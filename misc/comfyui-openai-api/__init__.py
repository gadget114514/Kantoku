"""ComfyUI OpenAI-compatible API - registers /v1/* routes on the ComfyUI server.

This pack exposes no canvas nodes; it only adds HTTP endpoints.
"""

from .openai_api import register

register()

NODE_CLASS_MAPPINGS = {}
NODE_DISPLAY_NAME_MAPPINGS = {}

__all__ = ["NODE_CLASS_MAPPINGS", "NODE_DISPLAY_NAME_MAPPINGS"]
