"""OpenAI-compatible HTTP API for ComfyUI.

Adds these endpoints to the running ComfyUI server (same port, e.g. 8188):

    GET  /v1/models
    GET  /v1/models/{model}
    POST /v1/images/generations

Requests are translated into a ComfyUI workflow (``workflows/*.json``, API
format), queued through ComfyUI's own /prompt endpoint, and the resulting
images are returned as ``b64_json`` or ``url`` - the shape OpenAI clients
expect, so Open WebUI / SillyTavern / LibreChat / the openai python lib can
use ComfyUI as their image backend.

No extra dependencies: everything here relies on aiohttp, which ComfyUI
already ships.

Configuration lives in ``config.json`` next to this file and is re-read on
every request, so model/size changes do not need a restart.
"""

from __future__ import annotations

import asyncio
import base64
import json
import logging
import os
import random
import time
import uuid
from typing import Any
from urllib.parse import quote

import aiohttp
from aiohttp import web

from server import PromptServer

LOGGER = logging.getLogger("openai-api")

NODE_DIR = os.path.dirname(os.path.abspath(__file__))
CONFIG_PATH = os.path.join(NODE_DIR, "config.json")
WORKFLOW_DIR = os.path.join(NODE_DIR, "workflows")

# A shared client session; created lazily on the running event loop.
_session: aiohttp.ClientSession | None = None


# --------------------------------------------------------------------------
# helpers
# --------------------------------------------------------------------------
class ApiError(Exception):
    """Raised for anything that should be reported as an OpenAI-style error."""

    def __init__(self, status: int, message: str, type_: str = "invalid_request_error", code: str | None = None):
        super().__init__(message)
        self.status = status
        self.message = message
        self.type = type_
        self.code = code


def load_config() -> dict[str, Any]:
    try:
        with open(CONFIG_PATH, encoding="utf-8") as handle:
            return json.load(handle)
    except FileNotFoundError as exc:
        raise ApiError(500, f"config.json not found at {CONFIG_PATH}", "server_error") from exc
    except json.JSONDecodeError as exc:
        raise ApiError(500, f"config.json is not valid JSON: {exc}", "server_error") from exc


def load_workflow(name: str) -> dict[str, Any]:
    path = os.path.join(WORKFLOW_DIR, name)
    try:
        with open(path, encoding="utf-8") as handle:
            return json.load(handle)
    except FileNotFoundError as exc:
        raise ApiError(500, f"workflow '{name}' not found in {WORKFLOW_DIR}", "server_error") from exc
    except json.JSONDecodeError as exc:
        raise ApiError(500, f"workflow '{name}' is not valid JSON: {exc}", "server_error") from exc


def comfy_base_url(cfg: dict[str, Any]) -> str:
    """URL of this very ComfyUI instance, used for internal /prompt calls."""
    override = (cfg.get("comfyui_base_url") or "").strip()
    if override:
        return override.rstrip("/")
    server = PromptServer.instance
    host = getattr(server, "address", None) or "127.0.0.1"
    if host in ("0.0.0.0", "::", "[::]", ""):
        host = "127.0.0.1"
    return f"http://{host}:{getattr(server, 'port', 8188)}"


async def get_session() -> aiohttp.ClientSession:
    global _session
    if _session is None or _session.closed:
        _session = aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=None))
    return _session


def json_response(payload: Any, status: int = 200) -> web.Response:
    return web.json_response(payload, status=status, dumps=lambda o: json.dumps(o, ensure_ascii=False))


def error_response(err: ApiError) -> web.Response:
    body = {"error": {"message": err.message, "type": err.type, "param": None, "code": err.code}}
    return json_response(body, err.status)


def check_auth(cfg: dict[str, Any], request: web.Request) -> None:
    expected = (cfg.get("api_key") or "").strip()
    if not expected:
        return
    header = request.headers.get("Authorization", "")
    token = header[7:].strip() if header.lower().startswith("bearer ") else header.strip()
    if token != expected:
        raise ApiError(401, "Invalid API key", "authentication_error", "invalid_api_key")


# --------------------------------------------------------------------------
# request -> workflow
# --------------------------------------------------------------------------
def parse_size(size: str | None, model_cfg: dict[str, Any]) -> tuple[int, int]:
    default = model_cfg.get("default_size") or "1024x1024"
    raw = (size or "auto").strip().lower()
    if raw in ("auto", "", "default"):
        raw = default
    if "x" not in raw:
        raise ApiError(400, f"Invalid size '{size}', expected WIDTHxHEIGHT", "invalid_request_error", "invalid_size")
    try:
        width, height = (int(part) for part in raw.split("x", 1))
    except ValueError as exc:
        raise ApiError(400, f"Invalid size '{size}', expected WIDTHxHEIGHT", "invalid_request_error", "invalid_size") from exc
    if not (16 <= width <= 16384 and 16 <= height <= 16384):
        raise ApiError(400, f"size out of range: {width}x{height}", "invalid_request_error", "invalid_size")
    # latent spaces are 8 (SD1.5) or 16 (SD3/SDXL friendly); round down to 16
    return max(16, width // 16 * 16), max(16, height // 16 * 16)


def _follow_link(nodes: dict[str, Any], node: dict[str, Any], key: str) -> dict[str, Any] | None:
    link = (node.get("inputs") or {}).get(key)
    if isinstance(link, list) and link:
        return nodes.get(str(link[0]))
    return None


def patch_workflow(
    workflow: dict[str, Any],
    model_cfg: dict[str, Any],
    *,
    prompt: str,
    negative_prompt: str | None,
    width: int,
    height: int,
    batch: int,
    seed: int,
    overrides: dict[str, Any],
) -> tuple[dict[str, Any], str]:
    """Return (patched graph, sampler node id)."""
    nodes = json.loads(json.dumps(workflow))  # deep copy via JSON round-trip

    sampler_id = None
    for node_id, node in nodes.items():
        if node.get("class_type") in ("KSampler", "KSamplerAdvanced"):
            sampler_id = node_id
            break
    if sampler_id is None:
        raise ApiError(500, "workflow has no KSampler node", "server_error")

    sampler = nodes[sampler_id]
    inputs = sampler.setdefault("inputs", {})

    # ---- prompts -------------------------------------------------------
    positive = _follow_link(nodes, sampler, "positive")
    negative = _follow_link(nodes, sampler, "negative")

    if positive is None or "text" not in (positive.get("inputs") or {}):
        raise ApiError(500, "could not find the positive CLIPTextEncode of the sampler", "server_error")
    positive["inputs"]["text"] = prompt

    if negative_prompt and negative is not None and "text" in (negative.get("inputs") or {}):
        negative["inputs"]["text"] = negative_prompt

    # ---- latent size / batch -------------------------------------------
    latent = _follow_link(nodes, sampler, "latent_image")
    if latent is not None:
        lat_inputs = latent.setdefault("inputs", {})
        if "width" in lat_inputs:
            lat_inputs["width"] = width
        if "height" in lat_inputs:
            lat_inputs["height"] = height
        if "batch_size" in lat_inputs:
            lat_inputs["batch_size"] = batch

    # ---- sampler parameters --------------------------------------------
    sampler_params = {
        "seed": seed,
        "steps": overrides.get("steps", model_cfg.get("steps")),
        "cfg": overrides.get("cfg", model_cfg.get("cfg")),
        "sampler_name": overrides.get("sampler", model_cfg.get("sampler")),
        "scheduler": overrides.get("scheduler", model_cfg.get("scheduler")),
        "denoise": overrides.get("denoise"),
    }
    for key, value in sampler_params.items():
        if value is not None and key in (sampler.get("inputs") or {}):
            inputs[key] = value

    return nodes, sampler_id


async def submit_prompt(graph: dict[str, Any], cfg: dict[str, Any]) -> dict[str, Any]:
    """Queue the graph on this ComfyUI instance and wait for it to finish."""
    base = comfy_base_url(cfg)
    session = await get_session()
    timeout = float(cfg.get("timeout_seconds", 600))
    poll = float(cfg.get("poll_interval_seconds", 0.25))

    payload = {"prompt": graph, "client_id": str(uuid.uuid4())}
    try:
        async with session.post(f"{base}/prompt", json=payload) as response:
            text = await response.text()
            if response.status != 200:
                raise ApiError(500, f"ComfyUI rejected the workflow: {text[:800]}", "server_error")
            data = json.loads(text)
    except aiohttp.ClientError as exc:
        raise ApiError(502, f"cannot reach ComfyUI at {base}: {exc}", "server_error") from exc

    if data.get("node_errors"):
        raise ApiError(500, f"workflow node errors: {json.dumps(data['node_errors'])[:800]}", "server_error")

    prompt_id = data.get("prompt_id")
    if not prompt_id:
        raise ApiError(500, f"ComfyUI returned no prompt_id: {data}", "server_error")

    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        await asyncio.sleep(poll)
        try:
            async with session.get(f"{base}/history/{prompt_id}") as response:
                if response.status != 200:
                    continue
                history = await response.json(content_type=None)
        except (aiohttp.ClientError, asyncio.TimeoutError):
            continue

        entry = history.get(prompt_id)
        if not entry:
            continue

        status = entry.get("status") or {}
        if status.get("status_str") == "error":
            messages = status.get("messages") or []
            detail = json.dumps(messages[-3:], ensure_ascii=False) if messages else "unknown error"
            raise ApiError(500, f"generation failed: {detail[:800]}", "server_error", "generation_failed")
        if status.get("completed", False) or entry.get("outputs"):
            return entry

    raise ApiError(504, f"generation did not finish within {int(timeout)}s", "server_error", "timeout")


def output_images(entry: dict[str, Any]) -> list[dict[str, Any]]:
    images: list[dict[str, Any]] = []
    for node_output in (entry.get("outputs") or {}).values():
        for image in node_output.get("images") or []:
            if image.get("type", "output") == "output":
                images.append(image)
    return images


async def fetch_image(cfg: dict[str, Any], image: dict[str, Any]) -> bytes:
    base = comfy_base_url(cfg)
    params = {"filename": image["filename"], "subfolder": image.get("subfolder", ""), "type": image.get("type", "output")}
    session = await get_session()
    async with session.get(f"{base}/view", params=params) as response:
        if response.status != 200:
            raise ApiError(500, f"failed to fetch generated image: HTTP {response.status}", "server_error")
        return await response.read()


def image_url(request: web.Request, image: dict[str, Any]) -> str:
    query = f"filename={quote(image['filename'])}"
    if image.get("subfolder"):
        query += f"&subfolder={quote(image['subfolder'])}"
    query += "&type=output"
    return f"{request.scheme}://{request.host}/view?{query}"


# --------------------------------------------------------------------------
# HTTP handlers
# --------------------------------------------------------------------------
def model_catalog(cfg: dict[str, Any]) -> list[dict[str, Any]]:
    created = int(cfg.get("catalog_created") or 1700000000)
    return [
        {"id": name, "object": "model", "created": created, "owned_by": "comfyui"}
        for name in (cfg.get("models") or {})
    ]


async def handle_models(request: web.Request) -> web.Response:
    try:
        cfg = load_config()
        check_auth(cfg, request)
    except ApiError as err:
        return error_response(err)
    return json_response({"object": "list", "data": model_catalog(cfg)})


async def handle_model(request: web.Request) -> web.Response:
    try:
        cfg = load_config()
        check_auth(cfg, request)
        model_id = request.match_info["model"]
        for item in model_catalog(cfg):
            if item["id"] == model_id:
                return json_response(item)
        raise ApiError(404, f"The model '{model_id}' does not exist", "invalid_request_error", "model_not_found")
    except ApiError as err:
        return error_response(err)


async def handle_generations(request: web.Request) -> web.Response:
    started = time.monotonic()
    try:
        cfg = load_config()
        check_auth(cfg, request)

        try:
            body = await request.json()
        except Exception as exc:  # noqa: BLE001 - aiohttp raises several parse errors
            raise ApiError(400, f"request body is not valid JSON: {exc}", "invalid_request_error") from exc
        if not isinstance(body, dict):
            raise ApiError(400, "request body must be a JSON object", "invalid_request_error")

        models = cfg.get("models") or {}
        model_id = body.get("model") or cfg.get("default_model")
        if model_id not in models:
            raise ApiError(
                404,
                f"The model '{model_id}' does not exist. Available: {', '.join(models)}",
                "invalid_request_error",
                "model_not_found",
            )
        model_cfg = models[model_id]

        prompt = body.get("prompt")
        if not isinstance(prompt, str) or not prompt.strip():
            raise ApiError(400, "'prompt' is required", "invalid_request_error", "missing_prompt")

        try:
            batch = int(body.get("n") or 1)
        except (TypeError, ValueError) as exc:
            raise ApiError(400, "'n' must be an integer", "invalid_request_error") from exc
        max_batch = int(cfg.get("max_batch", 4))
        if not 1 <= batch <= max_batch:
            raise ApiError(400, f"'n' must be between 1 and {max_batch}", "invalid_request_error")

        width, height = parse_size(body.get("size"), model_cfg)
        seed = body.get("seed")
        seed = int(seed) if seed is not None else random.randint(0, 2**32 - 1)

        workflow = load_workflow(model_cfg["workflow"])
        graph, _ = patch_workflow(
            workflow,
            model_cfg,
            prompt=prompt,
            negative_prompt=body.get("negative_prompt"),
            width=width,
            height=height,
            batch=batch,
            seed=seed,
            overrides={
                "steps": body.get("steps"),
                "cfg": body.get("cfg"),
                "sampler": body.get("sampler"),
                "scheduler": body.get("scheduler"),
                "denoise": body.get("denoise"),
            },
        )

        entry = await submit_prompt(graph, cfg)
        images = output_images(entry)
        if not images:
            raise ApiError(500, "ComfyUI finished but produced no output images", "server_error", "no_images")

        response_format = (body.get("response_format") or "b64_json").lower()
        data: list[dict[str, Any]] = []
        for image in images:
            if response_format == "url":
                data.append({"url": image_url(request, image), "revised_prompt": prompt})
            else:
                raw = await fetch_image(cfg, image)
                data.append({"b64_json": base64.b64encode(raw).decode("ascii"), "revised_prompt": prompt})

        LOGGER.info(
            "generated %s image(s) model=%s size=%sx%s seed=%s in %.1fs",
            len(data), model_id, width, height, seed, time.monotonic() - started,
        )

        payload = {
            "created": int(time.time()),
            "data": data,
            "model": model_id,
            "seed": seed,
            "size": f"{width}x{height}",
        }
        return json_response(payload)
    except ApiError as err:
        return error_response(err)
    except Exception as exc:  # noqa: BLE001 - never leak a raw traceback to HTTP clients
        LOGGER.exception("unexpected error in /v1/images/generations")
        return error_response(ApiError(500, f"internal error: {exc}", "server_error"))


async def handle_options(request: web.Request) -> web.Response:
    return web.Response(status=204)


# --------------------------------------------------------------------------
# registration
# --------------------------------------------------------------------------
def register() -> None:
    server = PromptServer.instance
    if server is None:
        LOGGER.error("PromptServer is not initialised; OpenAI API routes were not added")
        return
    routes = server.routes
    if getattr(routes, "_openai_api_registered", False):
        return
    routes.get("/v1/models")(handle_models)
    routes.get("/v1/models/{model}")(handle_model)
    routes.post("/v1/images/generations")(handle_generations)
    routes.options("/v1/models")(handle_options)
    routes.options("/v1/models/{model}")(handle_options)
    routes.options("/v1/images/generations")(handle_options)
    routes._openai_api_registered = True
    LOGGER.info("OpenAI-compatible API registered: /v1/models, /v1/images/generations")
