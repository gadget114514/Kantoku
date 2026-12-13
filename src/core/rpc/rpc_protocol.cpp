#include "core/rpc/rpc_protocol.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <utility>

namespace kantoku::rpc {

std::string_view error_code_name(ErrorCode code) {
  switch (code) {
    case ErrorCode::ParseError:
      return "parse_error";
    case ErrorCode::InvalidRequest:
      return "invalid_request";
    case ErrorCode::MethodNotFound:
      return "method_not_found";
    case ErrorCode::InvalidParams:
      return "invalid_params";
    case ErrorCode::InternalError:
      return "internal_error";
    case ErrorCode::ApplicationError:
      return "application_error";
    case ErrorCode::NotFound:
      return "not_found";
    case ErrorCode::Conflict:
      return "conflict";
    case ErrorCode::Unsupported:
      return "unsupported";
    case ErrorCode::ApprovalRequired:
      return "approval_required";
    case ErrorCode::Busy:
      return "busy";
    case ErrorCode::Timeout:
      return "timeout";
  }
  return "application_error";
}

int error_code_value(ErrorCode code) { return static_cast<int>(code); }

nlohmann::json RpcError::to_json() const {
  nlohmann::json value = {{"code", code}, {"message", message}};
  if (!data.is_null()) {
    value["data"] = data;
  }
  return value;
}

RpcError RpcError::from_json(const nlohmann::json& value) {
  RpcError error;
  if (!value.is_object()) {
    return error;
  }
  if (value.contains("code") && value.at("code").is_number_integer()) {
    error.code = value.at("code").get<int>();
  }
  if (value.contains("message") && value.at("message").is_string()) {
    error.message = value.at("message").get<std::string>();
  }
  if (value.contains("data")) {
    error.data = value.at("data");
  }
  return error;
}

RpcParseResult parse_request(const nlohmann::json& message) {
  RpcParseResult result;
  const auto invalid = [&](std::string text) {
    result.ok = false;
    result.error.code = error_code_value(ErrorCode::InvalidRequest);
    result.error.message = std::move(text);
    return result;
  };

  if (!message.is_object()) {
    return invalid("request must be a JSON object");
  }
  if (message.contains("jsonrpc")) {
    const auto& version = message.at("jsonrpc");
    if (!version.is_string() || version.get<std::string>() != kJsonRpcVersion) {
      return invalid("jsonrpc must be \"2.0\"");
    }
  }
  if (!message.contains("method") || !message.at("method").is_string() ||
      message.at("method").get<std::string>().empty()) {
    return invalid("method must be a non-empty string");
  }
  result.request.method = message.at("method").get<std::string>();

  if (message.contains("id")) {
    const auto& id = message.at("id");
    if (!(id.is_null() || id.is_string() || id.is_number())) {
      return invalid("id must be a string, number or null");
    }
    result.request.has_id = true;
    result.request.id = id;
  }
  if (message.contains("params")) {
    const auto& params = message.at("params");
    if (!(params.is_object() || params.is_array() || params.is_null())) {
      return invalid("params must be an object, array or null");
    }
    result.request.params = params.is_null() ? nlohmann::json::object() : params;
  }
  return result;
}

nlohmann::json make_response(const nlohmann::json& id, nlohmann::json result) {
  return {{"jsonrpc", std::string(kJsonRpcVersion)},
          {"id", id},
          {"result", std::move(result)}};
}

nlohmann::json make_error_response(const nlohmann::json& id,
                                   const RpcError& error) {
  return {{"jsonrpc", std::string(kJsonRpcVersion)},
          {"id", id},
          {"error", error.to_json()}};
}

nlohmann::json make_notification(std::string method, nlohmann::json params) {
  return {{"jsonrpc", std::string(kJsonRpcVersion)},
          {"method", std::move(method)},
          {"params", std::move(params)}};
}

nlohmann::json make_event(std::string type, nlohmann::json params,
                          std::int64_t seq) {
  if (!params.is_object()) {
    params = nlohmann::json::object();
  }
  params["type"] = std::move(type);
  params["seq"] = seq;
  return make_notification(std::string(kEventMethod), std::move(params));
}

std::string encode_line(const nlohmann::json& message) {
  // Tool output can contain bytes from the Windows ANSI codepage; never let
  // the JSON encoder throw on them (replace with U+FFFD instead).
  std::string line =
      message.dump(-1, ' ', false,
                   nlohmann::json::error_handler_t::replace);
  // JSON strings encode embedded newlines as \n, so one document is one line.
  std::replace(line.begin(), line.end(), '\n', ' ');
  line.push_back('\n');
  return line;
}

std::optional<nlohmann::json> decode_line(std::string_view line,
                                          RpcError* error) {
  while (!line.empty() &&
         (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) {
    line.remove_suffix(1);
  }
  if (line.empty()) {
    if (error != nullptr) {
      error->code = error_code_value(ErrorCode::ParseError);
      error->message = "empty input line";
    }
    return std::nullopt;
  }
  nlohmann::json parsed = nlohmann::json::parse(line.begin(), line.end(),
                                               nullptr, false);
  if (parsed.is_discarded()) {
    if (error != nullptr) {
      error->code = error_code_value(ErrorCode::ParseError);
      error->message = "invalid JSON";
    }
    return std::nullopt;
  }
  return parsed;
}

namespace {

const nlohmann::json* find_param(const nlohmann::json& params,
                                std::string_view key) {
  if (!params.is_object()) {
    return nullptr;
  }
  const auto it = params.find(std::string(key));
  return it == params.end() ? nullptr : &*it;
}

}  // namespace

std::string param_string(const nlohmann::json& params, std::string_view key,
                         std::string fallback) {
  const auto* value = find_param(params, key);
  if (value == nullptr || !value->is_string()) {
    return fallback;
  }
  return value->get<std::string>();
}

std::optional<std::string> param_optional_string(const nlohmann::json& params,
                                                 std::string_view key) {
  const auto* value = find_param(params, key);
  if (value == nullptr || !value->is_string()) {
    return std::nullopt;
  }
  return value->get<std::string>();
}

bool param_bool(const nlohmann::json& params, std::string_view key,
                bool fallback) {
  const auto* value = find_param(params, key);
  if (value == nullptr || !value->is_boolean()) {
    return fallback;
  }
  return value->get<bool>();
}

int param_int(const nlohmann::json& params, std::string_view key, int fallback) {
  const auto* value = find_param(params, key);
  if (value == nullptr || !value->is_number_integer()) {
    return fallback;
  }
  return value->get<int>();
}

std::int64_t param_int64(const nlohmann::json& params, std::string_view key,
                         std::int64_t fallback) {
  const auto* value = find_param(params, key);
  if (value == nullptr || !value->is_number_integer()) {
    return fallback;
  }
  return value->get<std::int64_t>();
}

std::vector<std::string> param_strings(const nlohmann::json& params,
                                      std::string_view key) {
  std::vector<std::string> result;
  const auto* value = find_param(params, key);
  if (value == nullptr || !value->is_array()) {
    return result;
  }
  for (const auto& item : *value) {
    if (item.is_string()) {
      result.push_back(item.get<std::string>());
    }
  }
  return result;
}

nlohmann::json param_json(const nlohmann::json& params, std::string_view key,
                          nlohmann::json fallback) {
  const auto* value = find_param(params, key);
  if (value == nullptr) {
    return fallback;
  }
  return *value;
}

bool param_has(const nlohmann::json& params, std::string_view key) {
  return find_param(params, key) != nullptr;
}

}  // namespace kantoku::rpc
