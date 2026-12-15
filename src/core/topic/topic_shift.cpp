#include "core/topic/topic_shift.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <utility>
#include <vector>

#include "core/exec/text.h"

namespace kantoku::topic {
namespace {

using nlohmann::json;

constexpr const char* kClassifierSystemPrompt =
    "You are the topic-shift classifier of a coding agent session.\n"
    "Decide whether the user's new input continues the current work or "
    "starts a different topic that belongs in a new session.\n"
    "Use the session title and recent summary as context.\n"
    "Reply with strict JSON only, no prose:\n"
    "{\"decision\":\"continue\"|\"new_session\","
    "\"harness\":\"design\"|\"coding\"|\"supervisor\","
    "\"title\":\"short title\",\"confidence\":0.0}\n"
    "Rules:\n"
    "- \"continue\" for follow-ups, answers, and work on the same task.\n"
    "- \"new_session\" only when the input clearly starts an unrelated task.\n"
    "- harness: \"coding\" for implementation/build/test work, \"design\" for "
    "investigation, specifications and planning, \"supervisor\" for goal "
    "decomposition and coordination.\n"
    "- confidence is between 0 and 1.\n";

std::string lower_ascii(std::string_view text) {
  std::string lower(text);
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return lower;
}

std::string truncate(std::string text, std::size_t max_chars) {
  if (max_chars == 0 || text.size() <= max_chars) {
    return text;
  }
  return exec::truncate_utf8_head(text, max_chars) + "...";
}

std::string json_string(const json& object, const char* key) {
  if (!object.is_object()) {
    return {};
  }
  const auto it = object.find(key);
  if (it == object.end() || !it->is_string()) {
    return {};
  }
  return it->get<std::string>();
}

// Flattens a session message content (string, block array or object) to text.
std::string content_text(const json& content) {
  if (content.is_null()) {
    return {};
  }
  if (content.is_string()) {
    return content.get<std::string>();
  }
  if (content.is_array()) {
    std::string result;
    for (const auto& part : content) {
      std::string piece;
      if (part.is_string()) {
        piece = part.get<std::string>();
      } else if (part.is_object()) {
        piece = json_string(part, "text");
      }
      if (piece.empty()) {
        continue;
      }
      if (!result.empty()) {
        result.push_back('\n');
      }
      result += piece;
    }
    return result;
  }
  if (content.is_object()) {
    const std::string text = json_string(content, "text");
    return text.empty() ? content.dump() : text;
  }
  return content.dump();
}

bool is_initial_context(std::string_view content) {
  return content.rfind("[SESSION PURPOSE]", 0) == 0 ||
         content.rfind("[INSTRUCTION]", 0) == 0;
}

constexpr std::array<std::string_view, 14> kExplicitMarkers = {
    "別件",
    "ところで",
    "話は変わる",
    "話が変わ",
    "別の話",
    "別の話題",
    "new topic",
    "unrelated",
    "by the way",
    "btw",
    "different topic",
    "another topic",
    "switching gears",
    "on another note",
};

}  // namespace

bool has_explicit_marker(std::string_view input) {
  const std::string lower = lower_ascii(input);
  for (const std::string_view marker : kExplicitMarkers) {
    const std::string lowered_marker = lower_ascii(marker);
    if (lower.find(lowered_marker) != std::string::npos) {
      return true;
    }
  }
  return false;
}

PreFilterDecision pre_filter(const PreFilterInput& input) {
  if (!input.settings.enabled || !input.harness_allows) {
    return PreFilterDecision::Continue;
  }
  if (input.run_active) {
    return PreFilterDecision::Continue;
  }
  if (input.user_turns < 2) {
    return PreFilterDecision::Continue;
  }
  const bool marker = has_explicit_marker(input.input);
  if (!marker &&
      static_cast<int>(input.input.size()) < input.settings.min_input_chars) {
    return PreFilterDecision::Continue;
  }
  if (input.cooldown_active) {
    return PreFilterDecision::Continue;
  }
  return PreFilterDecision::Classify;
}

TopicClassification parse_classification(std::string_view response) {
  TopicClassification result;  // default: continue
  const std::size_t start = response.find('{');
  const std::size_t end = response.rfind('}');
  if (start == std::string_view::npos || end == std::string_view::npos ||
      end <= start) {
    return result;
  }
  const json document = json::parse(
      std::string(response.substr(start, end - start + 1)), nullptr, false);
  if (document.is_discarded() || !document.is_object()) {
    return result;
  }
  const std::string decision =
      lower_ascii(json_string(document, "decision"));
  if (decision != "new_session") {
    return result;
  }
  result.new_session = true;

  const std::string harness = json_string(document, "harness");
  if (harness == "design" || harness == "coding" || harness == "supervisor") {
    result.harness = harness;
  }

  const std::string title = json_string(document, "title");
  result.title = title.empty() ? "New topic" : title;

  const auto confidence = document.find("confidence");
  if (confidence != document.end() && confidence->is_number()) {
    result.confidence = std::clamp(confidence->get<double>(), 0.0, 1.0);
  }
  return result;
}

bool should_propose(const TopicClassification& classification,
                    const agent::TopicShiftSettings& settings) {
  return settings.enabled && classification.new_session &&
         classification.confidence >= settings.threshold;
}

LlmTopicClassifier::LlmTopicClassifier(
    std::shared_ptr<llm::ILlmProvider> provider, std::string model)
    : provider_(std::move(provider)), model_(std::move(model)) {}

TopicClassification LlmTopicClassifier::classify(
    const TopicClassifyRequest& request) {
  if (provider_ == nullptr) {
    return {};
  }

  llm::LlmRequest llm_request;
  llm_request.model = model_;
  llm_request.system = kClassifierSystemPrompt;
  llm_request.temperature = 0.0;
  llm_request.max_tokens = 300;

  std::string content;
  content += "Session title: ";
  content += request.session_title.empty() ? "(untitled)"
                                           : request.session_title;
  content += "\nRecent summary:\n";
  content += request.recent_summary.empty() ? "(none)"
                                            : request.recent_summary;
  content += "\nNew input:\n";
  content += request.input;

  llm::LlmMessage message;
  message.role = "user";
  message.content = std::move(content);
  llm_request.messages.push_back(std::move(message));

  std::string text;
  provider_->stream(
      llm_request,
      [&text](const llm::LlmEvent& event) {
        if (event.type == llm::LlmEventType::TextDelta) {
          text += event.text;
        }
      },
      []() { return false; });
  return parse_classification(text);
}

int user_turn_count(const session::Session& session) {
  int count = 0;
  for (const auto& item : session.build_context()) {
    if (item.type != "message" || !item.message.is_object()) {
      continue;
    }
    if (json_string(item.message, "role") != "user") {
      continue;
    }
    const std::string content =
        content_text(item.message.contains("content")
                         ? item.message.at("content")
                         : json());
    if (content.rfind("[TOOL RESULT", 0) == 0 ||
        content.rfind("[[EPHEMERAL:BRIEF]]", 0) == 0 ||
        is_initial_context(content)) {
      continue;
    }
    ++count;
  }
  return count;
}

std::string recent_summary(const session::Session& session,
                           std::size_t max_messages, std::size_t max_chars) {
  const std::vector<std::string> ids = session.path_to(session.active_leaf());

  for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
    const session::SessionEntry* entry = session.find(*it);
    if (entry == nullptr || entry->type != session::EntryType::Compaction) {
      continue;
    }
    const std::string summary = json_string(entry->value, "summary");
    if (!summary.empty()) {
      return truncate(summary, max_chars);
    }
  }

  std::vector<std::string> lines;
  for (auto it = ids.rbegin();
       it != ids.rend() && lines.size() < max_messages; ++it) {
    const session::SessionEntry* entry = session.find(*it);
    if (entry == nullptr || entry->type != session::EntryType::Message) {
      continue;
    }
    const std::string role = json_string(entry->value, "role");
    const std::string content =
        content_text(entry->value.contains("content")
                         ? entry->value.at("content")
                         : json());
    if (content.empty() ||
        content.rfind("[[EPHEMERAL:BRIEF]]", 0) == 0) {
      continue;
    }
    lines.push_back((role.empty() ? std::string("user") : role) + ": " +
                    truncate(content, 400));
  }
  std::reverse(lines.begin(), lines.end());

  std::string joined;
  for (const auto& line : lines) {
    if (!joined.empty()) {
      joined.push_back('\n');
    }
    joined += line;
  }
  return truncate(std::move(joined), max_chars);
}

}  // namespace kantoku::topic
