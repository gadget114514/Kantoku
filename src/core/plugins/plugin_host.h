#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/agent/agent_config.h"
#include "core/exec/process.h"
#include "core/plugins/tool_plugin.h"
#include "core/tools/tool_registry.h"

namespace kantoku::plugins {

struct PluginHostOptions {
  // Folder containing bundled plugins (default: <executable-dir>/plugins).
  // Each plugin lives in its own folder with plugin.json plus a .dll /
  // .so / .dylib, .exe, or script file (.py/.js/.ps1/.sh/...).
  Path bundled_plugins_dir;
  // User-wide plugins: <config-dir>/plugins.
  Path config_dir;
  // Workspace/project data-dir plugins: <data-dir>/plugins.
  Path data_dir;
  Path workspace;
  // Only scan <data-dir>/plugins when the workspace is explicitly trusted.
  bool workspace_trusted = false;
  // HTTP client exposed to DLL plugins through the host service API.
  platform::IHttpClient* http = nullptr;
  // Optional process runner used by .exe plugins. When null the host creates
  // and owns the platform runner.
  exec::IProcessRunner* process_runner = nullptr;
};

// Discovers and registers tool plugins.
//
// Discovery scans plugin roots in precedence order:
//   1. bundled_plugins_dir (default <exe-dir>/plugins)
//   2. <config-dir>/plugins
//   3. <data-dir>/plugins
// Each folder tree is searched for `plugin.json` manifests. A manifest
// describes the plugin and its tools and points at (or sits next to) a
// .dll/.so/.dylib shared library, an .exe, or a script file (.py/.js/.ps1/
// .sh/...). DLL plugins are called in-process through plugin_abi.h; .exe and
// script plugins run as one-shot stdio subprocesses using the JSON request /
// response protocol. Later roots override earlier roots with the same id.
//
// All discovered tools are added to the registry, including disabled plugins,
// so config.json `plugins.<id>.enabled` can toggle them at run time based on
// each tool's plugin_enabled_by_default flag.
class PluginHost {
 public:
  explicit PluginHost(PluginHostOptions options);
  ~PluginHost();
  PluginHost(const PluginHost&) = delete;
  PluginHost& operator=(const PluginHost&) = delete;

  // Adds every discovered plugin tool to `registry`. Existing tools are not
  // overwritten (a warning is recorded instead).
  void register_tools(tools::ToolRegistry& registry);

  std::vector<PluginInfo> list() const;

  // Problems encountered while loading manifests/libraries/executables
  // (malformed JSON, missing entry, invalid ABI, duplicate tools).
  const std::vector<std::string>& warnings() const;

 private:
  struct State;
  std::shared_ptr<State> state_;
};

// Drops tools whose owning plugin is disabled by config.json
// `plugins.<id>.enabled` (falling back to the plugin's default).
tools::ToolRegistry without_disabled_plugins(const tools::ToolRegistry& source,
                                             const agent::AgentConfig& config);

}  // namespace kantoku::plugins
