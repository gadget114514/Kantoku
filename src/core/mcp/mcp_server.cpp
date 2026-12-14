#include "core/mcp/mcp_server.h"

#include <algorithm>
#include <istream>
#include <ostream>
#include <utility>

#include "core/mcp/mcp_transport.h"
#include "core/rpc/rpc_protocol.h"

#ifndef KANTOKU_VERSION
#define KANTOKU_VERSION "0.0.0"
#endif

namespace kantoku::mcp {
namespace {

namespace rpc = kantoku::rpc;
namespace supervisor = kantoku::supervisor;

using nlohmann::json;

json text_prop(std::string description) {
  return {{"type", "string"}, {"description", std::move(description)}};
}

json bool_prop(std::string description) {
  return {{"type", "boolean"}, {"description", std::move(description)}};
}

json int_prop(std::string description) {
  return {{"type", "integer"}, {"description", std::move(description)}};
}

json object_prop(std::string description) {
  return {{"type", "object"}, {"description", std::move(description)}};
}

json any_prop(std::string description) {
  return {{"description", std::move(description)}};
}

json string_array_prop(std::string description) {
  return {{"type", "array"},
          {"items", {{"type", "string"}}},
          {"description", std::move(description)}};
}

json schema(json properties, std::vector<std::string> required = {}) {
  if (!properties.is_object()) {
    properties = json::object();
  }
  json value = {{"type", "object"}, {"properties", std::move(properties)}};
  if (!required.empty()) {
    value["required"] = std::move(required);
  }
  return value;
}

std::string string_arg(const json& arguments, const char* key,
                       std::string fallback = {}) {
  if (!arguments.is_object() || !arguments.contains(key) ||
      !arguments.at(key).is_string()) {
    return fallback;
  }
  return arguments.at(key).get<std::string>();
}

bool bool_arg(const json& arguments, const char* key, bool fallback = false) {
  if (!arguments.is_object() || !arguments.contains(key) ||
      !arguments.at(key).is_boolean()) {
    return fallback;
  }
  return arguments.at(key).get<bool>();
}

}  // namespace

McpServer::McpServer(rpc::RpcDispatcher& dispatcher,
                     McpServerOptions options)
    : dispatcher_(dispatcher), options_(std::move(options)) {
  if (options_.server_version.empty()) {
    options_.server_version = KANTOKU_VERSION;
  }
  register_tools();
}

void McpServer::add_tool(McpServerTool tool) { tools_.push_back(std::move(tool)); }

void McpServer::register_tools() {
  // --- Workspace -----------------------------------------------------------
  add_tool({"workspace_status",
            "Show Workspace status: paths, session/project/task counts, "
            "pending approvals and configured MCP servers.",
            "workspace.status", schema({}), true, false, true});

  add_tool({"workspace_graph",
            "Show the Session graph (nodes and connection edges) of the "
            "Workspace.",
            "workspace.graph",
            schema({{"projectId",
                     text_prop("Only include Sessions in this Project.")}}),
            true, false, true});

  // --- Projects ------------------------------------------------------------
  add_tool({"project_list", "List Projects in the Workspace.", "project.list",
            schema({{"ordered", bool_prop("Order pinned Projects first "
                                          "(default true).")}}),
            true, false, true});

  add_tool({"project_get", "Get one Project by id.", "project.get",
            schema({{"projectId", text_prop("Project id.")}},
                   {"projectId"}),
            true, false, true});

  add_tool({"project_create",
            "Create a Project. Returns the created Project including its id.",
            "project.create",
            schema({{"title", text_prop("Project title.")},
                    {"goal", text_prop("Goal-bearing description.")},
                    {"projectId", text_prop("Explicit Project id.")}},
                   {"title"}),
            false, false, false});

  add_tool({"project_update",
            "Update a Project's title, goal or status.",
            "project.update",
            schema({{"projectId", text_prop("Project id.")},
                    {"title", text_prop("New title.")},
                    {"goal", text_prop("New goal.")},
                    {"status", text_prop("New status.")}},
                   {"projectId"}),
            false, false, true});

  add_tool({"project_pin", "Pin or unpin a Project.", "project.pin",
            schema({{"projectId", text_prop("Project id.")},
                    {"pinned", bool_prop("Pin when true (default true).")},
                    {"order", int_prop("Pin order.")}},
                   {"projectId"}),
            false, false, true});

  add_tool({"project_archive", "Archive a Project.", "project.archive",
            schema({{"projectId", text_prop("Project id.")}},
                   {"projectId"}),
            false, true, true, false, McpToolApproval::Confirm,
            "archiving a Project hides it from the active set"});

  add_tool({"project_merge", "Merge one Project into another.",
            "project.merge",
            schema({{"sourceId", text_prop("Project to merge.")},
                    {"targetId", text_prop("Project that receives it.")}},
                   {"sourceId", "targetId"}),
            false, true, true, false, McpToolApproval::Confirm,
            "merging Projects moves Sessions and cannot be undone"});

  // --- Sessions ------------------------------------------------------------
  add_tool({"session_list", "List Sessions in the Workspace.", "session.list",
            schema({{"projectId", text_prop("Filter by Project id.")},
                    {"parentSessionId",
                     text_prop("Filter by parent Session id.")},
                    {"includeArchived",
                     bool_prop("Include archived Sessions.")}}),
            true, false, true});

  add_tool({"session_get", "Get one Session's header, usage and graph node.",
            "session.get",
            schema({{"sessionId",
                     text_prop("Session id (defaults to the current one).")}}),
            true, false, true});

  add_tool({"session_use",
            "Make an existing Session the default target for later calls.",
            "session.use",
            schema({{"sessionId", text_prop("Session id.")}},
                   {"sessionId"}),
            false, false, true});

  add_tool({"session_read",
            "Read Session log entries, newest last unless fromStart is set.",
            "session.read",
            schema({{"sessionId", text_prop("Session id.")},
                    {"types", string_array_prop(
                                  "Only include these entry types.")},
                    {"limit", int_prop("Maximum entries (default 50).")},
                    {"fromStart",
                     bool_prop("Read from the oldest entry instead.")}}),
            true, false, true});

  add_tool({"session_read_output",
            "Read the latest published output of a Session.",
            "session.output",
            schema({{"sessionId",
                     text_prop("Session id (defaults to the current one).")}}),
            true, false, true});

  add_tool({"session_create", "Create a Session.", "session.create",
            schema({{"purpose", text_prop("One-line Session purpose.")},
                    {"projectId", text_prop("Place the Session in this Project.")},
                    {"parentSessionId",
                     text_prop("Create the Session under this parent.")},
                    {"taskIds", string_array_prop("Tasks to attach.")},
                    {"scope", string_array_prop("Scope paths.")},
                    {"message", text_prop("Initial instruction message.")}},
                   {"purpose"}),
            false, false, false});

  add_tool({"session_send",
            "Send a message to a Session. It is written to in.instructions "
            "and wakes the Session.",
            "session.send",
            schema({{"message", text_prop("Instruction text.")},
                    {"sessionId",
                     text_prop("Target Session (defaults to the current one).")},
                    {"rationale", text_prop("Why the message is sent.")}},
                   {"message"}),
            false, false, false});

  add_tool({"session_publish", "Publish a Session's output to its ports.",
            "session.publish",
            schema({{"output", object_prop(
                                  "Output object with at least a summary.")},
                    {"sessionId", text_prop("Session id.")},
                    {"rationale", text_prop("Why the output is published.")}},
                   {"output"}),
            false, false, false});

  add_tool({"session_rename",
            "Rename a Session (its display title).",
            "session.rename",
            schema({{"sessionId",
                     text_prop("Session id (defaults to the current one).")},
                    {"title", text_prop("New display title.")}},
                   {"title"}),
            false, false, true});

  add_tool({"session_archive",
            "Archive a Session and its descendants (requires approval).",
            "session.archive",
            schema({{"sessionId",
                     text_prop("Session id (defaults to the current one).")},
                    {"parentSessionId",
                     text_prop("Re-parent children instead of archiving them.")},
                    {"rationale", text_prop("Why the Session is archived.")}}),
            false, true, true, false, McpToolApproval::Confirm,
            "archiving a Session hides it from the active set"});

  // --- Ports ---------------------------------------------------------------
  add_tool({"port_list", "List a Session's input/output ports and values.",
            "port.list",
            schema({{"sessionId",
                     text_prop("Session id (defaults to the current one).")}}),
            true, false, true});

  add_tool({"port_set",
            "Write a value into a Session port (in.instructions, custom "
            "inputs) or update its port definitions.",
            "port.set",
            schema({{"sessionId",
                     text_prop("Target Session (defaults to the current one).")},
                    {"portName", text_prop("Input port to write.")},
                    {"portValue", any_prop("Value written to the port.")},
                    {"ports", object_prop(
                                  "Port definition changes: in/out/removeIn/"
                                  "removeOut.")},
                    {"rationale", text_prop("Why the port changes.")}}),
            false, false, false, false, McpToolApproval::Confirm,
            "port changes on another Session require approval"});

  // --- Approvals -----------------------------------------------------------
  add_tool({"approval_list", "List pending and decided approvals.",
            "approval.list", schema({}), true, false, true});

  add_tool({"approval_decide",
            "Approve or deny a pending approval (the human decision "
            "channel).",
            "approval.decide",
            schema({{"approvalId", text_prop("Approval id.")},
                    {"decision",
                     text_prop("'approved' or 'denied'.")}},
                   {"approvalId", "decision"}),
            false, false, false});
}

const McpServerTool* McpServer::find_tool(std::string_view name) const {
  for (const auto& tool : tools_) {
    if (tool.name == name) {
      return &tool;
    }
  }
  return nullptr;
}

nlohmann::json McpServer::tools_list_json() const {
  nlohmann::json tools = nlohmann::json::array();
  for (const auto& tool : tools_) {
    tools.push_back({{"name", tool.name},
                     {"description", tool.description},
                     {"inputSchema", tool.input_schema},
                     {"annotations",
                      {{"readOnlyHint", tool.read_only},
                       {"destructiveHint", tool.destructive},
                       {"idempotentHint", tool.idempotent},
                       {"openWorldHint", tool.open_world}}}});
  }
  return {{"tools", std::move(tools)}};
}

nlohmann::json McpServer::initialize_result(const nlohmann::json& params) const {
  const std::string requested =
      params.is_object() ? string_arg(params, "protocolVersion")
                         : std::string();
  const auto& supported = options_.supported_protocol_versions;
  std::string negotiated = supported.empty()
                               ? std::string("2024-11-05")
                               : supported.back();
  for (const auto& version : supported) {
    if (version == requested) {
      negotiated = version;
      break;
    }
  }
  nlohmann::json result = {
      {"protocolVersion", negotiated},
      {"capabilities", {{"tools", {{"listChanged", false}}}}},
      {"serverInfo",
       {{"name", options_.server_name},
        {"version", options_.server_version}}},
  };
  if (!options_.instructions.empty()) {
    result["instructions"] = options_.instructions;
  }
  return result;
}

std::optional<nlohmann::json> McpServer::handle(
    const nlohmann::json& message) {
  const rpc::RpcParseResult parsed = rpc::parse_request(message);
  if (!parsed.ok) {
    return rpc::make_error_response(nullptr, parsed.error);
  }
  const rpc::RpcRequest& request = parsed.request;
  const std::string& method = request.method;

  // Notifications (initialized, cancelled, ...) never get a response.
  if (method.rfind("notifications/", 0) == 0 || !request.has_id) {
    return std::nullopt;
  }

  if (method == "initialize") {
    initialized_ = true;
    return rpc::make_response(request.id, initialize_result(request.params));
  }
  if (method == "ping") {
    return rpc::make_response(request.id, nlohmann::json::object());
  }
  if (method == "tools/list") {
    return rpc::make_response(request.id, tools_list_json());
  }
  if (method == "tools/call") {
    if (!request.params.is_object() ||
        !request.params.contains("name") ||
        !request.params.at("name").is_string() ||
        request.params.at("name").get<std::string>().empty()) {
      return rpc::make_error_response(
          request.id,
          rpc::RpcError{
              rpc::error_code_value(rpc::ErrorCode::InvalidParams),
              "tools/call requires a tool name", nullptr});
    }
    const std::string name = request.params.at("name").get<std::string>();
    if (find_tool(name) == nullptr) {
      return rpc::make_error_response(
          request.id,
          rpc::RpcError{
              rpc::error_code_value(rpc::ErrorCode::InvalidParams),
              "unknown tool: " + name, {{"tool", name}}});
    }
    nlohmann::json arguments = nlohmann::json::object();
    if (request.params.contains("arguments")) {
      arguments = request.params.at("arguments");
    }
    return rpc::make_response(request.id, call_tool(name, std::move(arguments)));
  }

  return rpc::make_error_response(
      request.id,
      rpc::RpcError{
          rpc::error_code_value(rpc::ErrorCode::MethodNotFound),
          "unknown method: " + method, {{"method", method}}});
}

std::optional<nlohmann::json> McpServer::handle_line(std::string_view line) {
  rpc::RpcError error;
  const auto decoded = rpc::decode_line(line, &error);
  if (!decoded.has_value()) {
    return rpc::make_error_response(nullptr, error);
  }
  return handle(*decoded);
}

int McpServer::serve(std::istream& input, std::ostream& output) {
  std::string line;
  while (std::getline(input, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    const auto response = handle_line(line);
    if (response.has_value()) {
      output << encode_mcp_message(*response);
      output.flush();
    }
  }
  return 0;
}

McpToolApproval McpServer::effective_approval(
    const McpServerTool& tool, const nlohmann::json& arguments) const {
  (void)arguments;
  return tool.approval;
}

nlohmann::json McpServer::tool_error(std::string error_class,
                                    std::string message,
                                    nlohmann::json extra) const {
  nlohmann::json structured = {
      {"ok", false}, {"errorClass", error_class}, {"error", message}};
  if (extra.is_object()) {
    for (auto& [key, value] : extra.items()) {
      structured[key] = value;
    }
  }
  std::string text = message;
  if (structured.contains("approvalId") &&
      structured.at("approvalId").is_string()) {
    text += " (approvalId: " +
            structured.at("approvalId").get<std::string>() + ")";
  }
  return {{"content",
           nlohmann::json::array(
               {{{"type", "text"}, {"text", std::move(text)}}})},
          {"structuredContent", std::move(structured)},
          {"isError", true}};
}

nlohmann::json McpServer::dispatch(const McpServerTool& tool,
                                   nlohmann::json arguments) {
  const nlohmann::json request = {{"jsonrpc", "2.0"},
                                  {"id", 1},
                                  {"method", tool.rpc_method},
                                  {"params", std::move(arguments)}};
  const std::optional<nlohmann::json> response = dispatcher_.handle(request);
  if (!response.has_value()) {
    return tool_error("empty_response",
                      "the RPC dispatcher returned no response for " +
                          tool.rpc_method);
  }
  if (response->contains("error")) {
    const nlohmann::json& error = response->at("error");
    const int code = error.value("code", 0);
    const std::string message =
        error.value("message", std::string("RPC call failed"));
    nlohmann::json extra = {
        {"rpcCode", code},
        {"rpcError",
         std::string(rpc::error_code_name(
             static_cast<rpc::ErrorCode>(code)))}};
    if (error.contains("data") && !error.at("data").is_null()) {
      extra["data"] = error.at("data");
      const nlohmann::json& data = error.at("data");
      if (data.is_object() && data.value("needsConfirmation", false)) {
        extra["approvalRequired"] = true;
        extra["nextActions"] =
            data.value("nextActions", nlohmann::json::array());
      }
    }
    return tool_error("rpc_error", message, std::move(extra));
  }

  nlohmann::json result = response->value("result", nlohmann::json());
  nlohmann::json structured =
      result.is_object() ? result : nlohmann::json{{"result", result}};
  return {{"content",
           nlohmann::json::array(
               {{{"type", "text"}, {"text", result.dump(2)}}})},
          {"structuredContent", std::move(structured)},
          {"isError", false}};
}

nlohmann::json McpServer::call_tool(const std::string& name,
                                    nlohmann::json arguments) {
  const McpServerTool* tool = find_tool(name);
  if (tool == nullptr) {
    return tool_error("unknown_tool", "unknown tool: " + name);
  }
  if (!arguments.is_object()) {
    arguments = nlohmann::json::object();
  }

  const McpToolApproval approval = effective_approval(*tool, arguments);
  if (approval == McpToolApproval::Deny) {
    return tool_error("approval_denied",
                      "the approval policy denies " + name,
                      {{"tool", name}, {"approvalRequired", true}});
  }
  if (approval == McpToolApproval::Confirm) {
    const bool approved_flag =
        options_.accept_approved_flag && bool_arg(arguments, "approved");
    const std::string approval_id = string_arg(arguments, "approvalId");
    if (!approved_flag) {
      if (!approval_id.empty()) {
        const auto& decided = dispatcher_.approvals().decided();
        const auto it = std::find_if(
            decided.begin(), decided.end(), [&](const auto& record) {
              return record.first.id == approval_id;
            });
        if (it != decided.end()) {
          if (it->first.tool != name) {
            return tool_error("approval_mismatch",
                              "approval " + approval_id +
                                  " was issued for " + it->first.tool,
                              {{"approvalId", approval_id},
                               {"tool", name},
                               {"approvalTool", it->first.tool}});
          }
          if (it->second != supervisor::ApprovalOutcome::Approved) {
            return tool_error("approval_denied",
                              "approval " + approval_id + " was denied",
                              {{"approvalId", approval_id}, {"tool", name}});
          }
          arguments["approved"] = true;
        } else if (dispatcher_.approvals()
                       .find_pending(approval_id)
                       .has_value()) {
          return tool_error("approval_pending",
                            "approval " + approval_id + " is still pending",
                            {{"approvalId", approval_id},
                             {"tool", name},
                             {"approvalRequired", true}});
        } else {
          return tool_error("approval_not_found",
                            "approval not found: " + approval_id,
                            {{"approvalId", approval_id}, {"tool", name}});
        }
      } else {
        supervisor::ApprovalRequest request;
        request.id = "mcp_appr_" + std::to_string(next_approval_id_++);
        request.tool = name;
        request.arguments = arguments;
        request.reason = tool->approval_reason;
        request.session_id = string_arg(arguments, "sessionId",
                                        dispatcher_.default_session_id());
        const supervisor::ApprovalOutcome outcome =
            dispatcher_.approvals().request(request);
        if (outcome != supervisor::ApprovalOutcome::Approved) {
          return tool_error(
              "approval_required",
              "approval required before running " + name,
              {{"approvalId", request.id},
               {"tool", name},
               {"approvalRequired", true},
               {"reason", request.reason},
               {"nextActions",
                nlohmann::json::array(
                    {"call approval_decide with decision approved",
                     "retry the tool with approvalId"})}});
        }
        arguments["approved"] = true;
      }
    }
  }

  if (tool->rpc_method != "approval.decide") {
    arguments.erase("approvalId");
  }
  return dispatch(*tool, std::move(arguments));
}

}  // namespace kantoku::mcp
