#include "core/tools/recall_tool.h"

#include <cstddef>
#include <string>
#include <utility>

namespace kantoku::tools {
namespace {

std::string string_arg(const nlohmann::json& arguments, const char* primary,
                       const char* alternate) {
  if (arguments.contains(primary) && arguments.at(primary).is_string()) {
    return arguments.at(primary).get<std::string>();
  }
  if (alternate != nullptr && arguments.contains(alternate) &&
      arguments.at(alternate).is_string()) {
    return arguments.at(alternate).get<std::string>();
  }
  return {};
}

std::size_t size_arg(const nlohmann::json& arguments, const char* primary,
                     const char* alternate, std::size_t fallback) {
  const nlohmann::json* value = nullptr;
  if (arguments.contains(primary)) {
    value = &arguments.at(primary);
  } else if (alternate != nullptr && arguments.contains(alternate)) {
    value = &arguments.at(alternate);
  }
  if (value == nullptr || !value->is_number_integer()) {
    return fallback;
  }
  const long long parsed = value->get<long long>();
  return parsed < 0 ? fallback : static_cast<std::size_t>(parsed);
}

}  // namespace

nlohmann::json memory_tool_parameters() {
  return nlohmann::json{
      {"type", "object"},
      {"properties",
       nlohmann::json{
           {"action",
            nlohmann::json{
                {"type", "string"},
                {"enum", nlohmann::json::array({"query"})},
                {"description", "Subcommand: query."}}},
           {"query",
            nlohmann::json{{"type", "string"},
                           {"description", "Free-form keywords to search for"}}},
           {"taskId",
            nlohmann::json{{"type", "string"},
                           {"description", "Restrict results to a Task ID"}}},
           {"jobId",
            nlohmann::json{{"type", "string"},
                           {"description", "Restrict results to a Job ID"}}},
           {"limit",
            nlohmann::json{{"type", "integer"},
                           {"minimum", 1},
                           {"description", "Maximum number of fragments"}}},
           {"contextLines",
            nlohmann::json{
                {"type", "integer"},
                {"minimum", 0},
                {"description", "Lines of context around each match"}}},
           {"maxBytes",
            nlohmann::json{
                {"type", "integer"},
                {"minimum", 1},
                {"description", "Total byte budget across all fragments"}}},
       }},
      {"required", nlohmann::json::array({"action"})},
      {"additionalProperties", false},
  };
}

ToolResult memory_tool(recall::RecallService& service,
                       const nlohmann::json& arguments) {
  if (!arguments.is_object()) {
    return ToolResult::failure("arguments must be an object",
                               "invalid_arguments");
  }
  const std::string action = string_arg(arguments, "action", nullptr);
  if (action.empty()) {
    return ToolResult::failure("memory requires action='query'",
                               "invalid_arguments");
  }
  if (action != "query") {
    return ToolResult::failure(
        "unknown memory action: " + action + " (expected 'query')",
        "invalid_arguments");
  }

  recall::RecallQuery query;
  query.text = string_arg(arguments, "query", "text");
  query.task_id = string_arg(arguments, "taskId", "task_id");
  query.job_id = string_arg(arguments, "jobId", "job_id");
  query.limit = size_arg(arguments, "limit", nullptr, query.limit);
  query.context_lines =
      size_arg(arguments, "contextLines", "context_lines", query.context_lines);
  query.max_bytes =
      size_arg(arguments, "maxBytes", "max_bytes", query.max_bytes);

  if (query.text.empty() && query.task_id.empty() && query.job_id.empty()) {
    return ToolResult::failure(
        "memory query requires query, taskId, or jobId", "invalid_arguments");
  }

  const recall::RecallResult result = service.search(query);

  nlohmann::json fragments = nlohmann::json::array();
  for (const auto& fragment : result.fragments) {
    fragments.push_back(nlohmann::json{
        {"sourceId", fragment.source_id},
        {"kind", fragment.kind},
        {"path", fragment.path},
        {"taskId", fragment.task_id},
        {"jobId", fragment.job_id},
        {"startLine", fragment.start_line},
        {"endLine", fragment.end_line},
        {"score", fragment.score},
        {"truncated", fragment.truncated},
        {"text", fragment.text},
    });
  }

  const nlohmann::json output{
      {"fragments", std::move(fragments)},
      {"totalBytes", result.total_bytes},
      {"documentsConsidered", result.documents_considered},
      {"maxBytes", query.max_bytes},
  };
  return ToolResult::success(output.dump());
}

ToolDefinition make_memory_tool(
    std::shared_ptr<recall::RecallService> service) {
  ToolDefinition definition;
  definition.name = "memory";
  definition.description =
      "Search the external log/session store with action='query' and return "
      "only the relevant fragments (with surrounding lines and a byte "
      "budget) instead of dumping full history.";
  definition.parameters = memory_tool_parameters();
  definition.handler = [service](const nlohmann::json& arguments,
                                 const ToolContext& context) {
    (void)context;
    if (service == nullptr) {
      return ToolResult::failure("recall service unavailable",
                                 "tool_unavailable");
    }
    return memory_tool(*service, arguments);
  };
  return definition;
}

void register_memory_tool(ToolRegistry& registry,
                          std::shared_ptr<recall::RecallService> service) {
  if (service == nullptr) {
    return;
  }
  registry.add(make_memory_tool(std::move(service)));
}

}  // namespace kantoku::tools
