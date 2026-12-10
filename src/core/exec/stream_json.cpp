#include "core/exec/stream_json.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <utility>

#include "core/exec/text.h"

namespace kantoku::exec {
namespace {

std::string lower_ascii(std::string_view input) {
  std::string out(input);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

std::string trim(std::string_view input) {
  std::size_t begin = 0;
  while (begin < input.size() &&
         std::isspace(static_cast<unsigned char>(input[begin]))) {
    ++begin;
  }
  std::size_t end = input.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(input[end - 1]))) {
    --end;
  }
  return std::string(input.substr(begin, end - begin));
}

const nlohmann::json* find_first(const nlohmann::json& object,
                                 std::initializer_list<const char*> keys) {
  if (!object.is_object()) {
    return nullptr;
  }
  for (const char* key : keys) {
    if (object.contains(key)) {
      return &object.at(key);
    }
  }
  return nullptr;
}

std::string string_value(const nlohmann::json& value) {
  if (value.is_string()) {
    return value.get<std::string>();
  }
  return {};
}

std::string extract_text(const nlohmann::json& value, int depth = 0) {
  if (depth > 6) {
    return {};
  }
  if (value.is_string()) {
    return value.get<std::string>();
  }
  if (value.is_array()) {
    std::string out;
    for (const auto& item : value) {
      const std::string part = extract_text(item, depth + 1);
      if (!part.empty()) {
        out += part;
      }
    }
    return out;
  }
  if (!value.is_object()) {
    return {};
  }
  if (const auto* text = find_first(value, {"text", "content", "message",
                                            "result", "delta", "output"})) {
    const std::string extracted = extract_text(*text, depth + 1);
    if (!extracted.empty()) {
      return extracted;
    }
  }
  return {};
}

nlohmann::json merge_usage(nlohmann::json target, const nlohmann::json& add) {
  if (!add.is_object()) {
    return target;
  }
  if (!target.is_object()) {
    target = nlohmann::json::object();
  }
  for (const auto& [key, value] : add.items()) {
    if (value.is_number()) {
      const double previous =
          target.contains(key) && target.at(key).is_number()
              ? target.at(key).get<double>()
              : 0.0;
      target[key] = previous + value.get<double>();
    } else if (value.is_object()) {
      target[key] = merge_usage(target.value(key, nlohmann::json::object()),
                                value);
    } else if (!target.contains(key)) {
      target[key] = value;
    }
  }
  return target;
}

bool has_usage_keys(const nlohmann::json& value) {
  if (!value.is_object()) {
    return false;
  }
  static const char* keys[] = {
      "usage",          "input_tokens",   "output_tokens",
      "total_tokens",   "prompt_tokens",  "completion_tokens",
      "input",          "output",         "total",
      "cache_read_input_tokens", "cache_creation_input_tokens",
      "total_cost_usd", "cost_usd",       "cost",
      "token_usage",    "total_token_usage",
  };
  for (const char* key : keys) {
    if (value.contains(key)) {
      return true;
    }
  }
  return false;
}

nlohmann::json select_usage(const nlohmann::json& value) {
  if (!value.is_object()) {
    return value;
  }
  if (value.contains("usage")) {
    return value.at("usage");
  }
  if (value.contains("token_usage")) {
    return value.at("token_usage");
  }
  if (value.contains("total_token_usage")) {
    return value.at("total_token_usage");
  }
  return value;
}

const nlohmann::json* find_usage(const nlohmann::json& object) {
  if (!object.is_object()) {
    return nullptr;
  }
  if (const auto* usage = find_first(
          object, {"usage", "token_usage", "total_token_usage", "tokens"})) {
    return usage;
  }
  if (object.contains("info") && object.at("info").is_object()) {
    return find_usage(object.at("info"));
  }
  if (has_usage_keys(object)) {
    return &object;
  }
  return nullptr;
}

}  // namespace

std::string stream_event_type_name(StreamEventType type) {
  switch (type) {
    case StreamEventType::Text:
      return "text";
    case StreamEventType::ToolCall:
      return "tool_call";
    case StreamEventType::ToolResult:
      return "tool_result";
    case StreamEventType::Usage:
      return "usage";
    case StreamEventType::Error:
      return "error";
    case StreamEventType::Done:
      return "done";
  }
  return "text";
}

nlohmann::json StreamEvent::to_json() const {
  nlohmann::json value;
  value["type"] = stream_event_type_name(type);
  switch (type) {
    case StreamEventType::Text:
      value["text"] = text;
      break;
    case StreamEventType::Error:
      value["message"] = text;
      break;
    case StreamEventType::ToolCall:
      value["name"] = tool_name;
      if (!tool_call_id.empty()) {
        value["id"] = tool_call_id;
      }
      value["input"] = input;
      break;
    case StreamEventType::ToolResult:
      value["name"] = tool_name;
      if (!tool_call_id.empty()) {
        value["id"] = tool_call_id;
      }
      value["output"] = output;
      break;
    case StreamEventType::Usage:
      value["usage"] = usage;
      break;
    case StreamEventType::Done:
      value["usage"] = usage;
      break;
  }
  return value;
}

StreamJsonNormalizer::StreamJsonNormalizer(std::string provider)
    : provider_(lower_ascii(provider)) {
  if (provider_.empty()) {
    provider_ = "auto";
  }
}

std::vector<StreamEvent> StreamJsonNormalizer::feed(std::string_view chunk) {
  buffer_.append(chunk);
  std::vector<StreamEvent> events;
  std::size_t start = 0;
  while (true) {
    const std::size_t newline = buffer_.find('\n', start);
    if (newline == std::string::npos) {
      break;
    }
    std::string line = buffer_.substr(start, newline - start);
    start = newline + 1;
    std::vector<StreamEvent> line_events = feed_line(line);
    for (auto& event : line_events) {
      events.push_back(std::move(event));
    }
  }
  buffer_.erase(0, start);
  return events;
}

std::vector<StreamEvent> StreamJsonNormalizer::feed_line(std::string_view line) {
  const std::string cleaned = trim(strip_utf8_bom(line));
  if (cleaned.empty()) {
    return {};
  }
  return normalize_line(cleaned);
}

std::vector<StreamEvent> StreamJsonNormalizer::finish() {
  std::vector<StreamEvent> events;
  if (!buffer_.empty()) {
    std::vector<StreamEvent> remaining = feed_line(buffer_);
    buffer_.clear();
    for (auto& event : remaining) {
      events.push_back(std::move(event));
    }
  }
  emit_done(&events);
  return events;
}

void StreamJsonNormalizer::accumulate_usage(const nlohmann::json& usage) {
  usage_accum_ = merge_usage(usage_accum_, usage);
}

void StreamJsonNormalizer::emit_done(std::vector<StreamEvent>* events) {
  if (done_emitted_) {
    return;
  }
  done_emitted_ = true;
  StreamEvent done;
  done.type = StreamEventType::Done;
  done.usage = usage_accum_;
  events->push_back(std::move(done));
}

std::vector<StreamEvent> StreamJsonNormalizer::normalize_line(
    std::string_view line) {
  nlohmann::json document;
  try {
    document = nlohmann::json::parse(std::string(line));
  } catch (const nlohmann::json::exception&) {
    StreamEvent event;
    event.type = StreamEventType::Text;
    event.text = std::string(line);
    return {std::move(event)};
  }
  return normalize_document(document);
}

std::vector<StreamEvent> StreamJsonNormalizer::normalize_document(
    const nlohmann::json& document) {
  std::vector<StreamEvent> events;

  if (!document.is_object()) {
    StreamEvent text;
    text.type = StreamEventType::Text;
    text.text = extract_text(document);
    text.raw = document;
    if (!text.text.empty()) {
      events.push_back(std::move(text));
    }
    return events;
  }

  nlohmann::json payload = document;
  std::string type;

  if (document.contains("msg") && document.at("msg").is_object()) {
    payload = document.at("msg");
    type = string_value(payload.value("type", nlohmann::json()));
  }
  if (type.empty() && document.contains("type")) {
    type = string_value(document.at("type"));
  }
  type = lower_ascii(type);

  if (const nlohmann::json* usage = find_usage(payload)) {
    nlohmann::json selected = select_usage(*usage);
    accumulate_usage(selected);
    StreamEvent usage_event;
    usage_event.type = StreamEventType::Usage;
    usage_event.usage = selected;
    usage_event.raw = document;
    events.push_back(std::move(usage_event));
  }

  if (payload.contains("message") && payload.at("message").is_object()) {
    const nlohmann::json& message = payload.at("message");
    if (message.contains("content") &&
        (message.at("content").is_array() || message.at("content").is_object())) {
      payload = message;
    }
  }

  if (type == "error" || type == "failure" || type == "stream_error") {
    StreamEvent error;
    error.type = StreamEventType::Error;
    error.text = extract_text(payload);
    if (error.text.empty()) {
      error.text = extract_text(document);
    }
    error.raw = document;
    events.push_back(std::move(error));
    return events;
  }

  if (type == "done" || type == "complete" || type == "completed" ||
      type == "finished" || type == "result" || type == "task_complete" ||
      type == "turn_complete") {
    std::string final_text;
    if (const auto* text_field =
            find_first(payload, {"result", "message", "text", "response"})) {
      final_text = extract_text(*text_field);
    }
    if (final_text.empty() && type != "done" && type != "complete") {
      final_text = extract_text(payload);
    }
    if (!final_text.empty()) {
      StreamEvent text;
      text.type = StreamEventType::Text;
      text.text = final_text;
      text.raw = document;
      events.push_back(std::move(text));
    }
    emit_done(&events);
    return events;
  }

  if (type == "tool_use" || type == "tool_call" || type == "toolcall" ||
      type == "exec_command_begin" || type == "command_begin") {
    StreamEvent call;
    call.type = StreamEventType::ToolCall;
    if (const auto* name = find_first(payload, {"name", "tool", "tool_name",
                                                "command"})) {
      call.tool_name = extract_text(*name);
    }
    if (const auto* id = find_first(payload, {"id", "tool_use_id", "call_id"})) {
      call.tool_call_id = extract_text(*id);
    }
    if (const auto* input = find_first(payload, {"input", "arguments", "args"})) {
      call.input = *input;
    } else if (payload.contains("command")) {
      call.input = payload.at("command");
    }
    call.raw = document;
    events.push_back(std::move(call));
    return events;
  }

  if (type == "tool_result" || type == "toolresult" ||
      type == "exec_command_end" || type == "command_end") {
    StreamEvent result;
    result.type = StreamEventType::ToolResult;
    if (const auto* name = find_first(payload, {"name", "tool", "tool_name"})) {
      result.tool_name = extract_text(*name);
    }
    if (const auto* id =
            find_first(payload, {"tool_use_id", "id", "call_id"})) {
      result.tool_call_id = extract_text(*id);
    }
    if (const auto* output =
            find_first(payload, {"output", "result", "stdout", "content"})) {
      result.output = *output;
    } else {
      result.output = payload;
    }
    result.raw = document;
    events.push_back(std::move(result));
    return events;
  }

  if (payload.contains("content") && payload.at("content").is_array()) {
    for (const auto& block : payload.at("content")) {
      if (!block.is_object()) {
        continue;
      }
      const std::string block_type =
          lower_ascii(string_value(block.value("type", nlohmann::json())));
      if (block_type == "text") {
        StreamEvent text;
        text.type = StreamEventType::Text;
        text.text = extract_text(block);
        text.raw = block;
        if (!text.text.empty()) {
          events.push_back(std::move(text));
        }
      } else if (block_type == "tool_use") {
        StreamEvent call;
        call.type = StreamEventType::ToolCall;
        call.tool_name = extract_text(block.value("name", nlohmann::json()));
        call.tool_call_id =
            extract_text(block.value("id", nlohmann::json()));
        call.input = block.value("input", nlohmann::json::object());
        call.raw = block;
        events.push_back(std::move(call));
      } else if (block_type == "tool_result") {
        StreamEvent result;
        result.type = StreamEventType::ToolResult;
        result.tool_call_id =
            extract_text(block.value("tool_use_id", nlohmann::json()));
        result.output = block.value("content", nlohmann::json());
        result.raw = block;
        events.push_back(std::move(result));
      } else {
        StreamEvent text;
        text.type = StreamEventType::Text;
        text.text = extract_text(block);
        text.raw = block;
        if (!text.text.empty()) {
          events.push_back(std::move(text));
        }
      }
    }
    if (!events.empty()) {
      return events;
    }
  }

  if (type == "text" || type == "content_block_delta" ||
      type == "content_block_start" || type == "message_delta" ||
      type == "agent_message" || type == "agent_reasoning" ||
      type == "reasoning" || type == "message" || type == "assistant" ||
      type == "response") {
    StreamEvent text;
    text.type = StreamEventType::Text;
    text.text = extract_text(payload);
    if (text.text.empty()) {
      text.text = extract_text(document);
    }
    text.raw = document;
    if (!text.text.empty()) {
      events.push_back(std::move(text));
    }
    return events;
  }

  if (type == "system" || type == "init" || type == "step_start" ||
      type == "step_finish" || type == "start") {
    return events;
  }

  StreamEvent text;
  text.type = StreamEventType::Text;
  text.text = extract_text(payload);
  text.raw = document;
  if (!text.text.empty()) {
    events.push_back(std::move(text));
  }
  return events;
}

}  // namespace kantoku::exec
