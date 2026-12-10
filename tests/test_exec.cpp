#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/exec/json_transfer.h"
#include "core/exec/log_store.h"
#include "core/exec/projection.h"
#include "core/exec/sandbox.h"
#include "core/exec/stream_json.h"
#include "core/exec/text.h"
#include "platform/platform.h"
#include "test_support.h"

namespace {

using namespace kantoku::exec;

Path test_root() {
#ifdef KANTOKU_TEST_TEMP_DIR
  return kantoku::platform::path_from_utf8(KANTOKU_TEST_TEMP_DIR);
#else
  return std::filesystem::current_path() / "test-tmp";
#endif
}

void test_text_normalization() {
  const std::string bom = "\xEF\xBB\xBFhello\r\nworld\r\n";
  const std::string normalized = normalize_utf8_output(bom);
  CHECK_EQ(normalized, std::string("hello\nworld\n"));

  const std::vector<std::string> lines = split_lines("a\nb\r\nc");
  CHECK_EQ(lines.size(), std::size_t{3});
  CHECK_EQ(lines[0], std::string("a"));
  CHECK_EQ(lines[1], std::string("b\r"));
  CHECK_EQ(lines[2], std::string("c"));
}

void test_output_projection() {
  std::string raw;
  for (int i = 0; i < 400; ++i) {
    raw += "build line ";
    raw += std::to_string(i);
    raw += "\n";
  }
  raw += "FINAL ERROR: linker failed\n";

  ProjectionOptions options;
  options.max_bytes = 320;
  options.head_lines = 2;
  options.tail_lines = 6;
  options.full_log_path = Path("C:/logs/exec-1.log");

  const ProjectedOutput projected = project_output(raw, options);
  CHECK(projected.truncated);
  CHECK(projected.text.size() <= options.max_bytes);
  CHECK(projected.text.find("FINAL ERROR: linker failed") != std::string::npos);
  CHECK(projected.text.find("full log") != std::string::npos);
  CHECK(projected.text.find("exec-1.log") != std::string::npos);
  CHECK(projected.text.find("build line 200") == std::string::npos);

  nlohmann::json document = {
      {"id", "task-1"},
      {"state", "done"},
      {"exitCode", 0},
      {"summary", "ok"},
      {"error", nullptr},
      {"noise", "drop-me"},
  };
  ProjectionOptions json_options;
  json_options.json_projection = true;
  json_options.json_fields = {"id", "state", "exitCode", "summary", "error"};
  json_options.max_bytes = 4096;

  const ProjectedOutput json_projected =
      project_output(document.dump(), json_options);
  CHECK(json_projected.json_projected);
  const nlohmann::json parsed = nlohmann::json::parse(json_projected.text);
  CHECK_EQ(parsed.at("id").get<std::string>(), std::string("task-1"));
  CHECK_EQ(parsed.at("state").get<std::string>(), std::string("done"));
  CHECK_EQ(parsed.at("exitCode").get<int>(), 0);
  CHECK(parsed.contains("summary"));
  CHECK(parsed.contains("error"));
  CHECK(!parsed.contains("noise"));
}

void test_sandbox_rules() {
  const Path workspace = test_root() / "sandbox-workspace";
  CHECK(kantoku::platform::ensure_directory(workspace));

  const SandboxProfile profile = SandboxProfile::host_guarded(workspace);
  CHECK_EQ(sandbox_metadata(profile).at("level").get<std::string>(),
           std::string("host-guarded"));

  ProcessRequest safe;
  safe.argv = {"cmd.exe", "/c", "echo hello"};
  CHECK(!inspect_command(profile, safe).has_value());

  ProcessRequest deletion;
  deletion.argv = {"rm", "-rf", "build"};
  deletion.use_shell = true;
  const auto deletion_violation = inspect_command(profile, deletion);
  CHECK(deletion_violation.has_value());
  CHECK_EQ(deletion_violation->error_class,
           std::string("supervisor_boundary_violation"));

  ProcessRequest redirection;
  redirection.argv = {"cmd.exe", "/c", "echo hi > out.txt"};
  redirection.use_shell = true;
  CHECK(inspect_command(profile, redirection).has_value());

  ProcessRequest build;
  build.argv = {"cmd.exe", "/c", "git commit -m msg"};
  build.use_shell = true;
  CHECK(inspect_command(profile, build).has_value());

  ProcessRequest escape;
#ifdef _WIN32
  escape.argv = {"cmd.exe", "/c", "type ..\\..\\secret.txt"};
#else
  escape.argv = {"sh", "-c", "cat ../../secret.txt"};
#endif
  escape.use_shell = true;
  const auto escape_violation = inspect_command(profile, escape);
  CHECK(escape_violation.has_value());
  if (escape_violation.has_value()) {
    CHECK_EQ(escape_violation->rule, std::string("workspace_path_escape"));
  }

  ProcessRequest inside;
#ifdef _WIN32
  inside.argv = {"cmd.exe", "/c", "type src\\main.cpp"};
#else
  inside.argv = {"sh", "-c", "cat src/main.cpp"};
#endif
  inside.use_shell = true;
  CHECK(!inspect_command(profile, inside).has_value());

  ProcessRequest applied;
  applied.argv = {"cmd.exe", "/c", "echo hello"};
  const ProcessRequest sandboxed = apply_sandbox(profile, applied);
  CHECK_EQ(sandboxed.working_directory, workspace);
  CHECK(sandboxed.filter_environment);
  CHECK(!sandboxed.env_allowlist.empty());

  const SandboxProfile external = SandboxProfile::external_sandbox(
      workspace, {"sbx", "run", "--"}, "sbx");
  ProcessRequest wrapped_request;
  wrapped_request.argv = {"cmd.exe", "/c", "echo hi"};
  const ProcessRequest wrapped = apply_sandbox(external, wrapped_request);
  CHECK_EQ(wrapped.argv.size(), std::size_t{6});
  CHECK_EQ(wrapped.argv[0], std::string("sbx"));
  CHECK_EQ(sandbox_metadata(external).at("level").get<std::string>(),
           std::string("external-sandbox"));
  CHECK(!inspect_command(external, deletion).has_value());

  CHECK_EQ(isolation_level_name(IsolationLevel::WorkerNative),
           std::string("worker-native"));
  CHECK(parse_isolation_level("host-guarded").has_value());
  CHECK(parse_isolation_level("sbx").has_value());
  CHECK(!parse_isolation_level("unknown").has_value());
}

void test_log_store() {
  const Path data_dir = test_root() / "log-data";
  ExecutionLogStore store(data_dir);

  const std::string raw =
      "Authorization: Bearer abcdefghijklmnop\n"
      "token=s3cr3t-value-123\n"
      "plain line\n";
  const Path path = store.save("worker", raw, {"s3cr3t-value-123"});
  CHECK(kantoku::platform::path_exists(path));
  CHECK(path.parent_path() == store.logs_dir());

  std::ifstream stream(path, std::ios::binary);
  std::string saved((std::istreambuf_iterator<char>(stream)),
                    std::istreambuf_iterator<char>());
  CHECK(saved.find("abcdefghijklmnop") == std::string::npos);
  CHECK(saved.find("s3cr3t-value-123") == std::string::npos);
  CHECK(saved.find("[REDACTED]") != std::string::npos);
  CHECK(saved.find("plain line") != std::string::npos);
}

void test_json_transfer() {
  const nlohmann::json value = {
      {"id", "t-1"},
      {"args", {"a", "b"}},
      {"text", "日本語"},
  };
  const std::string encoded = encode_json_argument(value);
  CHECK_EQ(nlohmann::json::parse(encoded).at("id").get<std::string>(),
           std::string("t-1"));

  const Path directory = test_root() / "json-transfer";
  const Path path = write_json_temp_file(directory, value, "payload");
  CHECK(kantoku::platform::path_exists(path));

  std::ifstream stream(path, std::ios::binary);
  std::string content((std::istreambuf_iterator<char>(stream)),
                      std::istreambuf_iterator<char>());
  CHECK_EQ(nlohmann::json::parse(content).at("text").get<std::string>(),
           std::string("日本語"));
}

std::vector<StreamEvent> normalize_all(StreamJsonNormalizer* normalizer,
                                       std::string_view text) {
  std::vector<StreamEvent> events = normalizer->feed(text);
  std::vector<StreamEvent> tail = normalizer->finish();
  events.insert(events.end(), std::make_move_iterator(tail.begin()),
                std::make_move_iterator(tail.end()));
  return events;
}

bool has_type(const std::vector<StreamEvent>& events, StreamEventType type) {
  for (const auto& event : events) {
    if (event.type == type) {
      return true;
    }
  }
  return false;
}

const StreamEvent* first_of(const std::vector<StreamEvent>& events,
                            StreamEventType type) {
  for (const auto& event : events) {
    if (event.type == type) {
      return &event;
    }
  }
  return nullptr;
}

void test_stream_json_claude() {
  const std::string stream =
      R"({"type":"system","subtype":"init"})" "\n"
      R"({"type":"assistant","message":{"role":"assistant","content":[{"type":"text","text":"Hello"},{"type":"tool_use","id":"toolu_1","name":"Read","input":{"path":"a.txt"}}]}})" "\n"
      R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"toolu_1","content":"file body"}]}})" "\n"
      R"({"type":"result","subtype":"success","result":"done text","usage":{"input_tokens":10,"output_tokens":5,"cache_read_input_tokens":3},"total_cost_usd":0.01})" "\n";

  StreamJsonNormalizer normalizer("claude");
  const std::vector<StreamEvent> events = normalize_all(&normalizer, stream);

  CHECK(has_type(events, StreamEventType::Text));
  CHECK(has_type(events, StreamEventType::ToolCall));
  CHECK(has_type(events, StreamEventType::ToolResult));
  CHECK(has_type(events, StreamEventType::Usage));
  CHECK(has_type(events, StreamEventType::Done));

  const StreamEvent* text = first_of(events, StreamEventType::Text);
  CHECK(text != nullptr);
  if (text != nullptr) {
    CHECK_EQ(text->text, std::string("Hello"));
  }

  const StreamEvent* call = first_of(events, StreamEventType::ToolCall);
  CHECK(call != nullptr);
  if (call != nullptr) {
    CHECK_EQ(call->tool_name, std::string("Read"));
    CHECK_EQ(call->tool_call_id, std::string("toolu_1"));
  }

  const StreamEvent* done = first_of(events, StreamEventType::Done);
  CHECK(done != nullptr);
  if (done != nullptr) {
    CHECK_EQ(done->usage.at("input_tokens").get<int>(), 10);
    CHECK_EQ(done->usage.at("output_tokens").get<int>(), 5);
  }

  std::size_t done_count = 0;
  for (const auto& event : events) {
    if (event.type == StreamEventType::Done) {
      ++done_count;
    }
  }
  CHECK_EQ(done_count, std::size_t{1});
}

void test_stream_json_codex() {
  const std::string stream =
      R"({"id":"1","msg":{"type":"agent_message","message":"Working"}})" "\n"
      R"({"id":"2","msg":{"type":"exec_command_begin","command":["ls"]}})" "\n"
      R"({"id":"3","msg":{"type":"exec_command_end","stdout":"listing"}})" "\n"
      R"({"id":"4","msg":{"type":"token_count","info":{"total_token_usage":{"input_tokens":4,"output_tokens":2}}}})" "\n"
      R"({"id":"5","msg":{"type":"task_complete"}})" "\n";

  StreamJsonNormalizer normalizer("codex");
  const std::vector<StreamEvent> events = normalize_all(&normalizer, stream);

  CHECK(has_type(events, StreamEventType::Text));
  CHECK(has_type(events, StreamEventType::ToolCall));
  CHECK(has_type(events, StreamEventType::ToolResult));
  CHECK(has_type(events, StreamEventType::Usage));
  CHECK(has_type(events, StreamEventType::Done));

  const StreamEvent* call = first_of(events, StreamEventType::ToolCall);
  CHECK(call != nullptr);
  if (call != nullptr) {
    CHECK(call->tool_name.find("ls") != std::string::npos);
  }
}

void test_stream_json_opencode_and_agy() {
  const std::string opencode_stream =
      R"({"type":"text","text":"hi"})" "\n"
      R"({"type":"tool_call","name":"bash","input":{"cmd":"ls"}})" "\n"
      R"({"type":"tool_result","name":"bash","output":"ok"})" "\n"
      R"({"type":"usage","usage":{"input":7,"output":3}})" "\n"
      R"({"type":"done"})" "\n";

  StreamJsonNormalizer opencode("opencode");
  const std::vector<StreamEvent> events = normalize_all(&opencode, opencode_stream);
  CHECK(has_type(events, StreamEventType::Text));
  CHECK(has_type(events, StreamEventType::ToolCall));
  CHECK(has_type(events, StreamEventType::ToolResult));
  CHECK(has_type(events, StreamEventType::Usage));
  CHECK(has_type(events, StreamEventType::Done));

  const StreamEvent* text = first_of(events, StreamEventType::Text);
  CHECK(text != nullptr);
  if (text != nullptr) {
    CHECK_EQ(text->text, std::string("hi"));
  }

  const std::string agy_stream =
      R"({"type":"text","text":"thinking"})" "\n"
      R"({"type":"error","message":"boom"})" "\n";

  StreamJsonNormalizer agy("agy");
  const std::vector<StreamEvent> agy_events = normalize_all(&agy, agy_stream);
  CHECK(has_type(agy_events, StreamEventType::Text));
  CHECK(has_type(agy_events, StreamEventType::Error));
  CHECK(has_type(agy_events, StreamEventType::Done));
}

void test_stream_json_partial_lines() {
  StreamJsonNormalizer normalizer("auto");
  std::vector<StreamEvent> events = normalizer.feed(R"({"type":"text","te)");
  CHECK(events.empty());
  std::vector<StreamEvent> rest =
      normalizer.feed("xt\":\"split\"}\nplain text\n");
  for (auto& event : rest) {
    events.push_back(std::move(event));
  }
  std::vector<StreamEvent> tail = normalizer.finish();
  events.insert(events.end(), std::make_move_iterator(tail.begin()),
                std::make_move_iterator(tail.end()));

  CHECK(has_type(events, StreamEventType::Text));
  const StreamEvent* text = first_of(events, StreamEventType::Text);
  CHECK(text != nullptr);
  if (text != nullptr) {
    CHECK_EQ(text->text, std::string("split"));
  }
  CHECK(has_type(events, StreamEventType::Done));
}

void run_exec_core_tests() {
  test_text_normalization();
  test_output_projection();
  test_sandbox_rules();
  test_log_store();
  test_json_transfer();
  test_stream_json_claude();
  test_stream_json_codex();
  test_stream_json_opencode_and_agy();
  test_stream_json_partial_lines();
}

struct ExecCoreTestRegistrar {
  ExecCoreTestRegistrar() { run_exec_core_tests(); }
};

ExecCoreTestRegistrar g_exec_core_test_registrar;

}  // namespace
