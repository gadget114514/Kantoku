#include "core/mcp/mcp_manager.h"

#include <algorithm>
#include <fstream>
#include <optional>
#include <utility>

#include "core/exec/log_store.h"
#include "core/mcp/mcp_http_transport.h"
#include "core/mcp/mcp_pipe_transport.h"
#include "core/mcp/mcp_stdio_transport.h"
#include "platform/platform.h"

namespace kantoku::mcp {
namespace {

std::string first_line(std::string_view text) {
  const std::size_t end = text.find_first_of("\r\n");
  return std::string(text.substr(0, end));
}

std::string tool_key(const std::string& server, const std::string& tool) {
  return server + "." + tool;
}

}  // namespace

McpManager::McpManager(McpManagerOptions options)
    : options_(std::move(options)) {
  if (!options_.data_dir.empty()) {
    log_store_ = std::make_unique<exec::ExecutionLogStore>(options_.data_dir);
  }
  reload_config();
}

bool McpManager::workspace_trusted() const {
  if (options_.workspace_trusted) {
    return true;
  }
  if (options_.workspace.empty()) {
    return false;
  }
  WorkspaceTrustStore trust_store(options_.user_config_dir);
  return trust_store.is_trusted(options_.workspace);
}

void McpManager::reload_config() {
  const bool trusted = workspace_trusted();
  McpConfigLoadResult loaded = load_mcp_config(
      options_.user_config_dir, options_.workspace, trusted);
  std::vector<std::shared_ptr<McpClient>> to_close;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    std::map<std::string, std::string> old_raw;
    for (const auto& server : servers_) {
      old_raw[server.name] = server.raw.dump();
    }
    std::map<std::string, std::string> new_raw;
    for (const auto& server : loaded.servers) {
      new_raw[server.name] = server.raw.dump();
    }
    for (auto it = enabled_.begin(); it != enabled_.end();) {
      const auto found = new_raw.find(it->first);
      if (found == new_raw.end()) {
        auto client = clients_.find(it->first);
        if (client != clients_.end()) {
          to_close.push_back(std::move(client->second));
          clients_.erase(client);
        }
        server_errors_.erase(it->first);
        it = enabled_.erase(it);
        continue;
      }
      const auto old = old_raw.find(it->first);
      if (old != old_raw.end() && old->second != found->second) {
        // A changed config needs a fresh connection; re-enable explicitly.
        it->second = false;
        auto client = clients_.find(it->first);
        if (client != clients_.end()) {
          to_close.push_back(std::move(client->second));
          clients_.erase(client);
        }
        server_errors_.erase(it->first);
      }
      ++it;
    }
    for (auto it = clients_.begin(); it != clients_.end();) {
      if (new_raw.find(it->first) == new_raw.end()) {
        to_close.push_back(std::move(it->second));
        it = clients_.erase(it);
      } else {
        ++it;
      }
    }
    servers_ = std::move(loaded.servers);
    warnings_ = std::move(loaded.warnings);
    errors_ = std::move(loaded.errors);
  }
  for (auto& client : to_close) {
    if (client) {
      client->close();
    }
  }
}

McpManager::~McpManager() {
  std::map<std::string, std::shared_ptr<McpClient>> clients;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    clients.swap(clients_);
  }
  for (auto& [name, client] : clients) {
    (void)name;
    if (client) {
      client->close();
    }
  }
}

bool McpManager::enable(std::string_view server, std::string* error) {
  const bool trusted = workspace_trusted();
  McpServerConfig config;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = std::find_if(
        servers_.begin(), servers_.end(),
        [&](const McpServerConfig& candidate) {
          return candidate.name == server;
        });
    if (found == servers_.end()) {
      if (error != nullptr) {
        *error = "unknown MCP server: " + std::string(server);
        if (!trusted && !options_.workspace.empty()) {
          std::error_code code;
          if (std::filesystem::is_regular_file(
                  options_.workspace / ".kantoku" / "mcp.json", code)) {
            *error +=
                " (workspace .kantoku/mcp.json is ignored because this "
                "workspace is not trusted; trust the workspace and retry)";
          }
        }
      }
      return false;
    }
    if (enabled_[found->name]) {
      return true;
    }
    config = *found;
  }

  std::string connect_error;
  auto client = ensure_client(config, &connect_error);
  if (!client) {
    if (error != nullptr) {
      *error = connect_error;
    }
    return false;
  }

  std::vector<McpToolInfo> tools;
  McpError list_error;
  McpRequestOptions request;
  request.timeout_ms = config.default_timeout_ms;
  if (!client->list_tools(&tools, false, request, &list_error)) {
    if (error != nullptr) {
      *error = list_error.render();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    server_errors_[config.name] = list_error.summary;
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_[config.name] = true;
    server_errors_.erase(config.name);
  }
  return true;
}

bool McpManager::disable(std::string_view server) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = std::find_if(
      servers_.begin(), servers_.end(),
      [&](const McpServerConfig& candidate) {
        return candidate.name == server;
      });
  if (found == servers_.end()) {
    return false;
  }
  enabled_[found->name] = false;
  return true;
}

bool McpManager::is_enabled(std::string_view server) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = enabled_.find(std::string(server));
  return found != enabled_.end() && found->second;
}

bool McpManager::register_server(const std::string& name,
                                 const nlohmann::json& spec, bool persist,
                                 std::string* error) {
  if (name.empty() || !spec.is_object()) {
    if (error != nullptr) {
      *error = "server name and JSON object spec are required";
    }
    return false;
  }

  std::vector<std::string> warnings;
  std::vector<std::string> errors;
  const Path base_dir = !options_.data_dir.empty()
                            ? options_.data_dir
                            : (options_.workspace.empty()
                                   ? std::filesystem::current_path()
                                   : options_.workspace / ".kantoku");
  McpServerConfig config =
      parse_mcp_server(name, spec, base_dir, &warnings, &errors);
  if (!errors.empty()) {
    if (error != nullptr) {
      *error = errors.front();
    }
    return false;
  }
  if (!config.is_stdio() && !config.is_http() && !config.is_pipe()) {
    if (error != nullptr) {
      *error = "MCP server must specify command (stdio), url (http), or pipe";
    }
    return false;
  }
  config.from_workspace = true;

  if (persist) {
    const Path cfg_path = base_dir / "mcp.json";
    nlohmann::json doc = nlohmann::json::object();
    std::error_code io_err;
    if (std::filesystem::exists(cfg_path, io_err)) {
      std::ifstream in(cfg_path, std::ios::binary);
      if (in) {
        auto parsed = nlohmann::json::parse(in, nullptr, false);
        if (parsed.is_object()) {
          doc = std::move(parsed);
        }
      }
    }
    if (!doc.contains("mcpServers") || !doc["mcpServers"].is_object()) {
      doc["mcpServers"] = nlohmann::json::object();
    }
    doc["mcpServers"][name] = spec;

    std::filesystem::create_directories(cfg_path.parent_path(), io_err);
    std::ofstream out(cfg_path, std::ios::binary | std::ios::trunc);
    if (!out) {
      if (error != nullptr) {
        *error = "failed to write " + platform::path_to_utf8(cfg_path);
      }
      return false;
    }
    out << doc.dump(2) << "\n";
    out.close();
    if (!options_.user_config_dir.empty() && !options_.workspace.empty()) {
      // Registering a server is an explicit user action; persist workspace
      // trust too so the entry still loads on the next launch.
      WorkspaceTrustStore trust_store(options_.user_config_dir);
      if (!trust_store.is_trusted(options_.workspace)) {
        trust_store.set_trusted(options_.workspace, true);
      }
    }
  }

  std::shared_ptr<McpClient> old_client;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(servers_.begin(), servers_.end(),
                           [&](const McpServerConfig& candidate) {
                             return candidate.name == name;
                           });
    if (it != servers_.end()) {
      *it = std::move(config);
    } else {
      servers_.push_back(std::move(config));
    }
    enabled_[name] = false;
    server_errors_.erase(name);
    auto client_it = clients_.find(name);
    if (client_it != clients_.end()) {
      old_client = std::move(client_it->second);
      clients_.erase(client_it);
    }
  }
  if (old_client) {
    old_client->close();
  }
  return true;
}

std::shared_ptr<McpClient> McpManager::client_for(
    std::string_view server) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = clients_.find(std::string(server));
  return found == clients_.end() ? nullptr : found->second;
}

std::shared_ptr<McpClient> McpManager::ensure_client(
    const McpServerConfig& config, std::string* error) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = clients_.find(config.name);
    if (found != clients_.end()) {
      return found->second;
    }
  }

  McpClientOptions client_options;
  client_options.server_name = config.name;
  client_options.default_timeout_ms = config.default_timeout_ms;

  const McpServerConfig captured = config;
  McpClient::TransportFactory factory =
      [captured]() -> std::unique_ptr<IMcpTransport> {
    if (captured.is_http()) {
      HttpMcpTransportOptions http_options;
      http_options.url = captured.url;
      http_options.headers = captured.headers;
      return std::make_unique<HttpMcpTransport>(
          std::move(http_options), platform::make_http_client());
    }
    if (captured.is_pipe()) {
      return std::make_unique<NamedPipeMcpTransport>(captured.pipe_name);
    }
    return std::make_unique<StdioMcpTransport>(captured);
  };

  auto client =
      std::make_shared<McpClient>(std::move(client_options), std::move(factory));

  client->set_tools_changed_handler([this, name = config.name] {
    std::function<void(std::string_view)> handler;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      handler = options_.log_handler;
    }
    if (handler) {
      handler("MCP server " + name + " announced a tool list change");
    }
  });
  client->set_log_handler([this](const nlohmann::json& params) {
    std::function<void(std::string_view)> handler;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      handler = options_.log_handler;
    }
    if (handler) {
      handler(params.dump());
    }
  });

  std::string connect_error;
  if (!client->connect(&connect_error)) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      server_errors_[config.name] =
          connect_error.empty() ? "failed to connect" : connect_error;
    }
    if (error != nullptr) {
      *error = connect_error.empty() ? "failed to connect to MCP server"
                                     : connect_error;
    }
    return nullptr;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  const auto inserted = clients_.emplace(config.name, client);
  return inserted.first->second;
}

bool McpManager::ensure_tools(const std::string& server,
                              const std::shared_ptr<McpClient>& client,
                              std::vector<McpToolInfo>* tools,
                              McpError* error) {
  McpRequestOptions request;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = std::find_if(
        servers_.begin(), servers_.end(),
        [&](const McpServerConfig& candidate) {
          return candidate.name == server;
        });
    if (found != servers_.end()) {
      request.timeout_ms = found->default_timeout_ms;
    }
  }
  return client->list_tools(tools, false, request, error);
}

std::vector<McpServerSummary> McpManager::summaries() {
  std::vector<std::string> always;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    always = options_.always_enabled_servers;
  }
  for (const auto& name : always) {
    if (!is_enabled(name)) {
      enable(name);
    }
  }

  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<McpServerSummary> result;
  result.reserve(servers_.size());
  for (const auto& server : servers_) {
    McpServerSummary summary;
    summary.name = server.name;
    summary.description = server.description;
    const auto client = clients_.find(server.name);
    if (client != clients_.end() && client->second) {
      summary.connected = client->second->connected();
      summary.tool_count = client->second->cached_tool_count();
      if (summary.description.empty()) {
        const nlohmann::json info = client->second->server_info();
        if (info.contains("instructions") && info.at("instructions").is_string()) {
          summary.description =
              first_line(info.at("instructions").get<std::string>());
        } else if (info.contains("name") && info.at("name").is_string()) {
          summary.description = info.at("name").get<std::string>();
        }
      }
    }
    const auto enabled = enabled_.find(server.name);
    summary.enabled = enabled != enabled_.end() && enabled->second;
    result.push_back(std::move(summary));
  }
  return result;
}

std::vector<McpServerStatus> McpManager::statuses() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<McpServerStatus> result;
  result.reserve(servers_.size());
  for (const auto& server : servers_) {
    McpServerStatus status;
    status.name = server.name;
    status.description = server.description;
    status.transport = server.transport;
    const auto enabled = enabled_.find(server.name);
    status.enabled = enabled != enabled_.end() && enabled->second;
    const auto client = clients_.find(server.name);
    if (client != clients_.end() && client->second) {
      status.connected = client->second->connected();
      status.tool_count = client->second->cached_tool_count();
      status.process_id = client->second->process_id();
      if (status.description.empty()) {
        const nlohmann::json info = client->second->server_info();
        if (info.contains("name") && info.at("name").is_string()) {
          status.description = info.at("name").get<std::string>();
        }
      }
    }
    const auto error = server_errors_.find(server.name);
    if (error != server_errors_.end()) {
      status.error = error->second;
    }
    result.push_back(std::move(status));
  }
  return result;
}

std::vector<McpExposedTool> McpManager::expanded_tools() {
  std::vector<std::string> always;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    always = options_.always_enabled_servers;
  }
  for (const auto& name : always) {
    if (!is_enabled(name)) {
      enable(name);
    }
  }

  std::vector<std::string> names;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [name, on] : enabled_) {
      if (on) {
        names.push_back(name);
      }
    }
  }

  std::vector<McpExposedTool> result;
  for (const auto& name : names) {
    McpServerConfig config;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto found = std::find_if(
          servers_.begin(), servers_.end(),
          [&](const McpServerConfig& candidate) {
            return candidate.name == name;
          });
      if (found == servers_.end()) {
        continue;
      }
      config = *found;
    }
    auto client = client_for(name);
    if (!client) {
      continue;
    }
    std::vector<McpToolInfo> tools;
    McpError error;
    if (!ensure_tools(name, client, &tools, &error)) {
      std::lock_guard<std::mutex> lock(mutex_);
      server_errors_[name] = error.summary;
      continue;
    }
    for (auto& tool : tools) {
      McpExposedTool exposed;
      exposed.info = std::move(tool);
      exposed.approval = approval_for(config, exposed.info);
      result.push_back(std::move(exposed));
    }
  }
  return result;
}

ApprovalDecision McpManager::approval_for(const McpServerConfig& config,
                                          const McpToolInfo& tool) const {
  const auto lookup = [&](const std::string& key)
      -> std::optional<ApprovalDecision> {
    const auto found = config.approval_overrides.find(key);
    if (found == config.approval_overrides.end()) {
      return std::nullopt;
    }
    return found->second;
  };
  for (const std::string& key :
       {tool.name, tool_key(config.name, tool.name), config.name + ":" +
        tool.name, std::string("*")}) {
    if (const auto decision = lookup(key)) {
      return *decision;
    }
  }
  return tool.read_only ? ApprovalDecision::Allow : ApprovalDecision::Confirm;
}

McpToolResult McpManager::call_tool(std::string_view server,
                                    std::string_view tool,
                                    const nlohmann::json& arguments,
                                    const McpCallOptions& options) {
  McpToolResult result;
  McpServerConfig config;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = std::find_if(
        servers_.begin(), servers_.end(),
        [&](const McpServerConfig& candidate) {
          return candidate.name == server;
        });
    if (found == servers_.end()) {
      result.ok = false;
      result.error = McpError::make(
          McpErrorClass::Config,
          "unknown MCP server: " + std::string(server),
          {"check mcp.json", "use mcp_enable with a configured server"});
      return result;
    }
    config = *found;
    const auto enabled = enabled_.find(config.name);
    if (enabled == enabled_.end() || !enabled->second) {
      result.ok = false;
      result.error = McpError::make(
          McpErrorClass::Config,
          "MCP server is not enabled: " + config.name,
          {"call mcp_enable " + config.name + " first"});
      return result;
    }
  }

  auto client = client_for(config.name);
  if (!client) {
    result.ok = false;
    result.error = McpError::make(McpErrorClass::Transport,
                                  "MCP server is not connected: " + config.name,
                                  {"re-run mcp_enable " + config.name});
    return result;
  }

  std::vector<McpToolInfo> tools;
  McpError tools_error;
  if (!ensure_tools(config.name, client, &tools, &tools_error)) {
    result.ok = false;
    result.error = tools_error;
    return result;
  }

  const auto found_tool =
      std::find_if(tools.begin(), tools.end(), [&](const McpToolInfo& info) {
        return info.name == tool;
      });
  if (found_tool == tools.end()) {
    result.ok = false;
    result.error = McpError::make(
        McpErrorClass::Config,
        "unknown MCP tool: " + std::string(tool) + " on server " + config.name,
        {"check tools/list", "call mcp_enable to refresh the tool list"});
    return result;
  }

  const ApprovalDecision decision = approval_for(config, *found_tool);
  if (decision == ApprovalDecision::Deny) {
    result.ok = false;
    result.error = McpError::make(
        McpErrorClass::ApprovalDenied,
        "MCP tool is denied by policy: " + found_tool->qualified_name(),
        {"change the approval policy in mcp.json"});
    return result;
  }
  if (decision == ApprovalDecision::Confirm) {
    std::function<bool(const McpToolInfo&, const nlohmann::json&)> handler;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      handler = options_.approval_handler;
    }
    if (!handler) {
      result.ok = false;
      result.error = McpError::make(
          McpErrorClass::ApprovalRequired,
          "MCP tool requires approval: " + found_tool->qualified_name(),
          {"ask the user to approve the call",
           "configure an approval handler"});
      return result;
    }
    bool approved = false;
    try {
      approved = handler(*found_tool, arguments);
    } catch (...) {
      approved = false;
    }
    if (!approved) {
      result.ok = false;
      result.error = McpError::make(
          McpErrorClass::ApprovalDenied,
          "MCP tool call was not approved: " + found_tool->qualified_name(),
          {"explain why the tool is needed", "try a read-only alternative"});
      return result;
    }
  }

  McpRequestOptions request;
  std::int64_t timeout_ms = options.timeout_ms;
  if (timeout_ms <= 0) {
    const auto configured = config.tool_timeout_ms.find(std::string(tool));
    timeout_ms = configured != config.tool_timeout_ms.end()
                     ? configured->second
                     : config.default_timeout_ms;
  }
  request.timeout_ms = clamp_timeout_ms(timeout_ms);
  request.is_cancelled = options.is_cancelled;
  request.on_progress = options.on_progress;

  client->call_tool(tool, arguments, request, &result);
  return project_result(server, tool, std::move(result), options);
}

McpToolResult McpManager::call_qualified_tool(
    std::string_view qualified_name, const nlohmann::json& arguments,
    const McpCallOptions& options) {
  std::string server;
  std::string tool;
  const std::string name(qualified_name);
  if (name.rfind("mcp__", 0) == 0) {
    const std::size_t separator = name.find("__", 5);
    if (separator != std::string::npos) {
      server = name.substr(5, separator - 5);
      tool = name.substr(separator + 2);
    }
  } else {
    const std::size_t separator = name.find_first_of(".:");
    if (separator != std::string::npos) {
      server = name.substr(0, separator);
      tool = name.substr(separator + 1);
    }
  }

  if (server.empty() || tool.empty()) {
    McpToolResult result;
    result.ok = false;
    result.error = McpError::make(
        McpErrorClass::Config,
        "invalid qualified MCP tool name: " + name,
        {"use mcp__<server>__<tool>"});
    return result;
  }
  return call_tool(server, tool, arguments, options);
}

McpToolResult McpManager::project_result(std::string_view server,
                                         std::string_view tool,
                                         McpToolResult result,
                                         const McpCallOptions& options) {
  if (!result.ok || options.raw_output) {
    return result;
  }

  McpProjectionOptions projection;
  projection.max_bytes =
      options.max_bytes > 0 ? options.max_bytes : options_.default_max_bytes;
  projection.head_lines = options_.head_lines;
  projection.tail_lines = options_.tail_lines;
  projection.fields = options.fields.empty() ? options_.default_fields
                                             : options.fields;

  if (log_store_) {
    const std::string stream_name =
        "mcp_" + std::string(server) + "_" + std::string(tool);
    projection.full_log_path = log_store_->save(stream_name, result.text);
  }

  McpToolResult projected = project_mcp_result(std::move(result), projection);
  if (!projection.full_log_path.empty()) {
    projected.full_log_path =
        platform::path_to_utf8(projection.full_log_path);
  }
  return projected;
}

void McpManager::set_approval_handler(
    std::function<bool(const McpToolInfo&, const nlohmann::json&)> handler) {
  std::lock_guard<std::mutex> lock(mutex_);
  options_.approval_handler = std::move(handler);
}

void McpManager::set_log_handler(
    std::function<void(std::string_view)> handler) {
  std::lock_guard<std::mutex> lock(mutex_);
  options_.log_handler = std::move(handler);
}

}  // namespace kantoku::mcp
