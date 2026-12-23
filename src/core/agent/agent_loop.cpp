#include "core/agent/agent_loop.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <sstream>
#include <utility>

#include "core/exec/command_risk.h"
#include "core/exec/text.h"
#include "platform/platform.h"

namespace kantoku::agent {
namespace {

constexpr std::size_t kMaxToolResultBytes = 65535;

void add_usage(llm::Usage& total, const llm::Usage& usage) {
  total.input_tokens += usage.input_tokens;
  total.output_tokens += usage.output_tokens;
  total.cache_read_input_tokens += usage.cache_read_input_tokens;
  total.cache_creation_input_tokens += usage.cache_creation_input_tokens;
}

bool usage_is_empty(const llm::Usage& usage) {
  return usage.input_tokens == 0 && usage.output_tokens == 0 &&
         usage.cache_read_input_tokens == 0 &&
         usage.cache_creation_input_tokens == 0;
}

std::string json_string(const nlohmann::json& object, const char* key) {
  if (!object.is_object()) {
    return {};
  }
  const auto it = object.find(key);
  if (it == object.end() || it->is_null() || !it->is_string()) {
    return {};
  }
  return it->get<std::string>();
}

bool path_is_within_dir(const std::filesystem::path& base,
                        const std::filesystem::path& candidate) {
  std::error_code ec;
  const auto relative = std::filesystem::relative(candidate, base, ec);
  if (ec) {
    return false;
  }
  if (relative.empty()) {
    return true;
  }
  if (relative.is_absolute()) {
    return false;
  }
  const std::string text = relative.generic_string();
  return text != ".." && text.rfind("../", 0) != 0;
}

std::filesystem::path resolve_suggestion_cwd(const std::string& workdir,
                                             const AgentRunOptions& options) {
  std::filesystem::path workspace = options.workspace;
  if (workspace.empty()) {
    workspace = std::filesystem::current_path();
  }
  std::error_code ec;
  workspace = platform::canonicalize_for_security(
      std::filesystem::absolute(workspace, ec));
  if (workdir.empty()) {
    return workspace;
  }
  std::filesystem::path candidate = platform::path_from_utf8(workdir);
  if (candidate.is_relative()) {
    candidate = workspace / candidate;
  }
  candidate = platform::canonicalize_for_security(candidate);
  if (platform::path_is_in_private_dir(candidate) ||
      !std::filesystem::is_directory(candidate, ec)) {
    return workspace;
  }
  bool allowed = path_is_within_dir(workspace, candidate);
  const auto check_dirs = [&](const std::vector<std::filesystem::path>& dirs) {
    if (allowed) {
      return;
    }
    for (const auto& dir : dirs) {
      if (!dir.empty() &&
          path_is_within_dir(platform::canonicalize_for_security(dir),
                             candidate)) {
        allowed = true;
        return;
      }
    }
  };
  check_dirs(options.allowed_dirs);
  check_dirs(options.allowed_read_dirs);
  check_dirs(options.allowed_write_dirs);
  return allowed ? candidate : workspace;
}

std::string truncate_tail(std::string text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return text;
  }
  const std::string tail = exec::truncate_utf8_tail(text, max_bytes);
  return "... [truncated, earlier content omitted] ...\n" + tail;
}

std::string trim_ascii(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end &&
         std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

std::size_t skip_space(std::string_view text, std::size_t pos) {
  while (pos < text.size() &&
         std::isspace(static_cast<unsigned char>(text[pos])) != 0) {
    ++pos;
  }
  return pos;
}

std::optional<std::string> take_json_object(std::string_view text,
                                            std::size_t& pos) {
  if (pos >= text.size() || text[pos] != '{') {
    return std::nullopt;
  }
  const std::size_t start = pos;
  int depth = 0;
  bool in_string = false;
  bool escaped = false;
  for (std::size_t i = pos; i < text.size(); ++i) {
    const char c = text[i];
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == '"') {
        in_string = false;
      }
      continue;
    }
    if (c == '"') {
      in_string = true;
    } else if (c == '{') {
      ++depth;
    } else if (c == '}') {
      --depth;
      if (depth == 0) {
        pos = i + 1;
        return std::string(text.substr(start, pos - start));
      }
    }
  }
  return std::nullopt;
}

// Some providers occasionally answer with the textual tool-call marker used
// by Kantoku's transcript instead of the structured tool_calls field. If the
// whole message consists of one or more such markers with JSON object
// payloads, treat them as the intended tool calls instead of ending the run
// with a fake answer or hiding them as activity.
std::vector<llm::ToolCall> parse_text_tool_calls(std::string_view text,
                                                 const std::string& id_prefix) {
  static constexpr std::string_view kPrefix = "[TOOL CALL ";
  std::vector<llm::ToolCall> calls;
  std::string_view view = text;
  std::size_t pos = skip_space(view, 0);
  if (pos >= view.size()) {
    return calls;
  }
  while (pos < view.size()) {
    if (view.substr(pos).rfind(kPrefix, 0) != 0) {
      return {};
    }
    pos += kPrefix.size();
    const std::size_t close = view.find(']', pos);
    if (close == std::string_view::npos) {
      return {};
    }
    const std::string name =
        trim_ascii(view.substr(pos, close - pos));
    if (name.empty()) {
      return {};
    }
    pos = skip_space(view, close + 1);
    const auto payload = take_json_object(view, pos);
    if (!payload.has_value()) {
      return {};
    }
    try {
      const nlohmann::json parsed = nlohmann::json::parse(*payload);
      if (!parsed.is_object()) {
        return {};
      }
    } catch (const nlohmann::json::exception&) {
      return {};
    }
    llm::ToolCall call;
    call.id = id_prefix + "_" + std::to_string(calls.size() + 1);
    call.name = name;
    call.arguments = trim_ascii(*payload);
    calls.push_back(std::move(call));
    pos = skip_space(view, pos);
  }
  return calls;
}

}  // namespace

AgentLoop::AgentLoop(session::Session& session,
                     std::shared_ptr<llm::ILlmProvider> provider,
                     tools::ToolRegistry tools, ICompactor* compactor,
                     AgentConfig config, AgentRunOptions options)
    : session_(session),
      provider_(std::move(provider)),
      tools_(std::move(tools)),
      compactor_(compactor),
      config_(std::move(config)),
      options_(std::move(options)),
      static_prefix_(options_.system_prefix) {}

void AgentLoop::steer(std::string text) {
  {
    std::lock_guard<std::mutex> guard(queue_mutex_);
    steering_.push_back(std::move(text));
  }
  abort_requested_.store(true);
}

int AgentLoop::follow_up(std::string text) {
  std::lock_guard<std::mutex> guard(queue_mutex_);
  const int id = next_followup_id_++;
  followups_.push_back(PendingFollowUp{id, std::move(text)});
  return id;
}

bool AgentLoop::cancel_follow_up(int id) {
  std::lock_guard<std::mutex> guard(queue_mutex_);
  for (auto it = followups_.begin(); it != followups_.end(); ++it) {
    if (it->id == id) {
      followups_.erase(it);
      return true;
    }
  }
  return false;
}

std::vector<AgentLoop::PendingFollowUp> AgentLoop::pending_follow_ups() const {
  std::lock_guard<std::mutex> guard(queue_mutex_);
  return followups_;
}

void AgentLoop::cancel() {
  {
    std::lock_guard<std::mutex> guard(queue_mutex_);
    steering_.clear();
    followups_.clear();
  }
  cancel_requested_.store(true);
  abort_requested_.store(true);
}

void AgentLoop::request_background_detach(std::filesystem::path path) {
  if (path.empty()) {
    return;
  }
  {
    std::lock_guard<std::mutex> guard(background_mutex_);
    background_detach_path_ = std::move(path);
  }
  background_detach_requested_.store(true);
}

void AgentLoop::apply_background_detach_if_requested() {
  if (!background_detach_requested_.load()) {
    return;
  }
  std::filesystem::path path;
  {
    std::lock_guard<std::mutex> guard(background_mutex_);
    if (!background_detach_requested_.load()) {
      return;
    }
    background_detach_requested_.store(false);
    path = background_detach_path_;
  }
  if (path.empty()) {
    return;
  }
  // The detached background run must not consume steering or follow-up
  // messages intended for the original foreground session/run.
  {
    std::lock_guard<std::mutex> guard(queue_mutex_);
    steering_.clear();
    followups_.clear();
  }
  std::string error;
  // Session::save(path) switches the session to the background file and
  // writes the complete snapshot there; all subsequent appends use it.
  session_.save(path, &error);
}

bool AgentLoop::has_pending() const {
  std::lock_guard<std::mutex> guard(queue_mutex_);
  return !steering_.empty() || !followups_.empty();
}

std::size_t AgentLoop::steering_pending() const {
  std::lock_guard<std::mutex> guard(queue_mutex_);
  return steering_.size();
}

std::size_t AgentLoop::followup_pending() const {
  std::lock_guard<std::mutex> guard(queue_mutex_);
  return followups_.size();
}

std::string AgentLoop::model_for(Role role) const {
  if (role == Role::Supervisor && !options_.model_override.empty()) {
    return options_.model_override;
  }
  std::string model = config_.roles.model_for(role);
  if (model.empty()) {
    model = config_.provider.model;
  }
  if (model.empty()) {
    model = config_.roles.default_model;
  }
  return model;
}

void AgentLoop::apply_steering(AgentRunResult& result,
                               const AgentEventCallback& on_event) {
  std::vector<std::string> pending;
  {
    std::lock_guard<std::mutex> guard(queue_mutex_);
    pending.swap(steering_);
  }
  if (pending.empty()) {
    return;
  }
  abort_requested_.store(false);
  for (auto& text : pending) {
    session_.append_message("user", text);
    ++result.steering_consumed;
    if (on_event) {
      AgentEvent event;
      event.type = AgentEventType::Notice;
      event.name = "steering";
      event.text = text;
      on_event(event);
    }
  }
}

bool AgentLoop::pop_followup(int& id, std::string& text) {
  std::lock_guard<std::mutex> guard(queue_mutex_);
  if (followups_.empty()) {
    return false;
  }
  id = followups_.front().id;
  text = std::move(followups_.front().text);
  followups_.erase(followups_.begin());
  return true;
}

void AgentLoop::record_usage(Role role, const llm::Usage& usage) {
  if (usage_is_empty(usage)) {
    return;
  }
  nlohmann::json value = {
      {"input", usage.input_tokens},
      {"output", usage.output_tokens},
      {"cacheRead", usage.cache_read_input_tokens},
      {"cacheWrite", usage.cache_creation_input_tokens},
  };
  session_.append_usage(value, std::string(role_name(role)));
}

std::string AgentLoop::tool_result_message(
    const llm::ToolCall& call, const tools::ToolResult& result) const {
  std::string body;
  if (result.ok) {
    body = result.content;
  } else {
    body = "ERROR (" + result.error_class + "): " + result.error;
  }
  body = exec::ensure_valid_utf8(body);
  body = truncate_tail(std::move(body), kMaxToolResultBytes);
  return "[TOOL RESULT " + call.name + "]\n" + body;
}

bool AgentLoop::maybe_compact(const std::string& brief,
                              const AgentEventCallback& on_event) {
  if (compactor_ == nullptr) {
    return false;
  }

  ContextAssembler assembler(static_prefix_);
  const AssembledContext probe =
      assembler.assemble(session_, tools_.definitions(), brief, options_.leaf);

  const std::int64_t window =
      std::max<std::int64_t>(1, config_.compaction.context_window);
  double ratio = config_.compaction.trigger_ratio;
  if (!(ratio > 0.0) || ratio >= 1.0) {
    ratio = 0.75;
  }
  const std::int64_t threshold =
      static_cast<std::int64_t>(static_cast<double>(window) * ratio);
  if (probe.estimated_tokens <= threshold) {
    return false;
  }

  CompactionRequest request;
  request.fixed_tokens = estimate_fixed_tokens(probe.system, probe.tools, brief);
  request.estimated_tokens = probe.estimated_tokens;
  request.context_window = window;
  request.trigger_ratio = ratio;
  if (config_.compaction.harness_scoped) {
    request.keep_recent_messages = config_.compaction.keep_recent_messages;
  }

  for (const auto& item : session_.build_context(options_.leaf)) {
    if (!item.message.is_object()) {
      continue;
    }
    const std::string role = json_string(item.message, "role");
    const std::string content =
        ContextAssembler::content_to_text(item.message.contains("content")
                                              ? item.message.at("content")
                                              : nlohmann::json());
    if (content.empty() || ContextAssembler::is_ephemeral_content(content)) {
      continue;
    }
    CompactionMessage message;
    message.entry_id = item.entryId;
    message.role = role.empty() ? "user" : role;
    message.content = content;
    request.history.push_back(std::move(message));
  }

  const CompactionOutcome outcome = compactor_->compact(request);
  if (!outcome.compacted) {
    return false;
  }

  session_.append_compaction(outcome.summary, outcome.first_kept_entry_id,
                             outcome.tokens_before, outcome.tokens_after);
  if (outcome.used_llm) {
    record_usage(Role::Compaction, outcome.usage);
  }

  if (on_event) {
    AgentEvent event;
    event.type = AgentEventType::Compaction;
    event.name = outcome.used_llm ? "llm" : "mechanical";
    event.detail = outcome.summary;
    event.tokens_before = outcome.tokens_before;
    event.tokens_after = outcome.tokens_after;
    if (!outcome.error.empty()) {
      event.text = outcome.error;
    }
    on_event(event);
  }
  return true;
}

AgentRunResult AgentLoop::run(const std::string& prompt,
                              const AgentEventCallback& on_event) {
  AgentRunResult result;

  if (provider_ == nullptr) {
    result.status = AgentStatus::Error;
    result.error = "no LLM provider configured";
    session_.append_agent_error(result.error);
    return result;
  }

  apply_background_detach_if_requested();
  if (prompt.empty()) {
    if (session_.entries().empty() && !has_pending()) {
      result.status = AgentStatus::Empty;
      result.error = "empty prompt";
      return result;
    }
  } else {
    session_.append_message("user", prompt);
  }

  const int max_turns =
      options_.max_turns > 0 ? options_.max_turns : config_.max_turns;
  ContextAssembler assembler(static_prefix_);

  int steps = 0;
  while (true) {
    if (cancel_requested_.load()) {
      result.status = AgentStatus::Canceled;
      break;
    }
    apply_background_detach_if_requested();
    apply_steering(result, on_event);

    if (max_turns > 0 && steps >= max_turns) {
      result.status = AgentStatus::MaxTurns;
      result.error = "max turns reached";
      break;
    }

    const std::string brief =
        options_.brief_provider ? options_.brief_provider() : std::string();
    apply_background_detach_if_requested();
    maybe_compact(brief, on_event);

    std::string leading_brief;
    if (!leading_brief_used_) {
      leading_brief = options_.leading_brief;
      leading_brief_used_ = true;
    }
    const AssembledContext context = assembler.assemble(
        session_, tools_.definitions(), brief, options_.leaf, leading_brief);

    llm::LlmRequest request;
    request.model = model_for(Role::Supervisor);
    request.system = context.system;
    request.messages = context.messages;
    request.tools = context.tools;
    request.temperature = 0.0;
    request.session_id = session_.header().id;

    std::string text;
    std::vector<llm::ToolCall> calls;
    llm::Usage usage;
    bool failed = false;
    bool canceled = false;
    std::string error;

    ++steps;
    const llm::StreamResult stream_result = provider_->stream(
        request,
        [&](const llm::LlmEvent& event) {
          switch (event.type) {
            case llm::LlmEventType::TextDelta:
              text += event.text;
              if (on_event && !event.text.empty()) {
                AgentEvent emitted;
                emitted.type = AgentEventType::TextDelta;
                emitted.text = event.text;
                on_event(emitted);
              }
              break;
            case llm::LlmEventType::ToolCall:
              calls.push_back(event.tool_call);
              if (on_event) {
                AgentEvent emitted;
                emitted.type = AgentEventType::ToolCall;
                emitted.name = event.tool_call.name;
                emitted.detail = event.tool_call.arguments;
                on_event(emitted);
              }
              break;
            case llm::LlmEventType::Usage:
              usage = event.usage;
              if (on_event) {
                AgentEvent emitted;
                emitted.type = AgentEventType::Usage;
                emitted.usage = event.usage;
                on_event(emitted);
              }
              break;
            case llm::LlmEventType::Error:
              failed = true;
              error = event.error;
              break;
            case llm::LlmEventType::Done:
              break;
          }
        },
        [this]() { return abort_requested_.load(); });

    if (stream_result.status == llm::StreamStatus::Canceled ||
        cancel_requested_.load()) {
      canceled = true;
    } else if (stream_result.status == llm::StreamStatus::Failed) {
      failed = true;
      if (error.empty()) {
        error = stream_result.error;
      }
    }
    if (usage_is_empty(usage) && !usage_is_empty(stream_result.usage)) {
      usage = stream_result.usage;
    }

    if (!failed && !canceled && calls.empty() && !text.empty()) {
      auto parsed = parse_text_tool_calls(
          text, "text_call_" + std::to_string(steps));
      if (!parsed.empty()) {
        for (auto& call : parsed) {
          if (on_event) {
            AgentEvent emitted;
            emitted.type = AgentEventType::ToolCall;
            emitted.name = call.name;
            emitted.detail = call.arguments;
            on_event(emitted);
          }
          calls.push_back(std::move(call));
        }
        text.clear();
      }
    }

    apply_background_detach_if_requested();
    add_usage(result.usage, usage);
    record_usage(Role::Supervisor, usage);
    result.turns = steps;

    if (!text.empty()) {
      session_.append_message("assistant", text, request.model);
    }
    if (!canceled && !calls.empty()) {
      // Record each call with its arguments so the chat can show which
      // command produced each tool result.
      for (const auto& call : calls) {
        session_.append_message(
            "assistant",
            "[TOOL CALL " + call.name + "]\n" + call.arguments,
            request.model);
      }
    }
    if (!text.empty()) {
      result.text = text;
    }
    if (on_event) {
      AgentEvent committed;
      committed.type = AgentEventType::StepCommitted;
      on_event(committed);
    }

    if (cancel_requested_.load()) {
      result.status = AgentStatus::Canceled;
      break;
    }

    if (failed) {
      result.status = AgentStatus::Error;
      result.error = error.empty() ? "provider stream failed" : error;
      break;
    }

    if (canceled) {
      if (steering_pending() == 0) {
        result.status = AgentStatus::Error;
        result.error = "request canceled";
        break;
      }
      continue;
    }

    if (!calls.empty()) {
      apply_background_detach_if_requested();
      for (const auto& call : calls) {
        nlohmann::json arguments = nlohmann::json::object();
        bool arguments_ok = true;
        if (!call.arguments.empty()) {
          try {
            arguments = nlohmann::json::parse(call.arguments);
            arguments_ok = arguments.is_object();
          } catch (const std::exception&) {
            arguments_ok = false;
          }
        }

        const auto invoke_tool = [&](const std::string& name,
                                     const nlohmann::json& args) {
          tools::ToolContext tool_context;
          tool_context.workspace = options_.workspace;
          tool_context.data_dir = options_.data_dir;
          tool_context.session_id = session_.header().id;
          tool_context.allowed_dirs = options_.allowed_dirs;
          tool_context.allowed_read_dirs = options_.allowed_read_dirs;
          tool_context.allowed_write_dirs = options_.allowed_write_dirs;
          tool_context.denied_dirs = options_.denied_dirs;
          tool_context.plan_mode = options_.plan_mode;
          tool_context.read_only_shell = options_.read_only_shell;
          // Always deny the private secrets folder, even when the caller (CLI,
          // RPC without a harness, TUI) did not list it.
          platform::append_private_dir_deny(&tool_context.denied_dirs);
          tool_context.approve_outside_path = options_.approve_outside_path;
          return tools_.invoke(name, args, tool_context);
        };
        const auto emit_command_suggestion =
            [&](const std::string& suggestion_id,
                const std::string& command,
                const std::string& cwd_text,
                const std::string& reason,
                bool requires_approval) {
              if (!on_event) {
                return;
              }
              AgentEvent emitted;
              emitted.type = AgentEventType::CommandSuggestion;
              emitted.name = call.name;
              emitted.suggestion_id = suggestion_id;
              emitted.command = command;
              emitted.cwd = cwd_text;
              emitted.reason = reason;
              emitted.requires_approval = requires_approval;
              on_event(emitted);
            };

        tools::ToolResult tool_result;
        const std::string bash_command =
            arguments_ok && call.name == "bash"
                ? json_string(arguments, "command")
                : std::string();
        const exec::CommandRisk risk =
            bash_command.empty()
                ? exec::CommandRisk{}
                : exec::classify_command_risk(bash_command);
        if (!arguments_ok) {
          tool_result = tools::ToolResult::failure(
              "tool arguments must be a JSON object: " + call.arguments,
              "invalid_arguments");
        } else if (call.name == "suggest") {
          const std::string command = json_string(arguments, "command");
          if (command.empty()) {
            tool_result = tools::ToolResult::failure(
                "suggest requires a non-empty 'command'",
                "invalid_arguments");
          } else if (platform::text_mentions_private_dir(command)) {
            tool_result = tools::ToolResult::failure(
                "command mentions the private secrets folder",
                "permission_denied");
          } else {
            const std::filesystem::path cwd = resolve_suggestion_cwd(
                json_string(arguments, "workdir"), options_);
            const std::string cwd_text = platform::path_to_utf8(cwd);
            const std::string reason = json_string(arguments, "reason");
            const std::string suggestion_id =
                session_.append_command_suggestion(command, cwd_text, reason,
                                                   call.name, false);
            emit_command_suggestion(suggestion_id, command, cwd_text, reason,
                                    false);
            tool_result = tools::ToolResult::success(
                "Command suggestion card shown to the user; the command was "
                "not executed.\ncommand: " +
                command +
                "\nWait for the user to run or copy it from the card.");
          }
        } else if (risk.dangerous) {
          const bool allowed_by_rule =
              options_.is_command_allowed &&
              options_.is_command_allowed(bash_command);
          if (allowed_by_rule) {
            tool_result = invoke_tool(call.name, arguments);
          } else {
            const std::filesystem::path cwd = resolve_suggestion_cwd(
                json_string(arguments, "workdir"), options_);
            const std::string cwd_text = platform::path_to_utf8(cwd);
            const bool has_decision_callback =
                static_cast<bool>(options_.request_command_decision);
            const std::string suggestion_id = session_.append_command_suggestion(
                bash_command, cwd_text, risk.reason, call.name,
                has_decision_callback);
            if (has_decision_callback && options_.prepare_command_decision) {
              options_.prepare_command_decision(suggestion_id);
            }
            emit_command_suggestion(suggestion_id, bash_command, cwd_text,
                                    risk.reason, has_decision_callback);
            if (has_decision_callback) {
              const std::string decision = options_.request_command_decision(
                  suggestion_id, [this] {
                    return cancel_requested_.load() || abort_requested_.load();
                  });
              if (decision == "approved" || decision == "always") {
                if (decision == "always" && options_.allow_command) {
                  options_.allow_command(bash_command);
                }
                session_.append_command_decision(suggestion_id, decision);
                tool_result = invoke_tool(call.name, arguments);
              } else {
                std::string status = "expired";
                std::string message;
                std::string error_class = "approval_denied";
                if (decision == "denied") {
                  status = "denied";
                  message = "the user denied this dangerous command";
                } else if (decision == "cancelled") {
                  status = "cancelled";
                  message = "approval for this dangerous command was cancelled";
                  error_class = "approval_cancelled";
                } else {
                  message = "the dangerous command was not approved in time";
                }
                session_.append_command_decision(suggestion_id, status);
                tool_result = tools::ToolResult::failure(
                    message + ":\n" + bash_command +
                        "\nDo not retry this command automatically.",
                    error_class);
              }
            } else {
              tool_result = tools::ToolResult::failure(
                  "dangerous command was not executed automatically (" +
                      risk.reason +
                      "). A command suggestion card was shown in the chat for "
                      "the user to run:\n" +
                      bash_command +
                      "\nDo not retry the same command automatically; ask the "
                      "user to run it from the card or propose a safer "
                      "alternative.",
                  "approval_required");
            }
          }
        } else {
          tool_result = invoke_tool(call.name, arguments);
        }

        apply_background_detach_if_requested();

        // Tools such as `session` publish may append entries to the session
        // file through SessionManager.  Reload before continuing so the next
        // message follows the new active leaf instead of branching around it.
        if (tool_result.refresh_session && !session_.path().empty()) {
          std::string reload_error;
          auto reloaded = session::Session::load(session_.path(), &reload_error);
          if (reloaded.has_value()) {
            session_ = std::move(*reloaded);
          }
        }

        ++result.tool_calls;
        if (on_event) {
          AgentEvent emitted;
          emitted.type = AgentEventType::ToolResult;
          emitted.name = call.name;
          emitted.detail =
              tool_result.ok ? tool_result.content : tool_result.error;
          on_event(emitted);
        }
        if (call.name == "progress" && tool_result.ok && on_event) {
          AgentEvent emitted;
          emitted.type = AgentEventType::Progress;
          emitted.name = "progress";
          emitted.detail = tool_result.content;
          on_event(emitted);
        }
        session_.append_message("user",
                                tool_result_message(call, tool_result));
      }
      continue;
    }

    int followup_id = 0;
    std::string followup;
    if (pop_followup(followup_id, followup)) {
      session_.append_message("user", followup);
      ++result.followups_consumed;
      if (on_event) {
        AgentEvent emitted;
        emitted.type = AgentEventType::Notice;
        emitted.name = "follow_up";
        emitted.text = followup;
        emitted.follow_up_id = followup_id;
        on_event(emitted);
      }
      continue;
    }

    if (cancel_requested_.load()) {
      result.status = AgentStatus::Canceled;
      break;
    }

    if (steering_pending() > 0) {
      continue;
    }

    result.status = AgentStatus::Completed;
    break;
  }

  if (result.status == AgentStatus::Error && !result.error.empty()) {
    apply_background_detach_if_requested();
    session_.append_agent_error(result.error);
  }
  return result;
}

}  // namespace kantoku::agent
