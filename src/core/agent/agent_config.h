#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/llm/provider.h"

namespace kantoku::agent {

enum class Role { Design, Supervisor, Compaction };

std::string_view role_name(Role role);
Role role_from_string(std::string_view name);

struct RoleModels {
  std::string default_model;
  std::string design;
  std::string supervisor;
  std::string compaction;

  std::string model_for(Role role) const;
};

struct ProviderSettings {
  llm::ProviderConfig provider;
  std::string model;
};

struct CompactionSettings {
  std::int64_t context_window = 128000;
  double trigger_ratio = 0.75;
  bool enable_llm = true;
  std::size_t keep_recent_messages = 4;
  std::size_t max_summary_lines = 60;
  ProviderSettings endpoint;
  bool has_endpoint = false;
};

struct ToolSettings {
  std::size_t read_max_lines = 200;
  std::filesystem::path skills_dir;
};

struct AgentConfig {
  ProviderSettings provider;
  RoleModels roles;
  CompactionSettings compaction;
  ToolSettings tools;
  int max_turns = 12;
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
