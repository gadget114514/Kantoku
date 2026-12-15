#include "core/supervisor/brief.h"

#include <algorithm>
#include <cstdio>
#include <sstream>

#include "core/exec/text.h"

namespace kantoku::supervisor {
namespace {

std::string compact_number(long long value) {
  if (value >= 1000) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.1fk",
                  static_cast<double>(value) / 1000.0);
    return buffer;
  }
  return std::to_string(value);
}

std::string money(double value) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "$%.2f", value);
  return buffer;
}

std::string percent(double ratio) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%.0f%%", ratio * 100.0);
  return buffer;
}

std::string quote_title(const std::string& title, std::size_t max_length = 40) {
  std::string value = title;
  if (value.size() > max_length) {
    value = exec::truncate_utf8_head(value, max_length) + "...";
  }
  return "\"" + value + "\"";
}

std::string task_line(const BriefTask& task) {
  std::ostringstream out;
  out << task.id << " " << quote_title(task.title) << " [";
  if (task.total > 0) {
    out << task.done << "/" << task.total << " done";
    if (task.running > 0) {
      out << ", " << task.running << " running";
    }
    if (task.blocked > 0) {
      out << ", " << task.blocked << " blocked";
    }
  } else {
    out << task.status;
  }
  out << "]";
  return out.str();
}

std::string attention_line(const BriefAttention& item) {
  std::ostringstream out;
  std::string kind = item.kind.empty() ? "NOTICE" : item.kind;
  while (kind.size() < 8) {
    kind.push_back(' ');
  }
  out << "  - " << kind << " " << item.id;
  std::vector<std::string> where;
  if (!item.task_id.empty()) {
    where.push_back(item.task_id);
  }
  if (!item.job_id.empty()) {
    where.push_back(item.job_id);
  }
  if (!where.empty()) {
    out << " (";
    for (std::size_t i = 0; i < where.size(); ++i) {
      if (i > 0) {
        out << "/";
      }
      out << where[i];
    }
    out << ")";
  }
  out << ": " << item.detail;
  if (!item.expect.empty()) {
    out << ". expect=" << item.expect;
  }
  if (!item.suggested.empty()) {
    out << " (suggested: " << item.suggested << ")";
  }
  return out.str();
}

}  // namespace

std::vector<std::string> detect_session_suggestions(
    const SessionSuggestionSignals& signals,
    const SessionSuggestionThresholds& thresholds) {
  std::vector<std::string> suggestions;
  if (signals.recent_compactions >= thresholds.compactions) {
    suggestions.push_back(
        "compaction is repeating (" +
        std::to_string(signals.recent_compactions) +
        "x recently); split the context with session_manage create");
  }
  if (signals.unrelated_task_groups >= thresholds.task_groups) {
    suggestions.push_back(
        std::to_string(signals.unrelated_task_groups) +
        " unrelated task groups share this session; create one session per "
        "scope with session_manage create");
  }
  if (signals.investigation_tokens >= thresholds.investigation_tokens) {
    suggestions.push_back(
        "investigation tokens exceeded " +
        std::to_string(thresholds.investigation_tokens) +
        "; move research into a child session and publish only the result");
  }
  if (signals.open_tasks >= thresholds.open_tasks &&
      signals.active_sessions <= 1) {
    suggestions.push_back(
        std::to_string(signals.open_tasks) +
        " open tasks in one session; consider splitting them across sessions");
  }
  if (signals.attention_items >= 3) {
    suggestions.push_back(
        "many items need attention; resolve or triage them before starting "
        "new work");
  }
  return suggestions;
}

int estimate_brief_tokens(std::string_view text) {
  if (text.empty()) {
    return 0;
  }
  return static_cast<int>((text.size() + 3) / 4);
}

std::string render_supervisor_brief(const BriefInput& input, int max_tokens) {
  const int cap = max_tokens > 0 ? max_tokens : kBriefMaxTokens;

  std::ostringstream header;
  header << "[SUPERVISOR BRIEF @ "
         << (input.timestamp.empty() ? "now" : input.timestamp);
  if (!input.data_dir.empty()) {
    header << " | data-dir: " << input.data_dir;
  }
  if (input.hancho.has_value() && !input.hancho->data_dir.empty()) {
    header << " | hancho-data-dir: " << input.hancho->data_dir;
  }
  header << " | isolation: " << input.isolation_level << "]";

  std::vector<std::string> task_lines;
  int open_tasks = 0;
  for (const auto& task : input.tasks) {
    if (task.status == "done" || task.status == "cancelled") {
      continue;
    }
    ++open_tasks;
    task_lines.push_back(task_line(task));
  }

  std::vector<std::string> running_lines;
  for (const auto& worker : input.running) {
    std::ostringstream out;
    out << worker.job_id;
    if (!worker.worker.empty()) {
      out << " (worker:" << worker.worker;
      if (!worker.elapsed.empty()) {
        out << ", " << worker.elapsed << " elapsed";
      }
      if (!worker.last_activity.empty()) {
        out << ", last: " << quote_title(worker.last_activity, 60);
      }
      out << ")";
    }
    running_lines.push_back(out.str());
  }

  std::vector<std::string> attention_lines;
  for (const auto& item : input.attention) {
    attention_lines.push_back(attention_line(item));
  }

  std::ostringstream usage;
  usage << "Usage (session): sup=" << compact_number(input.usage.supervisor_tokens)
        << " tok (" << money(input.usage.supervisor_cost) << ", cache "
        << percent(input.usage.cache_hit_ratio) << ") | workers="
        << compact_number(input.usage.worker_tokens) << " tok ("
        << money(input.usage.worker_cost) << ")";

  std::ostringstream sessions;
  sessions << "Sessions: " << input.sessions.active << " active, "
           << input.sessions.waiting << " waiting, " << input.sessions.total
           << " total";

  // Sections in priority order.  Optional sections are removed from the back
  // when the brief would exceed the token cap.
  struct Section {
    std::string text;
    bool optional = false;
  };
  std::vector<Section> sections;
  {
    std::ostringstream out;
    out << "Tasks: " << open_tasks << " open";
    if (!task_lines.empty()) {
      out << " (";
      for (std::size_t i = 0; i < task_lines.size(); ++i) {
        if (i > 0) {
          out << "; ";
        }
        out << task_lines[i];
      }
      out << ")";
    }
    sections.push_back({out.str(), false});
  }
  if (input.hancho.has_value()) {
    const BriefHancho& h = *input.hancho;
    std::ostringstream out;
    out << "Hancho [" << h.mode << "] " << h.jobs_total << " jobs ("
        << h.running << " run, " << h.waiting << " wait";
    if (h.blocked > 0) {
      out << ", " << h.blocked << " blocked";
    }
    if (h.failed > 0) {
      out << ", " << h.failed << " failed";
    }
    out << "), " << h.tasks << " tasks";
    if (h.bts_active > 0) {
      out << ", " << h.bts_active << " BT active";
    }
    if (h.triage_open > 0) {
      out << ", " << h.triage_open << " triage";
    }
    if (h.memory_records > 0) {
      out << ", memory " << h.memory_records;
    }
    if (h.worker_tokens > 0 || h.worker_cost > 0.0) {
      out << " | usage " << compact_number(h.worker_tokens) << " tok ("
          << money(h.worker_cost) << ")";
    }
    if (!h.rev.empty()) {
      out << " | rev " << h.rev;
    }
    for (const auto& queue : h.queues) {
      out << "\n  Queue " << queue;
    }
    for (const auto& bt : h.bts) {
      out << "\n  BT " << bt;
    }
    for (const auto& item : h.attention) {
      out << "\n  ! " << item;
    }
    sections.push_back({out.str(), false});
  }
  if (!running_lines.empty()) {
    std::ostringstream out;
    out << "Running: ";
    for (std::size_t i = 0; i < running_lines.size(); ++i) {
      if (i > 0) {
        out << "; ";
      }
      out << running_lines[i];
    }
    sections.push_back({out.str(), false});
  }
  if (!attention_lines.empty()) {
    std::ostringstream out;
    out << "Needs attention:";
    for (const auto& line : attention_lines) {
      out << "\n" << line;
    }
    sections.push_back({out.str(), false});
  }
  sections.push_back({usage.str(), false});
  sections.push_back({sessions.str(), true});
  if (!input.session_lines.empty()) {
    std::ostringstream out;
    out << "Sessions:";
    for (const auto& line : input.session_lines) {
      out << "\n  " << (line.symbol.empty() ? " " : line.symbol) << " "
          << line.id;
      if (!line.purpose.empty()) {
        out << " " << quote_title(line.purpose, 48);
      }
      out << " [";
      std::vector<std::string> parts;
      if (!line.status.empty()) {
        parts.push_back(line.status);
      }
      if (line.output_version > 0) {
        parts.push_back("v" + std::to_string(line.output_version));
      }
      if (line.children > 0) {
        parts.push_back(std::to_string(line.children) + " children");
      }
      if (line.attention) {
        parts.push_back("needs attention");
      }
      if (line.unread) {
        parts.push_back("unread");
      }
      for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out << ", ";
        out << parts[i];
      }
      out << "]";
    }
    sections.push_back({out.str(), true});
  }
  for (const auto& suggestion : input.suggestions) {
    sections.push_back({"Suggest: " + suggestion, true});
  }

  auto render = [&]() {
    std::ostringstream out;
    out << header.str();
    for (const auto& section : sections) {
      out << "\n" << section.text;
    }
    return out.str();
  };

  std::string text = render();
  while (estimate_brief_tokens(text) > cap) {
    bool removed = false;
    for (auto it = sections.rbegin(); it != sections.rend(); ++it) {
      if (it->optional) {
        sections.erase(std::next(it).base());
        removed = true;
        break;
      }
    }
    if (!removed) {
      break;
    }
    text = render();
  }

  if (estimate_brief_tokens(text) > cap) {
    // Hard cap: keep the head (attention first) and cut at a line boundary.
    // Reserve a few bytes for the truncation marker.
    std::size_t limit = static_cast<std::size_t>(cap) * 4;
    limit = limit > 32 ? limit - 32 : limit;
    while (limit > 0 && text.size() > limit && text[limit] != '\n') {
      --limit;
    }
    if (limit == 0) {
      limit = static_cast<std::size_t>(cap) * 4;
    }
    text = exec::truncate_utf8_head(text, std::min(limit, text.size()));
    if (text.size() > 1 && text.back() != '\n') {
      text += "\n... [brief truncated]";
    }
  }
  return text;
}

}  // namespace kantoku::supervisor
