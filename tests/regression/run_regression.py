#!/usr/bin/env python3
"""Data-driven regression runner for Kantoku.

Loads every ``*.json`` case file under ``--cases`` (each file is
``{"schema_version": 1, "cases": [...]}``), runs each case and prints one
``PASS|FAIL <name> (<ms>)`` line per case followed by a summary. Exits 1 when
any case fails.

Case kinds
----------
``rpc``
    Starts ``kantoku-cli --mode rpc`` with a fresh data directory and
    workspace, sends each ``steps[i].request`` as one JSON-RPC line and checks
    ``steps[i].expect`` against the response.
``hancho_cli``
    Runs ``kantoku_regress_probe hancho-dispatch`` with the fake hancho-cli and
    checks the recorded argv against ``expect.calls``.

Expectation matching
--------------------
Objects match as subsets (every expected key must exist and match), arrays
match positionally with the same length, and these string/object markers are
special:

``"$any"``          matches any value.
``"$regex:<re>"``   matches a string searched by the regular expression.
``{"$contains": [..]}``  matches an array that contains every listed item
                        (each item matched with the same rules).

``steps[N].request`` strings may reference an earlier step with
``${steps.N.result.path.to.value}`` (N is the zero-based step index).
"""

import argparse
import json
import os
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import traceback

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
DEFAULT_CASES = os.path.join(SCRIPT_DIR, "cases")
FAKE_HANCHO_CLI = os.path.join(SCRIPT_DIR, "fake_hancho_cli.py")
DEFAULT_TIMEOUT = 60


class RegressionError(Exception):
    pass


# ---------------------------------------------------------------------------
# Matching
# ---------------------------------------------------------------------------


def _short(value, limit=240):
    text = json.dumps(value, ensure_ascii=False, default=str)
    return text if len(text) <= limit else text[:limit] + "..."


def match_value(expected, actual, path="$"):
    """Returns a list of human-readable mismatches (empty when it matches)."""
    if isinstance(expected, str) and expected == "$any":
        return []
    if isinstance(expected, str) and expected.startswith("$regex:"):
        pattern = expected[len("$regex:"):]
        if not isinstance(actual, str):
            return [f"{path}: expected a string matching /{pattern}/, got {_short(actual)}"]
        if re.search(pattern, actual) is None:
            return [f"{path}: expected a string matching /{pattern}/, got {_short(actual)}"]
        return []
    if isinstance(expected, dict):
        if set(expected) == {"$contains"}:
            wanted = expected["$contains"]
            if not isinstance(actual, list):
                return [f"{path}: expected an array, got {_short(actual)}"]
            errors = []
            for item in wanted:
                if not any(not match_value(item, candidate, path) for candidate in actual):
                    errors.append(
                        f"{path}: expected the array to contain {_short(item)}; "
                        f"got {_short(actual)}"
                    )
            return errors
        if not isinstance(actual, dict):
            return [f"{path}: expected an object, got {_short(actual)}"]
        errors = []
        for key, value in expected.items():
            if key not in actual:
                errors.append(f"{path}.{key}: missing (expected {_short(value)})")
            else:
                errors.extend(match_value(value, actual[key], f"{path}.{key}"))
        return errors
    if isinstance(expected, list):
        if not isinstance(actual, list):
            return [f"{path}: expected an array, got {_short(actual)}"]
        if len(expected) != len(actual):
            return [
                f"{path}: expected {len(expected)} item(s), got {len(actual)}: "
                f"{_short(actual)}"
            ]
        errors = []
        for index, (wanted, got) in enumerate(zip(expected, actual)):
            errors.extend(match_value(wanted, got, f"{path}[{index}]"))
        return errors
    if expected != actual:
        return [f"{path}: expected {_short(expected)}, got {_short(actual)}"]
    return []


# ---------------------------------------------------------------------------
# Step references
# ---------------------------------------------------------------------------

_REFERENCE = re.compile(r"\$\{steps\.(\d+)\.result((?:\.[A-Za-z0-9_\-]+)*)\}")


def _resolve_reference(results, match):
    index = int(match.group(1))
    if index >= len(results):
        raise RegressionError(
            f"${{steps.{index}.result}}: step {index} has not produced a result yet"
        )
    current = results[index]
    for part in [part for part in match.group(2).split(".") if part]:
        if isinstance(current, dict) and part in current:
            current = current[part]
        elif (
            isinstance(current, list)
            and part.isdigit()
            and int(part) < len(current)
        ):
            current = current[int(part)]
        else:
            raise RegressionError(
                f"${{steps.{index}.result{match.group(2)}}}: '{part}' not found in "
                f"{_short(current)}"
            )
    return current


def expand_references(value, results):
    if isinstance(value, str):
        whole = _REFERENCE.fullmatch(value)
        if whole is not None:
            return _resolve_reference(results, whole)

        def replace(match):
            resolved = _resolve_reference(results, match)
            return resolved if isinstance(resolved, str) else json.dumps(resolved)

        return _REFERENCE.sub(replace, value)
    if isinstance(value, dict):
        return {key: expand_references(item, results) for key, item in value.items()}
    if isinstance(value, list):
        return [expand_references(item, results) for item in value]
    return value


# ---------------------------------------------------------------------------
# RPC child process
# ---------------------------------------------------------------------------


class RpcProcess:
    def __init__(self, argv, cwd, env=None):
        self.argv = argv
        self.proc = subprocess.Popen(
            argv,
            cwd=cwd,
            env=env,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            bufsize=1,
        )
        self._lines = queue.Queue()
        self._stderr = []
        threading.Thread(target=self._pump_stdout, daemon=True).start()
        threading.Thread(target=self._pump_stderr, daemon=True).start()

    def _pump_stdout(self):
        for line in self.proc.stdout:
            self._lines.put(line.rstrip("\r\n"))
        self._lines.put(None)

    def _pump_stderr(self):
        for line in self.proc.stderr:
            self._stderr.append(line.rstrip("\r\n"))

    def send(self, message):
        if self.proc.stdin is None or self.proc.poll() is not None:
            raise RegressionError("kantoku-cli is no longer running")
        self.proc.stdin.write(json.dumps(message) + "\n")
        self.proc.stdin.flush()

    def _read_message(self, deadline):
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise RegressionError(
                    "timed out waiting for a response; stderr:\n" + self.stderr()
                )
            try:
                line = self._lines.get(timeout=remaining)
            except queue.Empty:
                raise RegressionError(
                    "timed out waiting for a response; stderr:\n" + self.stderr()
                )
            if line is None:
                raise RegressionError(
                    "kantoku-cli exited unexpectedly; stderr:\n" + self.stderr()
                )
            line = line.strip()
            if not line:
                continue
            try:
                return json.loads(line)
            except json.JSONDecodeError:
                continue  # ignore non-JSON noise on stdout

    def wait_for_response(self, request_id, timeout):
        deadline = time.monotonic() + timeout
        while True:
            message = self._read_message(deadline)
            if (
                isinstance(message, dict)
                and message.get("id") == request_id
                and ("result" in message or "error" in message)
            ):
                return message

    def stderr(self):
        return "\n".join(self._stderr[-40:])

    def close(self, timeout=10):
        try:
            self.send({"jsonrpc": "2.0", "id": "shutdown", "method": "rpc.shutdown"})
        except Exception:
            pass
        try:
            if self.proc.stdin is not None:
                self.proc.stdin.close()
        except Exception:
            pass
        try:
            self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()


# ---------------------------------------------------------------------------
# Case execution
# ---------------------------------------------------------------------------


def find_binary(build_dir, config, name):
    candidates = [
        os.path.join(build_dir, config, name),
        os.path.join(build_dir, name),
    ]
    for candidate in candidates:
        if os.path.isfile(candidate):
            return candidate
    for root, _dirs, files in os.walk(build_dir):
        if name in files:
            return os.path.join(root, name)
    raise RegressionError(f"{name} not found under {build_dir}")


def apply_fixture_entries(fixture, base):
    if not fixture:
        return
    if isinstance(fixture, str):
        source = fixture if os.path.isabs(fixture) else os.path.join(SCRIPT_DIR, fixture)
        shutil.copytree(source, base, dirs_exist_ok=True)
        return
    if not isinstance(fixture, dict):
        raise RegressionError("fixture must be an object of relative path -> content")
    for relative, content in fixture.items():
        target = os.path.join(base, relative)
        os.makedirs(os.path.dirname(target) or base, exist_ok=True)
        if isinstance(content, str):
            text = content
        else:
            text = json.dumps(content, indent=2)
        with open(target, "w", encoding="utf-8") as handle:
            handle.write(text)


def apply_fixture(fixture, workspace):
    apply_fixture_entries(fixture, workspace)


def run_rpc_case(case, cli_exe, work_root, verbose):
    directory = tempfile.mkdtemp(prefix="rpc-", dir=work_root)
    data_dir = os.path.join(directory, ".kantoku")
    workspace = os.path.join(directory, "workspace")
    os.makedirs(data_dir, exist_ok=True)
    os.makedirs(workspace, exist_ok=True)
    apply_fixture(case.get("fixture"), workspace)

    # Isolate the per-user config dir (catalog, MCP definitions, ...) so a case
    # never reads or writes the real one.
    env = dict(os.environ)
    if os.name == "nt":
        env["LOCALAPPDATA"] = directory
    else:
        env["XDG_CONFIG_HOME"] = directory
    config_dir = os.path.join(directory, "Kantoku")
    os.makedirs(config_dir, exist_ok=True)
    apply_fixture_entries(case.get("configFixture"), config_dir)
    for key, value in (case.get("env") or {}).items():
        text = str(value)
        text = text.replace("${tmp}", directory)
        text = text.replace("${workspace}", workspace)
        text = text.replace("${dataDir}", data_dir)
        text = text.replace("${configDir}", config_dir)
        env[str(key)] = text

    argv = [
        cli_exe,
        "--mode",
        "rpc",
        "--data-dir",
        data_dir,
        "--dir",
        workspace,
    ]
    if case.get("trustWorkspace"):
        argv.append("--trust-workspace")
    if verbose:
        print("    $ " + " ".join(argv))
    process = RpcProcess(argv, cwd=workspace, env=env)
    results = []
    errors = []
    timeout = case.get("timeout", DEFAULT_TIMEOUT)
    try:
        for index, step in enumerate(case.get("steps", [])):
            request = expand_references(step.get("request", {}), results)
            request.setdefault("jsonrpc", "2.0")
            request.setdefault("id", index + 1)
            if verbose:
                print("    > " + json.dumps(request))
            process.send(request)
            response = process.wait_for_response(request["id"], timeout)
            if verbose:
                print("    < " + json.dumps(response))
            results.append(response.get("result"))
            if "expect" in step:
                errors.extend(match_value(step["expect"], response, f"steps[{index}]"))
            if errors:
                break
    finally:
        process.close()
    return errors, directory


def run_hancho_case(case, probe_exe, work_root, verbose):
    directory = tempfile.mkdtemp(prefix="hancho-", dir=work_root)
    request_path = os.path.join(directory, "request.json")
    log_path = os.path.join(directory, "calls.jsonl")
    responses_path = os.path.join(directory, "responses.json")
    with open(request_path, "w", encoding="utf-8") as handle:
        json.dump(case.get("request", {}), handle)
    with open(responses_path, "w", encoding="utf-8") as handle:
        json.dump(case.get("responses", {}), handle)

    env = dict(os.environ)
    env["FAKE_HANCHO_LOG"] = log_path
    env["FAKE_HANCHO_RESPONSES"] = responses_path
    argv = [
        probe_exe,
        "hancho-dispatch",
        "--request",
        request_path,
        "--cli",
        sys.executable,
        FAKE_HANCHO_CLI,
    ]
    if verbose:
        print("    $ " + " ".join(argv))
    completed = subprocess.run(
        argv,
        cwd=SCRIPT_DIR,
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=case.get("timeout", DEFAULT_TIMEOUT),
    )
    if verbose:
        print("    probe stdout: " + completed.stdout.strip())
        if completed.stderr.strip():
            print("    probe stderr: " + completed.stderr.strip())
    if completed.returncode != 0:
        return [
            f"probe exited with {completed.returncode}: "
            f"{completed.stderr.strip() or completed.stdout.strip()}"
        ], directory

    try:
        result = json.loads(completed.stdout.strip().splitlines()[-1])
    except (IndexError, json.JSONDecodeError):
        return [
            f"probe output is not JSON: stdout={completed.stdout!r} "
            f"stderr={completed.stderr!r}"
        ], directory

    calls = []
    if os.path.isfile(log_path):
        with open(log_path, encoding="utf-8") as handle:
            for line in handle:
                line = line.strip()
                if line:
                    calls.append(json.loads(line))

    expect = case.get("expect", {})
    errors = []
    for key in ("ok", "ref", "error"):
        if key in expect:
            errors.extend(match_value(expect[key], result.get(key), f"result.{key}"))
    if "calls" in expect:
        expected_calls = expect["calls"]
        if len(expected_calls) != len(calls):
            errors.append(
                f"calls: expected {len(expected_calls)} call(s), got {len(calls)}: "
                f"{_short(calls)}"
            )
        else:
            for index, (wanted, got) in enumerate(zip(expected_calls, calls)):
                errors.extend(match_value(wanted, got, f"calls[{index}]"))
    return errors, directory


def run_probe_case(case, probe_exe, work_root, verbose):
    directory = tempfile.mkdtemp(prefix="case-", dir=work_root)
    request_path = os.path.join(directory, "request.json")
    with open(request_path, "w", encoding="utf-8") as handle:
        json.dump(case.get("request", {}), handle)

    subcommand = case.get("subcommand", "")
    if not subcommand:
        return ["probe case requires 'subcommand'"], directory

    env = os.environ.copy()
    env["USERPROFILE"] = directory
    env["HOME"] = directory
    argv = [probe_exe, subcommand, "--request", request_path]
    if verbose:
        print("    $ " + " ".join(argv))
    completed = subprocess.run(
        argv,
        cwd=SCRIPT_DIR,
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=case.get("timeout", DEFAULT_TIMEOUT),
    )
    if verbose:
        print("    probe stdout: " + completed.stdout.strip())
        if completed.stderr.strip():
            print("    probe stderr: " + completed.stderr.strip())
    if completed.returncode != 0:
        return [
            f"probe exited with {completed.returncode}: "
            f"{completed.stderr.strip() or completed.stdout.strip()}"
        ], directory

    try:
        result = json.loads(completed.stdout.strip().splitlines()[-1])
    except (IndexError, json.JSONDecodeError):
        return [
            f"probe output is not JSON: stdout={completed.stdout!r} "
            f"stderr={completed.stderr!r}"
        ], directory

    expect = case.get("expect", {})
    return match_value(expect, result, "result"), directory


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------


def load_cases(cases_dir):
    if not os.path.isdir(cases_dir):
        raise RegressionError(f"cases directory not found: {cases_dir}")
    cases = []
    for root, _dirs, files in os.walk(cases_dir):
        for name in sorted(files):
            if not name.endswith(".json"):
                continue
            path = os.path.join(root, name)
            with open(path, encoding="utf-8") as handle:
                document = json.load(handle)
            if document.get("schema_version") != 1:
                raise RegressionError(
                    f"{path}: schema_version must be 1, got {document.get('schema_version')!r}"
                )
            stem = os.path.splitext(os.path.relpath(path, cases_dir))[0]
            for index, case in enumerate(document.get("cases", [])):
                case = dict(case)
                case.setdefault("name", f"{stem}[{index}]")
                case["_source"] = path
                cases.append(case)
    return cases


def main(argv=None):
    parser = argparse.ArgumentParser(description="Kantoku regression runner")
    parser.add_argument("--build-dir", required=True, help="CMake build directory")
    parser.add_argument("--config", default="Debug", help="Build configuration")
    parser.add_argument("--cases", default=DEFAULT_CASES, help="Case directory")
    parser.add_argument("--filter", default="", help="Only run cases whose name contains this")
    parser.add_argument("--verbose", action="store_true", help="Show commands and payloads")
    args = parser.parse_args(argv)

    build_dir = os.path.abspath(args.build_dir)
    try:
        cases = load_cases(args.cases)
    except (RegressionError, json.JSONDecodeError) as error:
        print(f"error: {error}")
        return 1
    if args.filter:
        cases = [case for case in cases if args.filter in case["name"]]
    if not cases:
        print("no cases matched")
        return 1 if args.filter else 0

    cli_exe = probe_exe = None
    needs_cli = any(case.get("kind") == "rpc" for case in cases)
    needs_probe = any(
        case.get("kind") in ("hancho_cli", "probe") for case in cases
    )
    try:
        if needs_cli:
            cli_exe = find_binary(build_dir, args.config, "kantoku-cli.exe")
        if needs_probe:
            probe_exe = find_binary(build_dir, args.config, "kantoku_regress_probe.exe")
    except RegressionError as error:
        print(f"error: {error}")
        return 1

    work_root = os.path.join(build_dir, "regression-tmp")
    os.makedirs(work_root, exist_ok=True)

    passed = 0
    failed = 0
    for case in cases:
        name = case["name"]
        kind = case.get("kind")
        started = time.perf_counter()
        errors = []
        directory = None
        if args.verbose:
            print(f"# {name} ({kind}) from {case['_source']}")
        try:
            if kind == "rpc":
                errors, directory = run_rpc_case(case, cli_exe, work_root, args.verbose)
            elif kind == "hancho_cli":
                errors, directory = run_hancho_case(
                    case, probe_exe, work_root, args.verbose
                )
            elif kind == "probe":
                errors, directory = run_probe_case(
                    case, probe_exe, work_root, args.verbose
                )
            else:
                errors = [f"unknown case kind: {kind!r}"]
        except Exception as error:  # noqa: BLE001 - report any case failure
            errors = [f"{type(error).__name__}: {error}"]
            if args.verbose:
                errors.append(traceback.format_exc())
        elapsed_ms = int((time.perf_counter() - started) * 1000)
        if errors:
            failed += 1
            print(f"FAIL {name} ({elapsed_ms} ms)")
            for error in errors:
                print("  - " + str(error).replace("\n", "\n    "))
        else:
            passed += 1
            print(f"PASS {name} ({elapsed_ms} ms)")
        if directory is not None:
            if args.verbose:
                print(f"    kept: {directory}")
            else:
                shutil.rmtree(directory, ignore_errors=True)

    print()
    print(f"{passed} passed, {failed} failed, {passed + failed} case(s)")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
