#pragma once

#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/rpc/rpc_dispatcher.h"

namespace kantoku::mcp {

// Approval treatment for a tool exposed by the Kantoku MCP server.
enum class McpToolApproval { Allow, Confirm, Deny };

struct McpServerTool {
  std::string name;
  std::string description;
  // RPC dispatcher method (for example "project.create") backing this tool.
  std::string rpc_method;
  nlohmann::json input_schema = nlohmann::json::object();
  bool read_only = false;
  bool destructive = false;
  bool idempotent = false;
  bool open_world = false;
  McpToolApproval approval = McpToolApproval::Allow;
  std::string approval_reason;
};

struct McpServerOptions {
  std::string server_name = "kantoku";
  // Empty means KANTOKU_VERSION.
  std::string server_version;
  std::string instructions;
  // A Confirm tool may run when the caller passes "approved": true (the
  // human-in-the-loop client already asked the user).
  bool accept_approved_flag = true;
  // Protocol versions this server understands, newest last.
  std::vector<std::string> supported_protocol_versions = {
      "2024-11-05", "2025-03-26", "2025-06-18"};
};

// Exposes Kantoku's RPC command set as an MCP server (design §9.3),
// speaking newline-delimited JSON-RPC 2.0 over stdio.
//
// Tool calls are forwarded to the RpcDispatcher, so the MCP server and
// `kantoku-cli --mode rpc` share one command implementation.  Tools whose
// approval policy is Confirm go through the dispatcher's ApprovalGate first:
// the call returns an approval_required tool error with an approvalId, which
// `approval_decide` can approve or deny; the tool can then be retried with
// that approvalId (or with "approved": true).
class McpServer {
 public:
  explicit McpServer(rpc::RpcDispatcher& dispatcher,
                     McpServerOptions options = {});

  McpServer(const McpServer&) = delete;
  McpServer& operator=(const McpServer&) = delete;

  // Handles one decoded JSON-RPC message.  Returns a response for requests
  // and nullopt for notifications.
  std::optional<nlohmann::json> handle(const nlohmann::json& message);

  // Decodes one JSONL line and handles it.  Parse failures produce a
  // JSON-RPC parse error response.
  std::optional<nlohmann::json> handle_line(std::string_view line);

  // Runs the stdio loop until EOF.
  int serve(std::istream& input, std::ostream& output);

  const std::vector<McpServerTool>& tools() const { return tools_; }
  const McpServerTool* find_tool(std::string_view name) const;

  nlohmann::json tools_list_json() const;

  // Executes one tool call and returns an MCP tools/call result (success or
  // isError).  Unknown tools should be rejected by the caller.
  nlohmann::json call_tool(const std::string& name,
                           nlohmann::json arguments);

  bool initialized() const { return initialized_; }
  const McpServerOptions& options() const { return options_; }

 private:
  void register_tools();
  void add_tool(McpServerTool tool);

  nlohmann::json initialize_result(const nlohmann::json& params) const;

  // Approval policy for one call.  Allow means run, Confirm means ask.
  McpToolApproval effective_approval(const McpServerTool& tool,
                                     const nlohmann::json& arguments) const;

  nlohmann::json tool_error(std::string error_class, std::string message,
                            nlohmann::json extra = nlohmann::json::object()) const;
  nlohmann::json dispatch(const McpServerTool& tool,
                          nlohmann::json arguments);

  rpc::RpcDispatcher& dispatcher_;
  McpServerOptions options_;
  std::vector<McpServerTool> tools_;
  bool initialized_ = false;
  int next_approval_id_ = 1;
};

}  // namespace kantoku::mcp
