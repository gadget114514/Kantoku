#include "tui/model.h"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace kantoku::tui {

std::string_view session_status_symbol(SessionStatus status) {
  switch (status) {
    case SessionStatus::Idle:
      return "\u25CB";  // ○
    case SessionStatus::Working:
      return "\u25CF";  // ●
    case SessionStatus::NeedsAttention:
      return "!";
    case SessionStatus::Unread:
      return "*";
    case SessionStatus::Failed:
      return "\u00D7";  // ×
    case SessionStatus::Done:
      return "\u2713";  // ✓
  }
  return "?";
}

std::string_view session_status_name(SessionStatus status) {
  switch (status) {
    case SessionStatus::Idle:
      return "idle";
    case SessionStatus::Working:
      return "working";
    case SessionStatus::NeedsAttention:
      return "needs attention";
    case SessionStatus::Unread:
      return "unread";
    case SessionStatus::Failed:
      return "failed";
    case SessionStatus::Done:
      return "done";
  }
  return "unknown";
}

std::string_view timeline_kind_name(TimelineKind kind) {
  switch (kind) {
    case TimelineKind::User:
      return "user";
    case TimelineKind::Assistant:
      return "assistant";
    case TimelineKind::Supervisor:
      return "supervisor";
    case TimelineKind::Tool:
      return "tool";
    case TimelineKind::Notice:
      return "notice";
    case TimelineKind::Escalation:
      return "escalation";
    case TimelineKind::Triage:
      return "triage";
    case TimelineKind::System:
      return "system";
  }
  return "unknown";
}

int unread_session_count(const TuiModel& model) {
  int unread = 0;
  for (const SessionView& session : model.sessions) {
    unread += std::max(0, session.unread);
    if (session.status == SessionStatus::Unread) {
      ++unread;
    }
  }
  return unread;
}

int attention_session_count(const TuiModel& model) {
  int count = 0;
  for (const SessionView& session : model.sessions) {
    if (session.status == SessionStatus::NeedsAttention ||
        session.status == SessionStatus::Failed) {
      ++count;
    }
  }
  return count;
}

int open_attention_count(const TuiModel& model) {
  int count = 0;
  for (const AttentionView& item : model.attention) {
    if (item.status == "open" || item.status.empty()) {
      ++count;
    }
  }
  return count;
}

const SessionView* current_session(const TuiModel& model) {
  for (const SessionView& session : model.sessions) {
    if (session.current) {
      return &session;
    }
  }
  return model.sessions.empty() ? nullptr : &model.sessions.front();
}

SessionView* current_session(TuiModel& model) {
  for (SessionView& session : model.sessions) {
    if (session.current) {
      return &session;
    }
  }
  return model.sessions.empty() ? nullptr : &model.sessions.front();
}

std::string format_token_count(long tokens) {
  if (tokens < 0) {
    return "0";
  }
  char buffer[64];
  if (tokens >= 1000000) {
    std::snprintf(buffer, sizeof(buffer), "%.1fM", tokens / 1000000.0);
  } else if (tokens >= 1000) {
    std::snprintf(buffer, sizeof(buffer), "%.1fk", tokens / 1000.0);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%ld", tokens);
  }
  return buffer;
}

std::string format_percent(double rate) {
  if (rate < 0.0) {
    rate = 0.0;
  }
  if (rate > 1.0) {
    rate = 1.0;
  }
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%d%%",
                static_cast<int>(rate * 100.0 + 0.5));
  return buffer;
}

std::string trim_copy(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

std::string lower_copy(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return out;
}

}  // namespace kantoku::tui
