#include "core/rpc/rpc_agent.h"

#include <utility>

#include "core/rpc/rpc_util.h"

namespace kantoku::rpc {
namespace {

std::string status_name(agent::AgentStatus status) {
  switch (status) {
    case agent::AgentStatus::Completed:
      return "completed";
    case agent::AgentStatus::MaxTurns:
      return "max_turns";
    case agent::AgentStatus::Error:
      return "error";
    case agent::AgentStatus::Empty:
      return "empty";
  }
  return "error";
}

const char* agent_event_type(agent::AgentEventType type) {
  using agent::AgentEventType;
  switch (type) {
    case AgentEventType::TextDelta:
      return "agent.text_delta";
    case AgentEventType::ToolCall:
      return "agent.tool_call";
    case AgentEventType::ToolResult:
      return "agent.tool_result";
    case AgentEventType::Notice:
      return "agent.notice";
    case AgentEventType::Compaction:
      return "agent.compaction";
    case AgentEventType::Usage:
      return "agent.usage";
  }
  return "agent.notice";
}

}  // namespace

SessionAgentService::SessionAgentService(SessionAgentServiceOptions options)
    : options_(std::move(options)) {}

nlohmann::json SessionAgentService::prompt(const AgentPromptRequest& request,
                                           const RpcEventSink& on_event,
                                           std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();

  if (request.session_id.empty()) {
    *target_error = "sessionId is required";
    return nullptr;
  }
  std::shared_ptr<llm::ILlmProvider> effective_provider;
  agent::AgentConfig effective_config;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    effective_provider = options_.provider;
    effective_config = options_.config;
  }
  if (!request.provider.empty() || !request.api_key_spec.empty()) {
    if (options_.http == nullptr) {
      *target_error = "HTTP client is not configured for provider override";
      return nullptr;
    }
    if (!request.provider.empty()) {
      agent::apply_provider_override(effective_config, request.provider, false,
                                     !request.api_key_spec.empty(),
                                     !request.model.empty());
    }
    if (!request.api_key_spec.empty()) {
      effective_config.provider.provider.api_key_spec = request.api_key_spec;
    }
    auto created =
        llm::make_provider(effective_config.provider.provider, *options_.http);
    if (created == nullptr) {
      *target_error =
          "unable to create provider (check provider and API key reference)";
      return nullptr;
    }
    effective_provider =
        std::shared_ptr<llm::ILlmProvider>(std::move(created));
  }
  if (effective_provider == nullptr) {
    *target_error = "no LLM provider configured for RPC agent runs";
    return nullptr;
  }
  const std::filesystem::path path =
      find_session_file(options_.data_dir, request.session_id);
  if (path.empty()) {
    *target_error = "session not found: " + request.session_id;
    return nullptr;
  }
  auto loaded = session::Session::load(path, target_error);
  if (!loaded.has_value()) {
    if (target_error->empty()) {
      *target_error = "failed to load session";
    }
    return nullptr;
  }

  agent::AgentRunOptions run_options;
  run_options.system_prefix = options_.system_prefix;
  run_options.model_override = request.model;
  run_options.max_turns = request.max_turns;
  run_options.workspace = options_.workspace;
  run_options.data_dir = options_.data_dir;
  for (const auto& dir : request.allowed_dirs) {
    if (!dir.empty()) {
      run_options.allowed_dirs.push_back(platform::path_from_utf8(dir));
    }
  }
  for (const auto& dir : request.allowed_read_dirs) {
    if (!dir.empty()) {
      run_options.allowed_read_dirs.push_back(platform::path_from_utf8(dir));
    }
  }
  for (const auto& dir : request.allowed_write_dirs) {
    if (!dir.empty()) {
      run_options.allowed_write_dirs.push_back(platform::path_from_utf8(dir));
    }
  }
  for (const auto& dir : request.denied_dirs) {
    if (!dir.empty()) {
      run_options.denied_dirs.push_back(platform::path_from_utf8(dir));
    }
  }
  run_options.approve_outside_path = request.approve_outside_path;

  auto loop = std::make_shared<agent::AgentLoop>(
      *loaded, std::move(effective_provider), options_.tools,
      options_.compactor, effective_config, run_options);

  std::string run_id;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (active_ != nullptr) {
      *target_error = "another agent run is active";
      return nullptr;
    }
    active_ = loop;
    active_session_ = request.session_id;
    ++runs_;
    active_run_ = request.run_id.empty()
                      ? "run-" + std::to_string(runs_)
                      : request.run_id;
    run_id = active_run_;
  }

  const std::string session_id = request.session_id;
  const auto emit = [&](const std::string& type, nlohmann::json params) {
    if (!on_event) {
      return;
    }
    params["runId"] = run_id;
    params["sessionId"] = session_id;
    on_event(type, std::move(params));
  };

  // Clears the active-run registration even if the loop throws.
  struct ActiveRunGuard {
    SessionAgentService* service;
    ~ActiveRunGuard() {
      std::lock_guard<std::mutex> guard(service->mutex_);
      service->active_.reset();
      service->active_session_.clear();
      service->active_run_.clear();
    }
  };

  agent::AgentRunResult result;
  {
    ActiveRunGuard guard{this};
    result = loop->run(request.prompt, [&](const agent::AgentEvent& event) {
      nlohmann::json params = nlohmann::json::object();
      switch (event.type) {
        case agent::AgentEventType::TextDelta:
          params["text"] = event.text;
          break;
        case agent::AgentEventType::ToolCall:
          params["tool"] = event.name;
          params["arguments"] = event.detail;
          break;
        case agent::AgentEventType::ToolResult:
          params["tool"] = event.name;
          params["detail"] = event.detail;
          params["text"] = event.text;
          break;
        case agent::AgentEventType::Notice:
          params["name"] = event.name;
          params["detail"] = event.detail;
          params["text"] = event.text;
          break;
        case agent::AgentEventType::Compaction:
          params["summary"] = event.detail;
          params["tokensBefore"] = event.tokens_before;
          params["tokensAfter"] = event.tokens_after;
          params["text"] = event.text;
          break;
        case agent::AgentEventType::Usage:
          params["usage"] = usage_to_json(event.usage);
          break;
      }
      emit(agent_event_type(event.type), std::move(params));
    });
  }

  std::string save_error;
  if (!loaded->save(&save_error)) {
    *target_error = save_error.empty() ? "failed to save session" : save_error;
  }

  std::string result_error = result.error;
  if (result_error.empty() && !save_error.empty()) {
    result_error = save_error;
  }

  nlohmann::json done = {{"status", status_name(result.status)},
                         {"text", result.text},
                         {"turns", result.turns},
                         {"toolCalls", result.tool_calls},
                         {"usage", usage_to_json(result.usage)}};
  if (!result_error.empty()) {
    done["error"] = result_error;
  }
  emit("agent.done", std::move(done));

  if (result.status == agent::AgentStatus::Error && target_error->empty()) {
    *target_error = result.error.empty() ? "agent run failed" : result.error;
  }

  return {{"runId", run_id},
          {"sessionId", session_id},
          {"status", status_name(result.status)},
          {"text", result.text},
          {"turns", result.turns},
          {"toolCalls", result.tool_calls},
          {"steeringConsumed", result.steering_consumed},
          {"followupsConsumed", result.followups_consumed},
          {"usage", usage_to_json(result.usage)},
          {"error", result_error}};
}

std::shared_ptr<agent::AgentLoop> SessionAgentService::active_loop(
    const std::string& session_id, std::string* error) const {
  std::lock_guard<std::mutex> guard(mutex_);
  if (active_ == nullptr) {
    if (error != nullptr) {
      *error = "no active agent run";
    }
    return nullptr;
  }
  if (!session_id.empty() && session_id != active_session_) {
    if (error != nullptr) {
      *error = "the active agent run belongs to " + active_session_;
    }
    return nullptr;
  }
  return active_;
}

bool SessionAgentService::update_config(agent::AgentConfig new_config,
                                        std::string* error) {
  std::shared_ptr<llm::ILlmProvider> next_provider;
  if (options_.http != nullptr) {
    auto created =
        llm::make_provider(new_config.provider.provider, *options_.http);
    if (created == nullptr) {
      if (error != nullptr) {
        *error = "unable to create LLM provider (check API key reference)";
      }
      return false;
    }
    next_provider = std::shared_ptr<llm::ILlmProvider>(std::move(created));
  }
  std::lock_guard<std::mutex> guard(mutex_);
  options_.config = std::move(new_config);
  if (next_provider != nullptr) {
    options_.provider = std::move(next_provider);
  }
  return true;
}

bool SessionAgentService::steer(const std::string& session_id,
                                const std::string& text, std::string* error) {
  const auto loop = active_loop(session_id, error);
  if (loop == nullptr) {
    return false;
  }
  loop->steer(text);
  return true;
}

bool SessionAgentService::follow_up(const std::string& session_id,
                                    const std::string& text,
                                    std::string* error) {
  const auto loop = active_loop(session_id, error);
  if (loop == nullptr) {
    return false;
  }
  loop->follow_up(text);
  return true;
}

bool SessionAgentService::cancel(const std::string& session_id,
                                 std::string* error) {
  const auto loop = active_loop(session_id, error);
  if (loop == nullptr) {
    return false;
  }
  // AgentLoop delivers cancellation as a steering message: the in-flight LLM
  // stream is aborted and the message is appended for the next turn.
  loop->steer("[cancel requested by user] Stop the current work and report.");
  return true;
}

nlohmann::json SessionAgentService::status() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return {{"running", active_ != nullptr},
          {"sessionId", active_session_},
          {"runId", active_run_},
          {"runs", runs_}};
}

}  // namespace kantoku::rpc
