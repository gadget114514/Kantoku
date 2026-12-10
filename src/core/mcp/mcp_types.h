#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::mcp {

using Path = std::filesystem::path;

// The MCP tool timeout is capped at 24 hours (design §9.3).
constexpr std::int64_t kMaxToolTimeoutMs = 86400LL * 1000;
constexpr std::int64_t kDefaultToolTimeoutMs = 120LL * 1000;

std::int64_t clamp_timeout_ms(std::int64_t requested_ms);

enum class ApprovalDecision { Allow, Confirm, Deny };

std::string_view approval_decision_name(ApprovalDecision decision);
ApprovalDecision approval_decision_from_string(std::string_view value,
                                               ApprovalDecision fallback);

enum class McpErrorClass {
  None,
  Config,
  Transport,
  Timeout,
  Cancelled,
  ApprovalRequired,
  ApprovalDenied,
  Protocol,
  Tool,
  Server,
};

std::string_view mcp_error_class_name(McpErrorClass error_class);

struct McpError {
  McpErrorClass error_class = McpErrorClass::None;
  std::string summary;
  std::vector<std::string> next_actions;
  nlohmann::json details = nlohmann::json::object();

  bool ok() const { return error_class == McpErrorClass::None; }
  static McpError make(McpErrorClass error_class, std::string summary,
                       std::vector<std::string> next_actions = {},
                       nlohmann::json details = nlohmann::json::object());
  nlohmann::json to_json() const;
  std::string render() const;
};

McpError normalize_rpc_error(const nlohmann::json& error);

struct McpToolInfo {
  std::string server;
  std::string name;
  std::string description;
  nlohmann::json input_schema = nlohmann::json::object();
  nlohmann::json annotations = nlohmann::json::object();
  bool read_only = false;
  bool destructive = false;
  bool idempotent = false;
  bool open_world = false;

  std::string qualified_name() const;
};

struct McpToolResult {
  bool ok = true;
  bool is_error = false;
  std::string text;
  nlohmann::json structured = nlohmann::json();
  bool truncated = false;
  bool json_projected = false;
  std::size_t original_bytes = 0;
  std::size_t total_lines = 0;
  std::string full_log_path;
  McpError error;

  nlohmann::json to_json() const;
};

struct McpProjectionOptions {
  bool enabled = true;
  std::size_t max_bytes = 8192;
  std::size_t head_lines = 20;
  std::size_t tail_lines = 80;
  std::vector<std::string> fields;
  Path full_log_path;
};

// Applies the shared output projection (design §4.3) to a raw MCP result.
McpToolResult project_mcp_result(McpToolResult result,
                                 const McpProjectionOptions& options);

// Extracts human-readable text and structured content from a tools/call
// result payload.
void extract_tool_content(const nlohmann::json& payload, McpToolResult* result);

}  // namespace kantoku::mcp
