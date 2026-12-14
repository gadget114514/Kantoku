#include "cli/mcp_mode.h"

#include <filesystem>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "core/agent/agent_config.h"
#include "core/mcp/mcp_manager.h"
#include "core/mcp/mcp_server.h"
#include "core/rpc/rpc_dispatcher.h"
#include "platform/platform.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace kantoku::cli {
namespace {

namespace mcp = kantoku::mcp;
namespace platform = kantoku::platform;
namespace rpc = kantoku::rpc;
namespace agent = kantoku::agent;

bool workspace_trusted_for(const std::filesystem::path& data_dir) {
  const auto loaded = agent::load_agent_config(data_dir);
  return loaded.ok && loaded.config.trust_workspace;
}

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

int run_mcp_serve(const std::string& data_dir_arg,
                  const std::string& workspace_arg,
                  const std::string& model_override,
                  const std::string& session_selector) {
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

  rpc::RpcDispatcherOptions options;
  options.workspace = workspace;
  options.data_dir = data_dir;
  options.session_id = session_selector;
  options.model = model_override;
  rpc::RpcDispatcher dispatcher(options);

  mcp::McpServerOptions server_options;
  server_options.instructions =
      "Kantoku Workspace server. Use the read tools to inspect Projects and "
      "Sessions, session_send to write in.instructions, and approval_decide "
      "when a write tool returns approval_required.";
  mcp::McpServer server(dispatcher, std::move(server_options));
  return server.serve(std::cin, std::cout);
}

int run_mcp_list(const std::string& data_dir_arg,
                 const std::string& workspace_arg) {
  const std::filesystem::path data_dir =
      resolve_data_dir(data_dir_arg, workspace_arg);
  std::filesystem::path workspace = std::filesystem::current_path();
  if (!workspace_arg.empty()) {
    workspace = platform::path_from_utf8(workspace_arg);
  } else if (!data_dir_arg.empty() && !data_dir.empty()) {
    workspace = data_dir.parent_path();
  }
  mcp::McpManagerOptions mcp_options;
  mcp_options.user_config_dir = platform::resolve_config_dir();
  mcp_options.workspace = workspace;
  mcp_options.data_dir = data_dir;
  mcp_options.workspace_trusted = workspace_trusted_for(data_dir);
  mcp::McpManager manager(mcp_options);

  const auto servers = manager.statuses();
  if (servers.empty()) {
    std::cout << "(no MCP servers configured)\n";
    return 0;
  }
  for (const auto& s : servers) {
    std::cout << s.name << "\t" << s.transport
              << (s.enabled ? "\tenabled" : "\tdisabled")
              << (s.description.empty() ? "" : ("\t" + s.description)) << "\n";
  }
  return 0;
}

int run_mcp_enable(const std::string& data_dir_arg,
                   const std::string& workspace_arg,
                   const std::string& server_name) {
  if (server_name.empty()) {
    std::cerr << "Usage: kantoku-cli mcp enable <server> [--dir <workspace>] "
                 "[--data-dir <dir>]\n";
    return 2;
  }
  const std::filesystem::path data_dir =
      resolve_data_dir(data_dir_arg, workspace_arg);
  std::filesystem::path workspace = std::filesystem::current_path();
  if (!workspace_arg.empty()) {
    workspace = platform::path_from_utf8(workspace_arg);
  } else if (!data_dir_arg.empty() && !data_dir.empty()) {
    workspace = data_dir.parent_path();
  }
  mcp::McpManagerOptions mcp_options;
  mcp_options.user_config_dir = platform::resolve_config_dir();
  mcp_options.workspace = workspace;
  mcp_options.data_dir = data_dir;
  mcp_options.workspace_trusted = workspace_trusted_for(data_dir);
  mcp::McpManager manager(mcp_options);

  std::string error;
  if (!manager.enable(server_name, &error)) {
    std::cerr << (error.empty() ? "failed to enable MCP server" : error)
              << "\n";
    return 1;
  }
  std::cout << "enabled " << server_name << "\n";
  return 0;
}

int run_mcp_register(const std::string& data_dir_arg,
                     const std::string& workspace_arg,
                     const std::string& server_name,
                     const std::string& command,
                     const std::vector<std::string>& mcp_args,
                     const std::string& url,
                     const std::string& pipe,
                     bool do_enable) {
  if (server_name.empty() ||
      (command.empty() && url.empty() && pipe.empty())) {
    std::cerr << "Usage: kantoku-cli mcp register <name> (--command <exe> "
                 "[--arg <arg>...] | --url <url> | --pipe <pipe>) "
                 "[--no-enable] [--dir <workspace>] [--data-dir <dir>]\n";
    return 2;
  }
  const std::filesystem::path data_dir =
      resolve_data_dir(data_dir_arg, workspace_arg);
  std::filesystem::path workspace = std::filesystem::current_path();
  if (!workspace_arg.empty()) {
    workspace = platform::path_from_utf8(workspace_arg);
  } else if (!data_dir_arg.empty() && !data_dir.empty()) {
    workspace = data_dir.parent_path();
  }
  mcp::McpManagerOptions mcp_options;
  mcp_options.user_config_dir = platform::resolve_config_dir();
  mcp_options.workspace = workspace;
  mcp_options.data_dir = data_dir;
  mcp_options.workspace_trusted = workspace_trusted_for(data_dir);
  mcp::McpManager manager(mcp_options);

  nlohmann::json spec = nlohmann::json::object();
  if (!command.empty()) {
    spec["command"] = command;
    if (!mcp_args.empty()) {
      spec["args"] = mcp_args;
    }
  } else if (!url.empty()) {
    spec["url"] = url;
  } else if (!pipe.empty()) {
    spec["pipe"] = pipe;
  }

  std::string error;
  if (!manager.register_server(server_name, spec, true, &error)) {
    std::cerr << (error.empty() ? "failed to register MCP server" : error)
              << "\n";
    return 1;
  }
  std::cout << "registered " << server_name << "\n";
  if (do_enable) {
    if (!manager.enable(server_name, &error)) {
      std::cerr << (error.empty() ? "failed to enable MCP server" : error)
                << "\n";
      return 1;
    }
    std::cout << "enabled " << server_name << "\n";
  }
  return 0;
}

int run_mcp_command(const std::vector<std::string>& args) {
  std::size_t command_index = 0;
  while (command_index < args.size() && args[command_index] != "mcp") {
    ++command_index;
  }
  if (command_index >= args.size()) {
    return 2;
  }

  std::vector<std::string> positionals;
  std::map<std::string, std::string> flags;
  std::vector<std::string> multi_args;
  bool no_enable = false;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (i == command_index) {
      continue;
    }
    const std::string& arg = args[i];
    if (arg == "--no-enable") {
      no_enable = true;
      continue;
    }
    if (arg == "--arg" && i + 1 < args.size()) {
      multi_args.push_back(args[++i]);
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

  const std::string sub = positionals.empty() ? std::string() : positionals[0];
  if (sub == "list") {
    return run_mcp_list(flags.count("--data-dir") ? flags["--data-dir"] : "",
                        flags.count("--dir") ? flags["--dir"] : "");
  }
  if (sub == "enable") {
    return run_mcp_enable(flags.count("--data-dir") ? flags["--data-dir"] : "",
                          flags.count("--dir") ? flags["--dir"] : "",
                          positionals.size() > 1 ? positionals[1] : "");
  }
  if (sub == "register") {
    if (multi_args.empty() && flags.count("--args")) {
      std::istringstream iss(flags["--args"]);
      std::string tok;
      while (iss >> tok) {
        multi_args.push_back(tok);
      }
    }
    return run_mcp_register(
        flags.count("--data-dir") ? flags["--data-dir"] : "",
        flags.count("--dir") ? flags["--dir"] : "",
        positionals.size() > 1 ? positionals[1] : "",
        flags.count("--command") ? flags["--command"] : "", multi_args,
        flags.count("--url") ? flags["--url"] : "",
        flags.count("--pipe") ? flags["--pipe"] : "", !no_enable);
  }
  if (sub != "serve") {
    std::cerr
        << "Usage: kantoku-cli mcp <serve|list|enable|register> [--dir <workspace>] "
           "[--data-dir <dir>] [--session <id>] [--model <model>]\n";
    return 2;
  }
  return run_mcp_serve(flags.count("--data-dir") ? flags["--data-dir"] : "",
                       flags.count("--dir") ? flags["--dir"] : "",
                       flags.count("--model") ? flags["--model"] : "",
                       flags.count("--session") ? flags["--session"] : "");
}

}  // namespace kantoku::cli
