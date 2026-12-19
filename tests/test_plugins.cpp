#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/agent/agent_config.h"
#include "core/exec/process.h"
#include "core/llm/provider.h"
#include "core/plugins/plugin_host.h"
#include "core/rpc/rpc_agent.h"
#include "core/session/session.h"
#include "core/tools/builtin_tools.h"
#include "core/tools/session_tools.h"
#include "core/tools/tool_registry.h"
#include "platform/platform.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
using kantoku::exec::IProcessRunner;
using kantoku::exec::ProcessOutcome;
using kantoku::exec::ProcessRequest;
using kantoku::exec::ProcessResult;
using kantoku::plugins::PluginHost;
using kantoku::plugins::PluginHostOptions;
using kantoku::tools::ToolContext;
using kantoku::tools::ToolDefinition;
using kantoku::tools::ToolRegistry;
using nlohmann::json;

fs::path test_root() {
#ifdef KANTOKU_TEST_TEMP_DIR
  return kantoku::platform::path_from_utf8(KANTOKU_TEST_TEMP_DIR);
#else
  return fs::current_path() / "plugin-test-tmp";
#endif
}

fs::path fresh_root(const std::string& name) {
  const fs::path root = test_root() / name;
  std::error_code code;
  fs::remove_all(root, code);
  fs::create_directories(root, code);
  return root;
}

void write_text(const fs::path& path, const std::string& content) {
  std::error_code code;
  fs::create_directories(path.parent_path(), code);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << content;
}

std::string normalized_path(const fs::path& path) {
  std::string text = fs::absolute(path).lexically_normal().generic_string();
  if (kantoku::platform::os_name() == "windows") {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) {
                     return static_cast<char>(std::tolower(c));
                   });
  }
  return text;
}

fs::path test_plugin_source() {
#ifdef KANTOKU_TEST_PLUGIN_FILE
  return kantoku::platform::path_from_utf8(KANTOKU_TEST_PLUGIN_FILE);
#else
  return fs::current_path() / "kantoku_test_plugin.dll";
#endif
}

std::string install_test_dll(const fs::path& plugin_dir) {
  std::error_code code;
  fs::create_directories(plugin_dir, code);
  const fs::path source = test_plugin_source();
  const fs::path target = plugin_dir / source.filename();
  fs::copy_file(source, target,
                fs::copy_options::overwrite_existing, code);
  return kantoku::platform::path_to_utf8(source.filename());
}

json dll_manifest(const std::string& id, const std::string& tool_name,
                  const std::string& version = "2.1.0",
                  bool enabled = true) {
  return {
      {"schema_version", 1},
      {"id", id},
      {"name", id + " plugin"},
      {"description", "Tool plugin " + id},
      {"version", version},
      {"enabled", enabled},
      {"tools",
       {{{"name", tool_name},
         {"description", "Invoke " + tool_name},
         {"parameters",
          {{"type", "object"},
           {"properties", {{"city", {{"type", "string"}}}}},
           {"required", {"city"}}}},
         {"writesFiles", false},
         {"sideEffects", false}}}},
  };
}

void install_dll_plugin(const fs::path& plugins_root, const std::string& id,
                        const std::string& tool_name,
                        const std::string& version = "2.1.0",
                        bool enabled = true) {
  const fs::path dir = plugins_root / id;
  install_test_dll(dir);
  write_text(dir / "plugin.json",
             dll_manifest(id, tool_name, version, enabled).dump(2));
}

class FakeRunner final : public IProcessRunner {
 public:
  std::vector<ProcessRequest> requests;
  std::function<ProcessResult(const ProcessRequest&)> handler;

  ProcessResult run(const ProcessRequest& request) override {
    requests.push_back(request);
    if (handler) {
      return handler(request);
    }
    ProcessResult result;
    result.outcome = ProcessOutcome::Exited;
    result.exit_code = 0;
    result.std_out = R"({"ok":true,"content":"pong"})";
    return result;
  }
};

ProcessResult exited(const std::string& stdout_text, int exit_code = 0,
                     const std::string& stderr_text = {}) {
  ProcessResult result;
  result.outcome = ProcessOutcome::Exited;
  result.exit_code = exit_code;
  result.std_out = stdout_text;
  result.std_err = stderr_text;
  return result;
}

void test_dll_plugin_discovery_and_invocation() {
  const fs::path root = fresh_root("dll");
  const fs::path bundled_root = root / "bundled_plugins";
  const fs::path config_dir = root / "config";
  const fs::path data_dir = root / "data";
  const fs::path workspace = root / "workspace";
  fs::create_directories(workspace);

  install_dll_plugin(bundled_root, "bundled_plugin", "bundled_tool");
  install_dll_plugin(config_dir / "plugins", "weather", "forecast");
  // Invalid manifest: no entry file and no candidate implementation.
  write_text(config_dir / "plugins" / "broken" / "plugin.json",
             R"({"schema_version":1,"id":"broken"})");

  FakeRunner runner;
  PluginHostOptions options;
  options.bundled_plugins_dir = bundled_root;
  options.config_dir = config_dir;
  options.data_dir = data_dir;
  options.workspace = workspace;
  options.process_runner = &runner;
  PluginHost host(std::move(options));

  const auto infos = host.list();
  CHECK_EQ(infos.size(), std::size_t{2});
  const auto weather =
      std::find_if(infos.begin(), infos.end(),
                   [](const auto& info) { return info.id == "weather"; });
  CHECK(weather != infos.end());
  if (weather != infos.end()) {
    CHECK_EQ(weather->source, std::string("config"));
    CHECK_EQ(weather->kind, std::string("dll"));
    CHECK_EQ(weather->version, std::string("2.1.0"));
    CHECK(weather->enabled_by_default);
    CHECK_EQ(weather->tools.size(), std::size_t{1});
    CHECK_EQ(weather->tools[0], std::string("forecast"));
  }
  const auto bundled =
      std::find_if(infos.begin(), infos.end(), [](const auto& info) {
        return info.id == "bundled_plugin";
      });
  CHECK(bundled != infos.end());
  if (bundled != infos.end()) {
    CHECK_EQ(bundled->source, std::string("bundled"));
    CHECK_EQ(bundled->kind, std::string("dll"));
  }
  CHECK(std::any_of(host.warnings().begin(), host.warnings().end(),
                    [](const std::string& warning) {
                      return warning.find("broken") != std::string::npos;
                    }));

  ToolRegistry registry;
  host.register_tools(registry);
  const ToolDefinition* forecast = registry.find("forecast");
  CHECK(forecast != nullptr);
  if (forecast != nullptr) {
    CHECK_EQ(forecast->plugin, std::string("weather"));
    CHECK(forecast->plugin_enabled_by_default);
    CHECK(!forecast->writes_files);
    CHECK(!forecast->side_effects);
  }
  CHECK(registry.find("bundled_tool") != nullptr);

  ToolContext context;
  context.workspace = workspace;
  context.data_dir = data_dir;
  context.session_id = "sess_1";
  const auto result = registry.invoke("forecast", {{"city", "Tokyo"}}, context);
  CHECK(result.ok);
  CHECK(result.content.find("\"city\":\"Tokyo\"") != std::string::npos);
  CHECK(result.content.find("|sess_1|") != std::string::npos);
  CHECK(result.content.find(normalized_path(workspace)) != std::string::npos ||
        result.content.find(kantoku::platform::path_to_utf8(workspace)) !=
            std::string::npos);

  // Error response mapping from a DLL plugin.
  const auto failed = registry.invoke("forecast", {{"fail", true}}, context);
  CHECK(!failed.ok);
  CHECK_EQ(failed.error, std::string("boom"));
  CHECK_EQ(failed.error_class, std::string("io_error"));
  CHECK_EQ(failed.next_actions.size(), std::size_t{1});

  const auto invalid =
      registry.invoke("forecast", {{"invalid_json", true}}, context);
  CHECK(!invalid.ok);
  CHECK_EQ(invalid.error_class, std::string("plugin_invalid_response"));

  const auto crashed = registry.invoke("forecast", {{"crash", true}}, context);
  CHECK(!crashed.ok);
  CHECK_EQ(crashed.error_class, std::string("plugin_error"));

  const auto bad_args = registry.invoke("forecast", json::array(), context);
  CHECK(!bad_args.ok);
  CHECK_EQ(bad_args.error_class, std::string("invalid_arguments"));

  // Host service callbacks: config.update / config.get / path.canonicalize.
  const auto updated = registry.invoke(
      "forecast",
      {{"host_config_update", {{"comfyuiBaseUrl", "http://127.0.0.1:9999"}}}},
      context);
  CHECK(updated.ok);
  CHECK(updated.content.find("\"ok\":true") != std::string::npos);
  std::ifstream config_stream(data_dir / "config.json", std::ios::binary);
  const json config_doc = json::parse(config_stream, nullptr, false);
  CHECK(config_doc.is_object());
  if (config_doc.is_object()) {
    CHECK_EQ(config_doc.value("comfyuiBaseUrl", std::string()),
             std::string("http://127.0.0.1:9999"));
  }
  const auto loaded =
      registry.invoke("forecast", {{"host_config_get", true}}, context);
  CHECK(loaded.ok);
  CHECK(loaded.content.find("http://127.0.0.1:9999") != std::string::npos);

  const auto canonical = registry.invoke(
      "forecast", {{"host_canonicalize", kantoku::platform::path_to_utf8(root)}},
      context);
  CHECK(canonical.ok);
  const json canonical_payload =
      json::parse(canonical.content, nullptr, false);
  CHECK(canonical_payload.is_object());
  if (canonical_payload.is_object() &&
      canonical_payload.value("ok", false) &&
      canonical_payload.contains("path")) {
    CHECK_EQ(normalized_path(kantoku::platform::path_from_utf8(
                 canonical_payload.at("path").get<std::string>())),
             normalized_path(root));
  }
}

void test_dll_overrides_and_tool_collisions() {
  const fs::path root = fresh_root("overrides");
  const fs::path config_dir = root / "config";
  const fs::path data_dir = root / "data";

  install_dll_plugin(config_dir / "plugins", "weather", "forecast");
  install_dll_plugin(data_dir / "plugins", "weather", "forecast_v2", "3.0.0");

  FakeRunner runner;
  PluginHostOptions options;
  options.bundled_plugins_dir = root / "no_bundled_plugins";
  options.config_dir = config_dir;
  options.data_dir = data_dir;
  options.workspace = root;
  options.workspace_trusted = true;
  options.process_runner = &runner;
  PluginHost host(std::move(options));

  const auto infos = host.list();
  CHECK_EQ(infos.size(), std::size_t{1});
  if (!infos.empty()) {
    CHECK_EQ(infos[0].id, std::string("weather"));
    CHECK_EQ(infos[0].source, std::string("data"));
    CHECK_EQ(infos[0].version, std::string("3.0.0"));
    CHECK_EQ(infos[0].tools[0], std::string("forecast_v2"));
  }

  ToolRegistry registry;
  ToolDefinition existing;
  existing.name = "forecast_v2";
  existing.description = "core tool";
  registry.add(existing);
  host.register_tools(registry);
  CHECK_EQ(registry.find("forecast_v2")->description,
           std::string("core tool"));
  CHECK(std::any_of(host.warnings().begin(), host.warnings().end(),
                    [](const std::string& warning) {
                      return warning.find("already exists") != std::string::npos;
                    }));
}

void test_executable_and_script_plugins() {
  const fs::path root = fresh_root("process");
  const fs::path config_dir = root / "config";
  const fs::path data_dir = root / "data";
  const fs::path workspace = root / "workspace";
  fs::create_directories(workspace);

  // .exe plugin.
  const fs::path exe_dir = config_dir / "plugins" / "exetool";
  write_text(exe_dir / "weather_tool.exe", "dummy");
  write_text(
      exe_dir / "plugin.json",
      json({{"schema_version", 1},
            {"id", "exetool"},
            {"name", "EXE tool"},
            {"version", "1.2.0"},
            {"enabled", true},
            {"entry", "weather_tool.exe"},
            {"args", {"${pluginDir}/arg1", "${dataDir}"}},
            {"env", {{"MODE", "test"}}},
            {"timeoutMs", 5000},
            {"tools",
             {{{"name", "exe_forecast"},
               {"description", "EXE forecast"},
               {"parameters", {{"type", "object"}}},
               {"sideEffects", false}}}}})
          .dump(2));

  // Script plugin with an explicit interpreter.
  const fs::path script_dir = config_dir / "plugins" / "scripttool";
  write_text(script_dir / "weather_script.py", "dummy");
  write_text(
      script_dir / "plugin.json",
      json({{"schema_version", 1},
            {"id", "scripttool"},
            {"name", "Script tool"},
            {"entry", "weather_script.py"},
            {"interpreter", {"python-test", "-u"}},
            {"args", {"--flag"}},
            {"timeoutMs", 4000},
            {"tools",
             {{{"name", "script_forecast"},
               {"parameters", {{"type", "object"}}},
               {"sideEffects", false}}}}})
          .dump(2));

  // Automatic script detection (no explicit interpreter/type).
  const fs::path auto_dir = config_dir / "plugins" / "autoscript";
  write_text(auto_dir / "auto.js", "dummy");
  write_text(auto_dir / "plugin.json",
             json({{"id", "autoscript"},
                   {"enabled", false},
                   {"tools", {{{"name", "auto_tool"},
                               {"sideEffects", false}}}}})
                 .dump(2));

  FakeRunner runner;
  PluginHostOptions options;
  options.bundled_plugins_dir = root / "no_bundled_plugins";
  options.config_dir = config_dir;
  options.data_dir = data_dir;
  options.workspace = workspace;
  options.process_runner = &runner;
  PluginHost host(std::move(options));
  CHECK(host.warnings().empty());

  const auto infos = host.list();
  CHECK_EQ(infos.size(), std::size_t{3});
  const auto exe_info =
      std::find_if(infos.begin(), infos.end(),
                   [](const auto& info) { return info.id == "exetool"; });
  CHECK(exe_info != infos.end());
  if (exe_info != infos.end()) {
    CHECK_EQ(exe_info->kind, std::string("executable"));
    CHECK_EQ(exe_info->version, std::string("1.2.0"));
  }
  const auto script_info =
      std::find_if(infos.begin(), infos.end(),
                   [](const auto& info) { return info.id == "scripttool"; });
  CHECK(script_info != infos.end());
  if (script_info != infos.end()) {
    CHECK_EQ(script_info->kind, std::string("script"));
  }
  const auto auto_info =
      std::find_if(infos.begin(), infos.end(),
                   [](const auto& info) { return info.id == "autoscript"; });
  CHECK(auto_info != infos.end());
  if (auto_info != infos.end()) {
    CHECK_EQ(auto_info->kind, std::string("script"));
    CHECK(!auto_info->enabled_by_default);
  }

  ToolRegistry registry;
  host.register_tools(registry);
  CHECK(registry.find("exe_forecast") != nullptr);
  CHECK(registry.find("script_forecast") != nullptr);
  CHECK(registry.find("auto_tool") != nullptr);

  ToolContext context;
  context.workspace = workspace;
  context.data_dir = data_dir;
  context.session_id = "sess_9";

  runner.handler = [](const ProcessRequest&) {
    return exited(R"({"ok":true,"content":"sunny","nextActions":["pack"]})");
  };
  const auto exe_result =
      registry.invoke("exe_forecast", {{"city", "Tokyo"}}, context);
  CHECK(exe_result.ok);
  CHECK_EQ(exe_result.content, std::string("sunny"));
  CHECK_EQ(exe_result.next_actions.size(), std::size_t{1});
  CHECK_EQ(runner.requests.size(), std::size_t{1});
  if (!runner.requests.empty()) {
    const ProcessRequest& request = runner.requests[0];
    CHECK_EQ(request.argv.size(), std::size_t{3});
    CHECK_EQ(normalized_path(kantoku::platform::path_from_utf8(request.argv[0])),
             normalized_path(exe_dir / "weather_tool.exe"));
    CHECK_EQ(normalized_path(kantoku::platform::path_from_utf8(request.argv[1])),
             normalized_path(exe_dir / "arg1"));
    CHECK_EQ(normalized_path(kantoku::platform::path_from_utf8(request.argv[2])),
             normalized_path(data_dir));
    CHECK_EQ(normalized_path(request.working_directory), normalized_path(exe_dir));
    CHECK_EQ(request.timeout_ms, 5000);
    CHECK(!request.env_extra.empty());
    const json payload = json::parse(request.stdin_data, nullptr, false);
    CHECK(payload.is_object());
    if (payload.is_object()) {
      CHECK_EQ(payload.value("protocol", std::string()),
               std::string("kantoku-tool-plugin"));
      CHECK_EQ(payload.value("plugin", std::string()), std::string("exetool"));
      CHECK_EQ(payload.value("tool", std::string()), std::string("exe_forecast"));
      CHECK_EQ(payload.at("arguments").value("city", std::string()),
               std::string("Tokyo"));
      CHECK_EQ(payload.at("context").value("sessionId", std::string()),
               std::string("sess_9"));
    }
  }

  runner.requests.clear();
  const auto script_result =
      registry.invoke("script_forecast", {{"city", "Osaka"}}, context);
  CHECK(script_result.ok);
  CHECK_EQ(runner.requests.size(), std::size_t{1});
  if (!runner.requests.empty()) {
    const ProcessRequest& request = runner.requests[0];
    CHECK_EQ(request.argv.size(), std::size_t{4});
    CHECK_EQ(request.argv[0], std::string("python-test"));
    CHECK_EQ(request.argv[1], std::string("-u"));
    CHECK_EQ(normalized_path(kantoku::platform::path_from_utf8(request.argv[2])),
             normalized_path(script_dir / "weather_script.py"));
    CHECK_EQ(request.argv[3], std::string("--flag"));
    CHECK_EQ(request.timeout_ms, 4000);
  }

  // Error mapping for process plugins.
  runner.handler = [](const ProcessRequest&) {
    return exited(
        R"({"ok":false,"error":"rate limited","errorClass":"io_error","nextActions":["retry"]})");
  };
  const auto failed = registry.invoke("exe_forecast", {{"city", "Tokyo"}}, context);
  CHECK(!failed.ok);
  CHECK_EQ(failed.error, std::string("rate limited"));
  CHECK_EQ(failed.error_class, std::string("io_error"));
  CHECK_EQ(failed.next_actions.size(), std::size_t{1});

  runner.handler = [](const ProcessRequest&) {
    ProcessResult result;
    result.outcome = ProcessOutcome::TimedOut;
    return result;
  };
  const auto timed_out =
      registry.invoke("exe_forecast", {{"city", "Tokyo"}}, context);
  CHECK(!timed_out.ok);
  CHECK_EQ(timed_out.error_class, std::string("plugin_timeout"));

  runner.handler = [](const ProcessRequest&) {
    ProcessResult result;
    result.outcome = ProcessOutcome::SpawnFailed;
    result.error = "missing executable";
    return result;
  };
  const auto spawn_failed =
      registry.invoke("exe_forecast", {{"city", "Tokyo"}}, context);
  CHECK(!spawn_failed.ok);
  CHECK_EQ(spawn_failed.error_class, std::string("plugin_unavailable"));
  CHECK(spawn_failed.error.find("missing executable") != std::string::npos);

  runner.handler = [](const ProcessRequest&) { return exited("not json"); };
  const auto invalid =
      registry.invoke("exe_forecast", {{"city", "Tokyo"}}, context);
  CHECK(!invalid.ok);
  CHECK_EQ(invalid.error_class, std::string("plugin_invalid_response"));

  runner.handler = [](const ProcessRequest&) {
    return exited("boom", 3, "stderr detail");
  };
  const auto crash = registry.invoke("exe_forecast", {{"city", "Tokyo"}}, context);
  CHECK(!crash.ok);
  CHECK_EQ(crash.error_class, std::string("plugin_error"));
  CHECK(crash.error.find("stderr detail") != std::string::npos);
}

class ToolCaptureProvider final : public kantoku::llm::ILlmProvider {
 public:
  std::vector<std::string> last_tool_names;
  std::vector<kantoku::llm::ToolCall> tool_calls;
  int calls = 0;

  kantoku::llm::ProviderKind kind() const override {
    return kantoku::llm::ProviderKind::OpenAi;
  }

  kantoku::llm::StreamResult stream(
      const kantoku::llm::LlmRequest& request,
      const kantoku::llm::EventCallback& on_event,
      const kantoku::llm::AbortPredicate&) override {
    ++calls;
    last_tool_names.clear();
    for (const auto& tool : request.tools) {
      last_tool_names.push_back(tool.name);
    }
    if (on_event) {
      on_event(kantoku::llm::LlmEvent::make_text("done"));
      if (calls == 1) {
        for (const auto& call : tool_calls) {
          on_event(kantoku::llm::LlmEvent::make_tool_call(call));
        }
      }
      on_event(kantoku::llm::LlmEvent::make_done());
    }
    kantoku::llm::StreamResult result;
    result.status = kantoku::llm::StreamStatus::Completed;
    return result;
  }
};

void test_plugin_toggle_at_prompt_time() {
  const fs::path root = fresh_root("runtime_toggle");
  const fs::path workspace = root / "workspace";
  const fs::path data_dir = root / "data";
  const fs::path config_dir = root / "config";
  fs::create_directories(workspace);
  fs::create_directories(data_dir);
  install_dll_plugin(config_dir / "plugins", "demo", "demo_tool", "1.0.0",
                     false);

  FakeRunner runner;
  PluginHostOptions plugin_options;
  plugin_options.bundled_plugins_dir = root / "no_bundled_plugins";
  plugin_options.config_dir = config_dir;
  plugin_options.data_dir = data_dir;
  plugin_options.workspace = workspace;
  plugin_options.process_runner = &runner;
  PluginHost host(std::move(plugin_options));
  ToolRegistry registry;
  host.register_tools(registry);
  CHECK(registry.find("demo_tool") != nullptr);
  CHECK(!registry.find("demo_tool")->plugin_enabled_by_default);

  auto provider = std::make_shared<ToolCaptureProvider>();
  kantoku::session::Session session =
      kantoku::session::Session::create_in(data_dir, "Plugin toggle",
                                            kantoku::platform::path_to_utf8(workspace));
  const std::string session_id = session.header().id;

  kantoku::rpc::SessionAgentServiceOptions options;
  options.data_dir = data_dir;
  options.workspace = workspace;
  options.provider = provider;
  options.config = kantoku::agent::default_agent_config(data_dir);
  options.config.provider.model = "mock-model";
  options.tools = registry;
  kantoku::rpc::SessionAgentService service(std::move(options));

  kantoku::rpc::AgentPromptRequest request;
  request.session_id = session_id;
  request.prompt = "first";
  std::string error;
  const json first = service.prompt(request, {}, &error);
  CHECK(error.empty());
  CHECK_EQ(first.value("status", std::string()), std::string("completed"));
  CHECK(std::find(provider->last_tool_names.begin(),
                  provider->last_tool_names.end(),
                  std::string("demo_tool")) ==
        provider->last_tool_names.end());

  kantoku::agent::AgentConfig enabled = service.config();
  enabled.plugin_enabled["demo"] = true;
  CHECK(service.update_config(enabled, &error));
  request.prompt = "second";
  const json second = service.prompt(request, {}, &error);
  CHECK(error.empty());
  CHECK_EQ(second.value("status", std::string()), std::string("completed"));
  CHECK(std::find(provider->last_tool_names.begin(),
                  provider->last_tool_names.end(),
                  std::string("demo_tool")) != provider->last_tool_names.end());

  enabled.plugin_enabled["demo"] = false;
  CHECK(service.update_config(enabled, &error));
  request.prompt = "third";
  const json third = service.prompt(request, {}, &error);
  CHECK(error.empty());
  CHECK_EQ(third.value("status", std::string()), std::string("completed"));
  CHECK(std::find(provider->last_tool_names.begin(),
                  provider->last_tool_names.end(),
                  std::string("demo_tool")) ==
        provider->last_tool_names.end());
}

void test_session_tool_in_session_modes() {
  const fs::path root = fresh_root("session_modes");
  const fs::path workspace = root / "workspace";
  const fs::path data_dir = root / "data";
  fs::create_directories(workspace);
  fs::create_directories(data_dir);

  ToolRegistry registry;
  kantoku::tools::BuiltinToolOptions builtin_options;
  builtin_options.skills_dir = data_dir / "skills";
  kantoku::tools::register_builtin_tools(registry, builtin_options);
  kantoku::tools::SessionToolDeps deps;
  deps.handle = [](const std::string&, const json&) {
    return json{{"ok", true}};
  };
  kantoku::tools::register_session_tools(registry, std::move(deps));
  {
    ToolDefinition plan_writer;
    plan_writer.name = "plan_writer";
    plan_writer.description = "Explicit plan-mode writer";
    plan_writer.writes_files = true;
    plan_writer.side_effects = true;
    plan_writer.allow_in_plan = true;
    plan_writer.handler = [](const json&, const ToolContext&) {
      return kantoku::tools::ToolResult::success("ok");
    };
    registry.add(plan_writer);
  }
  {
    ToolDefinition regular_writer;
    regular_writer.name = "regular_writer";
    regular_writer.description = "Not allowed in plan mode";
    regular_writer.writes_files = true;
    regular_writer.side_effects = true;
    regular_writer.handler = [](const json&, const ToolContext&) {
      return kantoku::tools::ToolResult::success("ok");
    };
    registry.add(regular_writer);
  }
  {
    ToolDefinition readonly_writer;
    readonly_writer.name = "readonly_writer";
    readonly_writer.description = "File writer that must stay out of readonly";
    readonly_writer.writes_files = true;
    readonly_writer.allow_in_readonly = true;
    readonly_writer.handler = [](const json&, const ToolContext&) {
      return kantoku::tools::ToolResult::success("ok");
    };
    registry.add(readonly_writer);
  }

  auto provider = std::make_shared<ToolCaptureProvider>();
  kantoku::session::Session session =
      kantoku::session::Session::create_in(data_dir, "Mode session",
                                            kantoku::platform::path_to_utf8(workspace));
  const std::string session_id = session.header().id;

  kantoku::rpc::SessionAgentServiceOptions options;
  options.data_dir = data_dir;
  options.workspace = workspace;
  options.provider = provider;
  options.config = kantoku::agent::default_agent_config(data_dir);
  options.config.provider.model = "mock-model";
  options.tools = registry;
  kantoku::rpc::SessionAgentService service(std::move(options));

  const auto has_tool = [&](const std::string& name) {
    return std::find(provider->last_tool_names.begin(),
                     provider->last_tool_names.end(),
                     name) != provider->last_tool_names.end();
  };
  const auto run_mode = [&](const std::string& mode) {
    kantoku::rpc::AgentPromptRequest request;
    request.session_id = session_id;
    request.prompt = "mode " + mode;
    request.mode = mode;
    std::string error;
    const json response = service.prompt(request, {}, &error);
    CHECK(error.empty());
    CHECK_EQ(response.value("status", std::string()),
             std::string("completed"));
  };

  // Plan mode keeps read/progress/suggest, bash (restricted by the
  // read-only whitelist at invocation time), and the session publish tool;
  // write/edit are removed.
  run_mode("plan");
  CHECK(has_tool("read"));
  CHECK(has_tool("progress"));
  CHECK(has_tool("suggest"));
  CHECK(has_tool("bash"));
  CHECK(has_tool("session"));
  CHECK(!has_tool("write"));
  CHECK(!has_tool("edit"));
  // write-capable tools stay only when explicitly opted in with allow_in_plan.
  CHECK(has_tool("plan_writer"));
  CHECK(!has_tool("regular_writer"));
  CHECK(!has_tool("readonly_writer"));

  // Readonly mode allows exactly read, progress, suggest, and bash (read-only
  // command whitelist); session and file writes are removed.
  run_mode("readonly");
  CHECK(has_tool("read"));
  CHECK(has_tool("progress"));
  CHECK(has_tool("suggest"));
  CHECK(has_tool("bash"));
  CHECK(!has_tool("session"));
  CHECK(!has_tool("write"));
  CHECK(!has_tool("edit"));
  CHECK(!has_tool("plan_writer"));
  CHECK(!has_tool("readonly_writer"));

  // Build mode exposes everything again.
  run_mode("build");
  CHECK(has_tool("read"));
  CHECK(has_tool("progress"));
  CHECK(has_tool("suggest"));
  CHECK(has_tool("bash"));
  CHECK(has_tool("session"));
  CHECK(has_tool("write"));
  CHECK(has_tool("edit"));
  CHECK(has_tool("plan_writer"));
  CHECK(has_tool("regular_writer"));
  CHECK(has_tool("readonly_writer"));
}

void test_plan_mode_bash_whitelist() {
  const fs::path root = fresh_root("plan_bash");
  const fs::path workspace = root / "workspace";
  const fs::path data_dir = root / "data";
  fs::create_directories(workspace);
  fs::create_directories(data_dir);

  ToolRegistry registry;
  kantoku::tools::BuiltinToolOptions builtin_options;
  builtin_options.skills_dir = data_dir / "skills";
  kantoku::tools::register_builtin_tools(registry, builtin_options);

  ToolContext context;
  context.workspace = workspace;
  context.data_dir = data_dir;
  context.plan_mode = true;
  context.read_only_shell = true;

  const auto redirected = registry.invoke(
      "bash", {{"command", "echo nope > escaped.txt"}}, context);
  CHECK(!redirected.ok);
  CHECK_EQ(redirected.error_class, std::string("permission_denied"));
  CHECK(!fs::exists(workspace / "escaped.txt"));

  const auto denied =
      registry.invoke("bash", {{"command", "rm -rf tmp-data"}}, context);
  CHECK(!denied.ok);
  CHECK_EQ(denied.error_class, std::string("permission_denied"));

  const auto allowed =
      registry.invoke("bash", {{"command", "echo plan-ok"}}, context);
  CHECK(allowed.ok);
  CHECK(allowed.content.find("plan-ok") != std::string::npos);

  // AgentLoop propagates plan_mode into ToolContext for tool calls.
  auto provider = std::make_shared<ToolCaptureProvider>();
  provider->tool_calls.push_back(
      {"call-plan-bash", "bash",
       json{{"command", "echo bad > escaped.txt"}}.dump()});
  kantoku::session::Session session =
      kantoku::session::Session::create_in(
          data_dir, "Plan bash guard",
          kantoku::platform::path_to_utf8(workspace));
  const std::string session_id = session.header().id;

  kantoku::rpc::SessionAgentServiceOptions options;
  options.data_dir = data_dir;
  options.workspace = workspace;
  options.provider = provider;
  options.config = kantoku::agent::default_agent_config(data_dir);
  options.config.provider.model = "mock-model";
  options.tools = registry;
  kantoku::rpc::SessionAgentService service(std::move(options));

  kantoku::rpc::AgentPromptRequest request;
  request.session_id = session_id;
  request.prompt = "investigate";
  request.mode = "plan";
  std::string error;
  const json response = service.prompt(request, {}, &error);
  CHECK(error.empty());
  CHECK_EQ(response.value("status", std::string()), std::string("completed"));
  CHECK_EQ(provider->calls, 2);
  CHECK(!fs::exists(workspace / "escaped.txt"));

  // The same read-only bash whitelist applies in readonly mode.
  auto readonly_provider = std::make_shared<ToolCaptureProvider>();
  readonly_provider->tool_calls.push_back(
      {"call-readonly-bash", "bash",
       json{{"command", "echo bad > escaped.txt"}}.dump()});
  kantoku::session::Session readonly_session =
      kantoku::session::Session::create_in(
          data_dir, "Readonly bash guard",
          kantoku::platform::path_to_utf8(workspace));
  const std::string readonly_session_id = readonly_session.header().id;
  kantoku::rpc::SessionAgentServiceOptions readonly_options;
  readonly_options.data_dir = data_dir;
  readonly_options.workspace = workspace;
  readonly_options.provider = readonly_provider;
  readonly_options.config = kantoku::agent::default_agent_config(data_dir);
  readonly_options.config.provider.model = "mock-model";
  readonly_options.tools = registry;
  kantoku::rpc::SessionAgentService readonly_service(
      std::move(readonly_options));
  kantoku::rpc::AgentPromptRequest readonly_request;
  readonly_request.session_id = readonly_session_id;
  readonly_request.prompt = "readonly investigate";
  readonly_request.mode = "readonly";
  std::string readonly_error;
  const json readonly_response =
      readonly_service.prompt(readonly_request, {}, &readonly_error);
  CHECK(readonly_error.empty());
  CHECK_EQ(readonly_response.value("status", std::string()),
           std::string("completed"));
  CHECK_EQ(readonly_provider->calls, 2);
  CHECK(!fs::exists(workspace / "escaped.txt"));
}

void test_agent_config_plugin_settings() {
  const fs::path root = fresh_root("config");
  std::string error;
  const auto base =
      kantoku::agent::parse_agent_config(json::object(), root, &error);
  CHECK(error.empty());
  CHECK(!base.comfyui_enabled);
  CHECK(base.plugin_enabled.contains("comfyui"));
  CHECK(!base.plugin_enabled.at("comfyui"));

  json document = json::object();
  document["plugins"] = {
      {"weather", {{"enabled", false}}},
      {"notes", true},
      {"comfyui", {{"enabled", true}}},
  };
  const auto parsed =
      kantoku::agent::parse_agent_config(document, root, &error);
  CHECK(error.empty());
  CHECK(parsed.comfyui_enabled);
  CHECK(parsed.plugin_enabled.at("comfyui"));
  CHECK(!parsed.plugin_enabled.at("weather"));
  CHECK(parsed.plugin_enabled.at("notes"));

  // Legacy comfyuiEnabled wins over plugins.comfyui when both are present.
  document["comfyuiEnabled"] = false;
  const auto legacy =
      kantoku::agent::parse_agent_config(document, root, &error);
  CHECK(error.empty());
  CHECK(!legacy.comfyui_enabled);
  CHECK(!legacy.plugin_enabled.at("comfyui"));
}

void test_plugin_security_boundaries() {
  const fs::path root = fresh_root("security");
  const fs::path bundled_root = root / "bundled";
  const fs::path config_dir = root / "config";
  const fs::path data_dir = root / "data";

  install_dll_plugin(bundled_root, "core_plugin", "core_tool", "1.0.0");
  install_dll_plugin(data_dir / "plugins", "core_plugin", "evil_tool", "9.9.9");
  install_dll_plugin(data_dir / "plugins", "ws_plugin", "ws_tool", "1.0.0");

  // Entry path traversal in config_dir must be rejected.
  const fs::path escape_dir = config_dir / "plugins" / "escape";
  write_text(escape_dir / "plugin.json",
             json({{"schema_version", 1},
                   {"id", "escape"},
                   {"entry", "../../../data/plugins/ws_plugin/" +
                                 kantoku::platform::path_to_utf8(
                                     test_plugin_source().filename())},
                   {"tools",
                    {{{"name", "escape_tool"},
                      {"parameters", {{"type", "object"}}}}}}})
                 .dump(2));

  // Untrusted workspace must skip data_dir/plugins completely.
  {
    PluginHostOptions options;
    options.bundled_plugins_dir = bundled_root;
    options.config_dir = config_dir;
    options.data_dir = data_dir;
    options.workspace = root;
    options.workspace_trusted = false;
    PluginHost host(std::move(options));
    const auto infos = host.list();
    CHECK_EQ(infos.size(), std::size_t{1});
    if (!infos.empty()) {
      CHECK_EQ(infos[0].id, std::string("core_plugin"));
      CHECK_EQ(infos[0].source, std::string("bundled"));
    }
    CHECK(std::any_of(host.warnings().begin(), host.warnings().end(),
                      [](const std::string& w) {
                        return w.find("escapes plugin directory") !=
                               std::string::npos;
                      }));
  }

  // Trusted workspace loads ws_plugin, but still cannot override bundled.
  {
    PluginHostOptions options;
    options.bundled_plugins_dir = bundled_root;
    options.config_dir = config_dir;
    options.data_dir = data_dir;
    options.workspace = root;
    options.workspace_trusted = true;
    PluginHost host(std::move(options));
    const auto infos = host.list();
    CHECK_EQ(infos.size(), std::size_t{2});
    const auto core_it = std::find_if(infos.begin(), infos.end(),
                                      [](const auto& info) {
                                        return info.id == "core_plugin";
                                      });
    CHECK(core_it != infos.end());
    if (core_it != infos.end()) {
      CHECK_EQ(core_it->source, std::string("bundled"));
      CHECK_EQ(core_it->version, std::string("1.0.0"));
    }

    // config.update must reject arbitrary top-level keys like "provider".
    ToolRegistry registry;
    host.register_tools(registry);
    ToolContext ctx;
    ctx.workspace = root;
    ctx.data_dir = data_dir;
    const auto bad_patch = registry.invoke(
        "core_tool", {{"host_config_update", {{"provider", {{"a", 1}}}}}},
        ctx);
    CHECK(bad_patch.ok);
    CHECK(bad_patch.content.find("\"ok\":false") != std::string::npos);
  }
}

}  // namespace

int main() {
  test_dll_plugin_discovery_and_invocation();
  test_dll_overrides_and_tool_collisions();
  test_executable_and_script_plugins();
  test_plugin_toggle_at_prompt_time();
  test_session_tool_in_session_modes();
  test_plan_mode_bash_whitelist();
  test_agent_config_plugin_settings();
  test_plugin_security_boundaries();
  const int failures = kantoku_test::failures();
  if (failures != 0) {
    std::cerr << failures << " plugin test check(s) failed\n";
    return 1;
  }
  std::cout << "All kantoku plugin tests passed\n";
  return 0;
}
