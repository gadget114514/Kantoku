#include "core/supervisor/tool_set.h"

#include <nlohmann/json.hpp>

namespace kantoku::supervisor {
namespace {

llm::LlmTool make_tool(const char* name, const char* description,
                       nlohmann::json parameters) {
  llm::LlmTool tool;
  tool.name = name;
  tool.description = description;
  tool.parameters = std::move(parameters);
  return tool;
}

}  // namespace

std::vector<llm::LlmTool> supervisor_tool_definitions() {
  std::vector<llm::LlmTool> tools;

  tools.push_back(make_tool(
      "read", "Read a file inside the workspace with an explicit line range.",
      {{"type", "object"},
       {"properties",
        {{"path", {{"type", "string"}}},
         {"start_line", {{"type", "integer"}, {"minimum", 1}}},
         {"end_line", {{"type", "integer"}, {"minimum", 1}}}}},
       {"required", nlohmann::json::array({"path"})},
       {"additionalProperties", false}}));

  tools.push_back(make_tool(
      "write",
      "Create or overwrite a file. Only doc/, the plan folder and (when Hancho "
      "is enabled) .hancho/instructions/ are writable.",
      {{"type", "object"},
       {"properties",
        {{"path", {{"type", "string"}}},
         {"content", {{"type", "string"}}}}},
       {"required", nlohmann::json::array({"path", "content"})},
       {"additionalProperties", false}}));

  tools.push_back(make_tool(
      "edit",
      "Replace one exact, unique oldText with newText in a file. Only doc/, the "
      "plan folder and (when Hancho is enabled) .hancho/instructions/ are "
      "writable.",
      {{"type", "object"},
       {"properties",
        {{"path", {{"type", "string"}}},
         {"oldText", {{"type", "string"}}},
         {"newText", {{"type", "string"}}}}},
       {"required", nlohmann::json::array({"path", "oldText", "newText"})},
       {"additionalProperties", false}}));

  tools.push_back(make_tool(
      "dispatch",
      "Dispatch work to a worker backend. Omit backend to use the default "
      "(hancho when available, else session). Provide goal/title for a new "
      "worker, or taskIds for existing tasks.",
      {{"type", "object"},
       {"properties",
        {{"backend", {{"type", "string"}, {"enum", nlohmann::json::array({"session", "hancho"})}}},
         {"goal", {{"type", "string"}}},
         {"title", {{"type", "string"}}},
         {"taskIds", {{"type", "array"}, {"items", {{"type", "string"}}}}},
         {"queue",
          {{"type", "string"},
           {"description",
            "hancho backend: path of a jobs file for `taskqueue add --file`"}}},
         {"bt",
          {{"type", "string"},
           {"description",
            "hancho backend: path of a behavior tree file for `bt start --file` "
            "(write it under .hancho/ first)"}}},
         {"worker", {{"type", "string"}}},
         {"model", {{"type", "string"}}}}},
       {"additionalProperties", false}}));

  tools.push_back(make_tool(
      "wait",
      "Wait for dispatched work. The harness sleeps until the work finishes or "
      "the timeout elapses; do not poll.",
      {{"type", "object"},
       {"properties",
        {{"ids", {{"type", "array"}, {"items", {{"type", "string"}}}}},
         {"backend", {{"type", "string"}}},
         {"timeout_sec", {{"type", "integer"}, {"minimum", 1}}}}},
       {"required", nlohmann::json::array({"timeout_sec"})},
       {"additionalProperties", false}}));

  tools.push_back(make_tool(
      "status",
      "Compact status of dispatched work: state, summary and the report "
      "Status: line. Raw worker logs are never returned.",
      {{"type", "object"},
       {"properties",
        {{"id", {{"type", "string"}}}, {"backend", {{"type", "string"}}}}},
       {"additionalProperties", false}}));

  tools.push_back(make_tool(
      "resolve", "Answer a worker escalation with an answer and rationale.",
      {{"type", "object"},
       {"properties",
        {{"escalationId", {{"type", "string"}}},
         {"answer", {{"type", "string"}}},
         {"rationale", {{"type", "string"}}}}},
       {"required",
        nlohmann::json::array({"escalationId", "answer", "rationale"})},
       {"additionalProperties", false}}));

  return tools;
}

ProtocolSchema supervisor_protocol_schema(bool allow_write) {
  ProtocolSchema schema;
  schema.allowed_tools = {"read", "dispatch", "wait", "status", "resolve"};
  schema.forbidden_tools.clear();
  if (allow_write) {
    schema.allowed_tools.push_back("write");
    schema.allowed_tools.push_back("edit");
  } else {
    schema.forbidden_tools = {"write", "edit", "patch"};
  }
  schema.work_dispatch = true;
  return schema;
}

}  // namespace kantoku::supervisor
