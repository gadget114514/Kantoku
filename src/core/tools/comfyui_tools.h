#pragma once

#include <string>
#include <vector>

#include "core/tools/tool.h"
#include "core/tools/tool_registry.h"
#include "platform/platform.h"

namespace kantoku::tools {

// Dependencies for the ComfyUI tool.  The HTTP client is owned by the host
// (GUI / RPC mode) and must outlive the tool registry.
struct ComfyUiToolDeps {
  platform::IHttpClient* http = nullptr;
  std::string default_base_url = "http://127.0.0.1:8188";
};

// `comfyui` tool (native ComfyUI API):
//   action=workflows -> list bundled API-format workflows
//   action=generate  -> POST /prompt, poll /history/{id}, download /view
//                       and save images under <workspace>/out/comfyui/
// Only loopback base URLs are accepted.
std::vector<ToolDefinition> make_comfyui_tools(ComfyUiToolDeps deps);

void register_comfyui_tools(ToolRegistry& registry, ComfyUiToolDeps deps);

}  // namespace kantoku::tools
