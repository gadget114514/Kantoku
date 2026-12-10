#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

// Wire protocol shared by the JSONL transport (`kantoku-cli --mode rpc`) and
// the in-process WebView native bridge (design 7.1).  See doc/rpc-protocol.md.
namespace kantoku::rpc {

inline constexpr std::string_view kJsonRpcVersion = "2.0";
inline constexpr std::string_view kProtocolVersion = "1.0";

// Notifications (messages without an id) use this single method; the concrete
// event name lives in params.type.
inline constexpr std::string_view kEventMethod = "event";

enum class ErrorCode : int {
  ParseError = -32700,
  InvalidRequest = -32600,
  MethodNotFound = -32601,
  InvalidParams = -32602,
  InternalError = -32603,
  // Implementation-defined range (-32000..-32099).
  ApplicationError = -32000,
  NotFound = -32001,
  Conflict = -32002,
  Unsupported = -32003,
  ApprovalRequired = -32004,
  Busy = -32005,
  Timeout = -32006,
};

std::string_view error_code_name(ErrorCode code);
int error_code_value(ErrorCode code);

struct RpcError {
  int code = error_code_value(ErrorCode::ApplicationError);
  std::string message;
  nlohmann::json data = nullptr;

  nlohmann::json to_json() const;
  static RpcError from_json(const nlohmann::json& value);
};

struct RpcRequest {
  nlohmann::json id = nullptr;
  bool has_id = false;
  std::string method;
  nlohmann::json params = nlohmann::json::object();

  bool is_notification() const { return !has_id; }
};

struct RpcParseResult {
  bool ok = true;
  RpcRequest request;
  RpcError error;
};

// Validates the JSON-RPC envelope.  Does not validate params against a method.
RpcParseResult parse_request(const nlohmann::json& message);

nlohmann::json make_response(const nlohmann::json& id, nlohmann::json result);
nlohmann::json make_error_response(const nlohmann::json& id,
                                   const RpcError& error);
nlohmann::json make_notification(std::string method, nlohmann::json params);
// Event push: {"jsonrpc":"2.0","method":"event","params":{"type":...,"seq":...,...}}
nlohmann::json make_event(std::string type, nlohmann::json params,
                          std::int64_t seq);

// One JSON document per line (JSONL).  encode_line never emits raw newlines.
std::string encode_line(const nlohmann::json& message);
// Returns nullopt when the line is not valid JSON; `error` is then a parse
// error response payload.
std::optional<nlohmann::json> decode_line(std::string_view line,
                                          RpcError* error = nullptr);

// --- Parameter helpers -----------------------------------------------------
// All return a default when the key is absent or has the wrong type.
std::string param_string(const nlohmann::json& params, std::string_view key,
                         std::string fallback = {});
std::optional<std::string> param_optional_string(const nlohmann::json& params,
                                                 std::string_view key);
bool param_bool(const nlohmann::json& params, std::string_view key,
                bool fallback = false);
int param_int(const nlohmann::json& params, std::string_view key, int fallback);
std::int64_t param_int64(const nlohmann::json& params, std::string_view key,
                        std::int64_t fallback);
std::vector<std::string> param_strings(const nlohmann::json& params,
                                      std::string_view key);
nlohmann::json param_json(const nlohmann::json& params, std::string_view key,
                          nlohmann::json fallback = nullptr);
bool param_has(const nlohmann::json& params, std::string_view key);

}  // namespace kantoku::rpc
