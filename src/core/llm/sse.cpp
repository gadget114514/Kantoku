#include "core/llm/sse.h"

#include <algorithm>
#include <charconv>
#include <cstddef>

namespace kantoku::llm {
namespace {

constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";

bool starts_with_bom_prefix(std::string_view text) {
  if (text.size() >= kUtf8Bom.size()) {
    return false;
  }
  return kUtf8Bom.substr(0, text.size()) == text;
}

}  // namespace

void SseParser::reset() {
  buffer_.clear();
  event_name_.clear();
  data_.clear();
  last_id_.clear();
  retry_ms_.reset();
  has_data_ = false;
  bom_checked_ = false;
}

void SseParser::feed(std::string_view chunk, const Handler& handler) {
  buffer_.append(chunk);

  if (!bom_checked_) {
    if (buffer_.size() >= kUtf8Bom.size()) {
      if (std::string_view(buffer_).substr(0, kUtf8Bom.size()) == kUtf8Bom) {
        buffer_.erase(0, kUtf8Bom.size());
      }
      bom_checked_ = true;
    } else if (!starts_with_bom_prefix(buffer_)) {
      bom_checked_ = true;
    } else {
      return;
    }
  }

  process_lines(handler, false);
}

void SseParser::finish(const Handler& handler) {
  process_lines(handler, true);
  if (!buffer_.empty()) {
    process_line(buffer_, handler);
    buffer_.clear();
  }
  dispatch(handler);
}

void SseParser::process_lines(const Handler& handler, bool flush) {
  std::size_t consumed = 0;
  while (consumed < buffer_.size()) {
    const std::size_t lf = buffer_.find('\n', consumed);
    const std::size_t cr = buffer_.find('\r', consumed);
    std::size_t end = std::string::npos;
    if (lf != std::string::npos && cr != std::string::npos) {
      end = std::min(lf, cr);
    } else if (lf != std::string::npos) {
      end = lf;
    } else {
      end = cr;
    }

    if (end == std::string::npos) {
      break;
    }

    if (buffer_[end] == '\r' && end + 1 == buffer_.size() && !flush) {
      break;
    }

    const std::string_view line(buffer_.data() + consumed, end - consumed);
    std::size_t next = end + 1;
    if (buffer_[end] == '\r' && next < buffer_.size() && buffer_[next] == '\n') {
      ++next;
    }
    process_line(line, handler);
    consumed = next;
  }

  if (consumed > 0) {
    buffer_.erase(0, consumed);
  }
}

void SseParser::process_line(std::string_view line, const Handler& handler) {
  if (line.empty()) {
    dispatch(handler);
    return;
  }
  if (line.front() == ':') {
    return;
  }

  const std::size_t colon = line.find(':');
  std::string_view field = colon == std::string_view::npos
                               ? line
                               : line.substr(0, colon);
  std::string_view value;
  if (colon != std::string_view::npos) {
    value = line.substr(colon + 1);
    if (!value.empty() && value.front() == ' ') {
      value.remove_prefix(1);
    }
  }

  if (field == "data") {
    if (has_data_) {
      data_.push_back('\n');
    }
    data_.append(value);
    has_data_ = true;
  } else if (field == "event") {
    event_name_.assign(value);
  } else if (field == "id") {
    if (value.find('\0') == std::string_view::npos) {
      last_id_.assign(value);
    }
  } else if (field == "retry") {
    int parsed = 0;
    const auto result =
        std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (result.ec == std::errc() && result.ptr == value.data() + value.size() &&
        parsed >= 0) {
      retry_ms_ = parsed;
    }
  }
}

void SseParser::dispatch(const Handler& handler) {
  if (!has_data_ && event_name_.empty()) {
    return;
  }
  SseEvent event;
  event.event = event_name_;
  event.data = data_;
  event.id = last_id_;
  event.retry_ms = retry_ms_;
  event_name_.clear();
  data_.clear();
  has_data_ = false;
  retry_ms_.reset();
  if (handler) {
    handler(event);
  }
}

}  // namespace kantoku::llm
