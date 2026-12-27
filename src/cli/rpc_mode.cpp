#include "cli/rpc_mode.h"

#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

#include "core/agent/agent_config.h"
#include "core/agent/compactor.h"
#include "core/harness/harness_registry.h"
#include "core/llm/provider.h"
#include "core/mcp/mcp_config.h"
#include "core/mcp/mcp_manager.h"
#include "core/mcp/mcp_tools.h"
#include "core/plugins/plugin_host.h"
#include "core/recall/recall.h"
#include "core/rpc/rpc_dispatcher.h"
#include "core/rpc/rpc_protocol.h"
#include "core/rpc/rpc_server.h"
#include "core/tools/builtin_tools.h"
#include "core/tools/recall_tool.h"
#include "core/tools/session_tools.h"
#include "core/tools/tool_registry.h"
#include "platform/platform.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace kantoku::cli {
namespace {

namespace agent = kantoku::agent;
namespace harness = kantoku::harness;
namespace llm = kantoku::llm;
namespace mcp = kantoku::mcp;
namespace platform = kantoku::platform;
namespace rpc = kantoku::rpc;
namespace tools = kantoku::tools;

std::filesystem::path resolve_data_dir(const std::string& explicit_data_dir,
                                       const std::string& workspace_arg) {
  if (!explicit_data_dir.empty()) {
    const std::filesystem::path path =
        platform::path_from_utf8(explicit_data_dir);
    if (path.filename() == std::filesystem::path(L".kantoku")) {
      return path;
    }
    return platform::resolve_data_dir(path);
  }
  std::filesystem::path workspace = std::filesystem::current_path();
  if (!workspace_arg.empty()) {
    workspace = platform::path_from_utf8(workspace_arg);
  }
  return platform::resolve_data_dir(workspace);
}

void enable_binary_stdio() {
#ifdef _WIN32
  // Keep JSONL bytes exact: no CRLF translation on stdin/stdout.
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif
}

}  // namespace

int run_rpc_mode(const std::string& data_dir_arg,
                 const std::string& workspace_arg,
                 const std::string& model_override,
                 const std::string& session_selector, bool trust_workspace) {
  enable_binary_stdio();

  const std::filesystem::path data_dir =
      resolve_data_dir(data_dir_arg, workspace_arg);
  if (data_dir.empty()) {
    std::cerr << "unable to resolve the data directory\n";
    return 2;
  }
  std::filesystem::path workspace = std::filesystem::current_path();
  if (!workspace_arg.empty()) {
    workspace = platform::path_from_utf8(workspace_arg);
  } else if (!data_dir_arg.empty()) {
    workspace = data_dir.parent_path();
  }
  platform::ensure_directory(data_dir);

  // --- Optional agent runtime (provider + compactor + tools) --------------
  const auto loaded = agent::load_agent_config(data_dir);
  agent::AgentConfig config = loaded.ok ? loaded.config
                                        : agent::default_agent_config(data_dir);
  std::string config_error = loaded.ok ? std::string() : loaded.error;
  const bool workspace_trusted =
      trust_workspace ||
      mcp::WorkspaceTrustStore(platform::resolve_config_dir())
          .is_trusted(workspace);

  std::vector<std::string> harness_errors;
  harness::HarnessRegistry harness_registry = harness::HarnessRegistry::load(
      {data_dir, workspace, workspace_trusted}, &harness_errors);

  std::unique_ptr<platform::IHttpClient> http;
  std::shared_ptr<llm::ILlmProvider> provider;
  std::shared_ptr<llm::ILlmProvider> compaction_provider;
  std::unique_ptr<agent::HybridCompactor> compactor;
  tools::ToolRegistry tool_registry;

  if (config_error.empty()) {
    http = platform::make_http_client();
    if (http == nullptr) {
      config_error = "unable to create the HTTP client";
    }
  }
  if (config_error.empty()) {
    auto created = llm::make_provider(config.provider.provider, *http);
    if (created == nullptr) {
      config_error =
          "unable to create the LLM provider; check provider settings and "
          "the API key reference in config.json";
    } else {
      provider = std::shared_ptr<llm::ILlmProvider>(std::move(created));
      compaction_provider = provider;
      if (config.compaction.has_endpoint) {
        auto separate = llm::make_provider(config.compaction.endpoint.provider,
                                           *http);
        if (separate != nullptr) {
          compaction_provider =
              std::shared_ptr<llm::ILlmProvider>(std::move(separate));
        }
      }
    }
  }

  if (provider != nullptr) {
    std::string compaction_model = config.roles.model_for(agent::Role::Compaction);
    if (compaction_model.empty()) {
      compaction_model = config.provider.model;
    }
    std::shared_ptr<agent::ILlmSummarizer> summarizer;
    if (config.compaction.enable_llm) {
      summarizer = std::make_shared<agent::ProviderSummarizer>(
          compaction_provider, compaction_model);
    }
    agent::HybridCompactionConfig compaction_config;
    compaction_config.keep_recent_messages =
        config.compaction.keep_recent_messages;
    compaction_config.max_summary_lines = config.compaction.max_summary_lines;
    compactor = std::make_unique<agent::HybridCompactor>(compaction_config,
                                                        summarizer);

    tools::BuiltinToolOptions tool_options;
    tool_options.read_max_lines = config.tools.read_max_lines;
    tool_options.skills_dir = config.tools.skills_dir;
    if (tool_options.skills_dir.empty()) {
      tool_options.skills_dir = data_dir / "skills";
    }
    tools::register_builtin_tools(tool_registry, tool_options);
  }

  // --- MCP manager (config load only; servers connect when enabled) -------
  mcp::McpManagerOptions mcp_options;
  mcp_options.user_config_dir = platform::resolve_config_dir();
  mcp_options.workspace = workspace;
  mcp_options.data_dir = data_dir;
  // Only --trust-workspace forces trust; otherwise McpManager reads the
  // WorkspaceTrustStore dynamically so trust toggles apply immediately.
  mcp_options.workspace_trusted = trust_workspace;
  mcp::McpManager mcp_manager(mcp_options);
  mcp::register_mcp_tools(tool_registry, mcp_manager);

  // The log index is built on first search, not here, so startup stays fast.
  auto recall = std::make_shared<recall::RecallService>(data_dir);
  tools::register_memory_tool(tool_registry, recall);

  // --- Dispatcher ---------------------------------------------------------
  rpc::RpcDispatcherOptions options;
  options.workspace = workspace;
  options.data_dir = data_dir;
  options.session_id = session_selector;
  options.model = model_override;
  if (options.model.empty() && provider != nullptr) {
    // --model wins over the configured supervisor model.
    options.model = config.roles.model_for(agent::Role::Supervisor);
    if (options.model.empty()) {
      options.model = config.provider.model;
    }
  }
  options.mcp = &mcp_manager;
  options.recall = recall.get();
  options.workspace_trusted = workspace_trusted;
  options.harness_registry = harness_registry;
  rpc::RpcDispatcher dispatcher(options);
  std::unique_ptr<rpc::SessionAgentService> agent_service;

  if (provider != nullptr) {
    std::filesystem::path skills_dir = config.tools.skills_dir;
    if (skills_dir.empty()) {
      skills_dir = data_dir / "skills";
    }
    const auto skills = tools::scan_skills(skills_dir);
    tools::SessionToolDeps session_tool_deps;
    session_tool_deps.handle = [&dispatcher](const std::string& action,
                                             const nlohmann::json& params) {
      return dispatcher.session_action(action, params);
    };
    tools::register_session_tools(tool_registry,
                                  std::move(session_tool_deps));
    plugins::PluginHostOptions plugin_options;
    plugin_options.config_dir = platform::resolve_config_dir();
    plugin_options.data_dir = data_dir;
    plugin_options.workspace = workspace;
    plugin_options.workspace_trusted = workspace_trusted;
    plugin_options.http = http.get();
    auto plugin_host =
        std::make_unique<plugins::PluginHost>(std::move(plugin_options));
    plugin_host->register_tools(tool_registry);
    for (const auto& warning : plugin_host->warnings()) {
      std::cerr << "plugin warning: " << warning << "\n";
    }
    rpc::SessionAgentServiceOptions agent_options;
    agent_options.data_dir = data_dir;
    agent_options.workspace = workspace;
    agent_options.http = http.get();
    agent_options.provider = provider;
    agent_options.config = config;
    agent_options.tools = tool_registry;
    agent_options.harness_registry = harness_registry;
    agent_options.skill_index_lines = tools::skill_index_lines(skills);
    agent_options.compactor = compactor.get();
    agent_options.system_prefix = agent::build_static_system_prefix(
        platform::path_to_utf8(workspace), tools::skill_index_lines(skills));
    agent_service = std::make_unique<rpc::SessionAgentService>(
        std::move(agent_options));
    dispatcher.set_agent_service(agent_service.get());
  }

  // --- JSONL server -------------------------------------------------------
  rpc::RpcLineServer server(dispatcher, std::cin, std::cout);
  dispatcher.emit_event(
      "server.ready",
      {{"protocolVersion", std::string(rpc::kProtocolVersion)},
       {"workspace", platform::path_to_utf8(workspace)},
       {"dataDir", platform::path_to_utf8(data_dir)},
       {"sessionId", dispatcher.default_session_id()},
       {"agentConfigured", provider != nullptr},
       {"mcpServers", mcp_manager.servers().size()}});
  if (!config_error.empty()) {
    dispatcher.emit_event("server.warning",
                          {{"message", config_error},
                           {"agentConfigured", provider != nullptr}});
  }
  const int exit_code = server.run();
  dispatcher.set_agent_service(nullptr);
  return exit_code;
}

}  // namespace kantoku::cli
