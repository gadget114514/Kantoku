#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/llm/provider.h"

namespace kantoku::agent {

enum class Role { Design, Supervisor, Compaction, Router };

std::string_view role_name(Role role);
Role role_from_string(std::string_view name);

struct RoleModels {
  std::string default_model;
  std::string design;
  std::string supervisor;
  std::string compaction;
  // Cheap classification model (topic shift, routing). Falls back to the
  // compaction model, then the default model.
  std::string router;

  std::string model_for(Role role) const;
};

struct ProviderSettings {
  llm::ProviderConfig provider;
  std::string model;
};

constexpr std::int64_t kDefaultContextWindowTokens = 200000;

struct CompactionSettings {
  std::int64_t context_window = kDefaultContextWindowTokens;
  double trigger_ratio = 0.75;
  bool enable_llm = true;
  std::size_t keep_recent_messages = 4;
  std::size_t max_summary_lines = 60;
  ProviderSettings endpoint;
  bool has_endpoint = false;
  // True when keep_recent_messages came from a resolved harness; the agent
  // loop then forwards it as a per-run override to the compactor.
  bool harness_scoped = false;
};

struct ToolSettings {
  std::size_t read_max_lines = 200;
  std::filesystem::path skills_dir;
};

// harness-switching spec §8: whether a harness switch follows the harness
// model_role unless the session pins an explicit model.
struct HarnessSwitchSettings {
  bool follow_model_role = true;
};

// Topic-shift detection settings (harness-switching spec §6.4). Read from the
// top-level `topic_shift` object of config.json.
struct TopicShiftSettings {
  bool enabled = true;
  double threshold = 0.7;
  int cooldown_turns = 3;
  int min_input_chars = 24;
};

struct AgentConfig {
  ProviderSettings provider;
  RoleModels roles;
  CompactionSettings compaction;
  ToolSettings tools;
  HarnessSwitchSettings harness_switch;
  TopicShiftSettings topic_shift;
  // When true, an untitled session gets an LLM-generated title from its
  // first prompt. config.json: "autoTitle": true. Off by default.
  bool auto_title = false;
  // Exposes the local ComfyUI image tool. config.json: "comfyuiEnabled": true.
  // Off by default. Kept as a legacy alias for plugins["comfyui"].
  bool comfyui_enabled = false;
  // Per-plugin enable overrides read from config.json `plugins`:
  //   "plugins": { "my-plugin": { "enabled": false } }
  // Plugins not listed here use the plugin manifest/default.
  std::map<std::string, bool> plugin_enabled;
  int max_turns = 0;
};

struct ConfigLoadResult {
  bool ok = true;
  AgentConfig config;
  std::string error;
};

AgentConfig default_agent_config(const std::filesystem::path& data_dir);
void apply_provider_override(AgentConfig& config, std::string_view provider_name,
                             bool has_explicit_base_url = false,
                             bool has_explicit_api_key = false,
                             bool has_explicit_model = false);
AgentConfig parse_agent_config(const nlohmann::json& document,
                               const std::filesystem::path& data_dir,
                               std::string* error = nullptr);
ConfigLoadResult load_agent_config(const std::filesystem::path& data_dir);

std::int64_t estimate_tokens(std::string_view text);

std::string build_static_system_prefix(
    std::string_view workspace,
    const std::vector<std::string>& skill_index_lines);

}  // namespace kantoku::agent
