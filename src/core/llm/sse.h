#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace kantoku::llm {

struct SseEvent {
  std::string event;
  std::string data;
  std::string id;
  std::optional<int> retry_ms;
};

class SseParser {
 public:
  using Handler = std::function<void(const SseEvent&)>;

  void feed(std::string_view chunk, const Handler& handler);
  void finish(const Handler& handler);
  void reset();

 private:
  void process_lines(const Handler& handler, bool flush);
  void process_line(std::string_view line, const Handler& handler);
  void dispatch(const Handler& handler);

  std::string buffer_;
  std::string event_name_;
  std::string data_;
  std::string last_id_;
  std::optional<int> retry_ms_;
  bool has_data_ = false;
  bool bom_checked_ = false;
};

}  // namespace kantoku::llm
