#include "core/compaction/strategy.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <sstream>
#include <unordered_set>

#include "core/agent/agent_config.h"

namespace kantoku::compaction {
namespace {

std::vector<std::string> split_lines(std::string_view text) {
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

std::string lower_ascii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return value;
}

bool starts_with(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         text.substr(0, prefix.size()) == prefix;
}

bool is_tool_result(std::string_view content) {
  return starts_with(content, "[TOOL RESULT");
}

std::int64_t message_tokens(const CompactionMessage& message) {
  return agent::estimate_tokens(message.role) +
         agent::estimate_tokens(message.content);
}

std::int64_t history_tokens(const CompactionRequest& request) {
  if (request.estimated_tokens > 0) {
    return request.estimated_tokens;
  }
  std::int64_t total = request.fixed_tokens;
  for (const auto& message : request.history) {
    total += message_tokens(message);
  }
  return total;
}

std::int64_t compaction_threshold(const CompactionRequest& request) {
  const std::int64_t window =
      std::max<std::int64_t>(1, request.context_window);
  double ratio = request.trigger_ratio;
  if (!(ratio > 0.0) || ratio >= 1.0) {
    ratio = 0.75;
  }
  return static_cast<std::int64_t>(static_cast<double>(window) * ratio);
}

std::int64_t recent_tokens(const CompactionRequest& request,
                           std::size_t split) {
  std::int64_t total = 0;
  for (std::size_t i = split; i < request.history.size(); ++i) {
    total += message_tokens(request.history[i]);
  }
  return total;
}

std::string first_kept_entry_id(const CompactionRequest& request,
                                std::size_t split) {
  for (std::size_t i = split; i < request.history.size(); ++i) {
    if (!request.history[i].entry_id.empty()) {
      return request.history[i].entry_id;
    }
  }
  for (std::size_t i = request.history.size(); i > 0; --i) {
    if (!request.history[i - 1].entry_id.empty()) {
      return request.history[i - 1].entry_id;
    }
  }
  return {};
}

std::string render_transcript(const std::vector<CompactionMessage>& history,
                              std::size_t begin, std::size_t end,
                              const agent::HybridCompactionConfig& config) {
  std::ostringstream out;
  for (std::size_t i = begin; i < end; ++i) {
    const auto& message = history[i];
    out << (message.role.empty() ? "message" : message.role) << ": "
        << agent::HybridCompactor::mechanical_digest(message, config) << "\n";
  }
  return out.str();
}

agent::HybridCompactionConfig to_hybrid(const MechanicalStrategyConfig& config) {
  agent::HybridCompactionConfig hybrid;
  hybrid.keep_recent_messages = config.keep_recent_messages;
  hybrid.max_summary_lines = config.max_summary_lines;
  hybrid.max_message_lines = config.max_message_lines;
  hybrid.max_message_bytes = config.max_message_bytes;
  hybrid.max_transcript_bytes = config.max_transcript_bytes;
  return hybrid;
}

agent::HybridCompactionConfig to_hybrid(const StructuredSummaryConfig& config) {
  agent::HybridCompactionConfig hybrid;
  hybrid.keep_recent_messages = config.keep_recent_messages;
  hybrid.max_summary_lines = config.max_summary_lines;
  hybrid.max_message_lines = config.max_message_lines;
  hybrid.max_message_bytes = config.max_message_bytes;
  hybrid.max_transcript_bytes = config.max_transcript_bytes;
  return hybrid;
}

class InstructionSummarizer final : public ILlmSummarizer {
 public:
  InstructionSummarizer(std::shared_ptr<ILlmSummarizer> inner,
                        std::string instruction)
      : inner_(std::move(inner)), instruction_(std::move(instruction)) {}

  bool summarize(const std::string& transcript, std::string& summary,
                 llm::Usage& usage, std::string& error) override {
    if (inner_ == nullptr) {
      error = "no summarizer";
      return false;
    }
    return inner_->summarize(instruction_ + "\n\n" + transcript, summary, usage,
                            error);
  }

 private:
  std::shared_ptr<ILlmSummarizer> inner_;
  std::string instruction_;
};

bool looks_like_file(const std::string& line) {
  static const char* const kExtensions[] = {
      ".cpp", ".h",   ".hpp", ".c",    ".md",   ".json", ".jsonl",
      ".py",  ".ts",  ".js",  ".txt",  ".log",  ".cmake", ".xml",
      ".yml", ".yaml", ".toml", ".ps1", ".bat",
  };
  const std::string lower = lower_ascii(line);
  for (const char* extension : kExtensions) {
    if (lower.find(extension) != std::string::npos) {
      return true;
    }
  }
  return line.find('/') != std::string::npos ||
         line.find('\\') != std::string::npos;
}

bool looks_like_task_id(const std::string& line) {
  const std::string lower = lower_ascii(line);
  if (lower.find("task_") != std::string::npos ||
      lower.find("task id") != std::string::npos) {
    return true;
  }
  // Short ids such as "T-123" (but not arbitrary words containing "t-").
  std::size_t position = lower.find("t-");
  while (position != std::string::npos) {
    const std::size_t digit = position + 2;
    if (digit < lower.size() &&
        std::isdigit(static_cast<unsigned char>(lower[digit])) != 0) {
      return true;
    }
    position = lower.find("t-", position + 2);
  }
  return false;
}

bool looks_like_issue(const std::string& line) {
  const std::string lower = lower_ascii(line);
  static const char* const kMarkers[] = {
      "error", "fail",  "todo",    "fixme",  "blocked", "bug",
      "warning", "retry", "open issue", "unresolved", "timeout",
  };
  for (const char* marker : kMarkers) {
    if (lower.find(marker) != std::string::npos) {
      return true;
    }
  }
  return false;
}

void push_capped(std::vector<std::string>& target, const std::string& line,
                 std::size_t cap) {
  if (target.size() >= cap) {
    return;
  }
  target.push_back(line);
}

std::string render_section(const char* title,
                           const std::vector<std::string>& lines) {
  if (lines.empty()) {
    return {};
  }
  std::ostringstream out;
  out << title << "\n";
  for (const auto& line : lines) {
    out << "- " << line << "\n";
  }
  return out.str();
}

std::string structure_summary(const std::string& raw,
                              const CompactionRequest& request,
                              const StructuredSummaryConfig& config) {
  std::vector<std::string> objective;
  std::vector<std::string> decisions;
  std::vector<std::string> issues;
  std::vector<std::string> files;
  std::vector<std::string> task_ids;

  agent::HybridCompactionConfig digest_config;
  digest_config.max_message_lines = 4;
  digest_config.max_message_bytes = 400;

  for (const auto& message : request.history) {
    if (message.role != "user" || is_tool_result(message.content)) {
      continue;
    }
    const std::string digest =
        agent::HybridCompactor::mechanical_digest(message, digest_config);
    for (const auto& line : split_lines(digest)) {
      if (line.empty()) {
        continue;
      }
      push_capped(objective, agent::HybridCompactor::tail_truncate(line, 2, 300),
                  config.max_section_lines);
      if (objective.size() >= 2) {
        break;
      }
    }
    break;
  }

  for (const auto& line : split_lines(raw)) {
    if (line.empty()) {
      continue;
    }
    if (looks_like_issue(line)) {
      push_capped(issues, line, config.max_section_lines);
    } else if (looks_like_task_id(line)) {
      push_capped(task_ids, line, config.max_section_lines);
    } else if (looks_like_file(line)) {
      push_capped(files, line, config.max_section_lines);
    } else {
      push_capped(decisions, line, config.max_section_lines);
    }
  }

  std::ostringstream out;
  out << render_section("OBJECTIVE", objective);
  out << render_section("DECISIONS", decisions);
  out << render_section("OPEN ISSUES", issues);
  out << render_section("FILES", files);
  out << render_section("TASK IDS", task_ids);
  std::string result = out.str();
  if (result.empty()) {
    result = "(no compressible history)\n";
  }
  return agent::HybridCompactor::tail_truncate(result, config.max_summary_lines,
                                              0);
}

std::vector<std::vector<CompactionMessage>> split_task_units(
    const std::vector<CompactionMessage>& history, std::size_t count) {
  std::vector<std::vector<CompactionMessage>> units;
  for (std::size_t i = 0; i < count && i < history.size(); ++i) {
    const auto& message = history[i];
    const bool starts_unit =
        units.empty() ||
        (message.role == "user" && !is_tool_result(message.content));
    if (starts_unit) {
      units.emplace_back();
    }
    units.back().push_back(message);
  }
  return units;
}

std::vector<std::string> tokenize(std::string_view text) {
  static const std::unordered_set<std::string> kStopWords = {
      "the",  "and", "for", "with", "this", "that", "from", "into", "are",
      "was",  "were", "have", "has", "had", "not", "but", "you", "your",
      "can",  "will", "would", "should", "could", "then", "than", "when",
      "what", "which", "there", "their", "them", "they", "been", "being",
      "all",  "any", "some", "such", "only", "also", "more", "most", "other",
  };
  std::vector<std::string> tokens;
  std::string current;
  const auto flush = [&]() {
    if (current.size() >= 2 && kStopWords.find(current) == kStopWords.end()) {
      tokens.push_back(current);
    }
    current.clear();
  };
  for (char raw : text) {
    const unsigned char c = static_cast<unsigned char>(raw);
    if (std::isalnum(c) || c == '_') {
      current.push_back(static_cast<char>(std::tolower(c)));
    } else {
      flush();
    }
  }
  flush();
  return tokens;
}

}  // namespace

std::string_view strategy_kind_name(StrategyKind kind) {
  switch (kind) {
    case StrategyKind::Mechanical:
      return "mechanical";
    case StrategyKind::StructuredSummary:
      return "structured_summary";
    case StrategyKind::TaskUnitRag:
      return "task_unit_rag";
  }
  return "structured_summary";
}

std::optional<StrategyKind> strategy_kind_from_string(std::string_view name) {
  std::string value(name);
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  if (value == "mechanical" || value == "a" || value == "mechanical_only") {
    return StrategyKind::Mechanical;
  }
  if (value == "structured_summary" || value == "structured" || value == "b" ||
      value == "summary") {
    return StrategyKind::StructuredSummary;
  }
  if (value == "task_unit_rag" || value == "task_unit" || value == "c" ||
      value == "rag") {
    return StrategyKind::TaskUnitRag;
  }
  return std::nullopt;
}

std::vector<RetrievalFragment> KeywordRetrieval::retrieve(
    std::string_view query, const std::vector<CompactionMessage>& corpus,
    std::size_t limit) {
  std::vector<RetrievalFragment> results;
  if (limit == 0 || corpus.empty()) {
    return results;
  }
  std::unordered_set<std::string> query_terms;
  for (const auto& token : tokenize(query)) {
    query_terms.insert(token);
  }
  if (query_terms.empty()) {
    return results;
  }

  std::vector<std::pair<double, std::size_t>> scored;
  for (std::size_t i = 0; i < corpus.size(); ++i) {
    const auto terms = tokenize(corpus[i].content);
    if (terms.empty()) {
      continue;
    }
    std::size_t matches = 0;
    for (const auto& term : terms) {
      if (query_terms.find(term) != query_terms.end()) {
        ++matches;
      }
    }
    if (matches == 0) {
      continue;
    }
    const double score =
        static_cast<double>(matches) / std::sqrt(static_cast<double>(terms.size()));
    scored.emplace_back(score, i);
  }
  std::sort(scored.begin(), scored.end(),
            [](const auto& left, const auto& right) {
              if (left.first != right.first) {
                return left.first > right.first;
              }
              return left.second < right.second;
            });
  if (scored.size() > limit) {
    scored.resize(limit);
  }
  for (const auto& item : scored) {
    const auto& message = corpus[item.second];
    RetrievalFragment fragment;
    fragment.entry_id = message.entry_id;
    fragment.role = message.role;
    fragment.text = message.content;
    fragment.score = item.first;
    results.push_back(std::move(fragment));
  }
  return results;
}

MechanicalCompactor::MechanicalCompactor(MechanicalStrategyConfig config)
    : config_(config), hybrid_(to_hybrid(config), nullptr) {}

CompactionOutcome MechanicalCompactor::compact(
    const CompactionRequest& request) {
  return hybrid_.compact(request);
}

StructuredSummaryCompactor::StructuredSummaryCompactor(
    StructuredSummaryConfig config, std::shared_ptr<ILlmSummarizer> summarizer)
    : config_(config),
      hybrid_(to_hybrid(config),
              summarizer != nullptr && config.use_llm
                  ? std::make_shared<InstructionSummarizer>(
                        std::move(summarizer),
                        "Summarize the transcript into labeled sections: "
                        "OBJECTIVE, DECISIONS, OPEN ISSUES, FILES, TASK IDS. "
                        "Use only facts present in the transcript and keep "
                        "file paths and task ids verbatim.")
                  : nullptr) {}

CompactionOutcome StructuredSummaryCompactor::compact(
    const CompactionRequest& request) {
  CompactionOutcome outcome = hybrid_.compact(request);
  if (!outcome.compacted) {
    return outcome;
  }
  const std::int64_t before = agent::estimate_tokens(outcome.summary);
  outcome.summary = structure_summary(outcome.summary, request, config_);
  const std::int64_t after = agent::estimate_tokens(outcome.summary);
  outcome.tokens_after =
      std::max<std::int64_t>(0, outcome.tokens_after + (after - before));
  return outcome;
}

TaskUnitRagCompactor::TaskUnitRagCompactor(
    TaskUnitRagConfig config, std::shared_ptr<ILlmSummarizer> summarizer,
    std::shared_ptr<IRetrieval> retrieval)
    : config_(config),
      summarizer_(std::move(summarizer)),
      retrieval_(std::move(retrieval)) {}

CompactionOutcome TaskUnitRagCompactor::compact(
    const CompactionRequest& request) {
  CompactionOutcome outcome;
  const std::int64_t tokens_before = history_tokens(request);
  outcome.tokens_before = tokens_before;

  const std::int64_t threshold = compaction_threshold(request);
  const std::size_t keep_recent =
      std::max<std::size_t>(1, config_.keep_recent_messages);
  if (tokens_before <= threshold ||
      request.history.size() <= keep_recent) {
    outcome.tokens_after = tokens_before;
    return outcome;
  }

  const std::size_t split = request.history.size() - keep_recent;
  if (split == 0) {
    outcome.tokens_after = tokens_before;
    return outcome;
  }

  agent::HybridCompactionConfig digest_config;
  digest_config.keep_recent_messages = keep_recent;
  digest_config.max_summary_lines = config_.max_summary_lines;
  digest_config.max_message_lines = config_.max_message_lines;
  digest_config.max_message_bytes = config_.max_message_bytes;
  digest_config.max_transcript_bytes = config_.max_transcript_bytes;

  auto units = split_task_units(request.history, split);
  if (units.empty()) {
    outcome.tokens_after = tokens_before;
    return outcome;
  }

  // Fold the oldest units so at most max_units summaries are produced.
  const std::size_t max_units = std::max<std::size_t>(1, config_.max_units);
  if (units.size() > max_units) {
    const std::size_t extra = units.size() - max_units;
    std::vector<CompactionMessage> folded;
    for (std::size_t i = 0; i < extra + 1; ++i) {
      for (const auto& message : units[i]) {
        folded.push_back(message);
      }
    }
    units.erase(units.begin(),
                units.begin() + static_cast<std::ptrdiff_t>(extra + 1));
    units.insert(units.begin(), std::move(folded));
  }

  std::vector<std::string> parts;
  llm::Usage total_usage;
  bool used_llm = false;
  std::string last_error;

  for (std::size_t unit_index = 0; unit_index < units.size(); ++unit_index) {
    const auto& unit = units[unit_index];
    std::string summarized;
    const std::string transcript = render_transcript(
        unit, 0, unit.size(), digest_config);

    if (summarizer_ != nullptr && config_.use_llm &&
        agent::estimate_tokens(transcript) >
            static_cast<std::int64_t>(config_.summarize_min_tokens)) {
      llm::Usage usage;
      std::string error;
      ++summarizer_calls_;
      if (summarizer_->summarize(transcript, summarized, usage, error) &&
          !summarized.empty()) {
        total_usage.input_tokens += usage.input_tokens;
        total_usage.output_tokens += usage.output_tokens;
        total_usage.cache_read_input_tokens += usage.cache_read_input_tokens;
        total_usage.cache_creation_input_tokens +=
            usage.cache_creation_input_tokens;
        used_llm = true;
      } else {
        summarized.clear();
        last_error =
            error.empty() ? "task-unit summarizer failed" : std::move(error);
      }
    }

    if (summarized.empty()) {
      summarized = agent::HybridCompactor::tail_truncate(
          transcript, config_.max_message_lines * 3, config_.max_message_bytes);
    }

    std::ostringstream label;
    label << "TASK UNIT " << (unit_index + 1) << "/" << units.size();
    parts.push_back(label.str() + "\n" +
                    agent::HybridCompactor::tail_truncate(
                        summarized, config_.max_message_lines * 3,
                        config_.max_message_bytes));
  }

  // RAG fallback: pull back the most relevant dropped fragments for the
  // current objective so details lost by summarisation remain reachable.
  std::string query;
  for (std::size_t i = split; i > 0; --i) {
    const auto& message = request.history[i - 1];
    if (message.role == "user" && !is_tool_result(message.content)) {
      query = message.content;
      break;
    }
  }
  if (query.empty() && !request.history.empty()) {
    query = request.history[split - 1].content;
  }

  if (retrieval_ != nullptr && config_.retrieval_limit > 0 && !query.empty()) {
    std::vector<CompactionMessage> corpus(request.history.begin(),
                                          request.history.begin() +
                                              static_cast<std::ptrdiff_t>(split));
    const auto fragments =
        retrieval_->retrieve(query, corpus, config_.retrieval_limit);
    if (!fragments.empty()) {
      std::ostringstream rag;
      rag << "RECALLED CONTEXT (RAG)\n";
      for (const auto& fragment : fragments) {
        std::string text = agent::HybridCompactor::tail_truncate(
            fragment.text, config_.max_message_lines,
            config_.max_fragment_bytes);
        rag << "- [" << (fragment.entry_id.empty() ? "entry" : fragment.entry_id)
            << "] " << (fragment.role.empty() ? "message" : fragment.role)
            << ": " << text << "\n";
      }
      parts.push_back(rag.str());
    }
  }

  std::string joined;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) {
      joined += "\n";
    }
    joined += parts[i];
  }

  outcome.compacted = true;
  outcome.summary = agent::HybridCompactor::tail_truncate(
      joined, config_.max_summary_lines, 0);
  outcome.used_llm = used_llm;
  outcome.usage = total_usage;
  outcome.error = last_error;
  outcome.first_kept_entry_id = first_kept_entry_id(request, split);
  outcome.tokens_after =
      request.fixed_tokens + agent::estimate_tokens(outcome.summary) +
      recent_tokens(request, split);
  return outcome;
}

std::shared_ptr<ICompactor> make_strategy(StrategyKind kind,
                                         StrategyOptions options) {
  switch (kind) {
    case StrategyKind::Mechanical:
      return std::make_shared<MechanicalCompactor>(options.mechanical);
    case StrategyKind::StructuredSummary:
      return std::make_shared<StructuredSummaryCompactor>(
          options.structured, std::move(options.summarizer));
    case StrategyKind::TaskUnitRag:
      if (options.retrieval == nullptr) {
        options.retrieval = std::make_shared<KeywordRetrieval>();
      }
      return std::make_shared<TaskUnitRagCompactor>(
          options.task_unit, std::move(options.summarizer),
          std::move(options.retrieval));
  }
  return std::make_shared<StructuredSummaryCompactor>(
      options.structured, std::move(options.summarizer));
}

std::shared_ptr<ICompactor> make_strategy(std::string_view name,
                                         StrategyOptions options) {
  const auto kind = strategy_kind_from_string(name);
  return make_strategy(kind.value_or(StrategyKind::StructuredSummary),
                       std::move(options));
}

}  // namespace kantoku::compaction
