#include "core/rpc/rpc_agent.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <utility>

#include "core/harness/resolve.h"
#include "core/plugins/plugin_host.h"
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
    case agent::AgentStatus::Canceled:
      return "cancelled";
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
    case AgentEventType::CommandSuggestion:
      return "agent.command_suggestion";
    case AgentEventType::Progress:
      return "agent.progress";
    case AgentEventType::Notice:
      return "agent.notice";
    case AgentEventType::Compaction:
      return "agent.compaction";
    case AgentEventType::Usage:
      return "agent.usage";
    case AgentEventType::StepCommitted:
      return "agent.step_committed";
  }
  return "agent.notice";
}

// Maps a harness model_role onto the configured role models. "default" (and
// an unknown role) uses the default model.
std::string model_for_harness_role(const agent::AgentConfig& config,
                                   const std::string& model_role) {
  if (model_role.empty() || model_role == "default") {
    return config.roles.default_model.empty() ? config.provider.model
                                              : config.roles.default_model;
  }
  const agent::Role role = agent::role_from_string(model_role);
  std::string model = config.roles.model_for(role);
  if (model.empty()) {
    model = config.provider.model;
  }
  return model;
}

bool tool_writes_files(const tools::ToolDefinition& tool) {
  return tool.writes_files || tool.name == "write" || tool.name == "edit";
}

bool tool_has_side_effects(const tools::ToolDefinition& tool) {
  return tool.side_effects || tool.name == "bash" || tool.name == "exec" ||
         tool.name == "session" || tool.name == "mcp";
}

// Removes file-writing tools from a registry (double defense for write
// permissions that allow no writes at all).
tools::ToolRegistry without_write_tools(const tools::ToolRegistry& source) {
  tools::ToolRegistry filtered;
  for (const auto& tool : source.tools()) {
    if (tool_writes_files(tool)) {
      continue;
    }
    filtered.add(tool);
  }
  return filtered;
}

// Readonly mode: explicit allowlist (read, progress, suggest, bash with the
// read-only command whitelist enforced at invocation time). File-writing
// tools never enter readonly mode, even when allow_in_readonly is set.
tools::ToolRegistry without_readonly_disallowed_tools(
    const tools::ToolRegistry& source) {
  tools::ToolRegistry filtered;
  for (const auto& tool : source.tools()) {
    if (tool.allow_in_readonly && !tool_writes_files(tool)) {
      filtered.add(tool);
    }
  }
  return filtered;
}

// Plan mode: write/edit and other file-writing/side-effect tools are removed
// unless the tool explicitly opts in with allow_in_plan. Core write/edit do
// not opt in; explicitly opted-in plugin tools (for example a plan document
// writer) may still create files/folders under their ToolContext permissions.
tools::ToolRegistry without_plan_disallowed_tools(
    const tools::ToolRegistry& source) {
  tools::ToolRegistry filtered;
  for (const auto& tool : source.tools()) {
    if (!tool.allow_in_plan &&
        (tool_writes_files(tool) || tool_has_side_effects(tool))) {
      continue;
    }
    filtered.add(tool);
  }
  return filtered;
}

std::string entry_string(const session::SessionEntry& entry, const char* key) {
  const auto it = entry.value.find(key);
  if (it == entry.value.end() || !it->is_string()) {
    return {};
  }
  return it->get<std::string>();
}

// Titles the GUI/CLI use when the user left the title blank.
bool is_placeholder_title(const std::string& title) {
  std::string lower;
  for (char c : title) {
    if (c != ' ') {
      lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
  }
  return lower.empty() || lower == "newsession" || lower == "kantokusession" ||
         lower == "untitled" || lower == "(untitled)";
}

// Cleans an LLM reply into a one-line title: first non-empty line, quotes
// and a "Title:" prefix stripped, cut to 60 code points on a UTF-8 boundary.
std::string clean_generated_title(const std::string& raw) {
  std::string line;
  std::size_t start = 0;
  while (start <= raw.size()) {
    std::size_t end = raw.find('\n', start);
    if (end == std::string::npos) end = raw.size();
    std::string candidate = raw.substr(start, end - start);
    const auto first = candidate.find_first_not_of(" \t\r\"'`*#");
    if (first != std::string::npos) {
      const auto last = candidate.find_last_not_of(" \t\r\"'`*.");
      line = candidate.substr(first, last - first + 1);
      break;
    }
    start = end + 1;
  }
  for (const char* prefix : {"Title:", "title:", "タイトル:", "タイトル："}) {
    const std::string p(prefix);
    if (line.rfind(p, 0) == 0) {
      line = line.substr(p.size());
      const auto first = line.find_first_not_of(" \t\"'");
      line = first == std::string::npos ? std::string() : line.substr(first);
    }
  }
  constexpr std::size_t kMaxCodePoints = 60;
  std::size_t count = 0;
  for (std::size_t i = 0; i < line.size(); ++i) {
    if ((static_cast<unsigned char>(line[i]) & 0xC0) != 0x80) {
      if (count == kMaxCodePoints) {
        return line.substr(0, i);
      }
      ++count;
    }
  }
  return line;
}

std::string generate_session_title(llm::ILlmProvider& provider,
                                   const std::string& model,
                                   const std::string& prompt,
                                   const std::string& system_prompt = {},
                                   std::string* error = nullptr) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();
  llm::LlmRequest request;
  request.model = model;
  request.system =
      system_prompt.empty()
          ? std::string(
                "You name chat sessions. Reply with only a short title (at "
                "most 8 words, no quotes, no trailing punctuation) that "
                "summarizes the user's first message. Write the title in the "
                "same language as the message.")
          : system_prompt;
  request.temperature = 0.0;
  // Reasoning models (for example iceman-contributor-free) may spend several
  // hundred tokens in reasoning_content before emitting the actual title.
  // 60 tokens exhausted the budget before any text arrived, producing an
  // empty title; leave enough room for both reasoning and the short answer.
  request.max_tokens = 2048;
  llm::LlmMessage message;
  message.role = "user";
  // Keep the request small: the opening of the prompt is enough to name it.
  message.content = platform::truncate_utf8_bytes(prompt, 4000);
  request.messages.push_back(std::move(message));
  std::string text;
  std::string stream_error;
  const llm::StreamResult stream_result = provider.stream(
      request,
      [&text, &stream_error](const llm::LlmEvent& event) {
        if (event.type == llm::LlmEventType::TextDelta) {
          text += event.text;
        } else if (event.type == llm::LlmEventType::Error &&
                   stream_error.empty()) {
          stream_error = event.error;
        }
      },
      []() { return false; });
  if (stream_error.empty() &&
      stream_result.status == llm::StreamStatus::Failed) {
    stream_error = stream_result.error.empty() ? "provider stream failed"
                                               : stream_result.error;
  }
  const std::string title = clean_generated_title(text);
  if (title.empty()) {
    if (!stream_error.empty()) {
      *target_error = stream_error;
    } else if (stream_result.status == llm::StreamStatus::Canceled) {
      *target_error = "session title generation was cancelled";
    } else {
      *target_error = "LLM returned an empty session title";
    }
  }
  return title;
}

}  // namespace

SessionAgentService::SessionAgentService(SessionAgentServiceOptions options)
    : options_(std::move(options)) {}

SessionAgentService::~SessionAgentService() {
  std::vector<std::shared_ptr<agent::AgentLoop>> loops;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    for (auto& [id, run] : active_runs_) {
      (void)id;
      if (run.loop) loops.push_back(run.loop);
    }
    for (auto& [id, run] : background_runs_) {
      (void)id;
      if (run.loop) loops.push_back(run.loop);
    }
  }
  for (const auto& loop : loops) {
    loop->cancel();
  }
  std::vector<TrackedThread> threads;
  {
    std::lock_guard<std::mutex> guard(background_threads_mutex_);
    for (auto& entry : background_threads_) {
      threads.push_back(std::move(entry));
    }
    background_threads_.clear();
  }
  {
    std::lock_guard<std::mutex> guard(transform_threads_mutex_);
    for (auto& entry : transform_threads_) {
      if (entry.cancelled) {
        entry.cancelled->store(true);
      }
      threads.push_back(std::move(entry));
    }
    transform_threads_.clear();
  }
  for (auto& entry : threads) {
    if (entry.thread.joinable()) {
      entry.thread.join();
    }
  }
}

void SessionAgentService::reap_finished_background_threads() {
  std::vector<TrackedThread> finished_entries;
  {
    std::lock_guard<std::mutex> guard(background_threads_mutex_);
    auto it = background_threads_.begin();
    while (it != background_threads_.end()) {
      if (it->finished && it->finished->load()) {
        finished_entries.push_back(std::move(*it));
        it = background_threads_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& entry : finished_entries) {
    if (entry.thread.joinable()) {
      entry.thread.join();
    }
  }
}

void SessionAgentService::reap_finished_transform_threads() {
  std::vector<TrackedThread> finished_entries;
  {
    std::lock_guard<std::mutex> guard(transform_threads_mutex_);
    auto it = transform_threads_.begin();
    while (it != transform_threads_.end()) {
      if (it->finished && it->finished->load()) {
        finished_entries.push_back(std::move(*it));
        it = transform_threads_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& entry : finished_entries) {
    if (entry.thread.joinable()) {
      entry.thread.join();
    }
  }
}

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
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (active_runs_.count(request.session_id) > 0) {
      *target_error = "this session already has an active agent run";
      return nullptr;
    }
    if (summarizing_sessions_.count(request.session_id) > 0) {
      *target_error = "this session is busy summarizing context";
      return nullptr;
    }
  }
  std::shared_ptr<llm::ILlmProvider> effective_provider;
  agent::AgentConfig effective_config;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    effective_provider = options_.provider;
    effective_config = options_.config;
  }
  if (!request.provider.empty() || !request.api_key_spec.empty() ||
      !request.provider_kind.empty() || !request.provider_base_url.empty() ||
      request.clear_api_key) {
    if (options_.http == nullptr) {
      *target_error = "HTTP client is not configured for provider override";
      return nullptr;
    }
    if (!request.provider.empty()) {
      agent::apply_provider_override(effective_config, request.provider, false,
                                     !request.api_key_spec.empty(),
                                     !request.model.empty());
    }
    // Catalog provider overrides (provider.list entry id) are applied after
    // the built-in preset so their kind/base URL always win.
    if (!request.provider_kind.empty()) {
      effective_config.provider.provider.kind =
          request.provider_kind == "anthropic" ? llm::ProviderKind::Anthropic
                                               : llm::ProviderKind::OpenAi;
    }
    if (!request.provider_base_url.empty()) {
      effective_config.provider.provider.base_url = request.provider_base_url;
    }
    if (!request.provider_headers.empty()) {
      effective_config.provider.provider.extra_headers =
          request.provider_headers;
    }
    if (!request.api_key_spec.empty()) {
      effective_config.provider.provider.api_key_spec = request.api_key_spec;
    } else if (request.clear_api_key) {
      effective_config.provider.provider.api_key_spec.clear();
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
  auto loaded_opt = session::Session::load(path, target_error);
  if (!loaded_opt.has_value()) {
    if (target_error->empty()) {
      *target_error = "failed to load session";
    }
    return nullptr;
  }
  auto loaded =
      std::make_shared<session::Session>(std::move(*loaded_opt));

  // --- Auto title: an untitled session is named by the LLM from its first
  // prompt (config "autoTitle", off by default). Failures leave it untitled.
  if (effective_config.auto_title && !request.prompt.empty() &&
      is_placeholder_title(loaded->header().title)) {
    std::string title_model = effective_config.roles.model_for(agent::Role::Router);
    if (title_model.empty()) {
      title_model = request.model.empty() ? effective_config.provider.model
                                          : request.model;
    }
    try {
      std::string title =
          generate_session_title(*effective_provider, title_model, request.prompt);
      if (!title.empty()) {
        loaded->header().title = std::move(title);
        std::string save_error;
        loaded->save(&save_error);
      }
    } catch (const std::exception&) {
      // Title generation is best effort.
    }
  }

  // --- Harness resolution (harness-switching spec §3-§5) -------------------
  std::string effective_harness_id =
      session::effective_harness(*loaded, loaded->active_leaf());
  if (!request.harness.empty() && request.harness != effective_harness_id) {
    if (options_.harness_registry.size() > 0 &&
        options_.harness_registry.find(request.harness) == nullptr) {
      *target_error = "unknown harness: " + request.harness;
      return nullptr;
    }
    loaded->append_harness_change(request.harness, effective_harness_id,
                                  "user");
    effective_harness_id = request.harness;
  }
  const harness::HarnessDefinition* harness_definition =
      options_.harness_registry.find(effective_harness_id);
  tools::ToolRegistry available_tools =
      plugins::without_disabled_plugins(options_.tools, effective_config);
  std::filesystem::path session_workspace = options_.workspace;
  if (!loaded->header().cwd.empty()) {
    std::filesystem::path candidate =
        platform::path_from_utf8(loaded->header().cwd);
    if (candidate.is_relative()) {
      candidate = options_.workspace / candidate;
    }
    const std::filesystem::path canonical_candidate =
        platform::canonicalize_for_security(candidate);
    const auto within_root = [&](const std::filesystem::path& root) {
      if (root.empty() || canonical_candidate.empty()) {
        return false;
      }
      const std::filesystem::path canonical_root =
          platform::canonicalize_for_security(root);
      if (canonical_root.empty()) {
        return false;
      }
      std::string root_text = platform::path_to_utf8(canonical_root);
      std::string cand_text = platform::path_to_utf8(canonical_candidate);
      std::replace(root_text.begin(), root_text.end(), '\\', '/');
      std::replace(cand_text.begin(), cand_text.end(), '\\', '/');
      if (platform::os_name() == "windows") {
        std::transform(root_text.begin(), root_text.end(), root_text.begin(),
                       [](unsigned char c) {
                         return static_cast<char>(std::tolower(c));
                       });
        std::transform(cand_text.begin(), cand_text.end(), cand_text.begin(),
                       [](unsigned char c) {
                         return static_cast<char>(std::tolower(c));
                       });
      }
      if (cand_text == root_text) {
        return true;
      }
      if (!root_text.empty() && root_text.back() != '/') {
        root_text.push_back('/');
      }
      return cand_text.rfind(root_text, 0) == 0;
    };
    std::error_code workspace_error;
    if (!platform::path_is_in_private_dir(canonical_candidate) &&
        (within_root(options_.workspace) || within_root(options_.data_dir)) &&
        std::filesystem::is_directory(canonical_candidate, workspace_error)) {
      session_workspace = canonical_candidate;
    }
  }
  std::optional<harness::ResolvedHarness> resolved;
  if (harness_definition != nullptr) {
    harness::ResolveInputs inputs;
    inputs.all_tools = &available_tools;
    inputs.workspace = session_workspace;
    inputs.skill_index_lines = options_.skill_index_lines;
    for (const auto& raw : request.allowed_read_dirs) {
      if (!raw.empty()) {
        inputs.session_read_dirs.push_back(platform::path_from_utf8(raw));
      }
    }
    for (const auto& raw : request.allowed_write_dirs) {
      if (!raw.empty()) {
        inputs.session_write_dirs.push_back(platform::path_from_utf8(raw));
      }
    }
    for (const auto& raw : request.denied_dirs) {
      if (!raw.empty()) {
        inputs.session_denied_dirs.push_back(platform::path_from_utf8(raw));
      }
    }
    resolved = harness::resolve(*harness_definition, inputs);
  }
  if (resolved.has_value() && resolved->driver == "supervisor") {
    *target_error = "harness '" + resolved->id +
                    "' runs via the supervisor loop (not yet wired)";
    return nullptr;
  }

  std::string session_mode;
  for (const char ch : request.mode) {
    session_mode.push_back(static_cast<char>(
        std::tolower(static_cast<unsigned char>(ch))));
  }
  tools::ToolRegistry run_tools = available_tools;
  if (resolved.has_value()) {
    run_tools = resolved->tools;
    // An empty write list means workspace-wide in the tool layer, so the
    // "no write" cases must remove the tools as well.
    if (resolved->permissions.write == harness::WritePermission::None ||
        resolved->permissions.write_scope_empty) {
      run_tools = without_write_tools(run_tools);
    }
    effective_config.compaction.trigger_ratio =
        resolved->compaction.trigger_ratio;
    effective_config.compaction.keep_recent_messages =
        resolved->compaction.keep_recent_messages;
    effective_config.compaction.harness_scoped = true;
  }
  if (session_mode == "readonly") {
    run_tools = without_readonly_disallowed_tools(run_tools);
  } else if (session_mode == "plan") {
    run_tools = without_plan_disallowed_tools(run_tools);
  }

  agent::AgentRunOptions run_options;
  run_options.system_prefix = resolved.has_value()
                                  ? resolved->system_prefix
                                  : options_.system_prefix;
  run_options.model_override = request.model;
  if (resolved.has_value() && !request.model_explicit &&
      effective_config.harness_switch.follow_model_role) {
    const std::string harness_model =
        model_for_harness_role(effective_config, resolved->model_role);
    if (!harness_model.empty()) {
      run_options.model_override = harness_model;
    }
  }
  if (request.max_turns > 0) {
    run_options.max_turns = request.max_turns;
  } else if (resolved.has_value()) {
    run_options.max_turns = resolved->loop.max_turns;
  }
  run_options.workspace = session_workspace;
  run_options.data_dir = options_.data_dir;
  for (const auto& dir : request.allowed_dirs) {
    if (!dir.empty()) {
      run_options.allowed_dirs.push_back(platform::path_from_utf8(dir));
    }
  }
  if (resolved.has_value()) {
    run_options.allowed_read_dirs = resolved->permissions.read_dirs;
    run_options.allowed_write_dirs = resolved->permissions.write_dirs;
    run_options.denied_dirs = resolved->permissions.denied_dirs;
  } else {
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
  }
  run_options.plan_mode = session_mode == "plan";
  run_options.read_only_shell =
      session_mode == "plan" || session_mode == "readonly";
  run_options.approve_outside_path = request.approve_outside_path;
  run_options.is_command_allowed = request.is_command_allowed;
  run_options.allow_command = request.allow_command;
  run_options.prepare_command_decision = request.prepare_command_decision;
  run_options.request_command_decision = request.request_command_decision;
  // The private secrets folder is always denied, harness or not.
  platform::append_private_dir_deny(&run_options.denied_dirs);
  if (resolved.has_value() &&
      (!resolved->permissions.allow_outside_path ||
       resolved->permissions.write_scope_empty)) {
    // SECURITY: an empty allowed_write_dirs list is workspace-wide in the tool
    // layer, so outside-path approval must be denied explicitly.
    run_options.approve_outside_path =
        [](const std::string&, const std::filesystem::path&,
           const std::string&) { return false; };
  }
  // One-shot ephemeral context (topic-shift child handover): injected as the
  // first block of the first LLM call only.
  run_options.leading_brief = request.ephemeral_context;

  // Ephemeral switch notice: injected once for the first run after a
  // harness_change entry. It is never persisted (same mechanism as the
  // supervisor brief) and disappears once the run appends messages.
  {
    const std::vector<std::string> path_ids =
        loaded->path_to(loaded->active_leaf());
    if (!path_ids.empty()) {
      const session::SessionEntry* last = loaded->find(path_ids.back());
      if (last != nullptr && last->type == session::EntryType::HarnessChange) {
        std::string available;
        for (const auto& tool : run_tools.tools()) {
          if (!available.empty()) {
            available += ", ";
          }
          available += tool.name;
        }
        const std::string notice =
            "[harness: " + entry_string(*last, "previous") + " -> " +
            entry_string(*last, "harness") + "] Tools now available: " +
            available;
        const auto existing_brief = run_options.brief_provider;
        run_options.brief_provider = [existing_brief, notice]() {
          std::string text =
              existing_brief ? existing_brief() : std::string();
          if (!text.empty()) {
            text += "\n\n";
          }
          return text + notice;
        };
      }
    }
  }

  auto loop = std::make_shared<agent::AgentLoop>(
      *loaded, std::move(effective_provider), run_tools, options_.compactor,
      effective_config, run_options);

  auto control = std::make_shared<RunControl>();
  std::string run_id;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (active_runs_.count(request.session_id) > 0) {
      *target_error = "this session already has an active agent run";
      return nullptr;
    }
    if (summarizing_sessions_.count(request.session_id) > 0) {
      *target_error = "this session is busy summarizing context";
      return nullptr;
    }
    ++runs_;
    ActiveRun active;
    active.loop = loop;
    active.session_id = request.session_id;
    active.run_id = request.run_id.empty()
                        ? "run-" + std::to_string(runs_)
                        : request.run_id;
    active.control = control;
    run_id = active.run_id;
    active_runs_.emplace(request.session_id, std::move(active));
    latest_active_session_ = request.session_id;
  }

  const std::string session_id = request.session_id;
  RpcEventSink sink = on_event;
  auto runner_finished = std::make_shared<std::atomic<bool>>(false);
  std::thread runner = std::thread(
      [this, loop, loaded, session_id, run_id, prompt = request.prompt,
       control, sink = std::move(sink),
       runner_finished]() mutable {
        struct FinishedGuard {
          std::shared_ptr<std::atomic<bool>> flag;
          ~FinishedGuard() {
            if (flag) flag->store(true);
          }
        } finished_guard{runner_finished};
        const auto emit_event = [&](const std::string& type,
                                    nlohmann::json params,
                                    bool background_safe) {
          if (!sink) {
            return;
          }
          if (control->backgrounded.load()) {
            if (!background_safe) {
              return;
            }
            std::string bg_id;
            {
              std::lock_guard<std::mutex> cguard(control->mutex);
              bg_id = control->background_id;
            }
            if (!bg_id.empty()) {
              params["backgroundId"] = bg_id;
            }
          }
          params["runId"] = run_id;
          params["sessionId"] = session_id;
          sink(type, std::move(params));
        };
        const auto emit_foreground = [&](const std::string& type,
                                         nlohmann::json params) {
          emit_event(type, std::move(params), false);
        };

        agent::AgentRunResult result;
        try {
          result = loop->run(prompt, [&](const agent::AgentEvent& event) {
            nlohmann::json params = nlohmann::json::object();
            bool background_safe = false;
            switch (event.type) {
              case agent::AgentEventType::TextDelta:
                background_safe = true;
                {
                  std::lock_guard<std::mutex> guard(mutex_);
                  if (auto* active = find_run_locked(session_id, control)) {
                    active->partial_text += event.text;
                    active->phase = "streaming";
                  }
                }
                params["text"] = event.text;
                break;
              case agent::AgentEventType::ToolCall:
                background_safe = true;
                {
                  std::lock_guard<std::mutex> guard(mutex_);
                  if (auto* active = find_run_locked(session_id, control)) {
                    active->phase = "tool";
                    active->last_tool = event.name;
                    active->last_arguments = event.detail;
                  }
                }
                params["tool"] = event.name;
                params["arguments"] = event.detail;
                break;
              case agent::AgentEventType::ToolResult:
                background_safe = true;
                {
                  std::lock_guard<std::mutex> guard(mutex_);
                  if (auto* active = find_run_locked(session_id, control)) {
                    active->phase = "thinking";
                    active->last_tool = event.name;
                    active->last_arguments.clear();
                  }
                }
                params["tool"] = event.name;
                params["detail"] = event.detail;
                params["text"] = event.text;
                break;
              case agent::AgentEventType::CommandSuggestion:
                params["suggestionId"] = event.suggestion_id;
                params["command"] = event.command;
                params["cwd"] = event.cwd;
                params["reason"] = event.reason;
                params["tool"] = event.name;
                params["requiresApproval"] = event.requires_approval;
                params["text"] = event.command;
                if (event.requires_approval) {
                  // Approval cards raised by a backgrounded run must still
                  // reach the UI so the user can review or deny them.
                  background_safe = true;
                }
                break;
              case agent::AgentEventType::Progress: {
                background_safe = true;
                nlohmann::json progress =
                    nlohmann::json::parse(event.detail, nullptr, false);
                if (progress.is_discarded() || !progress.is_object()) {
                  progress = nlohmann::json::object(
                      {{"raw", event.detail}});
                }
                {
                  std::lock_guard<std::mutex> guard(mutex_);
                  if (auto* active = find_run_locked(session_id, control)) {
                    active->progress = progress;
                  }
                }
                params["progress"] = progress;
                for (const char* key : {"action", "intent", "plan", "stepId",
                                        "status", "reason"}) {
                  if (progress.contains(key)) {
                    params[key] = progress.at(key);
                  }
                }
                break;
              }
              case agent::AgentEventType::Notice:
                params["name"] = event.name;
                params["detail"] = event.detail;
                params["text"] = event.text;
                if (event.follow_up_id > 0) {
                  params["followUpId"] = event.follow_up_id;
                }
                break;
              case agent::AgentEventType::Compaction:
                background_safe = true;
                {
                  std::lock_guard<std::mutex> guard(mutex_);
                  if (auto* active = find_run_locked(session_id, control)) {
                    active->phase = "compacting";
                  }
                }
                params["summary"] = event.detail;
                params["tokensBefore"] = event.tokens_before;
                params["tokensAfter"] = event.tokens_after;
                params["text"] = event.text;
                break;
              case agent::AgentEventType::Usage:
                params["usage"] = usage_to_json(event.usage);
                break;
              case agent::AgentEventType::StepCommitted:
                background_safe = true;
                {
                  std::lock_guard<std::mutex> guard(mutex_);
                  if (auto* active = find_run_locked(session_id, control)) {
                    active->partial_text.clear();
                    active->phase = "thinking";
                  }
                }
                break;
            }
            emit_event(agent_event_type(event.type), std::move(params),
                       background_safe);
          });
        } catch (const std::exception& exception) {
          result.status = agent::AgentStatus::Error;
          result.error = std::string("agent run failed: ") + exception.what();
        } catch (...) {
          result.status = agent::AgentStatus::Error;
          result.error = "agent run failed with an unknown exception";
        }

        bool foreground = false;
        std::string background_id;
        {
          std::lock_guard<std::mutex> guard(mutex_);
          const auto foreground_it = active_runs_.find(session_id);
          if (foreground_it != active_runs_.end() &&
              foreground_it->second.control == control) {
            foreground_it->second.completed = true;
            foreground = true;
          } else {
            for (const auto& [key, run] : background_runs_) {
              if (run.control == control) {
                background_id = key;
                break;
              }
            }
            if (background_id.empty()) {
              std::lock_guard<std::mutex> cguard(control->mutex);
              background_id = control->background_id;
            }
          }
        }

        if (foreground) {
          std::string save_error;
          const bool saved = loaded->save(&save_error);
          std::string result_error = result.error;
          if (result_error.empty() && !save_error.empty()) {
            result_error = save_error;
          }
          std::string prompt_error;
          if (!saved && !save_error.empty()) {
            prompt_error = save_error;
          } else if (result.status == agent::AgentStatus::Error) {
            prompt_error =
                result.error.empty() ? "agent run failed" : result.error;
          }

          nlohmann::json done = {{"status", status_name(result.status)},
                                 {"text", result.text},
                                 {"turns", result.turns},
                                 {"toolCalls", result.tool_calls},
                                 {"usage", usage_to_json(result.usage)}};
          if (!result_error.empty()) {
            done["error"] = result_error;
          }
          emit_foreground("agent.done", std::move(done));

          // Append background results that completed while this run was
          // active, then release the session's foreground slot.
          std::vector<std::string> delivered_background_ids;
          {
            std::lock_guard<std::mutex> guard(mutex_);
            delivered_background_ids =
                drain_pending_background_notifications_locked(session_id);
            const auto erase_it = active_runs_.find(session_id);
            if (erase_it != active_runs_.end() &&
                erase_it->second.control == control) {
              active_runs_.erase(erase_it);
            }
            if (latest_active_session_ == session_id) {
              latest_active_session_ =
                  active_runs_.empty()
                      ? std::string()
                      : active_runs_.begin()->first;
            }
          }
          if (sink && !delivered_background_ids.empty()) {
            sink("agent.background_delivered",
                 {{"sessionId", session_id},
                  {"backgroundIds", delivered_background_ids}});
          }

          const nlohmann::json response = {
              {"runId", run_id},
              {"sessionId", session_id},
              {"status", status_name(result.status)},
              {"text", result.text},
              {"turns", result.turns},
              {"toolCalls", result.tool_calls},
              {"steeringConsumed", result.steering_consumed},
              {"followupsConsumed", result.followups_consumed},
              {"usage", usage_to_json(result.usage)},
              {"error", result_error},
          };
          {
            std::lock_guard<std::mutex> cguard(control->mutex);
            control->response = response;
            control->prompt_error = prompt_error;
            control->finished = true;
          }
          control->cv.notify_all();
          return;
        }

        // Background completion.
        std::string background_path;
        {
          std::lock_guard<std::mutex> cguard(control->mutex);
          if (background_id.empty()) {
            background_id = control->background_id;
          }
          background_path = control->background_path;
        }
        if (!background_path.empty()) {
          std::error_code remove_error;
          std::filesystem::remove(platform::path_from_utf8(background_path),
                                  remove_error);
        }
        nlohmann::json payload = {
            {"status", status_name(result.status)},
            {"text", result.text},
            {"turns", result.turns},
            {"toolCalls", result.tool_calls},
            {"usage", usage_to_json(result.usage)},
        };
        if (!result.error.empty()) {
          payload["error"] = result.error;
        }
        const bool deferred =
            deliver_background_result(session_id, background_id, payload);
        if (sink) {
          nlohmann::json event_params = payload;
          event_params["sessionId"] = session_id;
          event_params["parentSessionId"] = session_id;
          event_params["backgroundId"] = background_id;
          event_params["runId"] = run_id;
          event_params["deferred"] = deferred;
          sink("agent.background_done", std::move(event_params));
        }
        {
          std::lock_guard<std::mutex> guard(mutex_);
          const auto it = background_runs_.find(background_id);
          if (it != background_runs_.end() &&
              it->second.control == control) {
            background_runs_.erase(it);
          }
        }
        {
          std::lock_guard<std::mutex> cguard(control->mutex);
          control->finished = true;
        }
        control->cv.notify_all();
      });

  {
    std::unique_lock<std::mutex> lock(control->mutex);
    control->cv.wait(lock, [&] {
      return control->background_requested || control->finished;
    });
    if (control->background_requested) {
      const std::string background_id = control->background_id;
      lock.unlock();
      reap_finished_background_threads();
      {
        std::lock_guard<std::mutex> tguard(background_threads_mutex_);
        background_threads_.push_back(
            TrackedThread{std::move(runner), runner_finished, nullptr});
      }
      return {{"runId", run_id},
              {"sessionId", session_id},
              {"status", "backgrounded"},
              {"backgroundId", background_id},
              {"text", std::string()},
              {"turns", 0},
              {"toolCalls", 0},
              {"steeringConsumed", 0},
              {"followupsConsumed", 0},
              {"usage", nlohmann::json::object()},
              {"error", std::string()}};
    }
    const nlohmann::json response = control->response;
    const std::string prompt_error = control->prompt_error;
    lock.unlock();
    if (runner.joinable()) {
      runner.join();
    }
    if (!prompt_error.empty()) {
      *target_error = prompt_error;
    }
    return response;
  }
}

nlohmann::json SessionAgentService::background(const std::string& session_id,
                                               std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();
  if (session_id.empty()) {
    *target_error = "sessionId is required";
    return nullptr;
  }
  std::lock_guard<std::mutex> guard(mutex_);
  const auto it = active_runs_.find(session_id);
  if (it == active_runs_.end()) {
    *target_error = "no active foreground agent run for this session";
    return nullptr;
  }
  if (it->second.completed) {
    *target_error = "the agent run is already finishing";
    return nullptr;
  }
  ActiveRun& run = it->second;
  if (!run.control || !run.loop) {
    *target_error = "active run state is unavailable";
    return nullptr;
  }
  const auto control = run.control;
  const auto loop = run.loop;
  const std::string run_id = run.run_id;
  ++background_seq_;
  const std::string background_id =
      "bg-" + std::to_string(background_seq_);
  const std::filesystem::path background_dir = options_.data_dir / "background";
  std::error_code dir_error;
  std::filesystem::create_directories(background_dir, dir_error);
  const std::filesystem::path background_path =
      background_dir / (background_id + ".jsonl");
  {
    std::lock_guard<std::mutex> cguard(control->mutex);
    control->background_requested = true;
    control->background_id = background_id;
    control->background_path = platform::path_to_utf8(background_path);
  }
  control->backgrounded.store(true);
  loop->request_background_detach(background_path);

  ActiveRun moved = std::move(run);
  active_runs_.erase(it);
  if (latest_active_session_ == session_id) {
    latest_active_session_ =
        active_runs_.empty() ? std::string() : active_runs_.begin()->first;
  }
  background_runs_.emplace(background_id, std::move(moved));
  control->cv.notify_all();
  return {{"ok", true},
          {"sessionId", session_id},
          {"runId", run_id},
          {"backgroundId", background_id},
          {"status", "backgrounded"}};
}

bool SessionAgentService::deliver_background_result(
    const std::string& parent_session_id, const std::string& background_id,
    const nlohmann::json& payload) {
  nlohmann::json item = payload;
  item["backgroundId"] = background_id;
  bool defer = false;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    defer = active_runs_.count(parent_session_id) > 0 ||
            summarizing_sessions_.count(parent_session_id) > 0;
    if (defer) {
      pending_background_notifications_[parent_session_id].push_back(item);
    }
  }
  if (!defer) {
    append_background_notification(parent_session_id, item);
  }
  return defer;
}

std::vector<std::string>
SessionAgentService::drain_pending_background_notifications_locked(
    const std::string& session_id) {
  std::vector<std::string> delivered;
  const auto pending_it = pending_background_notifications_.find(session_id);
  if (pending_it == pending_background_notifications_.end()) {
    return delivered;
  }
  std::vector<nlohmann::json> pending;
  pending.swap(pending_it->second);
  pending_background_notifications_.erase(pending_it);
  for (const auto& item : pending) {
    const std::string background_id =
        item.value("backgroundId", std::string());
    if (!background_id.empty()) {
      delivered.push_back(background_id);
    }
    append_background_notification(session_id, item);
  }
  return delivered;
}

void SessionAgentService::append_background_notification(
    const std::string& parent_session_id, const nlohmann::json& item) {
  std::lock_guard<std::mutex> file_guard(background_file_mutex_);
  const std::filesystem::path path =
      find_session_file(options_.data_dir, parent_session_id);
  if (path.empty()) {
    return;
  }
  std::string load_error;
  auto loaded = session::Session::load(path, &load_error);
  if (!loaded.has_value()) {
    return;
  }
  const std::string background_id =
      item.value("backgroundId", std::string());
  const std::string status = item.value("status", std::string());
  const std::string error = item.value("error", std::string());
  const std::string text = item.value("text", std::string());
  std::string content = "[BACKGROUND TASK COMPLETED]\nid: " + background_id +
                        "\nstatus: " + status;
  if (!error.empty()) {
    content += "\nerror: " + error;
  }
  if (!text.empty()) {
    content += "\n\nresult:\n" + text;
  } else if (error.empty()) {
    content += "\n\nresult: (no text)";
  }
  nlohmann::json extra = {{"backgroundId", background_id},
                          {"status", status}};
  if (!error.empty()) {
    extra["error"] = error;
  }
  if (!text.empty()) {
    extra["text"] = text;
  }
  loaded->append_session_input(content, "background:" + background_id,
                               "background", 1, extra);
  loaded->save(nullptr);
}

bool SessionAgentService::check_topic_shift(
    const AgentPromptRequest& request, topic::TopicProposal* proposal,
    std::string* error) {
  if (proposal == nullptr) {
    return false;
  }
  *proposal = {};
  if (request.prompt.empty()) {
    return false;
  }

  std::shared_ptr<llm::ILlmProvider> provider;
  agent::AgentConfig config;
  bool run_active = false;
  int cooldown_until = 0;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    provider = options_.provider;
    config = options_.config;
    run_active = active_runs_.count(request.session_id) > 0;
    const auto cooldown = topic_cooldown_until_.find(request.session_id);
    if (cooldown != topic_cooldown_until_.end()) {
      cooldown_until = cooldown->second;
    }
  }
  if (provider == nullptr || !config.topic_shift.enabled) {
    return false;
  }

  const std::filesystem::path path =
      find_session_file(options_.data_dir, request.session_id);
  if (path.empty()) {
    return false;
  }
  std::string load_error;
  auto loaded = session::Session::load(path, &load_error);
  if (!loaded.has_value()) {
    if (error != nullptr) {
      *error = load_error;
    }
    return false;
  }

  const std::string harness_id =
      request.harness.empty()
          ? session::effective_harness(*loaded, loaded->active_leaf())
          : request.harness;
  const harness::HarnessDefinition* definition =
      options_.harness_registry.find(harness_id);
  if (definition != nullptr && definition->context.topic_shift == "off") {
    return false;
  }

  const int turns = topic::user_turn_count(*loaded);
  topic::PreFilterInput filter;
  filter.input = request.prompt;
  filter.user_turns = turns;
  filter.run_active = run_active;
  filter.cooldown_active = turns < cooldown_until;
  filter.harness_allows =
      definition == nullptr || definition->context.topic_shift != "off";
  filter.settings = config.topic_shift;
  if (topic::pre_filter(filter) != topic::PreFilterDecision::Classify) {
    return false;
  }

  std::string model = config.roles.model_for(agent::Role::Router);
  if (model.empty()) {
    model = config.provider.model;
  }
  topic::LlmTopicClassifier classifier(std::move(provider), std::move(model));
  topic::TopicClassifyRequest classify_request;
  classify_request.input = request.prompt;
  classify_request.session_title = loaded->header().title;
  classify_request.recent_summary = topic::recent_summary(*loaded);
  const topic::TopicClassification classification =
      classifier.classify(classify_request);
  if (!topic::should_propose(classification, config.topic_shift)) {
    return false;
  }

  proposal->title =
      classification.title.empty() ? "New topic" : classification.title;
  proposal->harness = classification.harness.empty() ? "coding"
                                                      : classification.harness;
  proposal->prompt = request.prompt;
  proposal->confidence = classification.confidence;
  return true;
}

void SessionAgentService::note_topic_shift_rejected(
    const std::string& session_id) {
  agent::AgentConfig config;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    config = options_.config;
  }
  int turns = 0;
  const std::filesystem::path path =
      find_session_file(options_.data_dir, session_id);
  if (!path.empty()) {
    auto loaded = session::Session::load(path);
    if (loaded.has_value()) {
      turns = topic::user_turn_count(*loaded);
    }
  }
  std::lock_guard<std::mutex> guard(mutex_);
  topic_cooldown_until_[session_id] =
      turns + std::max(0, config.topic_shift.cooldown_turns);
}

std::shared_ptr<agent::AgentLoop> SessionAgentService::active_loop(
    const std::string& session_id, std::string* error) const {
  std::lock_guard<std::mutex> guard(mutex_);
  if (active_runs_.empty()) {
    if (error != nullptr) {
      *error = "no active agent run";
    }
    return nullptr;
  }
  if (session_id.empty()) {
    if (active_runs_.size() == 1) {
      return active_runs_.begin()->second.loop;
    }
    if (error != nullptr) {
      *error = "sessionId is required when multiple agent runs are active";
    }
    return nullptr;
  }
  const auto found = active_runs_.find(session_id);
  if (found == active_runs_.end()) {
    if (error != nullptr) {
      *error = "no active agent run for session " + session_id;
    }
    return nullptr;
  }
  return found->second.loop;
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
                                    std::string* error, int* follow_up_id) {
  const auto loop = active_loop(session_id, error);
  if (loop == nullptr) {
    return false;
  }
  const int id = loop->follow_up(text);
  if (follow_up_id != nullptr) {
    *follow_up_id = id;
  }
  return true;
}

bool SessionAgentService::cancel_follow_up(const std::string& session_id,
                                           int follow_up_id,
                                           std::string* error) {
  const auto loop = active_loop(session_id, error);
  if (loop == nullptr) {
    return false;
  }
  if (!loop->cancel_follow_up(follow_up_id)) {
    if (error != nullptr) {
      *error = "queued follow-up " + std::to_string(follow_up_id) +
               " is no longer pending";
    }
    return false;
  }
  return true;
}

SessionAgentService::ActiveRun* SessionAgentService::find_run_locked(
    const std::string& session_id, const std::shared_ptr<RunControl>& control) {
  const auto active = active_runs_.find(session_id);
  if (active != active_runs_.end() && active->second.control == control) {
    return &active->second;
  }
  for (auto& [bg_id, run] : background_runs_) {
    (void)bg_id;
    if (run.control == control) {
      return &run;
    }
  }
  return nullptr;
}

bool SessionAgentService::cancel(const std::string& session_id,
                                 std::string* error) {
  const auto loop = active_loop(session_id, error);
  if (loop == nullptr) {
    return false;
  }
  // Stop the run immediately; never schedule another LLM turn just to report
  // the cancellation.
  loop->cancel();
  return true;
}

bool SessionAgentService::cancel_background(const std::string& background_id,
                                            std::string* error) {
  if (background_id.empty()) {
    if (error != nullptr) {
      *error = "backgroundId is required";
    }
    return false;
  }
  std::shared_ptr<agent::AgentLoop> loop;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto it = background_runs_.find(background_id);
    if (it == background_runs_.end() || it->second.loop == nullptr) {
      if (error != nullptr) {
        *error = "background run is not active";
      }
      return false;
    }
    loop = it->second.loop;
  }
  loop->cancel();
  return true;
}

nlohmann::json SessionAgentService::status() const {
  std::lock_guard<std::mutex> guard(mutex_);
  nlohmann::json active = nlohmann::json::array();
  std::string primary_session;
  std::string primary_run;
  std::string primary_partial;
  for (const auto& [session_id, run] : active_runs_) {
    nlohmann::json follow_ups = nlohmann::json::array();
    if (run.loop != nullptr) {
      for (const auto& item : run.loop->pending_follow_ups()) {
        follow_ups.push_back({{"id", item.id}, {"text", item.text}});
      }
    }
    active.push_back({{"sessionId", session_id},
                      {"runId", run.run_id},
                      {"partialText", run.partial_text},
                      {"phase", run.phase},
                      {"lastTool", run.last_tool},
                      {"lastArguments", run.last_arguments},
                      {"progress", run.progress},
                      {"followUps", std::move(follow_ups)}});
    if (session_id == latest_active_session_) {
      primary_session = session_id;
      primary_run = run.run_id;
      primary_partial = run.partial_text;
    }
  }
  if (primary_session.empty() && !active_runs_.empty()) {
    const auto& first = active_runs_.begin()->second;
    primary_session = active_runs_.begin()->first;
    primary_run = first.run_id;
    primary_partial = first.partial_text;
  }
  nlohmann::json background = nlohmann::json::array();
  for (const auto& [background_id, run] : background_runs_) {
    background.push_back({{"backgroundId", background_id},
                          {"sessionId", run.session_id},
                          {"runId", run.run_id},
                          {"partialText", run.partial_text},
                          {"phase", run.phase},
                          {"lastTool", run.last_tool},
                          {"lastArguments", run.last_arguments},
                          {"progress", run.progress}});
  }
  return {{"running", !active_runs_.empty()},
          {"sessionId", primary_session},
          {"runId", primary_run},
          {"runs", runs_},
          {"partialText", primary_partial},
          {"activeRuns", std::move(active)},
          {"backgroundRuns", std::move(background)}};
}

nlohmann::json SessionAgentService::summarize_context(
    const std::string& session_id, std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();
  if (session_id.empty()) {
    *target_error = "sessionId is required";
    return nullptr;
  }
  agent::ICompactor* compactor = nullptr;
  agent::AgentConfig config;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (active_runs_.count(session_id) > 0) {
      *target_error =
          "cannot summarize context while this session has an active run";
      return nullptr;
    }
    if (summarizing_sessions_.count(session_id) > 0) {
      *target_error =
          "cannot summarize context while another summary is in progress";
      return nullptr;
    }
    if (options_.compactor == nullptr) {
      *target_error = "context compactor is not configured";
      return nullptr;
    }
    compactor = options_.compactor;
    config = options_.config;
    summarizing_sessions_.insert(session_id);
  }
  struct SummarizeGuard {
    SessionAgentService* service;
    std::string session_id;
    ~SummarizeGuard() {
      std::lock_guard<std::mutex> guard(service->mutex_);
      service->summarizing_sessions_.erase(session_id);
      service->drain_pending_background_notifications_locked(session_id);
    }
  };
  SummarizeGuard summarize_guard{this, session_id};
  const std::filesystem::path path =
      find_session_file(options_.data_dir, session_id);
  if (path.empty()) {
    *target_error = "session not found: " + session_id;
    return nullptr;
  }
  auto loaded = session::Session::load(path, target_error);
  if (!loaded.has_value()) {
    if (target_error->empty()) {
      *target_error = "failed to load session";
    }
    return nullptr;
  }

  agent::CompactionRequest request;
  request.context_window = 1;
  request.trigger_ratio = 0.5;
  for (const auto& item : loaded->build_context()) {
    if (!item.message.is_object()) {
      continue;
    }
    const std::string role = [&]() {
      const auto it = item.message.find("role");
      return it != item.message.end() && it->is_string()
                 ? it->get<std::string>()
                 : std::string();
    }();
    const std::string content = agent::ContextAssembler::content_to_text(
        item.message.contains("content") ? item.message.at("content")
                                         : nlohmann::json());
    if (content.empty() ||
        agent::ContextAssembler::is_ephemeral_content(content)) {
      continue;
    }
    agent::CompactionMessage message;
    message.entry_id = item.entryId;
    message.role = role.empty() ? "user" : role;
    message.content = content;
    request.history.push_back(std::move(message));
  }
  if (request.history.size() <= 1) {
    *target_error = "not enough conversation history to summarize";
    return nullptr;
  }
  const std::size_t keep_recent = std::min<std::size_t>(
      config.compaction.keep_recent_messages > 0
          ? config.compaction.keep_recent_messages
          : 4,
      request.history.size() - 1);
  request.keep_recent_messages = std::max<std::size_t>(1, keep_recent);

  const agent::CompactionOutcome outcome = compactor->compact(request);
  if (!outcome.compacted) {
    *target_error = outcome.error.empty()
                        ? "not enough conversation history to summarize"
                        : outcome.error;
    return nullptr;
  }
  loaded->append_compaction(outcome.summary, outcome.first_kept_entry_id,
                            outcome.tokens_before, outcome.tokens_after);
  if (outcome.used_llm) {
    const nlohmann::json usage = {
        {"input", outcome.usage.input_tokens},
        {"output", outcome.usage.output_tokens},
        {"cacheRead", outcome.usage.cache_read_input_tokens},
        {"cacheWrite", outcome.usage.cache_creation_input_tokens},
    };
    loaded->append_usage(usage, "compaction");
  }
  std::string save_error;
  if (!loaded->save(&save_error)) {
    *target_error =
        save_error.empty() ? "failed to save session" : save_error;
    return nullptr;
  }
  return {{"ok", true},
          {"sessionId", session_id},
          {"summary", outcome.summary},
          {"tokensBefore", outcome.tokens_before},
          {"tokensAfter", outcome.tokens_after},
          {"usedLlm", outcome.used_llm},
          {"firstKeptEntryId", outcome.first_kept_entry_id}};
}

bool SessionAgentService::resolve_text_llm(
    const SessionTitleOptions& options,
    std::shared_ptr<llm::ILlmProvider>* provider_out, std::string* model_out,
    std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();
  std::shared_ptr<llm::ILlmProvider> provider;
  agent::AgentConfig config;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    provider = options_.provider;
    config = options_.config;
  }
  if (!options.provider.empty() || !options.api_key_spec.empty() ||
      !options.provider_kind.empty() || !options.provider_base_url.empty() ||
      !options.provider_headers.empty() || options.clear_api_key) {
    if (options_.http == nullptr) {
      *target_error = "HTTP client is not configured for provider override";
      return false;
    }
    if (!options.provider.empty()) {
      agent::apply_provider_override(config, options.provider, false,
                                     !options.api_key_spec.empty(),
                                     !options.model.empty());
    }
    if (!options.provider_kind.empty()) {
      config.provider.provider.kind =
          options.provider_kind == "anthropic"
              ? llm::ProviderKind::Anthropic
              : llm::ProviderKind::OpenAi;
    }
    if (!options.provider_base_url.empty()) {
      config.provider.provider.base_url = options.provider_base_url;
    }
    if (!options.provider_headers.empty()) {
      config.provider.provider.extra_headers = options.provider_headers;
    }
    if (!options.api_key_spec.empty()) {
      config.provider.provider.api_key_spec = options.api_key_spec;
    } else if (options.clear_api_key) {
      config.provider.provider.api_key_spec.clear();
    }
    auto created =
        llm::make_provider(config.provider.provider, *options_.http);
    if (created == nullptr) {
      *target_error =
          "unable to create provider (check provider and API key reference)";
      return false;
    }
    provider = std::shared_ptr<llm::ILlmProvider>(std::move(created));
  }
  if (provider == nullptr) {
    *target_error = "no LLM provider configured for text generation";
    return false;
  }
  std::string model = options.model;
  if (model == "default") {
    model.clear();
  }
  if (model.empty()) {
    model = config.provider.model;
  }
  if (model.empty()) {
    model = config.roles.model_for(agent::Role::Supervisor);
  }
  if (model.empty()) {
    model = config.roles.default_model;
  }
  if (provider_out != nullptr) *provider_out = std::move(provider);
  if (model_out != nullptr) *model_out = std::move(model);
  return true;
}

std::string SessionAgentService::suggest_session_title(
    const std::string& content, const SessionTitleOptions& options,
    std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();
  if (content.empty()) {
    *target_error = "session has no conversation content to name";
    return {};
  }
  std::shared_ptr<llm::ILlmProvider> provider;
  std::string model;
  if (!resolve_text_llm(options, &provider, &model, target_error)) {
    return {};
  }
  try {
    const std::string title = generate_session_title(
        *provider, model, content,
        "You name chat sessions. Reply with only a short title (at most 8 "
        "words, no quotes, no trailing punctuation) that summarizes the "
        "user's opening message. Write the title in the same language as the "
        "message.",
        target_error);
    return title;
  } catch (const std::exception& exception) {
    *target_error = exception.what();
    return {};
  }
}

std::string SessionAgentService::translate_text(
    const std::string& text, const std::string& target_language,
    const SessionTitleOptions& options, std::string* error) {
  return transform_text_impl(TextTransformKind::Translate, text, target_language,
                             options, nullptr, error);
}

std::string SessionAgentService::transform_text_impl(
    TextTransformKind kind, const std::string& text,
    const std::string& target_language, const SessionTitleOptions& options,
    const std::atomic<bool>* cancelled, std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();
  if (text.empty()) {
    if (kind == TextTransformKind::Translate) {
      *target_error = "translation text is empty";
    } else if (kind == TextTransformKind::Paraphrase) {
      *target_error = "paraphrase text is empty";
    } else {
      *target_error = "prompt text is empty";
    }
    return {};
  }
  std::string target = target_language;
  std::string lower;
  for (const char ch : target) {
    lower.push_back(static_cast<char>(
        std::tolower(static_cast<unsigned char>(ch))));
  }
  if (lower == "ja" || lower == "japanese" || target == "日本語") {
    target = "Japanese";
  } else if (lower == "en" || lower == "english" || target == "English") {
    target = "English";
  } else if (lower == "es" || lower == "spanish" || target == "Español" ||
             target == "Spanish") {
    target = "Spanish";
  } else if (lower == "zh" || lower == "chinese" || target == "中文") {
    target = "Chinese";
  } else if (lower == "ko" || lower == "korean" || target == "한국어") {
    target = "Korean";
  } else if (lower == "fr" || lower == "french" || target == "Français") {
    target = "French";
  } else if (lower == "de" || lower == "german" || target == "Deutsch") {
    target = "German";
  } else if (target.empty()) {
    target = "Japanese";
  }
  std::shared_ptr<llm::ILlmProvider> provider;
  std::string model;
  if (!resolve_text_llm(options, &provider, &model, target_error)) {
    return {};
  }
  const std::string cancelled_message =
      kind == TextTransformKind::Translate
          ? "translation cancelled"
          : (kind == TextTransformKind::Paraphrase
                 ? "paraphrase cancelled"
                 : "prompt proofreading cancelled");
  const std::string empty_message =
      kind == TextTransformKind::Translate
          ? "LLM returned an empty translation"
          : (kind == TextTransformKind::Paraphrase
                 ? "LLM returned an empty paraphrase"
                 : "LLM returned an empty corrected prompt");
  try {
    llm::LlmRequest request;
    request.model = model;
    request.temperature = kind == TextTransformKind::Paraphrase ? 0.2 : 0.0;
    request.max_tokens = 4096;
    llm::LlmMessage message;
    message.role = "user";
    if (kind == TextTransformKind::Translate) {
      request.system =
          "You translate chat messages between languages. Preserve Markdown "
          "formatting, code blocks, inline code, URLs, lists, and technical "
          "identifiers. Reply with only the translated text, without preamble "
          "or quotes.";
      message.content = "Translate the following message into " + target +
                        ":\n\n" + text;
    } else if (kind == TextTransformKind::Paraphrase) {
      request.system =
          "You translate and paraphrase chat messages. Translate the message "
          "into the requested language, then rewrite it so it is clearer and "
          "easier to understand. Keep the original meaning, facts, nuance, "
          "and technical accuracy. Preserve Markdown formatting, code blocks, "
          "inline code, URLs, lists, and technical identifiers. Reply with "
          "only the translated and paraphrased text, without preamble or "
          "quotes.";
      message.content = "Translate the following message into " + target +
                        " and paraphrase it so it is easier to understand:\n\n" +
                        text;
    } else {
      request.system =
          "You proofread and correct user prompts for an AI coding assistant. "
          "Fix spelling, grammar, punctuation, and unclear phrasing while "
          "preserving the user's intent, language, technical terms, file "
          "paths, URLs, and code. Do not answer the prompt or add new "
          "instructions. Reply with only the corrected prompt, without "
          "preamble or quotes.";
      message.content = "Proofread and correct the following prompt:\n\n" + text;
    }
    request.messages.push_back(std::move(message));
    const auto is_cancelled = [cancelled]() {
      return cancelled != nullptr && cancelled->load();
    };
    if (is_cancelled()) {
      *target_error = cancelled_message;
      return {};
    }
    std::string result;
    provider->stream(
        request,
        [&result](const llm::LlmEvent& event) {
          if (event.type == llm::LlmEventType::TextDelta) {
            result += event.text;
          }
        },
        is_cancelled);
    if (is_cancelled()) {
      *target_error = cancelled_message;
      return {};
    }
    const auto first = result.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
      *target_error = empty_message;
      return {};
    }
    const auto last = result.find_last_not_of(" \t\r\n");
    result = result.substr(first, last - first + 1);
    return result;
  } catch (const std::exception& exception) {
    *target_error = exception.what();
    return {};
  }
}

std::string SessionAgentService::transform_text_async(
    TextTransformKind kind, const std::string& text,
    const std::string& target_language, const SessionTitleOptions& options,
    const RpcEventSink& on_event, std::string* error) {
  std::string local_error;
  std::string* target_error = error == nullptr ? &local_error : error;
  target_error->clear();
  if (text.empty()) {
    if (kind == TextTransformKind::Translate) {
      *target_error = "translation text is empty";
    } else if (kind == TextTransformKind::Paraphrase) {
      *target_error = "paraphrase text is empty";
    } else {
      *target_error = "prompt text is empty";
    }
    return {};
  }
  const std::string id_prefix =
      kind == TextTransformKind::Translate
          ? "tr-"
          : (kind == TextTransformKind::Paraphrase ? "pa-" : "pf-");
  const std::string id_field =
      kind == TextTransformKind::Translate
          ? "translationId"
          : (kind == TextTransformKind::Paraphrase ? "paraphraseId"
                                                   : "proofreadId");
  const std::string result_field =
      kind == TextTransformKind::Translate
          ? "translation"
          : (kind == TextTransformKind::Paraphrase ? "paraphrase" : "proofread");
  const std::string done_event =
      kind == TextTransformKind::Translate
          ? "session.translation_done"
          : (kind == TextTransformKind::Paraphrase
                 ? "session.paraphrase_done"
                 : "session.proofread_done");
  const std::string failed_event =
      kind == TextTransformKind::Translate
          ? "session.translation_failed"
          : (kind == TextTransformKind::Paraphrase
                 ? "session.paraphrase_failed"
                 : "session.proofread_failed");
  const std::string default_error =
      kind == TextTransformKind::Translate
          ? "failed to translate text"
          : (kind == TextTransformKind::Paraphrase
                 ? "failed to paraphrase text"
                 : "failed to proofread prompt");
  const std::string unknown_error =
      kind == TextTransformKind::Translate
          ? "translation failed with an unknown exception"
          : (kind == TextTransformKind::Paraphrase
                 ? "paraphrase failed with an unknown exception"
                 : "prompt proofreading failed with an unknown exception");
  std::string transform_id;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    transform_id = id_prefix + std::to_string(++transform_seq_);
  }
  RpcEventSink sink = on_event;
  reap_finished_transform_threads();
  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  auto finished = std::make_shared<std::atomic<bool>>(false);
  std::thread worker([this, kind, transform_id, id_field, result_field,
                      done_event, failed_event, default_error, unknown_error,
                      text, target_language, options, sink = std::move(sink),
                      cancelled, finished]() mutable {
    struct FinishedGuard {
      std::shared_ptr<std::atomic<bool>> flag;
      ~FinishedGuard() {
        if (flag) flag->store(true);
      }
    } finished_guard{finished};
    std::string worker_error;
    std::string result;
    try {
      result = transform_text_impl(kind, text, target_language, options,
                                   cancelled.get(), &worker_error);
    } catch (const std::exception& exception) {
      worker_error = exception.what();
    } catch (...) {
      worker_error = unknown_error;
    }
    if (!sink || cancelled->load()) {
      return;
    }
    if (result.empty()) {
      nlohmann::json payload = nlohmann::json::object();
      payload[id_field] = transform_id;
      payload["error"] =
          worker_error.empty() ? default_error : worker_error;
      if (kind == TextTransformKind::Translate ||
          kind == TextTransformKind::Paraphrase) {
        payload["targetLanguage"] = target_language;
      }
      sink(failed_event, std::move(payload));
    } else {
      nlohmann::json payload = nlohmann::json::object();
      payload[id_field] = transform_id;
      payload[result_field] = result;
      payload["text"] = result;
      if (kind == TextTransformKind::Translate ||
          kind == TextTransformKind::Paraphrase) {
        payload["targetLanguage"] = target_language;
      }
      if (kind == TextTransformKind::Proofread) {
        payload["corrected"] = result;
      }
      sink(done_event, std::move(payload));
    }
  });
  {
    std::lock_guard<std::mutex> guard(transform_threads_mutex_);
    transform_threads_.push_back(
        TrackedThread{std::move(worker), finished, cancelled});
  }
  return transform_id;
}

std::string SessionAgentService::translate_text_async(
    const std::string& text, const std::string& target_language,
    const SessionTitleOptions& options, const RpcEventSink& on_event,
    std::string* error) {
  return transform_text_async(TextTransformKind::Translate, text,
                              target_language, options, on_event, error);
}

std::string SessionAgentService::paraphrase_text_async(
    const std::string& text, const std::string& target_language,
    const SessionTitleOptions& options, const RpcEventSink& on_event,
    std::string* error) {
  return transform_text_async(TextTransformKind::Paraphrase, text,
                              target_language, options, on_event, error);
}

std::string SessionAgentService::proofread_text_async(
    const std::string& text, const SessionTitleOptions& options,
    const RpcEventSink& on_event, std::string* error) {
  return transform_text_async(TextTransformKind::Proofread, text, "", options,
                              on_event, error);
}

}  // namespace kantoku::rpc
