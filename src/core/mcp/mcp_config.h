#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/mcp/mcp_types.h"

namespace kantoku::mcp {

using Path = std::filesystem::path;

// One entry from the standard `mcpServers` object.
struct McpServerConfig {
  std::string name;
  std::string transport = "stdio";  // stdio | http | pipe
  std::string description;

  // stdio
  std::string command;
  std::vector<std::string> args;
  std::vector<std::pair<std::string, std::string>> env;
  Path working_directory;

  // http
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;

  // pipe
  std::string pipe_name;

  std::int64_t default_timeout_ms = kDefaultToolTimeoutMs;
  std::map<std::string, std::int64_t> tool_timeout_ms;
  std::map<std::string, ApprovalDecision> approval_overrides;

  bool from_workspace = false;
  nlohmann::json raw = nlohmann::json::object();

  bool is_stdio() const { return transport == "stdio"; }
  bool is_http() const { return transport == "http"; }
  bool is_pipe() const { return transport == "pipe"; }
};

struct McpConfigLoadResult {
  std::vector<McpServerConfig> servers;
  std::vector<std::string> warnings;
  std::vector<std::string> errors;

  bool ok() const { return errors.empty(); }
  const McpServerConfig* find(std::string_view name) const;
};

// Loads the user-wide mcp.json and, when trusted, the workspace mcp.json.
// Workspace servers override user servers with the same name.
McpConfigLoadResult load_mcp_config(const Path& user_config_dir,
                                   const Path& workspace,
                                   bool workspace_trusted);

McpServerConfig parse_mcp_server(std::string_view name,
                                 const nlohmann::json& node,
                                 const Path& base_dir,
                                 std::vector<std::string>* warnings,
                                 std::vector<std::string>* errors);

// Trusted-workspace bookkeeping stored in <user-config>/workspaces.json.
class WorkspaceTrustStore {
 public:
  explicit WorkspaceTrustStore(Path config_dir);

  bool is_trusted(const Path& workspace) const;
  bool set_trusted(const Path& workspace, bool trusted);
  std::vector<Path> trusted_workspaces() const;

  const Path& config_dir() const { return config_dir_; }

 private:
  Path config_dir_;
};

}  // namespace kantoku::mcp
