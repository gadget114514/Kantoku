#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::exec {

enum class StreamEventType {
  Text,
  ToolCall,
  ToolResult,
  Usage,
  Error,
  Done,
};

std::string stream_event_type_name(StreamEventType type);

struct StreamEvent {
  StreamEventType type = StreamEventType::Text;

  std::string text;
  std::string tool_name;
  std::string tool_call_id;
  nlohmann::json input;
  nlohmann::json output;
  nlohmann::json usage;
  nlohmann::json raw;

  nlohmann::json to_json() const;
};

class StreamJsonNormalizer {
 public:
  explicit StreamJsonNormalizer(std::string provider = "auto");

  std::vector<StreamEvent> feed(std::string_view chunk);
  std::vector<StreamEvent> feed_line(std::string_view line);
  std::vector<StreamEvent> finish();

  const std::string& provider() const { return provider_; }

 private:
  std::vector<StreamEvent> normalize_line(std::string_view line);
  std::vector<StreamEvent> normalize_document(const nlohmann::json& document);
  void accumulate_usage(const nlohmann::json& usage);
  void emit_done(std::vector<StreamEvent>* events);

  std::string provider_;
  std::string buffer_;
  bool done_emitted_ = false;
  nlohmann::json usage_accum_ = nlohmann::json::object();
};

}  // namespace kantoku::exec
