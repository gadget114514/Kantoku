#include "core/mcp/mcp_tools.h"

#include <string>
#include <utility>

#include "core/mcp/mcp_manager.h"
#include "core/mcp/mcp_types.h"

namespace kantoku::mcp {
namespace {

using json = nlohmann::json;

tools::ToolDefinition make_expanded_tool(McpManager& manager,
                                         McpExposedTool exposed) {
  tools::ToolDefinition definition;
  definition.name = exposed.qualified_name();
  definition.description = exposed.info.description;
  if (definition.description.empty()) {
    definition.description =
        "MCP tool " + exposed.info.name + " from server " + exposed.server();
  } else {
    definition.description += " (MCP server: " + exposed.server() + ")";
  }
  definition.parameters = exposed.info.input_schema.is_object()
                              ? exposed.info.input_schema
                              : json{{"type", "object"},
                                     {"additionalProperties", true}};
  definition.side_effects = true;
  // MCP tools annotated readOnlyHint may be used for Plan-mode investigation.
  definition.allow_in_plan = exposed.info.read_only;

  const std::string server = exposed.server();
  const std::string tool = exposed.name();
  definition.handler = [&manager, server, tool](const json& arguments,
                                               const tools::ToolContext&) {
    McpCallOptions options;
    json call_arguments =
        arguments.is_object() ? arguments : json::object();
    for (const char* key : {"_kantoku", "_projection"}) {
      if (!call_arguments.contains(key) ||
          !call_arguments.at(key).is_object()) {
        continue;
      }
      const json meta = call_arguments.at(key);
      if (meta.contains("fields") && meta.at("fields").is_array()) {
        options.fields.clear();
        for (const auto& field : meta.at("fields")) {
          if (field.is_string()) {
            options.fields.push_back(field.get<std::string>());
          }
        }
      }
      if (meta.contains("maxBytes") && meta.at("maxBytes").is_number()) {
        options.max_bytes = meta.at("maxBytes").get<std::size_t>();
      }
      if (meta.contains("timeoutMs") && meta.at("timeoutMs").is_number()) {
        options.timeout_ms = meta.at("timeoutMs").get<std::int64_t>();
      }
      call_arguments.erase(key);
    }

    McpToolResult result =
        manager.call_tool(server, tool, call_arguments, options);
    if (!result.ok) {
      return tools::ToolResult::failure(
          result.error.summary.empty() ? "MCP tool call failed"
                                       : result.error.summary,
          std::string(mcp_error_class_name(result.error.error_class)),
          result.error.next_actions);
    }
    return tools::ToolResult::success(result.text);
  };
  return definition;
}

std::vector<tools::ToolDefinition> expanded_definitions(
    McpManager& manager, const std::string& server_filter = {}) {
  std::vector<tools::ToolDefinition> definitions;
  for (auto& exposed : manager.expanded_tools()) {
    if (!server_filter.empty() && exposed.server() != server_filter) {
      continue;
    }
    definitions.push_back(make_expanded_tool(manager, std::move(exposed)));
  }
  return definitions;
}

}  // namespace

tools::ToolDefinition make_mcp_enable_tool(McpManager& manager,
                                          tools::ToolRegistry* registry) {
  tools::ToolDefinition definition;
  definition.name = "mcp_enable";
  definition.description =
      "Enable an MCP server from mcp.json and expand its tools on demand.";
  definition.side_effects = true;
  definition.parameters = {
      {"type", "object"},
      {"properties",
       {{"server",
         {{"type", "string"},
          {"description", "MCP server name from mcp.json"}}}}},
      {"required", {"server"}},
  };
  definition.handler = [&manager, registry](const json& arguments,
                                           const tools::ToolContext&) {
    const std::string server = arguments.value("server", std::string());
    if (server.empty()) {
      return tools::ToolResult::failure(
          "server is required", "invalid_argument",
          {"pass {\"server\":\"<name>\"}"});
    }
    std::string error;
    manager.reload_config();
    if (!manager.enable(server, &error)) {
      return tools::ToolResult::failure(
          error.empty() ? "failed to enable MCP server" : error, "mcp_error",
          {"check mcp.json", "verify the MCP server command or url"});
    }
    json names = json::array();
    for (auto& tool : expanded_definitions(manager, server)) {
      names.push_back(tool.name);
      if (registry != nullptr) {
        registry->add(std::move(tool));
      }
    }
    return tools::ToolResult::success(
        json{{"server", server}, {"enabled", true}, {"tools", names}}.dump());
  };
  return definition;
}

tools::ToolDefinition make_mcp_register_tool(
    McpManager& manager, tools::ToolRegistry* registry) {
  tools::ToolDefinition definition;
  definition.name = "mcp_register";
  definition.description =
      "Register or update an MCP server in .kantoku/mcp.json and optionally "
      "enable it immediately without restarting.";
  definition.side_effects = true;
  definition.parameters = {
      {"type", "object"},
      {"properties",
       {{"name",
         {{"type", "string"},
          {"description", "Unique MCP server name (e.g. 'fastsh')."}}},
        {"command",
         {{"type", "string"},
          {"description", "Executable path for stdio MCP server."}}},
        {"args",
         {{"type", "array"},
          {"items", {{"type", "string"}}},
          {"description", "Command-line arguments (e.g. ['mcp'])."}}},
        {"url",
         {{"type", "string"},
          {"description", "HTTP endpoint URL for Streamable HTTP MCP."}}},
        {"pipe",
         {{"type", "string"},
          {"description", "Windows named pipe path for pipe MCP."}}},
        {"env",
         {{"type", "object"},
          {"description", "Optional environment variables object."}}},
        {"description",
         {{"type", "string"},
          {"description", "Optional description of the MCP server."}}},
        {"enable",
         {{"type", "boolean"},
          {"description", "Immediately connect and expand tools (default true)."}}}}},
      {"required", {"name"}},
  };
  definition.handler = [&manager, registry](const json& arguments,
                                            const tools::ToolContext&) {
    const std::string name = arguments.value("name", std::string());
    if (name.empty()) {
      return tools::ToolResult::failure("name is required", "invalid_argument");
    }
    json spec = json::object();
    for (const char* key :
         {"command", "args", "url", "pipe", "env", "description"}) {
      if (arguments.contains(key) && !arguments.at(key).is_null()) {
        spec[key] = arguments.at(key);
      }
    }
    std::string error;
    if (!manager.register_server(name, spec, true, &error)) {
      return tools::ToolResult::failure(
          error.empty() ? "failed to register MCP server" : error, "mcp_error");
    }
    const bool do_enable = arguments.value("enable", true);
    json names = json::array();
    if (do_enable) {
      if (!manager.enable(name, &error)) {
        return tools::ToolResult::failure(
            error.empty() ? "registered in mcp.json, but enable failed"
                          : "registered in mcp.json, enable failed: " + error,
            "mcp_error");
      }
      for (auto& tool : expanded_definitions(manager, name)) {
        names.push_back(tool.name);
        if (registry != nullptr) {
          registry->add(std::move(tool));
        }
      }
    }
    return tools::ToolResult::success(
        json{{"server", name},
             {"registered", true},
             {"enabled", do_enable},
             {"tools", names}}
            .dump());
  };
  return definition;
}

std::vector<tools::ToolDefinition> make_mcp_expanded_tool_definitions(
    McpManager& manager) {
  return expanded_definitions(manager);
}

tools::ToolDefinition make_mcp_unified_tool(McpManager& manager,
                                            tools::ToolRegistry* registry) {
  tools::ToolDefinition definition;
  definition.name = "mcp";
  definition.description =
      "Manage MCP servers with subcommands: action='list' | 'enable' | "
      "'disable' | 'register'.";
  definition.side_effects = true;
  // Plan mode keeps `mcp action='list'` for discovery; other actions are
  // rejected at invocation time.
  definition.allow_in_plan = true;
  definition.parameters = {
      {"type", "object"},
      {"properties",
       {{"action",
         {{"type", "string"},
          {"enum", {"list", "enable", "disable", "register"}},
          {"description", "Subcommand: list, enable, disable, or register."}}},
        {"server",
         {{"type", "string"},
          {"description", "Server name (for enable/disable)."}}},
        {"name",
         {{"type", "string"},
          {"description", "Server name (for register)."}}},
        {"command",
         {{"type", "string"},
          {"description", "Executable path (for register stdio)."}}},
        {"args",
         {{"type", "array"},
          {"items", {{"type", "string"}}},
          {"description", "CLI arguments (for register stdio)."}}},
        {"url",
         {{"type", "string"},
          {"description", "HTTP URL (for register http)."}}},
        {"pipe",
         {{"type", "string"},
          {"description", "Named pipe path (for register pipe)."}}},
        {"env",
         {{"type", "object"},
          {"description", "Environment variables (for register)."}}},
        {"enable",
         {{"type", "boolean"},
          {"description", "Enable immediately on register (default true)."}}}}},
      {"required", {"action"}},
  };
  auto register_tool = make_mcp_register_tool(manager, registry);
  auto enable_tool = make_mcp_enable_tool(manager, registry);
  definition.handler = [&manager, register_tool, enable_tool](
                           const json& arguments,
                           const tools::ToolContext& ctx) -> tools::ToolResult {
    const std::string action = arguments.value("action", std::string());
    if (action == "list") {
      manager.reload_config();
      json items = json::array();
      for (const auto& s : manager.statuses()) {
        items.push_back({{"name", s.name},
                         {"transport", s.transport},
                         {"enabled", s.enabled},
                         {"connected", s.connected},
                         {"toolCount", s.tool_count}});
      }
      return tools::ToolResult::success(items.dump());
    }
    if (ctx.plan_mode) {
      return tools::ToolResult::failure(
          "plan mode allows only mcp action='list' (server state cannot be "
          "changed while planning)",
          "permission_denied");
    }
    if (action == "register") {
      return register_tool.handler(arguments, ctx);
    }
    if (action == "enable") {
      json fwd = arguments;
      if (!fwd.contains("server") && fwd.contains("name")) {
        fwd["server"] = fwd["name"];
      }
      return enable_tool.handler(fwd, ctx);
    }
    if (action == "disable") {
      const std::string server = arguments.value(
          "server", arguments.value("name", std::string()));
      if (server.empty()) {
        return tools::ToolResult::failure("server is required",
                                          "invalid_argument");
      }
      if (!manager.disable(server)) {
        return tools::ToolResult::failure("unknown MCP server: " + server,
                                          "not_found");
      }
      return tools::ToolResult::success(
          json{{"server", server}, {"enabled", false}}.dump());
    }
    return tools::ToolResult::failure(
        "unknown mcp action: " + action +
            " (use list, enable, disable, or register)",
        "invalid_argument");
  };
  return definition;
}

void register_mcp_tools(tools::ToolRegistry& registry, McpManager& manager) {
  registry.add(make_mcp_unified_tool(manager, &registry));
  for (auto& definition : expanded_definitions(manager)) {
    registry.add(std::move(definition));
  }
}

}  // namespace kantoku::mcp
