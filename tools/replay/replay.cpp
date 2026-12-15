#include "replay.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <unordered_set>

#include "core/agent/agent_config.h"
#include "core/agent/context_assembler.h"
#include "core/compaction/strategy.h"
#include "core/exec/text.h"
#include "core/eval/evaluator.h"
#include "core/router/task_kind.h"
#include "core/session/session.h"

namespace kantoku::replay {
namespace {

using compaction::CompactionMessage;
using compaction::CompactionOutcome;
using compaction::CompactionRequest;

struct LoggedMessage {
  std::string entry_id;
  std::string role;
  std::string content;
};

std::vector<std::string> split_lines(const std::string& text) {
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
    lines.push_back(current);
  }
  return lines;
}

std::string lower_ascii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return value;
}

std::string trim(std::string value) {
  const auto not_space = [](unsigned char c) { return !std::isspace(c); };
  value.erase(value.begin(),
              std::find_if(value.begin(), value.end(), not_space));
  value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(),
              value.end());
  return value;
}

bool starts_with(const std::string& text, const char* prefix) {
  return text.rfind(prefix, 0) == 0;
}

std::vector<std::string> tokenize(const std::string& text, std::size_t min_len) {
  static const std::unordered_set<std::string> kStopWords = {
      "the",   "and",  "for",   "with",  "this",  "that",  "from", "into",
      "are",   "was",  "were",  "have",  "has",   "had",   "not",  "but",
      "you",   "your", "can",   "will",  "would", "should", "could", "then",
      "than",  "when", "what",  "which", "there", "their", "them", "they",
      "been",  "being", "all",  "any",   "some",  "such",  "only", "also",
      "more",  "most", "other", "message", "assistant", "user", "system",
      "content", "result", "tool", "line", "lines",
  };
  std::vector<std::string> tokens;
  std::string current;
  const auto flush = [&]() {
    if (current.size() >= min_len &&
        kStopWords.find(current) == kStopWords.end()) {
      tokens.push_back(current);
    }
    current.clear();
  };
  for (char raw : text) {
    const unsigned char c = static_cast<unsigned char>(raw);
    if (std::isalnum(c) || c == '_' || c == '.' || c == '/') {
      current.push_back(static_cast<char>(std::tolower(c)));
    } else {
      flush();
    }
  }
  flush();
  return tokens;
}

std::vector<std::string> decision_signatures(
    const std::vector<LoggedMessage>& history, std::size_t start,
    std::size_t lookahead) {
  std::vector<std::string> signatures;
  std::size_t taken = 0;
  std::unordered_set<std::string> seen;
  for (std::size_t i = start; i < history.size() && taken < lookahead; ++i) {
    const auto& message = history[i];
    if (message.role != "assistant") {
      continue;
    }
    ++taken;
    if (starts_with(message.content, "[tool calls:")) {
      const std::string inside = message.content;
      std::string names = inside;
      const auto colon = names.find(':');
      if (colon != std::string::npos) {
        names = names.substr(colon + 1);
      }
      const auto close = names.find(']');
      if (close != std::string::npos) {
        names = names.substr(0, close);
      }
      std::stringstream stream(names);
      std::string item;
      while (std::getline(stream, item, ',')) {
        item = trim(item);
        if (!item.empty() && seen.insert(item).second) {
          signatures.push_back("tool:" + item);
        }
      }
      continue;
    }
    std::size_t words = 0;
    for (const auto& token : tokenize(message.content, 4)) {
      if (seen.insert(token).second) {
        signatures.push_back(token);
        ++words;
      }
      if (words >= 6) {
        break;
      }
    }
  }
  return signatures;
}

bool signature_present(const std::string& summary_lower,
                       const std::string& signature) {
  if (starts_with(signature, "tool:")) {
    return summary_lower.find(signature.substr(5)) != std::string::npos;
  }
  return summary_lower.find(signature) != std::string::npos;
}

std::string tool_signature(const LoggedMessage& message) {
  if (message.role != "user" ||
      !starts_with(message.content, "[TOOL RESULT")) {
    return {};
  }
  const auto close = message.content.find(']');
  if (close == std::string::npos) {
    return {};
  }
  const std::string name = trim(
      message.content.substr(std::string("[TOOL RESULT").size(),
                             close - std::string("[TOOL RESULT").size()));
  std::string body = message.content.substr(close + 1);
  const auto lines = split_lines(body);
  std::string head;
  for (const auto& line : lines) {
    if (trim(line).empty()) {
      continue;
    }
    head = trim(line);
    break;
  }
  if (head.size() > 160) {
    head = exec::truncate_utf8_head(head, 160);
  }
  return name + "|" + lower_ascii(head);
}

class HeuristicSummarizer final : public compaction::ILlmSummarizer {
 public:
  bool summarize(const std::string& transcript, std::string& summary,
                 llm::Usage& usage, std::string& error) override {
    ++calls_;
    usage.input_tokens = agent::estimate_tokens(transcript);
    const auto lines = split_lines(transcript);
    std::vector<std::string> kept;
    static const char* const kSalient[] = {
        "error", "fail", "fix",  "decid", "task", "file", "todo",
        "block", "warn", "read", "edit",  "test", "pass", "add",
    };
    for (std::size_t i = 0; i < lines.size(); ++i) {
      const std::string lower = lower_ascii(lines[i]);
      bool salient = i < 2 || i + 2 >= lines.size();
      for (const char* marker : kSalient) {
        if (lower.find(marker) != std::string::npos) {
          salient = true;
          break;
        }
      }
      if (!salient) {
        continue;
      }
      std::string line = lines[i];
      if (line.size() > 240) {
        line = exec::truncate_utf8_head(line, 240);
      }
      kept.push_back(line);
      if (kept.size() >= 40) {
        break;
      }
    }
    if (kept.empty()) {
      kept.push_back("(no salient lines)");
    }
    std::ostringstream out;
    for (std::size_t i = 0; i < kept.size(); ++i) {
      if (i > 0) {
        out << '\n';
      }
      out << kept[i];
    }
    summary = out.str();
    usage.output_tokens = agent::estimate_tokens(summary);
    if (summary.empty()) {
      error = "empty heuristic summary";
      return false;
    }
    return true;
  }

  int calls() const { return calls_; }

 private:
  int calls_ = 0;
};

std::vector<LoggedMessage> logged_history(const session::Session& session) {
  std::vector<LoggedMessage> history;
  const std::string leaf = session.active_leaf();
  for (const auto& id : session.path_to(leaf)) {
    const auto* entry = session.find(id);
    if (entry == nullptr || entry->type != session::EntryType::Message) {
      continue;
    }
    const auto content_it = entry->value.find("content");
    const std::string content =
        content_it == entry->value.end()
            ? std::string()
            : agent::ContextAssembler::content_to_text(*content_it);
    if (content.empty() ||
        agent::ContextAssembler::is_ephemeral_content(content)) {
      continue;
    }
    LoggedMessage message;
    message.entry_id = id;
    const auto role_it = entry->value.find("role");
    message.role =
        role_it != entry->value.end() && role_it->is_string()
            ? role_it->get<std::string>()
            : std::string("user");
    message.content = content;
    history.push_back(std::move(message));
  }
  return history;
}

CompactionMessage to_compaction(const LoggedMessage& message) {
  CompactionMessage result;
  result.entry_id = message.entry_id;
  result.role = message.role;
  result.content = message.content;
  return result;
}

std::size_t keep_recent_for(const std::string& strategy,
                            const compaction::PipelineConfig& config) {
  if (strategy == "mechanical") {
    return config.strategies.mechanical.keep_recent_messages;
  }
  if (strategy == "structured_summary") {
    return config.strategies.structured.keep_recent_messages;
  }
  return config.strategies.task_unit.keep_recent_messages;
}

void replay_history(const std::vector<LoggedMessage>& history,
                    const std::string& strategy_name,
                    const ReplayOptions& options,
                    const compaction::PipelineConfig& config,
                    const std::shared_ptr<eval::IEvaluator>& evaluator,
                    StrategyReport& report) {
  if (history.size() < options.min_history) {
    return;
  }
  compaction::StrategyOptions strategy_options;
  strategy_options.summarizer = std::make_shared<HeuristicSummarizer>();
  strategy_options.retrieval = std::make_shared<compaction::KeywordRetrieval>();
  strategy_options.mechanical = config.strategies.mechanical;
  strategy_options.structured = config.strategies.structured;
  strategy_options.task_unit = config.strategies.task_unit;

  const auto strategy = compaction::make_strategy(strategy_name, strategy_options);
  if (strategy == nullptr) {
    return;
  }
  const std::size_t keep_recent = keep_recent_for(strategy_name, config);

  std::vector<CompactionMessage> working;
  std::set<std::string> seen_tool_signatures;
  std::size_t index = 0;
  std::size_t events = 0;
  std::size_t next_check = options.min_history;

  while (index < history.size() &&
         events < options.max_events_per_session) {
    while (index < history.size() && working.size() < next_check) {
      const auto& message = history[index];
      working.push_back(to_compaction(message));
      const std::string signature = tool_signature(message);
      if (!signature.empty()) {
        seen_tool_signatures.insert(signature);
      }
      ++index;
    }
    if (working.size() < options.min_history) {
      break;
    }

    CompactionRequest request;
    request.history = working;
    request.context_window = options.context_window;
    request.trigger_ratio = options.trigger_ratio;

    const CompactionOutcome outcome = strategy->compact(request);
    next_check = working.size() + options.checkpoint_every;
    if (!outcome.compacted) {
      continue;
    }

    ++events;
    ++report.events;
    report.tokens_before += outcome.tokens_before;
    report.tokens_after += outcome.tokens_after;
    report.compression_cost_tokens += outcome.usage.total_tokens();
    if (outcome.used_llm) {
      ++report.llm_calls;
    }

    const auto signatures =
        decision_signatures(history, index, options.lookahead_decisions);
    const std::string summary_lower = lower_ascii(outcome.summary);
    for (const auto& signature : signatures) {
      ++report.decision_signatures;
      if (signature_present(summary_lower, signature)) {
        ++report.decision_matches;
      }
    }

    const std::size_t window_end =
        std::min(history.size(), index + options.checkpoint_every);
    for (std::size_t i = index; i < window_end; ++i) {
      const std::string signature = tool_signature(history[i]);
      if (signature.empty()) {
        continue;
      }
      if (seen_tool_signatures.find(signature) != seen_tool_signatures.end()) {
        ++report.reinvestigations;
      }
      seen_tool_signatures.insert(signature);
    }

    eval::EvaluationInput input;
    input.text = outcome.summary;
    input.important_task = options.important_task;
    input.original_tokens = outcome.tokens_before;
    input.compacted_tokens = outcome.tokens_after;
    input.compaction_used_llm = outcome.used_llm;
    for (const auto& signature : signatures) {
      input.required_facts.push_back(
          starts_with(signature, "tool:") ? signature.substr(5) : signature);
    }
    input.metadata = {{"strategy", strategy_name}};
    const eval::EvaluationResult evaluation = evaluator->evaluate(input);
    if (evaluation.verdict == "pass") {
      ++report.evaluation_pass;
    } else if (evaluation.verdict == "fail") {
      ++report.evaluation_fail;
    }

    // Live simulation: replace the compressed prefix with the summary and
    // keep the recent tail, exactly like AgentLoop would.
    const std::size_t split =
        working.size() > keep_recent ? working.size() - keep_recent : 0;
    std::vector<CompactionMessage> next;
    CompactionMessage summary_message;
    summary_message.entry_id = "__summary__";
    summary_message.role = "system";
    summary_message.content = outcome.summary;
    next.push_back(std::move(summary_message));
    for (std::size_t i = split; i < working.size(); ++i) {
      next.push_back(working[i]);
    }
    working = std::move(next);
    next_check = working.size() + options.checkpoint_every;
  }
}

std::vector<std::filesystem::path> collect_sessions(
    const ReplayOptions& options, std::string* error) {
  std::vector<std::filesystem::path> paths;
  const auto add_directory = [&paths](const std::filesystem::path& directory) {
    std::error_code code;
    if (!std::filesystem::is_directory(directory, code)) {
      return;
    }
    std::vector<std::filesystem::path> found;
    for (const auto& item : std::filesystem::directory_iterator(directory, code)) {
      if (code) {
        break;
      }
      if (item.is_regular_file(code) && item.path().extension() == ".jsonl") {
        found.push_back(item.path());
      }
    }
    std::sort(found.begin(), found.end());
    for (auto& path : found) {
      paths.push_back(std::move(path));
    }
  };

  for (const auto& path : options.session_paths) {
    std::error_code code;
    if (std::filesystem::is_directory(path, code)) {
      add_directory(path);
    } else if (std::filesystem::is_regular_file(path, code)) {
      paths.push_back(path);
    }
  }
  if (paths.empty() && !options.data_dir.empty()) {
    auto directory = session::sessions_directory(options.data_dir);
    std::error_code code;
    if (!std::filesystem::is_directory(directory, code) &&
        options.data_dir.filename() == std::filesystem::path("sessions")) {
      directory = options.data_dir;
    }
    add_directory(directory);
  }
  if (paths.empty() && error != nullptr) {
    *error = "no session logs found (pass session files or --data-dir)";
  }
  return paths;
}

}  // namespace

void StrategyReport::finalize() {
  decision_agreement = decision_signatures > 0
                           ? static_cast<double>(decision_matches) /
                                 static_cast<double>(decision_signatures)
                           : 0.0;
  token_reduction = tokens_before > 0
                        ? 1.0 - static_cast<double>(tokens_after) /
                                    static_cast<double>(tokens_before)
                        : 0.0;
}

nlohmann::json StrategyReport::to_json() const {
  return {
      {"strategy", strategy},
      {"events", events},
      {"decisionAgreement", decision_agreement},
      {"decisionSignatures", decision_signatures},
      {"decisionMatches", decision_matches},
      {"reinvestigations", reinvestigations},
      {"tokensBefore", tokens_before},
      {"tokensAfter", tokens_after},
      {"tokenReduction", token_reduction},
      {"compressionCostTokens", compression_cost_tokens},
      {"llmCalls", llm_calls},
      {"evaluationPass", evaluation_pass},
      {"evaluationFail", evaluation_fail},
  };
}

nlohmann::json ReplayReport::to_json() const {
  nlohmann::json strategies_json = nlohmann::json::array();
  for (const auto& strategy : strategies) {
    strategies_json.push_back(strategy.to_json());
  }
  return {
      {"sessionsLoaded", sessions_loaded},
      {"sessionsSkipped", sessions_skipped},
      {"messagesReplayed", messages_replayed},
      {"taskKind", task_kind},
      {"taskRoute", task_route},
      {"strategies", std::move(strategies_json)},
  };
}

std::string ReplayReport::to_text() const {
  std::ostringstream out;
  out << "Replay report: " << sessions_loaded << " session(s), "
      << messages_replayed << " message(s)";
  if (sessions_skipped > 0) {
    out << ", " << sessions_skipped << " skipped";
  }
  out << "\n";
  if (!task_route.empty()) {
    out << "router(task=" << task_kind << ") -> " << task_route << "\n";
  }
  out << "\n";
  out << std::left << std::setw(20) << "strategy" << std::right
      << std::setw(7) << "events" << std::setw(9) << "agree%"
      << std::setw(10) << "re-invest" << std::setw(9) << "reduce%"
      << std::setw(12) << "cost(tok)" << std::setw(6) << "llm"
      << std::setw(10) << "eval p/f" << "\n";
  for (const auto& strategy : strategies) {
    std::ostringstream eval;
    eval << strategy.evaluation_pass << "/" << strategy.evaluation_fail;
    out << std::left << std::setw(20) << strategy.strategy << std::right
        << std::setw(7) << strategy.events << std::setw(8)
        << std::fixed << std::setprecision(1)
        << (strategy.decision_agreement * 100.0) << "%"
        << std::setw(10) << strategy.reinvestigations << std::setw(8)
        << (strategy.token_reduction * 100.0) << "%"
        << std::setw(12) << strategy.compression_cost_tokens
        << std::setw(6) << strategy.llm_calls << std::setw(10) << eval.str()
        << "\n";
  }
  return out.str();
}

ReplayReport run_replay(const ReplayOptions& options, std::string* error) {
  ReplayReport report;
  report.task_kind = std::string(router::task_kind_name(options.task_kind));

  const auto paths = collect_sessions(options, error);
  if (paths.empty()) {
    return report;
  }

  compaction::PipelineConfig config;
  if (!options.config_path.empty()) {
    std::string config_error;
    config = compaction::load_pipeline_config(options.config_path, &config_error);
    if (!config_error.empty()) {
      if (error != nullptr) {
        *error = config_error;
      }
      return report;
    }
  }

  std::vector<std::string> names = options.strategies;
  if (names.empty()) {
    names = {"mechanical", "structured_summary", "task_unit_rag"};
  }
  std::vector<std::string> unique_names;
  for (const auto& name : names) {
    if (std::find(unique_names.begin(), unique_names.end(), name) ==
        unique_names.end()) {
      unique_names.push_back(name);
    }
  }

  std::map<std::string, StrategyReport> reports;
  for (const auto& name : unique_names) {
    reports[name].strategy = name;
  }

  const auto evaluator = eval::make_evaluator(config.evaluator, nullptr);

  for (const auto& path : paths) {
    std::string load_error;
    auto loaded = session::Session::load(path, &load_error);
    if (!loaded.has_value()) {
      ++report.sessions_skipped;
      continue;
    }
    const auto history = logged_history(*loaded);
    if (history.size() < options.min_history) {
      ++report.sessions_skipped;
      continue;
    }
    ++report.sessions_loaded;
    report.messages_replayed += history.size();
    for (const auto& name : unique_names) {
      replay_history(history, name, options, config, evaluator, reports[name]);
    }
  }

  for (auto& name : unique_names) {
    reports[name].finalize();
    report.strategies.push_back(reports[name]);
  }

  if (options.use_task_router) {
    auto router = router::make_router(config.router);
    router::RouteRequest request;
    request.task_kind = options.task_kind;
    request.history_size = 10;
    request.context_window = std::max<std::int64_t>(1, options.context_window);
    request.trigger_ratio = options.trigger_ratio;
    request.estimated_tokens = static_cast<std::int64_t>(
        static_cast<double>(request.context_window) * request.trigger_ratio);
    request.llm_available = true;
    request.llm_evaluation_enabled = config.evaluator.llm_enabled;
    request.important_task = options.important_task;
    report.task_route = router->route(request).strategy;
  }
  return report;
}

}  // namespace kantoku::replay
