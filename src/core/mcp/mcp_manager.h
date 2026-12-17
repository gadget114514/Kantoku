#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core/mcp/mcp_client.h"
#include "core/mcp/mcp_config.h"
#include "core/mcp/mcp_types.h"

namespace kantoku::exec {
class ExecutionLogStore;
}

namespace kantoku::mcp {

using Path = std::filesystem::path;

struct McpExposedTool {
  McpToolInfo info;
  ApprovalDecision approval = ApprovalDecision::Confirm;

  const std::string& name() const { return info.name; }
  const std::string& server() const { return info.server; }
  std::string qualified_name() const { return info.qualified_name(); }
};

struct McpServerSummary {
  std::string name;
  std::string description;
  bool enabled = false;
  bool connected = false;
  std::size_t tool_count = 0;
};

struct McpServerStatus {
  std::string name;
  std::string description;
  std::string transport;
  bool enabled = false;
  bool connected = false;
  std::size_t tool_count = 0;
  unsigned int process_id = 0;
  std::string error;
};

struct McpCallOptions {
  std::int64_t timeout_ms = 0;
  std::function<bool()> is_cancelled;
  std::function<void(const nlohmann::json&)> on_progress;
  std::vector<std::string> fields;
  std::size_t max_bytes = 0;
  bool raw_output = false;
};

struct McpManagerOptions {
  Path user_config_dir;
  Path workspace;
  Path data_dir;
  bool workspace_trusted = false;
  std::vector<std::string> always_enabled_servers;
  std::function<bool(const McpToolInfo&, const nlohmann::json&)> approval_handler;
  std::function<void(std::string_view)> log_handler;
  std::size_t default_max_bytes = 8192;
  std::size_t head_lines = 20;
  std::size_t tail_lines = 80;
  std::vector<std::string> default_fields;
};

// Owns one long-lived MCP client per configured server and exposes tools only
// for servers enabled with mcp_enable.
class McpManager {
 public:
  explicit McpManager(McpManagerOptions options);
  ~McpManager();

  McpManager(const McpManager&) = delete;
  McpManager& operator=(const McpManager&) = delete;

  const std::vector<McpServerConfig>& servers() const { return servers_; }
  const std::vector<std::string>& warnings() const { return warnings_; }
  const std::vector<std::string>& errors() const { return errors_; }

  // Re-reads user and workspace mcp.json using the current trust state.
  // Existing connections are kept when their server config is unchanged.
  void reload_config();
  bool workspace_trusted() const;

  bool enable(std::string_view server, std::string* error = nullptr);
  bool disable(std::string_view server);
  bool is_enabled(std::string_view server) const;
  bool register_server(const std::string& name, const nlohmann::json& spec,
                       bool persist = true, std::string* error = nullptr);

  // Server name + one-line description shown in the static prefix.
  std::vector<McpServerSummary> summaries();
  std::vector<McpServerStatus> statuses() const;

  // Tools of enabled servers. Refreshes a stale tool cache first.
  std::vector<McpExposedTool> expanded_tools();

  McpToolResult call_tool(std::string_view server, std::string_view tool,
                          const nlohmann::json& arguments,
                          const McpCallOptions& options = {});
  McpToolResult call_qualified_tool(std::string_view qualified_name,
                                    const nlohmann::json& arguments,
                                    const McpCallOptions& options = {});

  void set_approval_handler(
      std::function<bool(const McpToolInfo&, const nlohmann::json&)> handler);
  void set_log_handler(std::function<void(std::string_view)> handler);

  ApprovalDecision approval_for(const McpServerConfig& config,
                                const McpToolInfo& tool) const;

 private:
  std::shared_ptr<McpClient> client_for(std::string_view server) const;
  std::shared_ptr<McpClient> ensure_client(const McpServerConfig& config,
                                          std::string* error);
  bool ensure_tools(const std::string& server,
                    const std::shared_ptr<McpClient>& client,
                    std::vector<McpToolInfo>* tools, McpError* error);
  McpToolResult project_result(std::string_view server, std::string_view tool,
                               McpToolResult result,
                               const McpCallOptions& options);

  McpManagerOptions options_;
  std::vector<McpServerConfig> servers_;
  std::vector<std::string> warnings_;
  std::vector<std::string> errors_;
  mutable std::mutex mutex_;
  std::map<std::string, std::shared_ptr<McpClient>> clients_;
  std::map<std::string, bool> enabled_;
  std::map<std::string, std::string> server_errors_;
  std::unique_ptr<exec::ExecutionLogStore> log_store_;
};

}  // namespace kantoku::mcp
