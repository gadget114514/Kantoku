#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace kantoku::plugins {

using Path = std::filesystem::path;

// Metadata for a discovered tool plugin. Plugins are folders containing a
// plugin.json manifest and a .dll/.so/.dylib (in-process) or .exe (subprocess)
// implementation.
struct PluginInfo {
  std::string id;
  std::string name;
  std::string description;
  std::string version;
  // "bundled" (<exe-dir>/plugins), "config" (<config-dir>/plugins) or
  // "data" (<data-dir>/plugins).
  std::string source;
  // "dll" (in-process shared library), "executable" (direct subprocess) or
  // "script" (script file run through an interpreter over stdio).
  std::string kind;
  Path manifest_path;
  Path entry_path;
  bool enabled_by_default = true;
  std::vector<std::string> tools;
};

}  // namespace kantoku::plugins
