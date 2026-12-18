#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/agent/agent_config.h"
#include "core/harness/builtin_harnesses.h"
#include "core/harness/harness.h"
#include "core/harness/harness_registry.h"
#include "core/harness/resolve.h"
#include "core/tools/tool_registry.h"
#include "platform/platform.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
using kantoku::harness::ExecPermission;
using kantoku::harness::HarnessDefinition;
using kantoku::harness::HarnessRegistry;
using kantoku::harness::LoadOptions;
using kantoku::harness::ResolveInputs;
using kantoku::harness::ResolvedHarness;
using kantoku::harness::WritePermission;
using kantoku::tools::ToolDefinition;
using kantoku::tools::ToolRegistry;
using nlohmann::json;

fs::path unique_dir(const std::string& name) {
  const auto dir = fs::path(KANTOKU_TEST_TEMP_DIR) / ("harness_" + name);
  std::error_code code;
  fs::remove_all(dir, code);
  fs::create_directories(dir, code);
  return dir;
}

void write_file(const fs::path& path, const std::string& content) {
  std::error_code code;
  fs::create_directories(path.parent_path(), code);
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << content;
}

std::string lower_text(const fs::path& path) {
  std::string text = path.lexically_normal().generic_string();
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(std::tolower(c));
                 });
  return text;
}

bool same_path(const fs::path& left, const fs::path& right) {
  std::error_code code;
  const auto left_canonical = fs::weakly_canonical(left, code);
  const auto right_canonical = fs::weakly_canonical(right, code);
  return lower_text(left_canonical) == lower_text(right_canonical);
}

bool contains_path(const std::vector<fs::path>& paths, const fs::path& wanted) {
  return std::any_of(paths.begin(), paths.end(),
                     [&wanted](const fs::path& path) {
                       return same_path(path, wanted);
                     });
}

ToolRegistry make_registry(std::initializer_list<const char*> names) {
  ToolRegistry registry;
  for (const char* name : names) {
    ToolDefinition definition;
    definition.name = name;
    definition.description = std::string("description for ") + name;
    registry.add(std::move(definition));
  }
  return registry;
}

bool has_tool(const ToolRegistry& registry, std::string_view name) {
  return registry.find(name) != nullptr;
}

HarnessDefinition builtin(std::string_view id) {
  for (const auto& definition : kantoku::harness::builtin_harnesses()) {
    if (definition.id == id) {
      return definition;
    }
  }
  return HarnessDefinition{};
}

void test_parse_valid() {
  const json document = json::parse(R"json({
    "schema_version": 1,
    "id": "my-harness_1",
    "label": "My Harness",
    "extends": "coding",
    "driver": "supervisor",
    "model_role": "design",
    "prompt": {
      "template": "design.md",
      "include_skills_index": false,
      "include_tool_summary": false
    },
    "tools": { "allow": ["read", "mcp:*"], "deny": ["bash"] },
    "permissions": {
      "write": "scoped",
      "write_scope": ["doc/", "${plan_dir}"],
      "exec": "read_only"
    },
    "context": {
      "brief": true,
      "foreign_tool_blocks": "summarize",
      "topic_shift": "off"
    },
    "compaction": {
      "trigger_ratio": 0.5,
      "keep_recent_messages": 3,
      "summary_focus": "progress"
    },
    "loop": {
      "max_turns": 7,
      "one_action_per_turn": true,
      "max_consecutive_same_action": 2
    },
    "ui": { "color": "red", "icon": "star", "order": 5 }
  })json");

  std::string error = "not cleared";
  const auto parsed = kantoku::harness::parse_harness(document, &error);
  CHECK(parsed.has_value());
  CHECK(error.empty());
  if (!parsed.has_value()) {
    return;
  }
  CHECK_EQ(parsed->schema_version, 1);
  CHECK_EQ(parsed->id, std::string("my-harness_1"));
  CHECK_EQ(parsed->label, std::string("My Harness"));
  CHECK_EQ(parsed->extends, std::string("coding"));
  CHECK_EQ(parsed->driver, std::string("supervisor"));
  CHECK_EQ(parsed->model_role, std::string("design"));
  CHECK_EQ(parsed->prompt.template_name, std::string("design.md"));
  CHECK(!parsed->prompt.include_skills_index);
  CHECK(!parsed->prompt.include_tool_summary);
  CHECK_EQ(parsed->tools.allow.size(), std::size_t(2));
  CHECK_EQ(parsed->tools.deny.size(), std::size_t(1));
  CHECK(parsed->permissions.write == WritePermission::Scoped);
  CHECK_EQ(parsed->permissions.write_scope.size(), std::size_t(2));
  CHECK(parsed->permissions.exec == ExecPermission::ReadOnly);
  CHECK(parsed->context.brief);
  CHECK_EQ(parsed->context.foreign_tool_blocks, std::string("summarize"));
  CHECK_EQ(parsed->context.topic_shift, std::string("off"));
  CHECK_EQ(parsed->compaction.trigger_ratio, 0.5);
  CHECK_EQ(parsed->compaction.keep_recent_messages, std::size_t(3));
  CHECK_EQ(parsed->compaction.summary_focus, std::string("progress"));
  CHECK_EQ(parsed->loop.max_turns, 7);
  CHECK(parsed->loop.one_action_per_turn);
  CHECK_EQ(parsed->loop.max_consecutive_same_action, 2);
  CHECK_EQ(parsed->ui.color, std::string("red"));
  CHECK_EQ(parsed->ui.order, 5);
}

void test_parse_invalid() {
  const auto expect_invalid = [](const json& document, const char* label) {
    std::string error;
    const auto parsed = kantoku::harness::parse_harness(document, &error);
    if (parsed.has_value()) {
      std::cerr << "FAIL expected invalid harness: " << label << "\n";
      ++kantoku_test::failures();
      return;
    }
    CHECK(!error.empty());
  };

  expect_invalid(json::array(), "not an object");
  expect_invalid({{"schema_version", 2}, {"id", "x"}}, "schema_version");
  expect_invalid({{"schema_version", 1}}, "missing id");
  expect_invalid({{"id", "Bad Id"}}, "id pattern");
  expect_invalid({{"id", ""}}, "empty id");
  expect_invalid({{"id", "ok"}, {"driver", "worker"}}, "driver enum");
  expect_invalid({{"id", "ok"}, {"permissions", {{"write", "all"}}}},
                 "write enum");
  expect_invalid({{"id", "ok"}, {"permissions", {{"exec", "sometimes"}}}},
                 "exec enum");
  expect_invalid({{"id", "ok"}, {"context", {{"topic_shift", "maybe"}}}},
                 "topic_shift enum");
  expect_invalid({{"id", "ok"}, {"context", {{"foreign_tool_blocks", "drop"}}}},
                 "foreign_tool_blocks enum");
  expect_invalid({{"id", "ok"}, {"compaction", {{"summary_focus", "other"}}}},
                 "summary_focus enum");
  expect_invalid({{"id", "ok"}, {"compaction", {{"trigger_ratio", 1.5}}}},
                 "trigger ratio");
  expect_invalid({{"id", "ok"}, {"tools", {{"allow", "read"}}}},
                 "allow array");
  expect_invalid({{"id", "ok"}, {"prompt", {{"include_skills_index", "yes"}}}},
                 "prompt bool");
  expect_invalid({{"id", "ok"}, {"loop", {{"max_turns", -1}}}}, "max turns");
}

void test_extends_merge() {
  const json base = json::parse(R"json({
    "schema_version": 1,
    "id": "base",
    "label": "Base",
    "tools": { "allow": ["read"], "deny": ["bash"] },
    "permissions": { "write": "scoped", "write_scope": ["doc/"] },
    "ui": { "color": "red", "icon": "circle", "order": 3 }
  })json");
  const json overlay = json::parse(R"json({
    "id": "child",
    "extends": "base",
    "tools": { "deny": ["write"] },
    "permissions": { "exec": "none" },
    "ui": { "color": "blue" }
  })json");

  const json merged = kantoku::harness::merge_harness_json(base, overlay);
  std::string error;
  const auto parsed = kantoku::harness::parse_harness(merged, &error);
  CHECK(parsed.has_value());
  if (!parsed.has_value()) {
    return;
  }
  CHECK_EQ(parsed->id, std::string("child"));
  CHECK_EQ(parsed->label, std::string("Base"));
  CHECK_EQ(parsed->tools.allow.size(), std::size_t(1));
  CHECK_EQ(parsed->tools.deny.size(), std::size_t(1));
  CHECK_EQ(parsed->tools.deny[0], std::string("write"));
  CHECK(parsed->permissions.write == WritePermission::Scoped);
  CHECK_EQ(parsed->permissions.write_scope.size(), std::size_t(1));
  CHECK(parsed->permissions.exec == ExecPermission::None);
  CHECK_EQ(parsed->ui.color, std::string("blue"));
  CHECK_EQ(parsed->ui.icon, std::string("circle"));
  CHECK_EQ(parsed->ui.order, 3);
}

void test_registry_override_order() {
  const fs::path root = unique_dir("registry");
  const fs::path data_dir = root / "data";
  const fs::path workspace = root / "workspace";

  write_file(data_dir / "harnesses" / "10_coding.json",
             R"json({"schema_version": 1, "id": "coding", "loop": {"max_turns": 20}})json");
  write_file(data_dir / "harnesses" / "20_custom.json",
             R"json({"schema_version": 1, "id": "custom", "label": "Custom", "extends": "coding", "ui": {"order": 5}})json");
  write_file(data_dir / "harnesses" / "30_broken.json", R"json({ not json)json");
  write_file(data_dir / "harnesses" / "40_invalid.json",
             R"json({"schema_version": 1, "id": "invalid", "permissions": {"write": "everything"}})json");
  write_file(workspace / ".kantoku" / "harnesses" / "coding.json",
             R"json({"schema_version": 1, "id": "coding", "loop": {"max_turns": 30}})json");

  std::vector<std::string> errors;
  LoadOptions options;
  options.data_dir = data_dir;
  options.workspace = workspace;
  options.workspace_trusted = false;

  const HarnessRegistry registry = HarnessRegistry::load(options, &errors);
  const HarnessDefinition* coding = registry.find("coding");
  CHECK(coding != nullptr);
  if (coding != nullptr) {
    CHECK_EQ(coding->loop.max_turns, 20);
  }
  const HarnessDefinition* custom = registry.find("custom");
  CHECK(custom != nullptr);
  if (custom != nullptr) {
    CHECK_EQ(custom->loop.max_turns, 20);
    CHECK_EQ(custom->prompt.template_name, std::string("coding"));
    CHECK_EQ(custom->ui.order, 5);
  }
  CHECK_EQ(errors.size(), std::size_t(2));

  errors.clear();
  options.workspace_trusted = true;
  const HarnessRegistry trusted = HarnessRegistry::load(options, &errors);
  const HarnessDefinition* trusted_coding = trusted.find("coding");
  CHECK(trusted_coding != nullptr);
  if (trusted_coding != nullptr) {
    CHECK_EQ(trusted_coding->loop.max_turns, 30);
  }
}

void test_registry_list_order() {
  std::vector<std::string> errors;
  const HarnessRegistry registry =
      HarnessRegistry::load(LoadOptions{}, &errors);
  CHECK(errors.empty());
  const auto list = registry.list();
  CHECK_EQ(list.size(), std::size_t(3));
  if (list.size() == 3) {
    CHECK_EQ(list[0]->id, std::string("supervisor"));
    CHECK_EQ(list[1]->id, std::string("design"));
    CHECK_EQ(list[2]->id, std::string("coding"));
  }
}

void test_builtin_topic_shift() {
  CHECK_EQ(builtin("supervisor").context.topic_shift, std::string("off"));
  CHECK_EQ(builtin("design").context.topic_shift, std::string("suggest"));
  CHECK_EQ(builtin("coding").context.topic_shift, std::string("suggest"));
}

void test_tool_patterns() {
  using kantoku::harness::tool_pattern_matches;
  CHECK(tool_pattern_matches("mcp:*", "mcp"));
  CHECK(tool_pattern_matches("mcp:*", "mcp_enable"));
  CHECK(tool_pattern_matches("mcp:*", "mcp__server__tool"));
  CHECK(!tool_pattern_matches("mcp:*", "read"));
  CHECK(tool_pattern_matches("re?d", "read"));
  CHECK(tool_pattern_matches("mem*", "memory"));
  CHECK(!tool_pattern_matches("read", "reader"));
}

void test_tool_filtering() {
  const ToolRegistry registry =
      make_registry({"read", "write", "bash", "mcp", "mcp_enable",
                     "mcp__server__tool", "memory"});
  HarnessDefinition definition;
  definition.id = "filter";
  definition.tools.allow = {"read", "mcp:*"};
  definition.tools.deny = {"mcp_enable"};

  ResolveInputs inputs;
  inputs.all_tools = &registry;
  const ResolvedHarness resolved = kantoku::harness::resolve(definition, inputs);

  CHECK(has_tool(resolved.tools, "read"));
  CHECK(has_tool(resolved.tools, "mcp"));
  CHECK(has_tool(resolved.tools, "mcp__server__tool"));
  CHECK(!has_tool(resolved.tools, "mcp_enable"));
  CHECK(!has_tool(resolved.tools, "write"));
  CHECK(!has_tool(resolved.tools, "bash"));
}

void test_permission_narrowing() {
  const fs::path workspace = unique_dir("permissions");
  const fs::path doc = workspace / "doc";
  const fs::path src = workspace / "src";
  const fs::path plans = workspace / "plans";
  std::error_code code;
  fs::create_directories(doc, code);
  fs::create_directories(src, code);
  fs::create_directories(plans, code);

  const ToolRegistry registry = make_registry({"read", "write", "edit", "bash"});
  ResolveInputs inputs;
  inputs.all_tools = &registry;
  inputs.workspace = workspace;
  inputs.session_read_dirs = {src};
  inputs.session_write_dirs = {doc, src};
  inputs.session_denied_dirs = {workspace / "secret"};
  inputs.variables["plan_dir"] = kantoku::platform::path_to_utf8(plans);

  HarnessDefinition definition;
  definition.id = "perms";

  // write none / exec none: write/edit/bash disappear, no outside approval.
  definition.permissions.write = WritePermission::None;
  definition.permissions.exec = ExecPermission::None;
  ResolvedHarness resolved = kantoku::harness::resolve(definition, inputs);
  CHECK(resolved.permissions.write_dirs.empty());
  CHECK(!has_tool(resolved.tools, "write"));
  CHECK(!has_tool(resolved.tools, "edit"));
  CHECK(!has_tool(resolved.tools, "bash"));
  CHECK(!resolved.permissions.allow_outside_path);

  // write session / exec full: session dirs pass through unchanged.
  definition.permissions.write = WritePermission::Session;
  definition.permissions.exec = ExecPermission::Full;
  resolved = kantoku::harness::resolve(definition, inputs);
  CHECK_EQ(resolved.permissions.write_dirs.size(), std::size_t(2));
  CHECK(has_tool(resolved.tools, "bash"));
  CHECK(has_tool(resolved.tools, "write"));
  CHECK(resolved.permissions.allow_outside_path);
  CHECK(contains_path(resolved.permissions.denied_dirs, workspace / "secret"));
  CHECK(contains_path(resolved.permissions.denied_dirs,
                      kantoku::platform::resolve_private_dir()));
  CHECK_EQ(resolved.permissions.exec, ExecPermission::Full);

  // write scoped: doc/ and ${plan_dir} intersect, src/sub falls inside src.
  definition.permissions.write = WritePermission::Scoped;
  definition.permissions.write_scope = {"doc/", "${plan_dir}", "src/sub"};
  inputs.session_write_dirs = {doc, src, plans};
  resolved = kantoku::harness::resolve(definition, inputs);
  CHECK_EQ(resolved.permissions.write_dirs.size(), std::size_t(3));
  CHECK(contains_path(resolved.permissions.write_dirs, doc));
  CHECK(contains_path(resolved.permissions.write_dirs, plans));
  CHECK(contains_path(resolved.permissions.write_dirs, src / "sub"));
  CHECK(!resolved.permissions.write_scope_empty);

  // write scoped: a parent scope narrows to the session directory.
  definition.permissions.write_scope = {"src"};
  inputs.session_write_dirs = {src / "nested"};
  resolved = kantoku::harness::resolve(definition, inputs);
  CHECK_EQ(resolved.permissions.write_dirs.size(), std::size_t(1));
  CHECK(contains_path(resolved.permissions.write_dirs, src / "nested"));

  // write scoped: no overlap yields an empty (denying) scope.
  definition.permissions.write_scope = {"other/"};
  resolved = kantoku::harness::resolve(definition, inputs);
  CHECK(resolved.permissions.write_dirs.empty());
  CHECK(resolved.permissions.write_scope_empty);

  // exec read_only keeps bash but records the restriction.
  definition.permissions.exec = ExecPermission::ReadOnly;
  resolved = kantoku::harness::resolve(definition, inputs);
  CHECK(has_tool(resolved.tools, "bash"));
  CHECK(resolved.permissions.exec == ExecPermission::ReadOnly);
}

void test_coding_prefix_matches_static() {
  const fs::path workspace = unique_dir("coding_prefix");
  const ToolRegistry registry = make_registry(
      {"memory", "bash", "read", "mcp", "edit", "write"});
  const std::vector<std::string> skills = {
      "alpha (C:/skills/alpha.md): first skill", "beta: second"};

  const HarnessDefinition coding = builtin("coding");
  CHECK_EQ(coding.id, std::string("coding"));

  ResolveInputs inputs;
  inputs.all_tools = &registry;
  inputs.workspace = workspace;
  inputs.skill_index_lines = skills;
  const ResolvedHarness resolved = kantoku::harness::resolve(coding, inputs);

  const std::string expected = kantoku::agent::build_static_system_prefix(
      kantoku::platform::path_to_utf8(workspace), skills);
  CHECK_EQ(resolved.system_prefix, expected);

  // Empty workspace and empty skill index keep the same current wording.
  ResolveInputs empty_inputs;
  empty_inputs.all_tools = &registry;
  const ResolvedHarness empty_resolved =
      kantoku::harness::resolve(coding, empty_inputs);
  const std::string empty_expected =
      kantoku::agent::build_static_system_prefix("", {});
  CHECK_EQ(empty_resolved.system_prefix, empty_expected);
}

void test_builtin_tool_sets() {
  const ToolRegistry registry =
      make_registry({"read", "write", "edit", "bash", "mcp", "memory",
                     "skill_load", "exec", "dispatch", "session_manage",
                     "session", "comfyui", "progress", "suggest_command"});
  ResolveInputs inputs;
  inputs.all_tools = &registry;
  inputs.workspace = unique_dir("builtin_tools");
  inputs.session_write_dirs = {inputs.workspace / "doc"};

  const ResolvedHarness supervisor =
      kantoku::harness::resolve(builtin("supervisor"), inputs);
  CHECK(!has_tool(supervisor.tools, "bash"));
  CHECK(has_tool(supervisor.tools, "write"));
  CHECK(has_tool(supervisor.tools, "edit"));
  CHECK(has_tool(supervisor.tools, "read"));
  CHECK(!has_tool(supervisor.tools, "exec"));
  CHECK(!has_tool(supervisor.tools, "progress"));
  CHECK(has_tool(supervisor.tools, "dispatch"));
  CHECK_EQ(supervisor.tools.size(), std::size_t(4));
  CHECK_EQ(supervisor.permissions.write_dirs.size(), std::size_t(1));
  CHECK(contains_path(supervisor.permissions.write_dirs,
                      inputs.workspace / "doc"));
  CHECK(supervisor.permissions.write == WritePermission::Scoped);
  CHECK(supervisor.permissions.exec == ExecPermission::None);
  CHECK(supervisor.permissions.allow_outside_path);
  CHECK_EQ(supervisor.loop.max_turns, 0);
  CHECK(supervisor.loop.one_action_per_turn);
  CHECK_EQ(supervisor.summary_focus, std::string("progress"));
  CHECK_EQ(supervisor.model_role, std::string("supervisor"));

  const ResolvedHarness design =
      kantoku::harness::resolve(builtin("design"), inputs);
  CHECK(has_tool(design.tools, "bash"));
  CHECK(has_tool(design.tools, "suggest_command"));
  CHECK(has_tool(design.tools, "write"));
  CHECK(has_tool(design.tools, "edit"));
  CHECK(has_tool(design.tools, "session"));
  CHECK(has_tool(design.tools, "comfyui"));
  CHECK(has_tool(design.tools, "progress"));
  CHECK(design.permissions.exec == ExecPermission::Full);
  CHECK(design.permissions.write == WritePermission::Scoped);
  CHECK_EQ(design.permissions.write_dirs.size(), std::size_t(1));
  CHECK(contains_path(design.permissions.write_dirs,
                      inputs.workspace / "doc"));
  CHECK_EQ(design.summary_focus, std::string("decisions"));

  const ResolvedHarness coding =
      kantoku::harness::resolve(builtin("coding"), inputs);
  CHECK(has_tool(coding.tools, "bash"));
  CHECK(has_tool(coding.tools, "write"));
  CHECK(has_tool(coding.tools, "edit"));
  CHECK(has_tool(coding.tools, "session"));
  CHECK(has_tool(coding.tools, "progress"));
  CHECK(coding.permissions.write == WritePermission::Session);
  CHECK(coding.permissions.exec == ExecPermission::Full);
  CHECK_EQ(coding.summary_focus, std::string("code_changes"));
  CHECK_EQ(coding.loop.max_turns, 0);
  CHECK_EQ(coding.compaction.trigger_ratio, 0.75);
  CHECK_EQ(coding.compaction.keep_recent_messages, std::size_t(6));

  // design with session write dirs that do not overlap doc/ or the plan
  // folder: an empty (denying) scope, never workspace-wide.
  ResolveInputs outside;
  outside.all_tools = &registry;
  outside.workspace = inputs.workspace;
  outside.session_write_dirs = {inputs.workspace / "src"};
  const ResolvedHarness design_outside =
      kantoku::harness::resolve(builtin("design"), outside);
  CHECK(design_outside.permissions.write_dirs.empty());
  CHECK(design_outside.permissions.write_scope_empty);
  CHECK(has_tool(design_outside.tools, "bash"));
}

}  // namespace

int run_harness_tests() {
  const int before = kantoku_test::failures();
  test_parse_valid();
  test_parse_invalid();
  test_extends_merge();
  test_registry_override_order();
  test_registry_list_order();
  test_builtin_topic_shift();
  test_tool_patterns();
  test_tool_filtering();
  test_permission_narrowing();
  test_coding_prefix_matches_static();
  test_builtin_tool_sets();
  return kantoku_test::failures() - before;
}
