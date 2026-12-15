#include "core/agent/compactor.h"

#include <algorithm>
#include <cctype>
#include <sstream>

#include "core/agent/agent_config.h"
#include "core/exec/text.h"

namespace kantoku::agent {
namespace {

std::vector<std::string> split_all_lines(std::string_view text) {
  std::vector<std::string> lines;
  std::string current;
  for (char c : text) {
    if (c == '\n') {
      if (!current.empty() && current.back() == '\r') {
        current.pop_back();
      }
      lines.push_back(current);
      current.clear();
    } else {
      current.push_back(c);
    }
  }
  if (!current.empty()) {
    if (current.back() == '\r') {
      current.pop_back();
    }
    lines.push_back(current);
  }
  return lines;
}

std::string join_lines(const std::vector<std::string>& lines) {
  std::string result;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) {
      result.push_back('\n');
    }
    result += lines[i];
  }
  return result;
}

bool starts_with_ci(std::string_view text, std::string_view prefix) {
  if (text.size() < prefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    const auto left = static_cast<unsigned char>(text[i]);
    const auto right = static_cast<unsigned char>(prefix[i]);
    if (std::tolower(left) != std::tolower(right)) {
      return false;
    }
  }
  return true;
}

std::string ltrim(std::string_view text) {
  std::size_t start = 0;
  while (start < text.size() &&
         (text[start] == ' ' || text[start] == '\t' || text[start] == '\r')) {
    ++start;
  }
  return std::string(text.substr(start));
}

std::string remove_ansi_escapes(std::string_view text) {
  std::string result;
  result.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c != '\x1b') {
      result.push_back(c);
      continue;
    }
    if (i + 1 >= text.size()) {
      break;
    }
    const char next = text[i + 1];
    if (next == '[') {
      i += 2;
      while (i < text.size()) {
        const unsigned char value = static_cast<unsigned char>(text[i]);
        if (value >= 0x40 && value <= 0x7e) {
          break;
        }
        ++i;
      }
    } else {
      ++i;
    }
  }
  return result;
}

bool is_boilerplate_line(const std::string& line) {
  const std::string trimmed = ltrim(line);
  if (trimmed.empty()) {
    return false;
  }
  static const char* const kPrefixes[] = {
      "[INFO", "[DEBUG", "[TRACE", "[VERBOSE", "INFO ", "DEBUG ", "TRACE ",
      "VERBOSE ",
  };
  for (const char* prefix : kPrefixes) {
    if (starts_with_ci(trimmed, prefix)) {
      return true;
    }
  }
  if (trimmed.find("Downloading") != std::string::npos &&
      trimmed.find('%') != std::string::npos) {
    return true;
  }
  if (trimmed.find("progress") != std::string::npos &&
      trimmed.find('%') != std::string::npos) {
    return true;
  }
  return false;
}

std::int64_t estimate_message(const CompactionMessage& message) {
  return estimate_tokens(message.role) + estimate_tokens(message.content);
}

}  // namespace

HybridCompactor::HybridCompactor(HybridCompactionConfig config,
                                 std::shared_ptr<ILlmSummarizer> summarizer)
    : config_(config), summarizer_(std::move(summarizer)) {}

std::string HybridCompactor::strip_boilerplate(std::string_view text) {
  const std::string cleaned = remove_ansi_escapes(text);
  std::vector<std::string> kept;
  for (const auto& line : split_all_lines(cleaned)) {
    if (is_boilerplate_line(line)) {
      continue;
    }
    kept.push_back(line);
  }
  return join_lines(kept);
}

std::string HybridCompactor::fold_duplicate_lines(std::string_view text) {
  const auto lines = split_all_lines(text);
  std::vector<std::string> folded;
  std::size_t index = 0;
  while (index < lines.size()) {
    std::size_t run = 1;
    while (index + run < lines.size() && lines[index + run] == lines[index]) {
      ++run;
    }
    if (run == 1) {
      folded.push_back(lines[index]);
    } else {
      folded.push_back(lines[index] + "  (x" + std::to_string(run) + ")");
    }
    index += run;
  }
  return join_lines(folded);
}

std::string HybridCompactor::tail_truncate(std::string_view text,
                                           std::size_t max_lines,
                                           std::size_t max_bytes) {
  if (text.empty()) {
    return {};
  }
  if (max_lines == 0) {
    max_lines = 1;
  }

  std::string result(text);
  const auto lines = split_all_lines(text);
  if (lines.size() > max_lines) {
    std::vector<std::string> truncated;
    const std::size_t omitted = lines.size() > max_lines ? lines.size() : 0;
    if (max_lines == 1) {
      truncated.push_back(lines.back());
    } else {
      std::size_t head_count = max_lines >= 6 ? 2 : 0;
      std::size_t tail_count =
          max_lines - head_count - (head_count > 0 ? 1 : 0);
      if (tail_count == 0) {
        tail_count = 1;
      }
      for (std::size_t i = 0; i < head_count; ++i) {
        truncated.push_back(lines[i]);
      }
      if (head_count > 0) {
        truncated.push_back("... [" + std::to_string(omitted) +
                            " lines omitted] ...");
      }
      const std::size_t tail_start =
          lines.size() > tail_count ? lines.size() - tail_count : 0;
      for (std::size_t i = tail_start; i < lines.size(); ++i) {
        truncated.push_back(lines[i]);
      }
    }
    result = join_lines(truncated);
  }

  if (max_bytes > 0 && result.size() > max_bytes) {
    std::string tail = exec::truncate_utf8_tail(result, max_bytes);
    const std::size_t newline = tail.find('\n');
    if (newline != std::string::npos && newline + 1 < tail.size()) {
      tail = tail.substr(newline + 1);
    }
    result = "... [truncated, earlier content omitted] ...\n" + tail;
  }
  return result;
}

std::string HybridCompactor::mechanical_digest(
    const CompactionMessage& message, const HybridCompactionConfig& config) {
  std::string text = strip_boilerplate(message.content);
  text = fold_duplicate_lines(text);
  text = tail_truncate(text, config.max_message_lines,
                       config.max_message_bytes);
  return text;
}

CompactionOutcome HybridCompactor::compact(const CompactionRequest& request) {
  CompactionOutcome outcome;
  std::int64_t tokens_before = request.estimated_tokens;
  if (tokens_before <= 0) {
    tokens_before = request.fixed_tokens;
    for (const auto& message : request.history) {
      tokens_before += estimate_message(message);
    }
  }
  outcome.tokens_before = tokens_before;

  const std::int64_t window = std::max<std::int64_t>(1, request.context_window);
  double ratio = request.trigger_ratio;
  if (!(ratio > 0.0) || ratio >= 1.0) {
    ratio = 0.75;
  }
  const std::int64_t threshold =
      static_cast<std::int64_t>(static_cast<double>(window) * ratio);

  if (tokens_before <= threshold || request.history.empty()) {
    outcome.tokens_after = tokens_before;
    return outcome;
  }

  const std::size_t keep_recent = std::max<std::size_t>(
      1, request.keep_recent_messages > 0 ? request.keep_recent_messages
                                          : config_.keep_recent_messages);
  if (request.history.size() <= keep_recent) {
    outcome.tokens_after = tokens_before;
    return outcome;
  }

  const std::size_t split = request.history.size() - keep_recent;
  if (split == 0) {
    outcome.tokens_after = tokens_before;
    return outcome;
  }

  std::ostringstream mechanical;
  for (std::size_t i = 0; i < split; ++i) {
    const auto& message = request.history[i];
    mechanical << (message.role.empty() ? "message" : message.role) << ": "
               << mechanical_digest(message, config_) << "\n";
  }
  std::string summary = tail_truncate(mechanical.str(), config_.max_summary_lines,
                                      0);

  std::int64_t recent_tokens = 0;
  for (std::size_t i = split; i < request.history.size(); ++i) {
    recent_tokens += estimate_message(request.history[i]);
  }
  std::int64_t tokens_after =
      request.fixed_tokens + estimate_tokens(summary) + recent_tokens;

  outcome.compacted = true;
  outcome.summary = summary;
  outcome.tokens_after = tokens_after;

  for (std::size_t i = split; i < request.history.size(); ++i) {
    if (!request.history[i].entry_id.empty()) {
      outcome.first_kept_entry_id = request.history[i].entry_id;
      break;
    }
  }
  if (outcome.first_kept_entry_id.empty()) {
    for (std::size_t i = request.history.size(); i > 0; --i) {
      if (!request.history[i - 1].entry_id.empty()) {
        outcome.first_kept_entry_id = request.history[i - 1].entry_id;
        break;
      }
    }
  }

  if (tokens_after <= threshold || summarizer_ == nullptr) {
    return outcome;
  }

  std::ostringstream transcript;
  for (std::size_t i = 0; i < split; ++i) {
    const auto& message = request.history[i];
    transcript << (message.role.empty() ? "message" : message.role) << ": "
               << mechanical_digest(message, config_) << "\n";
  }
  const std::string transcript_text =
      tail_truncate(transcript.str(), config_.max_transcript_bytes / 40 + 1,
                    config_.max_transcript_bytes);

  llm::Usage usage;
  std::string llm_summary;
  std::string error;
  ++summarizer_calls_;
  const bool ok =
      summarizer_->summarize(transcript_text, llm_summary, usage, error);
  if (ok && !llm_summary.empty()) {
    outcome.summary = llm_summary;
    outcome.used_llm = true;
    outcome.usage = usage;
    outcome.tokens_after = request.fixed_tokens +
                           estimate_tokens(outcome.summary) + recent_tokens;
  } else {
    outcome.error = error.empty() ? "compaction summarizer failed" : error;
  }
  return outcome;
}

ProviderSummarizer::ProviderSummarizer(
    std::shared_ptr<llm::ILlmProvider> provider, std::string model,
    std::string system_prompt)
    : provider_(std::move(provider)),
      model_(std::move(model)),
      system_prompt_(
          system_prompt.empty()
              ? std::string(
                    "You compact agent conversation history. Produce a concise "
                    "structured note covering: objective, decisions made, open "
                    "issues, referenced files and tool outcomes. Do not invent "
                    "facts. Keep it under 400 tokens.")
              : std::move(system_prompt)) {}

bool ProviderSummarizer::summarize(const std::string& transcript,
                                   std::string& summary, llm::Usage& usage,
                                   std::string& error) {
  if (provider_ == nullptr) {
    error = "no provider for compaction";
    return false;
  }
  ++calls_;

  llm::LlmRequest request;
  request.model = model_;
  request.system = system_prompt_;
  request.max_tokens = 800;
  llm::LlmMessage message;
  message.role = "user";
  message.content = transcript;
  request.messages.push_back(std::move(message));

  std::string text;
  llm::Usage collected;
  const llm::StreamResult result = provider_->stream(
      request,
      [&](const llm::LlmEvent& event) {
        if (event.type == llm::LlmEventType::TextDelta) {
          text += event.text;
        } else if (event.type == llm::LlmEventType::Usage) {
          collected = event.usage;
        }
      },
      {});

  usage = collected;
  if (result.status != llm::StreamStatus::Completed) {
    error = result.error.empty() ? "compaction stream failed" : result.error;
    return false;
  }
  if (text.empty()) {
    error = "compaction returned an empty summary";
    return false;
  }
  summary = std::move(text);
  return true;
}

}  // namespace kantoku::agent
