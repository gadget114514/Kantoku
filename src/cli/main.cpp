#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include "core/agent/agent_config.h"
#include "core/agent/agent_loop.h"
#include "core/agent/compactor.h"
#include "core/agent/context_assembler.h"
#include "core/exec/process.h"
#include "core/exec/projection.h"
#include "core/exec/text.h"
#include "core/llm/provider.h"
#include "core/mcp/mcp_config.h"
#include "core/plugins/plugin_host.h"
#include "core/project/graph.h"
#include "core/project/ports.h"
#include "core/project/project.h"
#include "core/recall/recall.h"
#include "core/secrets/key_store.h"
#include "core/session/session.h"
#include "core/session/session_store.h"
#include "core/supervisor/boundary_guard.h"
#include "core/supervisor/runtime.h"
#include "core/supervisor/session_manager.h"
#include "core/supervisor/supervisor_llm.h"
#include "core/supervisor/supervisor_loop.h"
#include "core/task/task.h"
#include "core/tools/builtin_tools.h"
#include "core/tools/supervisor_tools.h"
#include "core/tools/tool_registry.h"
#include "cli/mcp_mode.h"
#include "cli/rpc_mode.h"
#include "platform/platform.h"
#include "tui/tui.h"

#ifndef KANTOKU_VERSION
#define KANTOKU_VERSION "0.0.0"
#endif

namespace {

using kantoku::agent::AgentConfig;
using kantoku::agent::AgentEvent;
using kantoku::agent::AgentEventType;
using kantoku::agent::AgentLoop;
using kantoku::agent::AgentRunOptions;
using kantoku::agent::AgentRunResult;
using kantoku::agent::AgentStatus;
using kantoku::agent::ContextAssembler;
using kantoku::agent::HybridCompactionConfig;
using kantoku::agent::HybridCompactor;
using kantoku::agent::ProviderSummarizer;
using kantoku::agent::Role;
using kantoku::session::Session;

void print_usage() {
  std::cout
      << "Usage: kantoku-cli [options]\n"
         "\n"
         "Options:\n"
         "  -h, --help              Show this help message\n"
         "  -v, --version           Print the version and exit\n"
         "  -p, --prompt <text>     Run one agent turn with <text> and exit\n"
         "  supervise               Run the event-driven supervisor loop\n"
         "  tui                     Run the interactive terminal UI\n"
         "      --mode <mode>       Interface mode: rpc (JSONL over stdin/stdout)\n"
         "      --goal <text>       Goal for the supervise loop\n"
         "      --project <goal>    Goal-bearing Project for supervise\n"
         "      --resume [id|path]  Resume a session (latest when no id given)\n"
         "      --session <id>      Open <id> in the TUI\n"
         "      --branch <entryId>  Set the active branch entry before running\n"
         "      --provider <name>   Override provider (openai, anthropic, opencode, opencode-go)\n"
         "      --model <model>     Override the supervisor model\n"
         "      --data-dir [dir]    Use <dir>/.kantoku as the data directory\n"
         "      --dir [workspace]   Workspace root (data dir is <workspace>/.kantoku)\n"
         "      --trust-workspace   Load workspace .kantoku/mcp.json and harnesses\n"
         "      --demo              Seed the TUI with example content\n"
         "      --max-turns <n>     Maximum LLM calls for this run\n"
         "      --confirm-plan      Ask before creating planned sessions\n"
         "      --config-dir        Resolve the user config directory\n"
         "      --resolve-secret S  Resolve a secret spec (env:VAR / cred:NAME / key:PROVIDER / opencode)\n"
         "\n"
         "Hierarchy commands:\n"
         "  project list|show|create|update|pin|archive|merge\n"
         "  session list|move|connect|disconnect|pin|search <query>\n"
         "  workspace list|pin|open\n"
         "  sessions                 List sessions with status symbols\n"
         "  mcp serve                Expose Workspace commands as an MCP server (stdio)\n"
         "  mcp list                 List configured MCP servers\n"
         "  mcp enable <server>      Enable and test a configured MCP server\n"
         "  mcp register <name> ...  Register and enable an MCP server in mcp.json\n"
         "  skill list               List available on-demand skills\n"
         "  skill load <name>        Print the contents of a skill\n";
}

std::optional<std::string> take_value(const std::vector<std::string>& args,
                                      std::size_t& index) {
  if (index + 1 >= args.size()) {
    return std::nullopt;
  }
  const std::string& next = args[index + 1];
  if (next.rfind("-", 0) == 0) {
    return std::nullopt;
  }
  ++index;
  return next;
}

std::filesystem::path resolve_data_dir(const std::string& explicit_data_dir,
                                       const std::string& workspace_arg) {
  if (!explicit_data_dir.empty()) {
    const std::filesystem::path path =
        kantoku::platform::path_from_utf8(explicit_data_dir);
    if (path.filename() == std::filesystem::path(L".kantoku")) {
      return path;
    }
    return kantoku::platform::resolve_data_dir(path);
  }
  std::filesystem::path workspace = std::filesystem::current_path();
  if (!workspace_arg.empty()) {
    workspace = kantoku::platform::path_from_utf8(workspace_arg);
  }
  return kantoku::platform::resolve_data_dir(workspace);
}

// Command-line arguments reach main() in the ANSI code page on Windows, so
// non-ASCII text (for example a Japanese search query) must be converted back
// to UTF-8 before it is compared with transcript contents.
std::string argument_to_utf8(const std::string& arg) {
#ifdef _WIN32
  const int wide_size = MultiByteToWideChar(CP_ACP, 0, arg.data(),
                                            static_cast<int>(arg.size()), nullptr, 0);
  if (wide_size <= 0) {
    return arg;
  }
  std::wstring wide(static_cast<std::size_t>(wide_size), L'\0');
  MultiByteToWideChar(CP_ACP, 0, arg.data(), static_cast<int>(arg.size()),
                      wide.data(), wide_size);
  return kantoku::platform::wide_to_utf8(wide);
#else
  return arg;
#endif
}

std::optional<std::filesystem::path> find_session(
    const std::filesystem::path& data_dir, const std::string& selector) {
  if (!selector.empty()) {
    const std::filesystem::path candidate =
        kantoku::platform::path_from_utf8(selector);
    std::error_code code;
    if (std::filesystem::is_regular_file(candidate, code)) {
      return candidate;
    }
  }

  const std::filesystem::path directory = kantoku::session::sessions_directory(data_dir);
  std::error_code code;
  if (!std::filesystem::is_directory(directory, code)) {
    return std::nullopt;
  }

  std::vector<std::filesystem::path> matches;
  for (const auto& path : kantoku::session::list_session_files(directory)) {
    const std::string filename =
        kantoku::platform::path_to_utf8(path.filename());
    if (selector.empty() || filename.find(selector) != std::string::npos) {
      matches.push_back(path);
    }
  }
  if (matches.empty()) {
    return std::nullopt;
  }
  std::sort(matches.begin(), matches.end());
  return matches.back();
}

std::string title_from_prompt(const std::string& prompt) {
  std::string title = prompt;
  const std::size_t newline = title.find('\n');
  if (newline != std::string::npos) {
    title.resize(newline);
  }
  if (title.size() > 60) {
    title = kantoku::exec::truncate_utf8_head(title, 60) + "...";
  }
  if (title.empty()) {
    title = "kantoku session";
  }
  return title;
}

int run_agent(const std::string& data_dir_arg, const std::string& workspace_arg,
              const std::string& prompt, const std::string& resume,
              const std::string& branch, const std::string& model_override,
              int max_turns) {
  std::filesystem::path data_dir =
      resolve_data_dir(data_dir_arg, workspace_arg);
  std::filesystem::path workspace = std::filesystem::current_path();
  if (!workspace_arg.empty()) {
    workspace = kantoku::platform::path_from_utf8(workspace_arg);
  } else if (!data_dir_arg.empty()) {
    workspace = data_dir.parent_path();
  }
  if (data_dir.empty()) {
    std::cerr << "unable to resolve the data directory\n";
    return 2;
  }
  kantoku::platform::ensure_directory(data_dir);

  const auto loaded = kantoku::agent::load_agent_config(data_dir);
  if (!loaded.ok) {
    std::cerr << "config error: " << loaded.error << "\n";
    return 2;
  }
  AgentConfig config = loaded.config;

  auto http = kantoku::platform::make_http_client();
  if (http == nullptr) {
    std::cerr << "unable to create the HTTP client\n";
    return 2;
  }

  auto provider = kantoku::llm::make_provider(config.provider.provider, *http);
  if (provider == nullptr) {
    std::cerr << "unable to create the LLM provider; check provider settings "
                 "and the API key reference in config.json\n";
    return 2;
  }
  std::shared_ptr<kantoku::llm::ILlmProvider> provider_shared(
      std::move(provider));

  std::shared_ptr<kantoku::llm::ILlmProvider> compaction_provider =
      provider_shared;
  if (config.compaction.has_endpoint) {
    auto separate = kantoku::llm::make_provider(
        config.compaction.endpoint.provider, *http);
    if (separate != nullptr) {
      compaction_provider = std::move(separate);
    }
  }

  std::string compaction_model = config.roles.model_for(Role::Compaction);
  if (compaction_model.empty()) {
    compaction_model = config.provider.model;
  }
  auto summarizer = std::make_shared<ProviderSummarizer>(
      compaction_provider, compaction_model);

  HybridCompactionConfig compaction_config;
  compaction_config.keep_recent_messages =
      config.compaction.keep_recent_messages;
  compaction_config.max_summary_lines = config.compaction.max_summary_lines;
  auto compactor = std::make_shared<HybridCompactor>(
      compaction_config, config.compaction.enable_llm ? summarizer : nullptr);

  kantoku::tools::BuiltinToolOptions tool_options;
  tool_options.read_max_lines = config.tools.read_max_lines;
  tool_options.skills_dir = config.tools.skills_dir;
  if (tool_options.skills_dir.empty()) {
    tool_options.skills_dir = data_dir / "skills";
  }
  kantoku::tools::ToolRegistry tools;
  kantoku::tools::register_builtin_tools(tools, tool_options);

  kantoku::plugins::PluginHostOptions plugin_options;
  plugin_options.config_dir = kantoku::platform::resolve_config_dir();
  plugin_options.data_dir = data_dir;
  plugin_options.workspace = workspace;
  plugin_options.workspace_trusted =
      kantoku::mcp::WorkspaceTrustStore(plugin_options.config_dir)
          .is_trusted(workspace);
  plugin_options.http = http.get();
  kantoku::plugins::PluginHost plugin_host(std::move(plugin_options));
  plugin_host.register_tools(tools);
  tools = kantoku::plugins::without_disabled_plugins(tools, config);
  for (const auto& warning : plugin_host.warnings()) {
    std::cerr << "plugin warning: " << warning << "\n";
  }

  const auto skills = kantoku::tools::scan_skills(tool_options.skills_dir);
  const std::string prefix = kantoku::agent::build_static_system_prefix(
      kantoku::platform::path_to_utf8(workspace),
      kantoku::tools::skill_index_lines(skills));

  std::optional<Session> session;
  const bool wants_resume = !resume.empty() || !branch.empty();
  if (wants_resume) {
    const auto path = find_session(
        data_dir, resume == "-" ? std::string() : resume);
    if (!path.has_value()) {
      std::cerr << "no session found to resume\n";
      return 2;
    }
    std::string error;
    auto loaded_session = Session::load(*path, &error);
    if (!loaded_session.has_value()) {
      std::cerr << "failed to load session: " << error << "\n";
      return 2;
    }
    session = std::move(*loaded_session);
  } else {
    session = Session::create_in(data_dir, title_from_prompt(prompt),
                                 kantoku::platform::path_to_utf8(workspace));
  }

  if (!branch.empty() && !session->set_active_leaf(branch)) {
    std::cerr << "branch entry not found: " << branch << "\n";
    return 2;
  }

  AgentRunOptions options;
  options.system_prefix = prefix;
  options.model_override = model_override;
  options.max_turns = max_turns;
  options.workspace = workspace;
  options.data_dir = data_dir;

  AgentLoop loop(*session, provider_shared, std::move(tools), compactor.get(),
                 config, options);

  bool streamed = false;
  AgentRunResult result = loop.run(
      prompt, [&](const AgentEvent& event) {
        if (event.type == AgentEventType::TextDelta) {
          std::cout << event.text << std::flush;
          streamed = true;
        } else if (event.type == AgentEventType::Notice &&
                   event.name == "compaction") {
          std::cerr << "[compaction] " << event.text << "\n";
        }
      });

  if (!streamed && !result.text.empty()) {
    std::cout << result.text;
  }
  std::cout << "\n";

  if (result.status == AgentStatus::Error) {
    std::cerr << "error: " << result.error << "\n";
    return 1;
  }
  if (result.status == AgentStatus::Empty) {
    std::cerr << "error: empty prompt\n";
    return 2;
  }
  if (result.status == AgentStatus::MaxTurns) {
    std::cerr << "warning: " << result.error << "\n";
    return 0;
  }
  return 0;
}

std::string task_command(const kantoku::task::Task& item) {
  if (!item.spec.is_object()) {
    return {};
  }
  if (item.spec.contains("command") && item.spec.at("command").is_string()) {
    return item.spec.at("command").get<std::string>();
  }
  if (item.spec.contains("argv") && item.spec.at("argv").is_array()) {
    std::string command;
    for (const auto& part : item.spec.at("argv")) {
      if (!part.is_string()) {
        continue;
      }
      if (!command.empty()) {
        command.push_back(' ');
      }
      const std::string value = part.get<std::string>();
      if (value.find(' ') != std::string::npos) {
        command += "\"" + value + "\"";
      } else {
        command += value;
      }
    }
    return command;
  }
  return {};
}

kantoku::supervisor::WorkerLauncher make_worker_launcher(
    kantoku::exec::IProcessRunner& runner,
    const std::filesystem::path& workspace) {
  return [&runner, workspace](const kantoku::task::Task& item) {
    kantoku::supervisor::WorkerLaunchResult result;
    const std::string command = task_command(item);
    if (command.empty()) {
      result.ok = false;
      result.error =
          "task has no spec.command or spec.argv; update the task first";
      return result;
    }
    int timeout_ms = 600000;
    if (item.spec.contains("timeoutMs") &&
        item.spec.at("timeoutMs").is_number()) {
      timeout_ms = item.spec.at("timeoutMs").get<int>();
    }
    kantoku::exec::ProcessRequest request =
        kantoku::exec::make_shell_request(command, workspace, {}, timeout_ms);
    request.timeout_ms = timeout_ms;
    const kantoku::exec::ProcessResult process = runner.run(request);
    kantoku::exec::ProjectionOptions projection;
    projection.max_bytes = 4096;
    const kantoku::exec::ProjectedOutput projected =
        kantoku::exec::project_output(process.std_out + process.std_err,
                                      projection);
    result.summary = projected.text;
    result.exit_code = process.exit_code;
    result.ok = process.ok();
    if (!result.ok) {
      result.error = process.timed_out()
                         ? "worker timed out"
                         : ("worker exited with code " +
                            std::to_string(process.exit_code));
    }
    return result;
  };
}

int run_supervise(const std::string& data_dir_arg,
                  const std::string& workspace_arg, const std::string& goal,
                  const std::string& resume, const std::string& model_override,
                  int max_turns, bool confirm_plan) {
  if (goal.empty() && resume.empty()) {
    std::cerr << "supervise requires --goal <text> (or -p) or --resume\n";
    return 2;
  }
  std::filesystem::path data_dir =
      resolve_data_dir(data_dir_arg, workspace_arg);
  std::filesystem::path workspace = std::filesystem::current_path();
  if (!workspace_arg.empty()) {
    workspace = kantoku::platform::path_from_utf8(workspace_arg);
  } else if (!data_dir_arg.empty()) {
    workspace = data_dir.parent_path();
  }
  if (data_dir.empty()) {
    std::cerr << "unable to resolve the data directory\n";
    return 2;
  }
  kantoku::platform::ensure_directory(data_dir);

  const auto loaded = kantoku::agent::load_agent_config(data_dir);
  if (!loaded.ok) {
    std::cerr << "config error: " << loaded.error << "\n";
    return 2;
  }
  const AgentConfig config = loaded.config;

  auto http = kantoku::platform::make_http_client();
  if (http == nullptr) {
    std::cerr << "unable to create the HTTP client\n";
    return 2;
  }
  auto provider =
      kantoku::llm::make_provider(config.provider.provider, *http);
  if (provider == nullptr) {
    std::cerr << "unable to create the LLM provider; check provider settings "
                 "and the API key reference in config.json\n";
    return 2;
  }
  std::shared_ptr<kantoku::llm::ILlmProvider> provider_shared(
      std::move(provider));

  std::string model = model_override;
  if (model.empty()) {
    model = config.roles.model_for(Role::Supervisor);
  }
  if (model.empty()) {
    model = config.provider.model;
  }
  std::string design_model = config.roles.model_for(Role::Design);
  if (design_model.empty()) {
    design_model = model;
  }

  std::optional<Session> session;
  if (!resume.empty()) {
    const auto path = find_session(
        data_dir, resume == "-" ? std::string() : resume);
    if (!path.has_value()) {
      std::cerr << "no session found to resume\n";
      return 2;
    }
    std::string error;
    auto loaded_session = Session::load(*path, &error);
    if (!loaded_session.has_value()) {
      std::cerr << "failed to load session: " << error << "\n";
      return 2;
    }
    session = std::move(*loaded_session);
  } else {
    session = Session::create_in(data_dir, title_from_prompt(goal),
                                 kantoku::platform::path_to_utf8(workspace));
  }

  kantoku::task::TaskStore store(data_dir);
  std::string store_error;
  if (!store.initialize(&store_error)) {
    std::cerr << "task store error: " << store_error << "\n";
    return 2;
  }

  auto process_runner = kantoku::exec::make_process_runner();
  if (process_runner == nullptr) {
    std::cerr << "unable to create the process runner\n";
    return 2;
  }

  kantoku::supervisor::TaskWorkerRuntime runtime(
      store, make_worker_launcher(*process_runner, workspace));

  kantoku::supervisor::SessionManagerOptions session_options;
  session_options.data_dir = data_dir;
  session_options.workspace = workspace;
  kantoku::supervisor::SessionManager sessions(session_options);
  sessions.attach_root(*session, "supervisor root");

  kantoku::recall::RecallService recall(data_dir);
  recall.refresh();

  kantoku::tools::ToolRegistry tools;
  kantoku::tools::BuiltinToolOptions builtin_options;
  builtin_options.read_max_lines = config.tools.read_max_lines;
  builtin_options.skills_dir = config.tools.skills_dir;
  if (builtin_options.skills_dir.empty()) {
    builtin_options.skills_dir = data_dir / "skills";
  }
  kantoku::tools::register_builtin_tools(tools, builtin_options);

  kantoku::tools::SupervisorToolDeps tool_deps;
  tool_deps.runtime = &runtime;
  tool_deps.sessions = &sessions;
  tool_deps.recall = &recall;
  tool_deps.process_runner = process_runner.get();
  tool_deps.workspace = workspace;
  tool_deps.data_dir = data_dir;
  kantoku::tools::register_supervisor_tools(tools, tool_deps);

  kantoku::plugins::PluginHostOptions plugin_options;
  plugin_options.config_dir = kantoku::platform::resolve_config_dir();
  plugin_options.data_dir = data_dir;
  plugin_options.workspace = workspace;
  plugin_options.workspace_trusted =
      kantoku::mcp::WorkspaceTrustStore(plugin_options.config_dir)
          .is_trusted(workspace);
  plugin_options.http = http.get();
  kantoku::plugins::PluginHost plugin_host(std::move(plugin_options));
  plugin_host.register_tools(tools);
  tools = kantoku::plugins::without_disabled_plugins(tools, config);
  for (const auto& warning : plugin_host.warnings()) {
    std::cerr << "plugin warning: " << warning << "\n";
  }

  kantoku::supervisor::ProviderSupervisorLlm supervisor_llm(provider_shared,
                                                           model);
  kantoku::supervisor::ProviderSupervisorLlm design_llm(provider_shared,
                                                       design_model);
  kantoku::supervisor::SupervisorConcurrency concurrency;
  kantoku::supervisor::SupervisorLoopDeps loop_deps;
  loop_deps.llm = &supervisor_llm;
  loop_deps.design_llm = &design_llm;
  loop_deps.runtime = &runtime;
  loop_deps.events = &runtime;
  loop_deps.tools = &tools;
  loop_deps.sessions = &sessions;
  loop_deps.concurrency = &concurrency;

  kantoku::supervisor::SupervisorLoopOptions loop_options;
  loop_options.goal =
      goal.empty() ? "Continue supervising the current tasks." : goal;
  loop_options.model = model;
  loop_options.workspace = workspace;
  loop_options.data_dir = data_dir;
  loop_options.current_session_id = session->header().id;

  kantoku::supervisor::SupervisorLimits limits;
  if (max_turns > 0) {
    limits.max_turns = max_turns;
  }

  kantoku::supervisor::SupervisorLoop loop(loop_deps, loop_options, limits);
  if (confirm_plan) {
    loop.policy().set_action(
        "session_manage", "plan",
        kantoku::supervisor::PolicyDecision::Confirm,
        "the Session Plan must be reviewed before creating sessions");
  }
  const kantoku::supervisor::SupervisorLoopResult result = loop.run();

  for (const auto& event : result.events) {
    std::cout << "[" << kantoku::supervisor::event_kind_name(event.kind)
              << "] " << event.id << " " << event.detail << "\n";
  }
  if (!result.final_text.empty()) {
    std::cout << result.final_text << "\n";
  }
  std::cout << "supervise: " << kantoku::supervisor::stop_reason_name(
                                   result.reason)
            << " (turns=" << result.turns << ", waits=" << result.waits
            << ")\n";
  if (!result.error.empty()) {
    std::cerr << "error: " << result.error << "\n";
  }
  return result.reason == kantoku::supervisor::SupervisorStopReason::Final ? 0
                                                                          : 1;
}

bool is_hierarchy_command(const std::string& arg) {
  return arg == "project" || arg == "session" || arg == "workspace" ||
         arg == "sessions";
}

int run_hierarchy_command(const std::vector<std::string>& args) {
  using kantoku::project::GraphEdge;
  using kantoku::project::Project;
  using kantoku::project::ProjectStore;
  using kantoku::project::SessionNode;
  using kantoku::project::WorkspaceEntry;
  using kantoku::project::WorkspaceGraph;
  using kantoku::project::WorkspaceRegistry;
  using kantoku::session::Session;

  std::size_t command_index = 0;
  while (command_index < args.size() &&
         !is_hierarchy_command(args[command_index])) {
    ++command_index;
  }
  if (command_index >= args.size()) {
    return 2;
  }
  const std::string command = args[command_index];

  std::vector<std::string> positionals;
  std::map<std::string, std::string> flags;
  std::set<std::string> switches;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (i == command_index) {
      continue;
    }
    const std::string& arg = args[i];
    if (arg == "--off" || arg == "--root" || arg == "--unparent" || arg == "--force") {
      switches.insert(arg);
      continue;
    }
    if (arg.rfind("--", 0) == 0) {
      if (i + 1 < args.size() && args[i + 1].rfind("--", 0) != 0) {
        flags[arg] = args[++i];
      } else {
        flags[arg] = "";
      }
      continue;
    }
    if (i > command_index) {
      positionals.push_back(arg);
    }
  }

  const std::string workspace_arg = flags.count("--dir") ? flags["--dir"] : "";
  const std::string data_dir_arg =
      flags.count("--data-dir") ? flags["--data-dir"] : "";
  const std::filesystem::path data_dir =
      resolve_data_dir(data_dir_arg, workspace_arg);
  std::filesystem::path workspace = std::filesystem::current_path();
  if (!workspace_arg.empty()) {
    workspace = kantoku::platform::path_from_utf8(workspace_arg);
  }

  const auto next_pin_order = [](const auto& items) {
    int order = 0;
    for (const auto& item : items) {
      if (item.pinned) {
        order = std::max(order, item.pinOrder + 1);
      }
    }
    return order;
  };
  const auto flag_int = [&](const char* name, int fallback) {
    if (!flags.count(name) || flags.at(name).empty()) {
      return fallback;
    }
    try {
      return std::stoi(flags.at(name));
    } catch (const std::exception&) {
      return fallback;
    }
  };

  if (command == "project") {
    ProjectStore store(data_dir);
    std::string error;
    store.initialize(&error);
    const std::string sub = positionals.empty() ? "list" : positionals[0];
    if (sub == "list") {
      for (const auto& item : store.ordered(&error)) {
        std::cout << (item.pinned ? "* " : "  ") << item.id << "  "
                  << item.title;
        if (!item.goal.empty()) {
          std::cout << "  goal: " << item.goal;
        }
        std::cout << "  [" << item.status << "]\n";
      }
      return 0;
    }
    if (sub == "show" || sub == "get") {
      if (positionals.size() < 2) {
        std::cerr << "project show requires an id\n";
        return 2;
      }
      const auto found = store.get(positionals[1], &error);
      if (!found.has_value()) {
        std::cerr << error << "\n";
        return 1;
      }
      std::cout << found->to_json().dump(2) << "\n";
      return 0;
    }
    if (sub == "create") {
      std::string title = positionals.size() > 1 ? positionals[1] : "";
      if (title.empty() && flags.count("--title")) {
        title = flags["--title"];
      }
      if (title.empty()) {
        std::cerr << "project create requires a title\n";
        return 2;
      }
      const auto created = store.create(
          title, flags.count("--goal") ? flags["--goal"] : "", &error);
      if (!created.has_value()) {
        std::cerr << error << "\n";
        return 1;
      }
      std::cout << created->id << "\n";
      return 0;
    }
    if (sub == "update") {
      if (positionals.size() < 2) {
        std::cerr << "project update requires an id\n";
        return 2;
      }
      nlohmann::json fields = nlohmann::json::object();
      for (const char* key : {"--title", "--goal", "--status"}) {
        if (flags.count(key)) {
          fields[std::string(key).substr(2)] = flags[key];
        }
      }
      if (!store.update(positionals[1], fields, &error)) {
        std::cerr << error << "\n";
        return 1;
      }
      return 0;
    }
    if (sub == "pin") {
      if (positionals.size() < 2) {
        std::cerr << "project pin requires an id\n";
        return 2;
      }
      const bool off = switches.count("--off") > 0;
      int order = flag_int("--order", -1);
      if (!off && order < 0) {
        order = next_pin_order(store.list(&error));
      }
      if (!store.set_pin(positionals[1], !off, order, &error)) {
        std::cerr << error << "\n";
        return 1;
      }
      return 0;
    }
    if (sub == "archive") {
      if (positionals.size() < 2) {
        std::cerr << "project archive requires an id\n";
        return 2;
      }
      if (!store.archive(positionals[1], &error)) {
        std::cerr << error << "\n";
        return 1;
      }
      return 0;
    }
    if (sub == "merge") {
      if (positionals.size() < 2 || !flags.count("--into")) {
        std::cerr << "project merge <source> --into <target>\n";
        return 2;
      }
      if (!store.merge(positionals[1], flags["--into"], &error)) {
        std::cerr << error << "\n";
        return 1;
      }
      WorkspaceGraph graph(data_dir, workspace);
      std::string graph_error;
      if (graph.load(&graph_error)) {
        for (const auto& root : graph.in_project(positionals[1])) {
          graph.set_project(root, flags["--into"]);
        }
        graph.save(&graph_error);
      }
      return 0;
    }
    std::cerr << "unknown project command: " << sub << "\n";
    return 2;
  }

  if (command == "workspace") {
    const std::filesystem::path config_dir =
        kantoku::platform::resolve_config_dir();
    const std::filesystem::path file =
        (config_dir.empty() ? std::filesystem::current_path() : config_dir) /
        "workspaces.json";
    WorkspaceRegistry registry(file);
    std::string error;
    registry.load(&error);
    const std::string sub = positionals.empty() ? "list" : positionals[0];
    if (sub == "list") {
      for (const auto& item : registry.ordered()) {
        std::cout << (item.pinned ? "* " : "  ") << item.path;
        if (!item.lastOpenedAt.empty()) {
          std::cout << "  (last opened " << item.lastOpenedAt << ")";
        }
        std::cout << "\n";
      }
      return 0;
    }
    if (sub == "pin") {
      std::string target = positionals.size() > 1
                               ? positionals[1]
                               : (flags.count("--path") ? flags["--path"]
                                                        : workspace.string());
      const bool off = switches.count("--off") > 0;
      int order = flag_int("--order", -1);
      if (!off && order < 0) {
        order = next_pin_order(registry.entries());
      }
      registry.set_pin(target, !off, order);
      registry.save(&error);
      return 0;
    }
    if (sub == "open") {
      const std::string target =
          positionals.size() > 1 ? positionals[1] : workspace.string();
      registry.record_open(target);
      registry.save(&error);
      return 0;
    }
    std::cerr << "unknown workspace command: " << sub << "\n";
    return 2;
  }

  WorkspaceGraph graph(data_dir, workspace);
  std::string graph_error;
  if (!graph.load(&graph_error)) {
    std::cerr << graph_error << "\n";
    return 1;
  }

  if (command == "sessions") {
    for (const auto& [id, node] : graph.nodes()) {
      std::cout << (graph.status_symbol(id).empty() ? " " : graph.status_symbol(id))
                << " " << id << "  " << node.purpose << "  ["
                << graph.status_label(id) << "]";
      const std::string project_id = graph.project_of(id);
      if (!project_id.empty()) {
        std::cout << "  project=" << project_id;
      }
      if (!node.parentSessionId.empty()) {
        std::cout << "  parent=" << node.parentSessionId;
      }
      std::cout << "\n";
    }
    return 0;
  }

  // command == "session"
  const std::string sub = positionals.empty() ? "list" : positionals[0];

  if (sub == "search") {
    if (positionals.size() < 2) {
      std::cerr << "session search <query> [--limit N] [--session <sessionId>]\n";
      return 2;
    }
    const auto lower = [](std::string text) {
      std::transform(text.begin(), text.end(), text.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      return text;
    };
    const std::string needle = lower(argument_to_utf8(positionals[1]));
    const int limit = flag_int("--limit", 20);
    const std::string only_session =
        flags.count("--session") ? flags["--session"] : std::string();

    const auto sessions_dir = kantoku::session::sessions_directory(data_dir);
    std::vector<std::filesystem::path> files =
        kantoku::session::list_session_files(sessions_dir);
    std::sort(files.begin(), files.end());

    int hits = 0;
    for (const auto& file : files) {
      if (hits >= limit) {
        break;
      }
      const std::string stem = file.stem().string();
      const auto marker = stem.find("sess_");
      const std::string session_id =
          marker == std::string::npos ? stem : stem.substr(marker);
      if (!only_session.empty() && session_id != only_session) {
        continue;
      }
      // Sessions live in sessions.db now; read each as JSONL text from the store.
      std::istringstream in(kantoku::session::store_jsonl_text(file));
      std::string line;
      std::size_t line_no = 0;
      while (hits < limit && std::getline(in, line)) {
        ++line_no;
        if (lower(line).find(needle) == std::string::npos) {
          continue;
        }
        const auto parsed = nlohmann::json::parse(line, nullptr, false);
        if (parsed.is_discarded()) {
          continue;
        }
        std::string body = line;
        for (const char* key : {"content", "message"}) {
          if (parsed.contains(key)) {
            body = parsed.at(key).is_string() ? parsed.at(key).get<std::string>()
                                              : parsed.at(key).dump();
            break;
          }
        }
        constexpr std::size_t kMaxSnippet = 200;
        if (body.size() > kMaxSnippet) {
          std::size_t cut = kMaxSnippet;
          // Do not split a UTF-8 sequence.
          while (cut > 0 && (static_cast<unsigned char>(body[cut]) & 0xC0) == 0x80) {
            --cut;
          }
          body = body.substr(0, cut) + "...";
        }
        std::replace(body.begin(), body.end(), '\n', ' ');
        std::cout << session_id << "  line " << line_no << "  ["
                  << parsed.value("type", std::string("?")) << "]  " << body
                  << "\n";
        ++hits;
      }
    }
    if (hits == 0) {
      std::cout << "no matches\n";
    }
    return 0;
  }

  const auto notify = [&](const std::string& parent_id,
                          const std::string& text) {
    if (parent_id.empty()) {
      return;
    }
    const auto path = find_session(data_dir, parent_id);
    if (!path.has_value()) {
      return;
    }
    std::string error;
    auto parent = Session::load(*path, &error);
    if (!parent.has_value()) {
      return;
    }
    parent->append_session_input(text, positionals.size() > 1
                                            ? positionals[1]
                                            : std::string(),
                                  "in.children");
    parent->save(&error);
    graph.wake(parent_id);
  };

  if (sub == "list") {
    for (const auto& [id, node] : graph.nodes()) {
      (void)node;
      std::cout << (graph.status_symbol(id).empty() ? " " : graph.status_symbol(id))
                << " " << id << "  [" << graph.status_label(id) << "]\n";
    }
    return 0;
  }

  if (sub == "move") {
    if (positionals.size() < 2) {
      std::cerr << "session move <sessionId> [--project <id> | --parent <id> | "
                   "--root | --unparent]\n";
      return 2;
    }
    const std::string id = positionals[1];
    SessionNode* node = graph.find(id);
    if (node == nullptr) {
      std::cerr << "session not found in graph: " << id << "\n";
      return 1;
    }
    const std::string old_parent = node->parentSessionId;
    const std::string old_project = graph.project_of(id);
    std::string new_project = old_project;
    if (flags.count("--project")) {
      new_project = flags["--project"];
      if (!graph.set_parent(id, "", &graph_error) ||
          !graph.set_project(id, new_project, &graph_error)) {
        std::cerr << graph_error << "\n";
        return 1;
      }
    } else if (flags.count("--parent")) {
      if (!graph.set_parent(id, flags["--parent"], &graph_error)) {
        std::cerr << graph_error << "\n";
        return 1;
      }
      new_project = graph.project_of(id);
    } else if (switches.count("--unparent")) {
      // Detach from the parent but stay in the project it inherited.
      if (!graph.set_parent(id, "", &graph_error) ||
          !graph.set_project(id, old_project, &graph_error)) {
        std::cerr << graph_error << "\n";
        return 1;
      }
    } else if (switches.count("--root")) {
      new_project.clear();
      if (!graph.set_parent(id, "", &graph_error) ||
          !graph.set_project(id, "", &graph_error)) {
        std::cerr << graph_error << "\n";
        return 1;
      }
    } else {
      std::cerr << "specify --project, --parent, --root or --unparent\n";
      return 2;
    }

    const auto path = find_session(data_dir, id);
    if (path.has_value()) {
      std::string error;
      auto loaded = Session::load(*path, &error);
      if (loaded.has_value()) {
        if (old_project != new_project) {
          loaded->append_project_move(old_project, new_project, "user");
        }
        const std::string new_parent = graph.find(id)->parentSessionId;
        if (old_parent != new_parent) {
          loaded->append_parent_change(old_parent, new_parent, "user");
        }
        loaded->header().projectId = new_parent.empty() ? new_project : "";
        loaded->header().parentSessionId = new_parent;
        loaded->save(&error);
      }
    }
    if (old_parent != graph.find(id)->parentSessionId) {
      notify(old_parent, "[CHILD LEFT] " + id + " was moved out of your subtree.");
      notify(graph.find(id)->parentSessionId,
             "[CATCH-UP] " + id + " was moved under you.");
    }
    if (!graph.save(&graph_error)) {
      std::cerr << graph_error << "\n";
      return 1;
    }
    std::cout << id << " -> project=" << new_project
              << " parent=" << graph.find(id)->parentSessionId << "\n";
    return 0;
  }

  if (sub == "connect" || sub == "disconnect") {
    if (positionals.size() < 3) {
      std::cerr << "session " << sub
                << " <fromSession> <toSession> [--from-port p] [--to-port p] "
                   "[--when w]\n";
      return 2;
    }
    if (sub == "disconnect") {
      if (!graph.disconnect(positionals[1],
                            flags.count("--from-port") ? flags["--from-port"]
                                                       : "",
                            positionals[2],
                            flags.count("--to-port") ? flags["--to-port"]
                                                     : "")) {
        std::cerr << "no matching connection\n";
        return 1;
      }
    } else {
      GraphEdge edge;
      edge.fromSession = positionals[1];
      edge.toSession = positionals[2];
      edge.fromPort = flags.count("--from-port") ? flags["--from-port"] : "";
      edge.toPort = flags.count("--to-port") ? flags["--to-port"] : "";
      edge.when = flags.count("--when") ? flags["--when"] : "every_publish";
      std::string warning;
      if (!graph.connect(edge, &graph_error, &warning)) {
        std::cerr << graph_error << "\n";
        return 1;
      }
      if (!warning.empty()) {
        std::cerr << "warning: " << warning << "\n";
      }
    }
    if (!graph.save(&graph_error)) {
      std::cerr << graph_error << "\n";
      return 1;
    }
    std::cout << "edges=" << graph.edges().size() << "\n";
    return 0;
  }

  if (sub == "pin") {
    if (positionals.size() < 2) {
      std::cerr << "session pin <sessionId> [--off] [--order n]\n";
      return 2;
    }
    SessionNode* node = graph.find(positionals[1]);
    if (node == nullptr) {
      std::cerr << "session not found in graph: " << positionals[1] << "\n";
      return 1;
    }
    const bool off = switches.count("--off") > 0;
    node->pinned = !off;
    if (!off) {
      int order = flag_int("--order", -1);
      if (order < 0) {
        int max_order = 0;
        for (const auto& [id, item] : graph.nodes()) {
          (void)id;
          if (item.pinned) {
            max_order = std::max(max_order, item.pinOrder + 1);
          }
        }
        order = max_order;
      }
      node->pinOrder = order;
    } else {
      node->pinOrder = 0;
    }
    graph.save(&graph_error);
    return 0;
  }

  std::cerr << "unknown session command: " << sub << "\n";
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);

#ifdef KANTOKU_CLI_DEFAULT_TUI
  // `ktk` is a short launcher for the TUI: `ktk [options]` == `kantoku-cli tui [options]`.
  if (args.empty() || args[0] != "tui") {
    args.insert(args.begin(), "tui");
  }
#endif

  if (!args.empty() && is_hierarchy_command(args[0])) {
    return run_hierarchy_command(args);
  }
  if (args.size() >= 3 &&
      (args[0] == "--data-dir" || args[0] == "--dir") &&
      is_hierarchy_command(args[2])) {
    return run_hierarchy_command(args);
  }
  if (!args.empty() && args[0] == "skill") {
    const std::string sub = args.size() > 1 ? args[1] : "list";
    const std::filesystem::path data_dir = resolve_data_dir("", "");
    const std::filesystem::path skills_dir = data_dir / "skills";
    if (sub == "list") {
      const auto entries = kantoku::tools::scan_skills(skills_dir);
      if (entries.empty()) {
        std::cout << "(no skills found)\n";
      } else {
        std::cout << kantoku::tools::format_skill_index(entries);
      }
      return 0;
    }
    if (sub == "load" && args.size() > 2) {
      kantoku::tools::BuiltinToolOptions opts;
      opts.skills_dir = skills_dir;
      kantoku::tools::ToolContext ctx;
      ctx.data_dir = data_dir;
      const auto res = kantoku::tools::skill_load_tool(
          nlohmann::json{{"name", args[2]}}, ctx, opts);
      if (!res.ok) {
        std::cerr << res.content << "\n";
        return 1;
      }
      std::cout << res.content << "\n";
      return 0;
    }
    std::cerr << "Usage: kantoku-cli skill <list|load <name>>\n";
    return 2;
  }
  if (!args.empty() && args[0] == "mcp") {
    return kantoku::cli::run_mcp_command(args);
  }
  if (args.size() >= 3 &&
      (args[0] == "--data-dir" || args[0] == "--dir") &&
      args[2] == "mcp") {
    return kantoku::cli::run_mcp_command(args);
  }

  std::string data_dir_arg;
  std::string workspace_arg;
  std::string prompt;
  std::string resume;
  std::string branch;
  std::string model;
  std::string session_selector;
  int max_turns = 0;
  bool have_prompt = false;
  bool have_resume = false;
  bool supervise_mode = false;
  bool tui_mode = false;
  bool demo_mode = false;
  bool confirm_plan = false;
  bool trust_workspace = false;
  std::string mode;

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string& arg = args[i];

    if (arg == "--mode") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--mode requires a value (rpc)\n";
        return 2;
      }
      mode = *value;
      continue;
    }

    if (arg == "supervise") {
      supervise_mode = true;
      continue;
    }

    if (arg == "tui") {
      tui_mode = true;
      continue;
    }

    if (arg == "--demo") {
      demo_mode = true;
      continue;
    }

    if (arg == "--trust-workspace") {
      trust_workspace = true;
      continue;
    }

    if (arg == "--session") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--session requires a session id\n";
        return 2;
      }
      session_selector = *value;
      continue;
    }

    if (arg == "--confirm-plan") {
      confirm_plan = true;
      continue;
    }

    if (arg == "-v" || arg == "--version" || arg == "version") {
      std::cout << "kantoku-cli " << KANTOKU_VERSION << "\n";
      return 0;
    }

    if (arg == "-h" || arg == "--help" || arg == "help") {
      print_usage();
      return 0;
    }

    if (arg == "--config-dir") {
      const auto config = kantoku::platform::resolve_config_dir();
      if (config.empty()) {
        std::cerr << "unable to resolve config directory\n";
        return 2;
      }
      std::cout << kantoku::platform::path_to_utf8(config) << "\n";
      return 0;
    }

    if (arg == "--resolve-secret") {
      if (i + 1 >= args.size()) {
        std::cerr << "--resolve-secret requires a spec\n";
        return 2;
      }
      const auto resolved =
          kantoku::secrets::resolve_secret_spec(args[++i]);
      if (resolved.has_value()) {
        std::cout << "resolved\n";
        return 0;
      }
      std::cout << "unresolved\n";
      return 1;
    }

    if (arg == "-p" || arg == "--prompt" || arg == "--goal") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << arg << " requires a prompt\n";
        return 2;
      }
      prompt = *value;
      have_prompt = true;
      continue;
    }

    if (arg == "--project") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--project requires a goal\n";
        return 2;
      }
      if (prompt.empty()) {
        prompt = *value;
        have_prompt = true;
      }
      continue;
    }

    if (arg == "--resume") {
      have_resume = true;
      const auto value = take_value(args, i);
      resume = value.value_or("-");
      continue;
    }

    if (arg == "--branch") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--branch requires an entry id\n";
        return 2;
      }
      branch = *value;
      continue;
    }

    if (arg == "--provider") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--provider requires a provider name\n";
        return 2;
      }
#ifdef _WIN32
      _putenv_s("KANTOKU_PROVIDER", value->c_str());
#else
      setenv("KANTOKU_PROVIDER", value->c_str(), 1);
#endif
      continue;
    }

    if (arg == "--model") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--model requires a model name\n";
        return 2;
      }
      model = *value;
      continue;
    }

    if (arg == "--max-turns") {
      const auto value = take_value(args, i);
      if (!value.has_value()) {
        std::cerr << "--max-turns requires a number\n";
        return 2;
      }
      try {
        max_turns = std::stoi(*value);
      } catch (const std::exception&) {
        std::cerr << "--max-turns requires a number\n";
        return 2;
      }
      continue;
    }

    if (arg == "--data-dir") {
      const auto value = take_value(args, i);
      data_dir_arg = value.value_or("");
      continue;
    }

    if (arg == "--dir") {
      const auto value = take_value(args, i);
      workspace_arg = value.value_or("");
      continue;
    }
  }

  if (!mode.empty()) {
    if (mode == "rpc") {
      return kantoku::cli::run_rpc_mode(data_dir_arg, workspace_arg, model,
                                       session_selector, trust_workspace);
    }
    std::cerr << "unknown mode: " << mode << " (supported: rpc)\n";
    return 2;
  }

  if (tui_mode) {
    std::filesystem::path workspace = std::filesystem::current_path();
    if (!workspace_arg.empty()) {
      workspace = kantoku::platform::path_from_utf8(workspace_arg);
    } else if (!data_dir_arg.empty()) {
      workspace = kantoku::platform::path_from_utf8(data_dir_arg).parent_path();
    }
    const auto data_dir = resolve_data_dir(data_dir_arg, workspace_arg);
    if (data_dir.empty()) {
      std::cerr << "unable to resolve data directory\n";
      return 2;
    }
    kantoku::tui::TuiLaunchOptions options;
    options.workspace = workspace;
    options.data_dir = data_dir;
    options.session = session_selector;
    options.model = model;
    options.demo = demo_mode;
    return kantoku::tui::run_tui_command(options);
  }

  if (supervise_mode) {
    return run_supervise(data_dir_arg, workspace_arg, prompt, resume, model,
                         max_turns, confirm_plan);
  }

  if (have_prompt || have_resume) {
    return run_agent(data_dir_arg, workspace_arg, prompt, resume, branch, model,
                     max_turns);
  }

  if (!data_dir_arg.empty() || !workspace_arg.empty()) {
    const auto data_dir = resolve_data_dir(data_dir_arg, workspace_arg);
    if (data_dir.empty()) {
      std::cerr << "unable to resolve data directory\n";
      return 2;
    }
    std::cout << kantoku::platform::path_to_utf8(data_dir) << "\n";
    return 0;
  }

  print_usage();
  return 0;
}
