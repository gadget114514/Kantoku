// Regression probe: drives one real C++ component and prints a JSON result.
//
// Only the Hancho work backend is probed so far. It is dispatched exactly as
// the supervisor does it, but the hancho-cli runner points at the fake CLI
// (tests/regression/fake_hancho_cli.py) so the argv the backend emits can be
// checked without a live Hancho installation.
//
//   kantoku_regress_probe hancho-dispatch --request <json file> --cli <cmd...>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/exec/process.h"
#include "core/hancho/hancho.h"
#include "core/hancho/hancho_bridge.h"
#include "core/hancho/hancho_client.h"
#include "core/harness/builtin_harnesses.h"
#include "core/harness/harness_registry.h"
#include "core/harness/resolve.h"
#include "core/supervisor/boundary_guard.h"
#include "core/supervisor/hancho_work_backend.h"
#include "core/supervisor/policy.h"
#include "core/supervisor/runtime.h"
#include "core/supervisor/supervisor_loop.h"
#include "core/supervisor/work_backend.h"
#include "core/tools/builtin_tools.h"
#include "core/tools/tool_registry.h"
#include "platform/platform.h"

namespace fs = std::filesystem;

namespace {

int usage() {
  std::cerr << "usage: kantoku_regress_probe <hancho-dispatch|tool-security|role-separation> "
               "--request <json file> [--cli <command...>]\n";
  return 2;
}

std::string string_value(const nlohmann::json& value, const char* key) {
  if (value.contains(key) && value.at(key).is_string()) {
    return value.at(key).get<std::string>();
  }
  return {};
}

std::vector<std::string> string_list(const nlohmann::json& value,
                                    const char* key) {
  std::vector<std::string> out;
  if (value.contains(key) && value.at(key).is_array()) {
    for (const auto& item : value.at(key)) {
      if (item.is_string()) {
        out.push_back(item.get<std::string>());
      }
    }
  }
  return out;
}

int hancho_dispatch(const fs::path& request_file,
                    const std::vector<std::string>& cli) {
  nlohmann::json request_json = nlohmann::json::object();
  {
    std::ifstream in(request_file, std::ios::binary);
    if (!in) {
      std::cerr << "cannot open request file: "
                << kantoku::platform::path_to_utf8(request_file) << "\n";
      return 2;
    }
    try {
      in >> request_json;
    } catch (const std::exception& error) {
      std::cerr << "invalid request JSON: " << error.what() << "\n";
      return 2;
    }
  }

  const fs::path data_dir = request_file.parent_path() / "hancho-data";
  std::error_code ec;
  fs::create_directories(data_dir, ec);

  kantoku::hancho::HanchoSettings settings;
  settings.mode = kantoku::hancho::HanchoMode::On;
  settings.enabled = true;
  settings.detected = true;
  settings.data_dir = data_dir;
  settings.data_dir_source = "option";
  settings.poll_interval_ms = 10;

  std::unique_ptr<kantoku::exec::IProcessRunner> process =
      kantoku::exec::make_process_runner();
  if (process == nullptr) {
    std::cerr << "unable to create the process runner\n";
    return 2;
  }
  kantoku::hancho::HanchoCommandRunner runner =
      kantoku::hancho::make_cli_runner(*process, cli, data_dir);
  kantoku::hancho::HanchoBridge bridge(settings, runner);

  kantoku::supervisor::DispatchRequest request;
  request.task_ids = string_list(request_json, "taskIds");
  request.worker = string_value(request_json, "worker");
  request.model = string_value(request_json, "model");
  request.backend = string_value(request_json, "backend");
  request.goal = string_value(request_json, "goal");
  request.title = string_value(request_json, "title");
  request.queue = string_value(request_json, "queue");
  request.bt = string_value(request_json, "bt");
  request.session_id = string_value(request_json, "sessionId");

  kantoku::supervisor::HanchoWorkBackend backend(bridge, runner);
  std::string error;
  const kantoku::supervisor::WorkRef ref = backend.dispatch(request, &error);

  nlohmann::json output = {
      {"ok", !ref.id.empty()},
      {"ref", ref.id.empty()
                  ? nlohmann::json()
                  : nlohmann::json{{"backend", ref.backend}, {"id", ref.id}}},
      {"error", error}};
  std::cout << output.dump() << "\n";
  return 0;
}

bool read_json_file(const fs::path& path, nlohmann::json* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::cerr << "cannot open request file: "
              << kantoku::platform::path_to_utf8(path) << "\n";
    return false;
  }
  try {
    in >> *out;
  } catch (const std::exception& error) {
    std::cerr << "invalid request JSON: " << error.what() << "\n";
    return false;
  }
  return true;
}

nlohmann::json tool_result_json(const kantoku::tools::ToolResult& result) {
  return {{"ok", result.ok},
          {"errorClass", result.error_class},
          {"error", result.error},
          {"content", result.content}};
}

int tool_security(const fs::path& request_file) {
  nlohmann::json req = nlohmann::json::object();
  if (!read_json_file(request_file, &req)) {
    return 2;
  }
  const fs::path base = request_file.parent_path();
  const fs::path workspace = base / "workspace";
  const fs::path denied_dir = workspace / "secrets";
  std::error_code ec;
  fs::create_directories(workspace / "doc", ec);
  fs::create_directories(denied_dir, ec);
  {
    std::ofstream f(denied_dir / "token.txt", std::ios::binary);
    f << "SECRET_TOKEN_VALUE\n";
  }
  {
    std::ofstream f(workspace / "doc" / "note.txt", std::ios::binary);
    f << "hello\n";
  }

  kantoku::tools::ToolRegistry registry;
  kantoku::tools::register_builtin_tools(registry, {});

  kantoku::tools::ToolContext ctx;
  ctx.workspace = workspace;
  ctx.data_dir = base / ".kantoku";
  ctx.denied_dirs = {denied_dir};
  kantoku::platform::append_private_dir_deny(&ctx.denied_dirs);

  const fs::path private_file =
      kantoku::platform::resolve_private_dir() / "api_keys.json";
  const std::string private_utf8 =
      kantoku::platform::path_to_utf8(private_file);

  const auto run = [&](const std::string& tool, const nlohmann::json& args) {
    return tool_result_json(registry.invoke(tool, args, ctx));
  };

  nlohmann::json output = {
      {"ok", true},
      {"readPrivate", run("read", {{"path", private_utf8}})},
      {"writePrivate",
       run("write", {{"path", private_utf8}, {"content", "pwn"}})},
      {"editPrivate",
       run("edit",
           {{"path", private_utf8}, {"oldText", "a"}, {"newText", "b"}})},
      {"bashPrivate",
       run("bash", {{"command", "type \"" + private_utf8 + "\""}})},
      {"readTraversal", run("read", {{"path", "../outside.txt"}})},
      {"writeTraversal",
       run("write", {{"path", "../outside.txt"}, {"content", "x"}})},
      {"readDenied", run("read", {{"path", "secrets/token.txt"}})},
      {"writeDenied",
       run("write", {{"path", "secrets/new.txt"}, {"content", "x"}})},
      {"readAllowed", run("read", {{"path", "doc/note.txt"}})},
  };
  std::cout << output.dump() << "\n";
  return 0;
}

nlohmann::json resolved_summary(const kantoku::harness::ResolvedHarness& r) {
  nlohmann::json tools = nlohmann::json::array();
  for (const auto& t : r.tools.tools()) {
    tools.push_back(t.name);
  }
  return {
      {"id", r.id},
      {"driver", r.driver},
      {"modelRole", r.model_role},
      {"tools", tools},
      {"writeScopeEmpty", r.permissions.write_scope_empty},
      {"allowOutsidePath", r.permissions.allow_outside_path},
      {"oneActionPerTurn", r.loop.one_action_per_turn},
      {"maxTurns", r.loop.max_turns},
  };
}

int role_separation(const fs::path& request_file) {
  nlohmann::json req = nlohmann::json::object();
  if (!read_json_file(request_file, &req)) {
    return 2;
  }
  const fs::path workspace = request_file.parent_path() / "workspace";
  std::error_code ec;
  fs::create_directories(workspace / "doc", ec);
  fs::create_directories(workspace / "src", ec);

  kantoku::tools::ToolRegistry all_tools;
  kantoku::tools::register_builtin_tools(all_tools, {});

  const auto builtins = kantoku::harness::builtin_harnesses();
  const auto find_builtin = [&](const std::string& id) {
    for (const auto& h : builtins) {
      if (h.id == id) return h;
    }
    return builtins.front();
  };

  kantoku::harness::ResolveInputs ws_inputs;
  ws_inputs.all_tools = &all_tools;
  ws_inputs.workspace = workspace;
  ws_inputs.session_write_dirs = {workspace};

  kantoku::harness::ResolveInputs src_only_inputs = ws_inputs;
  src_only_inputs.session_write_dirs = {workspace / "src"};

  kantoku::supervisor::PolicyEngine policy;
  kantoku::supervisor::PolicyContext pctx;
  pctx.current_session_id = "ses_sup";

  kantoku::supervisor::SupervisorBoundaryGuard guard;
  const auto exec_redirect = guard.inspect_exec("echo hi > out.txt", 5000);
  const auto exec_destructive = guard.inspect_exec("git push origin main", 5000);
  const auto exec_readonly = guard.inspect_exec("git status", 5000);

  kantoku::supervisor::SupervisorLoopOptions sup_opts;
  sup_opts.workspace = workspace;
  sup_opts.harness =
      kantoku::harness::resolve(find_builtin("supervisor"), ws_inputs);
  kantoku::supervisor::SupervisorLoop sup_loop({}, sup_opts);
  const std::string sup_harness_exec_policy(
      kantoku::supervisor::policy_decision_name(
          sup_loop.policy().evaluate("exec", nlohmann::json::object(), pctx)
              .decision));

  nlohmann::json output = {
      {"ok", true},
      {"coding",
       resolved_summary(kantoku::harness::resolve(find_builtin("coding"), ws_inputs))},
      {"designWithWorkspaceWrite",
       resolved_summary(kantoku::harness::resolve(find_builtin("design"), ws_inputs))},
      {"designWithSrcOnlyWrite",
       resolved_summary(
           kantoku::harness::resolve(find_builtin("design"), src_only_inputs))},
      {"supervisor",
       resolved_summary(
           kantoku::harness::resolve(find_builtin("supervisor"), ws_inputs))},
      {"policyPatch",
       std::string(kantoku::supervisor::policy_decision_name(
           policy.evaluate("patch", nlohmann::json::object(), pctx).decision))},
      {"policyWriteDefault",
       std::string(kantoku::supervisor::policy_decision_name(
           policy.evaluate("write", nlohmann::json::object(), pctx).decision))},
      {"policySessionArchive",
       std::string(kantoku::supervisor::policy_decision_name(
           policy.evaluate("session_manage", {{"action", "archive"}}, pctx)
               .decision))},
      {"supervisorHarnessExecPolicy", sup_harness_exec_policy},
      {"guardRedirectAllowed", exec_redirect.allowed},
      {"guardDestructiveAllowed", exec_destructive.allowed},
      {"guardReadonlyAllowed", exec_readonly.allowed},
  };
  std::cout << output.dump() << "\n";
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
  if (args.empty()) {
    return usage();
  }
  const std::string subcommand = args.front();

  fs::path request_file;
  std::vector<std::string> cli;
  for (std::size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--request") {
      if (++i >= args.size()) {
        return usage();
      }
      request_file = kantoku::platform::path_from_utf8(args[i]);
    } else if (args[i] == "--cli") {
      for (++i; i < args.size(); ++i) {
        cli.push_back(args[i]);
      }
    } else {
      return usage();
    }
  }
  if (request_file.empty()) {
    return usage();
  }
  if (subcommand == "hancho-dispatch") {
    if (cli.empty()) {
      return usage();
    }
    return hancho_dispatch(request_file, cli);
  }
  if (subcommand == "tool-security") {
    return tool_security(request_file);
  }
  if (subcommand == "role-separation") {
    return role_separation(request_file);
  }
  return usage();
}
