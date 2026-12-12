#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/agent/agent_config.h"
#include "core/agent/agent_loop.h"
#include "core/agent/compactor.h"
#include "core/agent/context_assembler.h"
#include "core/llm/provider.h"
#include "core/session/session.h"
#include "core/tools/builtin_tools.h"
#include "core/tools/tool_registry.h"
#include "test_support.h"

namespace {

using kantoku::agent::AgentConfig;
using kantoku::agent::AgentEvent;
using kantoku::agent::AgentEventType;
using kantoku::agent::AgentLoop;
using kantoku::agent::AgentRunOptions;
using kantoku::agent::AgentRunResult;
using kantoku::agent::AgentStatus;
using kantoku::agent::CompactionMessage;
using kantoku::agent::CompactionOutcome;
using kantoku::agent::CompactionRequest;
using kantoku::agent::ContextAssembler;
using kantoku::agent::HybridCompactionConfig;
using kantoku::agent::HybridCompactor;
using kantoku::agent::ILlmSummarizer;
using kantoku::agent::Role;
using kantoku::agent::kEphemeralBriefMarker;
using kantoku::llm::AbortPredicate;
using kantoku::llm::EventCallback;
using kantoku::llm::LlmEvent;
using kantoku::llm::LlmRequest;
using kantoku::llm::LlmMessage;
using kantoku::llm::StreamResult;
using kantoku::llm::StreamStatus;
using kantoku::llm::ToolCall;
using kantoku::llm::Usage;
using kantoku::session::EntryType;
using kantoku::session::Session;
using kantoku::tools::BuiltinToolOptions;
using kantoku::tools::ToolContext;
using kantoku::tools::ToolRegistry;
using kantoku::tools::ToolResult;

std::filesystem::path unique_dir(const std::string& name) {
  const auto dir =
      std::filesystem::path(KANTOKU_TEST_TEMP_DIR) / ("agent_" + name);
  std::error_code code;
  std::filesystem::remove_all(dir, code);
  std::filesystem::create_directories(dir, code);
  return dir;
}

void write_file(const std::filesystem::path& path, const std::string& content) {
  std::error_code code;
  std::filesystem::create_directories(path.parent_path(), code);
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << content;
}

std::string numbered_lines(std::size_t count, const std::string& prefix) {
  std::ostringstream out;
  for (std::size_t i = 1; i <= count; ++i) {
    out << prefix << i << "\n";
  }
  return out.str();
}

class MockProvider final : public kantoku::llm::ILlmProvider {
 public:
  using Handler = std::function<StreamResult(
      const LlmRequest&, const EventCallback&, const AbortPredicate&)>;

  std::vector<Handler> handlers;
  int calls = 0;
  std::vector<LlmRequest> requests;

  kantoku::llm::ProviderKind kind() const override {
    return kantoku::llm::ProviderKind::OpenAi;
  }

  StreamResult stream(const LlmRequest& request, const EventCallback& on_event,
                      const AbortPredicate& is_cancelled) override {
    requests.push_back(request);
    const int index = std::min<int>(calls, static_cast<int>(handlers.size()) - 1);
    ++calls;
    if (handlers.empty()) {
      if (on_event) {
        on_event(LlmEvent::make_done());
      }
      StreamResult result;
      result.status = StreamStatus::Completed;
      return result;
    }
    return handlers[static_cast<std::size_t>(std::max(0, index))](
        request, on_event, is_cancelled);
  }
};

bool usage_nonempty(const Usage& usage) {
  return usage.input_tokens != 0 || usage.output_tokens != 0 ||
         usage.cache_read_input_tokens != 0 ||
         usage.cache_creation_input_tokens != 0;
}

MockProvider::Handler text_response(std::string text, Usage usage = {}) {
  return [text = std::move(text), usage](const LlmRequest&,
                                         const EventCallback& on_event,
                                         const AbortPredicate&) {
    if (!text.empty() && on_event) {
      on_event(LlmEvent::make_text(text));
    }
    if (usage_nonempty(usage) && on_event) {
      on_event(LlmEvent::make_usage(usage));
    }
    if (on_event) {
      on_event(LlmEvent::make_done());
    }
    StreamResult result;
    result.status = StreamStatus::Completed;
    result.usage = usage;
    return result;
  };
}

MockProvider::Handler tool_response(std::vector<ToolCall> calls,
                                    Usage usage = {}) {
  return [calls = std::move(calls), usage](const LlmRequest&,
                                           const EventCallback& on_event,
                                           const AbortPredicate&) {
    if (!calls.empty() && on_event) {
      on_event(LlmEvent::make_tool_call(calls.front()));
    }
    if (usage_nonempty(usage) && on_event) {
      on_event(LlmEvent::make_usage(usage));
    }
    if (on_event) {
      on_event(LlmEvent::make_done());
    }
    StreamResult result;
    result.status = StreamStatus::Completed;
    result.usage = usage;
    return result;
  };
}

class CountingSummarizer final : public ILlmSummarizer {
 public:
  int calls = 0;
  std::string reply = "LLM SUMMARY";
  Usage usage{5, 3, 0, 0};

  bool summarize(const std::string&, std::string& summary, Usage& used_usage,
                 std::string&) override {
    ++calls;
    summary = reply;
    used_usage = usage;
    return true;
  }
};

AgentConfig make_config(const std::string& model = "mock-model") {
  AgentConfig config;
  config.provider.provider.base_url = "https://mock.test/v1";
  config.provider.model = model;
  config.roles.default_model = model;
  config.roles.supervisor = model;
  config.roles.design = model;
  config.roles.compaction = model;
  config.compaction.context_window = 1000000;
  config.compaction.trigger_ratio = 0.75;
  config.compaction.enable_llm = false;
  config.compaction.keep_recent_messages = 4;
  config.max_turns = 10;
  config.tools.read_max_lines = 200;
  return config;
}

AgentRunOptions make_options(const std::filesystem::path& workspace,
                             const std::filesystem::path& data_dir,
                             const std::string& prefix = "STATIC PREFIX") {
  AgentRunOptions options;
  options.system_prefix = prefix;
  options.workspace = workspace;
  options.data_dir = data_dir;
  return options;
}

Session make_session(const std::filesystem::path& data_dir,
                     const std::filesystem::path& workspace) {
  return Session::create_in(data_dir, "Agent Test",
                            kantoku::platform::path_to_utf8(workspace));
}

std::size_t count_entries(const Session& session, EntryType type) {
  std::size_t count = 0;
  for (const auto& entry : session.entries()) {
    if (entry.type == type) {
      ++count;
    }
  }
  return count;
}

std::vector<std::string> usage_roles(const Session& session) {
  std::vector<std::string> roles;
  for (const auto& entry : session.entries()) {
    if (entry.type != EntryType::Usage) {
      continue;
    }
    const auto it = entry.value.find("role");
    if (it != entry.value.end() && it->is_string()) {
      roles.push_back(it->get<std::string>());
    } else {
      roles.push_back("");
    }
  }
  return roles;
}

bool session_contains(const Session& session, const std::string& text) {
  for (const auto& entry : session.entries()) {
    if (entry.type != EntryType::Message) {
      continue;
    }
    const auto it = entry.value.find("content");
    if (it != entry.value.end() && it->is_string() &&
        it->get<std::string>().find(text) != std::string::npos) {
      return true;
    }
  }
  return false;
}

void test_role_models_and_config_parse() {
  const auto dir = unique_dir("config");
  nlohmann::json document;
  document["provider"] = {
      {"baseUrl", "https://example.test/v1"},
      {"model", "default-model"},
      {"apiKey", "env:TEST_KEY"},
  };
  document["roles"] = {
      {"design", "design-model"},
      {"supervisor", "supervisor-model"},
  };
  document["compaction"] = {
      {"contextWindow", 4096},
      {"triggerRatio", 0.8},
      {"keepRecentMessages", 3},
      {"endpoint", {{"baseUrl", "https://compact.test/v1"},
                    {"model", "compact-model"},
                    {"kind", "openai"}}},
  };
  document["agent"] = {{"maxTurns", 5}};
  document["tools"] = {{"readMaxLines", 42}, {"skillsDir", "skills"}};

  std::string error;
  const AgentConfig config =
      kantoku::agent::parse_agent_config(document, dir, &error);
  CHECK(error.empty());
  CHECK_EQ(config.provider.model, std::string("default-model"));
  CHECK_EQ(config.roles.model_for(Role::Design), std::string("design-model"));
  CHECK_EQ(config.roles.model_for(Role::Supervisor),
           std::string("supervisor-model"));
  CHECK_EQ(config.roles.model_for(Role::Compaction),
           std::string("default-model"));
  CHECK_EQ(config.compaction.context_window, std::int64_t{4096});
  CHECK(config.compaction.has_endpoint);
  CHECK_EQ(config.compaction.endpoint.model, std::string("compact-model"));
  CHECK_EQ(config.max_turns, 5);
  CHECK_EQ(config.tools.read_max_lines, std::size_t{42});

  AgentConfig defaults = kantoku::agent::default_agent_config(dir);
  CHECK_EQ(defaults.roles.model_for(Role::Design),
           defaults.roles.model_for(Role::Supervisor));
  CHECK_EQ(defaults.roles.model_for(Role::Compaction),
           defaults.roles.model_for(Role::Supervisor));
}

void test_context_assembler_excludes_old_ephemeral_brief() {
  const auto dir = unique_dir("assembler");
  const auto workspace = dir / "workspace";
  std::filesystem::create_directories(workspace);

  Session session = make_session(dir, workspace);
  session.append_message("user", "hello");
  session.append_message("user",
                         std::string(kEphemeralBriefMarker) + "\nold brief");
  session.append_message("assistant", "hi there");

  ContextAssembler assembler("STATIC PREFIX");
  const auto first = assembler.assemble(session, {}, "new brief");
  CHECK_EQ(first.system, std::string("STATIC PREFIX"));
  CHECK_EQ(first.ephemeral_excluded, std::size_t{1});
  CHECK_EQ(first.messages.size(), std::size_t{3});
  if (first.messages.size() == 3) {
    CHECK_EQ(first.messages[0].content, std::string("hello"));
    CHECK_EQ(first.messages[1].content, std::string("hi there"));
    CHECK(first.messages[2].content.find("new brief") != std::string::npos);
  }
  for (const auto& message : first.messages) {
    CHECK(message.content.find("old brief") == std::string::npos);
  }

  const auto second = assembler.assemble(session, {}, "another brief");
  CHECK_EQ(second.system, first.system);
  CHECK_EQ(second.messages[0].content, first.messages[0].content);
  CHECK_EQ(second.ephemeral_excluded, std::size_t{1});
}

void test_read_and_skill_tools() {
  const auto dir = unique_dir("tools");
  const auto workspace = dir / "workspace";
  const auto data_dir = dir / ".kantoku";
  std::filesystem::create_directories(workspace);
  std::filesystem::create_directories(data_dir);

  write_file(workspace / "file.txt", numbered_lines(10, "line"));
  write_file(dir / "outside.txt", "outside\n");

  const auto skills = data_dir / "skills";
  write_file(skills / "alpha.md", "# Alpha skill\nHelps with alpha.\n");

  BuiltinToolOptions options;
  options.read_max_lines = 3;
  options.skills_dir = skills;
  ToolRegistry registry;
  kantoku::tools::register_builtin_tools(registry, options);

  ToolContext context;
  context.workspace = workspace;
  context.data_dir = data_dir;
  context.session_id = "sess_test";

  const ToolResult read = registry.invoke(
      "read", {{"path", "file.txt"}, {"start_line", 3}, {"end_line", 6}},
      context);
  CHECK(read.ok);
  CHECK(read.content.find("3: line3") != std::string::npos);
  CHECK(read.content.find("5: line5") != std::string::npos);
  CHECK(read.content.find("6: line6") == std::string::npos);

  const ToolResult exact =
      registry.invoke("read", {{"path", "file.txt"}, {"start_line", 1},
                               {"end_line", 2}},
                      context);
  CHECK(exact.ok);
  CHECK(exact.content.find("1: line1") != std::string::npos);
  CHECK(exact.content.find("3: line3") == std::string::npos);

  const ToolResult escape =
      registry.invoke("read", {{"path", "../outside.txt"}}, context);
  CHECK(!escape.ok);
  CHECK_EQ(escape.error_class, std::string("out_of_workspace"));

  const auto index = kantoku::tools::scan_skills(skills);
  CHECK_EQ(index.size(), std::size_t{1});
  if (!index.empty()) {
    CHECK_EQ(index[0].name, std::string("alpha"));
    CHECK_EQ(index[0].description, std::string("Alpha skill"));
  }

  const ToolResult loaded = registry.invoke(
      "read",
      {{"path", kantoku::platform::path_to_utf8(skills / "alpha.md")},
       {"start_line", 1},
       {"end_line", 20}},
      context);
  CHECK(loaded.ok);
  CHECK(loaded.content.find("Helps with alpha") != std::string::npos);

  const ToolResult traversal = registry.invoke(
      "read", {{"path", "../outside.txt"}}, context);
  CHECK(!traversal.ok);
}

void test_compactor_mechanical_only_skips_llm() {
  auto summarizer = std::make_shared<CountingSummarizer>();
  HybridCompactionConfig config;
  config.keep_recent_messages = 2;
  config.max_summary_lines = 20;
  config.max_message_lines = 2;
  config.max_message_bytes = 80;
  HybridCompactor compactor(config, summarizer);

  CompactionRequest request;
  request.context_window = 200;
  request.trigger_ratio = 0.75;
  for (int i = 0; i < 6; ++i) {
    CompactionMessage message;
    message.entry_id = "e" + std::to_string(i + 1);
    message.role = "user";
    if (i < 4) {
      std::ostringstream content;
      for (int line = 0; line < 50; ++line) {
        content << "[INFO] boilerplate noise " << line << "\n";
      }
      content << "keep-a-" << i << "\nkeep-b-" << i << "\n";
      message.content = content.str();
    } else {
      message.content = "recent message " + std::to_string(i);
    }
    request.history.push_back(std::move(message));
  }

  const CompactionOutcome outcome = compactor.compact(request);
  CHECK(outcome.compacted);
  CHECK(!outcome.used_llm);
  CHECK_EQ(summarizer->calls, 0);
  CHECK_EQ(compactor.summarizer_calls(), 0);
  CHECK(!outcome.summary.empty());
  CHECK(outcome.tokens_before > outcome.tokens_after);
  CHECK_EQ(outcome.first_kept_entry_id, std::string("e5"));

  // The harness can override keep_recent_messages per run.
  CompactionRequest overridden = request;
  overridden.keep_recent_messages = 1;
  const CompactionOutcome overridden_outcome = compactor.compact(overridden);
  CHECK(overridden_outcome.compacted);
  CHECK_EQ(overridden_outcome.first_kept_entry_id, std::string("e6"));

  const std::string boiler = HybridCompactor::strip_boilerplate(
      "[INFO] drop me\nkeep me\n[DEBUG] drop too\n");
  CHECK(boiler.find("drop me") == std::string::npos);
  CHECK(boiler.find("keep me") != std::string::npos);

  const std::string folded = HybridCompactor::fold_duplicate_lines(
      "same\nsame\nsame\ndifferent\n");
  CHECK(folded.find("(x3)") != std::string::npos);
  CHECK_EQ(
      std::count(folded.begin(), folded.end(), '\n'), std::ptrdiff_t{1});

  const std::string truncated = HybridCompactor::tail_truncate(
      "one\ntwo\nthree\nfour\nfive\n", 3, 0);
  CHECK(truncated.find("five") != std::string::npos);
  CHECK(truncated.find("one") == std::string::npos);
}

void test_compactor_uses_llm_when_mechanical_insufficient() {
  auto summarizer = std::make_shared<CountingSummarizer>();
  HybridCompactionConfig config;
  config.keep_recent_messages = 8;
  config.max_summary_lines = 10000;
  config.max_message_lines = 10000;
  config.max_message_bytes = 100000;
  config.max_transcript_bytes = 100000;
  HybridCompactor compactor(config, summarizer);

  CompactionRequest request;
  request.context_window = 100;
  request.trigger_ratio = 0.75;
  for (int i = 0; i < 10; ++i) {
    CompactionMessage message;
    message.entry_id = "e" + std::to_string(i + 1);
    message.role = "user";
    std::ostringstream content;
    for (int line = 0; line < 40; ++line) {
      content << "distinct content " << i << " line " << line << "\n";
    }
    message.content = content.str();
    request.history.push_back(std::move(message));
  }

  const CompactionOutcome outcome = compactor.compact(request);
  CHECK(outcome.compacted);
  CHECK(outcome.used_llm);
  CHECK_EQ(summarizer->calls, 1);
  CHECK_EQ(outcome.summary, std::string("LLM SUMMARY"));
  CHECK_EQ(outcome.usage.input_tokens, 5LL);
  CHECK_EQ(outcome.usage.output_tokens, 3LL);
}

void test_agent_tool_loop_and_persistence() {
  const auto dir = unique_dir("loop");
  const auto workspace = dir / "workspace";
  const auto data_dir = dir / ".kantoku";
  std::filesystem::create_directories(workspace);
  std::filesystem::create_directories(data_dir);
  write_file(workspace / "file.txt", numbered_lines(5, "line"));

  auto provider = std::make_shared<MockProvider>();
  ToolCall call;
  call.id = "call_1";
  call.name = "read";
  call.arguments = "{\"path\":\"file.txt\",\"start_line\":1,\"end_line\":2}";
  provider->handlers.push_back(tool_response({call}, Usage{10, 5, 0, 0}));
  provider->handlers.push_back(text_response("final answer", Usage{20, 7, 1, 0}));

  BuiltinToolOptions tool_options;
  tool_options.read_max_lines = 200;
  tool_options.skills_dir = data_dir / "skills";
  ToolRegistry registry;
  kantoku::tools::register_builtin_tools(registry, tool_options);

  AgentConfig config = make_config("supervisor-model");
  Session session = make_session(data_dir, workspace);
  AgentLoop loop(session, provider, std::move(registry), nullptr, config,
                 make_options(workspace, data_dir));

  const AgentRunResult result = loop.run("please read");
  CHECK(result.status == AgentStatus::Completed);
  CHECK_EQ(result.text, std::string("final answer"));
  CHECK_EQ(result.turns, 2);
  CHECK_EQ(result.tool_calls, 1);
  CHECK_EQ(result.usage.input_tokens, 30LL);
  CHECK_EQ(result.usage.output_tokens, 12LL);

  CHECK_EQ(provider->calls, 2);
  CHECK_EQ(provider->requests[0].model, std::string("supervisor-model"));
  CHECK_EQ(provider->requests[0].system, std::string("STATIC PREFIX"));
  CHECK_EQ(provider->requests[1].system, std::string("STATIC PREFIX"));
  CHECK_EQ(provider->requests[0].messages.front().content,
           std::string("please read"));
  CHECK_EQ(provider->requests[0].tools.size(), std::size_t{4});

  const auto roles = usage_roles(session);
  CHECK_EQ(roles.size(), std::size_t{2});
  for (const auto& role : roles) {
    CHECK_EQ(role, std::string("supervisor"));
  }
  CHECK(session_contains(session, "[TOOL RESULT read]"));
  CHECK(session_contains(session, "final answer"));

  const auto path = session.path();
  CHECK(!path.empty());
  const auto loaded = Session::load(path);
  CHECK(loaded.has_value());
  if (loaded.has_value()) {
    CHECK_EQ(loaded->entries().size(), session.entries().size());
    CHECK(session_contains(*loaded, "final answer"));
  }
}

void test_agent_steering_mid_turn() {
  const auto dir = unique_dir("steering");
  const auto workspace = dir / "workspace";
  const auto data_dir = dir / ".kantoku";
  std::filesystem::create_directories(workspace);
  std::filesystem::create_directories(data_dir);
  write_file(workspace / "file.txt", numbered_lines(4, "line"));

  auto provider = std::make_shared<MockProvider>();
  ToolCall call;
  call.id = "call_1";
  call.name = "read";
  call.arguments = "{\"path\":\"file.txt\"}";
  provider->handlers.push_back(tool_response({call}));
  provider->handlers.push_back(text_response("after steering"));

  ToolRegistry registry;
  BuiltinToolOptions tool_options;
  tool_options.skills_dir = data_dir / "skills";
  kantoku::tools::register_builtin_tools(registry, tool_options);

  AgentConfig config = make_config();
  Session session = make_session(data_dir, workspace);
  AgentLoop loop(session, provider, std::move(registry), nullptr, config,
                 make_options(workspace, data_dir));

  const AgentRunResult result = loop.run(
      "start", [&](const AgentEvent& event) {
        if (event.type == AgentEventType::ToolResult) {
          loop.steer("steer-now");
        }
      });

  CHECK(result.status == AgentStatus::Completed);
  CHECK_EQ(result.steering_consumed, 1);
  CHECK_EQ(result.text, std::string("after steering"));
  CHECK(session_contains(session, "steer-now"));
}

void test_agent_mid_stream_interrupt() {
  const auto dir = unique_dir("interrupt");
  const auto workspace = dir / "workspace";
  const auto data_dir = dir / ".kantoku";
  std::filesystem::create_directories(workspace);
  std::filesystem::create_directories(data_dir);

  auto provider = std::make_shared<MockProvider>();
  AgentLoop* loop_ptr = nullptr;
  provider->handlers.push_back(
      [&](const LlmRequest&, const EventCallback& on_event,
          const AbortPredicate& is_cancelled) {
        if (on_event) {
          on_event(LlmEvent::make_text("partial"));
        }
        if (loop_ptr != nullptr) {
          loop_ptr->steer("interrupt now");
        }
        StreamResult result;
        if (is_cancelled && is_cancelled()) {
          result.status = StreamStatus::Canceled;
          return result;
        }
        if (on_event) {
          on_event(LlmEvent::make_done());
        }
        result.status = StreamStatus::Completed;
        return result;
      });
  provider->handlers.push_back(text_response("recovered"));

  AgentConfig config = make_config();
  Session session = make_session(data_dir, workspace);
  AgentLoop loop(session, provider, ToolRegistry{}, nullptr, config,
                 make_options(workspace, data_dir));
  loop_ptr = &loop;

  const AgentRunResult result = loop.run("start");
  CHECK(result.status == AgentStatus::Completed);
  CHECK_EQ(result.turns, 2);
  CHECK_EQ(result.steering_consumed, 1);
  CHECK_EQ(result.text, std::string("recovered"));
  CHECK_EQ(provider->calls, 2);
  CHECK(session_contains(session, "interrupt now"));
}

void test_agent_follow_up_queue() {
  const auto dir = unique_dir("followup");
  const auto workspace = dir / "workspace";
  const auto data_dir = dir / ".kantoku";
  std::filesystem::create_directories(workspace);
  std::filesystem::create_directories(data_dir);

  auto provider = std::make_shared<MockProvider>();
  provider->handlers.push_back(text_response("first"));
  provider->handlers.push_back(text_response("second"));

  AgentConfig config = make_config();
  Session session = make_session(data_dir, workspace);
  AgentLoop loop(session, provider, ToolRegistry{}, nullptr, config,
                 make_options(workspace, data_dir));
  loop.follow_up("more details");

  const AgentRunResult result = loop.run("start");
  CHECK(result.status == AgentStatus::Completed);
  CHECK_EQ(result.followups_consumed, 1);
  CHECK_EQ(result.text, std::string("second"));
  CHECK_EQ(provider->calls, 2);
  CHECK(session_contains(session, "more details"));
}

void test_agent_compaction_mechanical_no_llm() {
  const auto dir = unique_dir("agent_compaction");
  const auto workspace = dir / "workspace";
  const auto data_dir = dir / ".kantoku";
  std::filesystem::create_directories(workspace);
  std::filesystem::create_directories(data_dir);

  auto provider = std::make_shared<MockProvider>();
  provider->handlers.push_back(text_response("ok"));

  auto summarizer = std::make_shared<CountingSummarizer>();
  HybridCompactionConfig compaction_config;
  compaction_config.keep_recent_messages = 1;
  compaction_config.max_summary_lines = 20;
  compaction_config.max_message_lines = 2;
  compaction_config.max_message_bytes = 80;
  HybridCompactor compactor(compaction_config, summarizer);

  AgentConfig config = make_config();
  config.compaction.context_window = 1000;
  config.compaction.trigger_ratio = 0.75;
  config.compaction.enable_llm = false;

  Session session = make_session(data_dir, workspace);
  for (int i = 0; i < 6; ++i) {
    std::ostringstream content;
    for (int line = 0; line < 100; ++line) {
      content << "[INFO] very noisy log line " << line << "\n";
    }
    content << "summary detail " << i << "\n";
    session.append_message("user", content.str());
  }

  AgentLoop loop(session, provider, ToolRegistry{}, &compactor, config,
                 make_options(workspace, data_dir));
  const AgentRunResult result = loop.run("continue");
  CHECK(result.status == AgentStatus::Completed);
  CHECK_EQ(result.text, std::string("ok"));
  CHECK_EQ(summarizer->calls, 0);
  CHECK_EQ(compactor.summarizer_calls(), 0);
  CHECK_EQ(count_entries(session, EntryType::Compaction), std::size_t{1});
  CHECK_EQ(provider->calls, 1);
}

void test_agent_compaction_records_compaction_usage() {
  const auto dir = unique_dir("agent_compaction_llm");
  const auto workspace = dir / "workspace";
  const auto data_dir = dir / ".kantoku";
  std::filesystem::create_directories(workspace);
  std::filesystem::create_directories(data_dir);

  auto provider = std::make_shared<MockProvider>();
  provider->handlers.push_back(text_response("ok", Usage{4, 2, 0, 0}));

  auto summarizer = std::make_shared<CountingSummarizer>();
  HybridCompactionConfig compaction_config;
  compaction_config.keep_recent_messages = 8;
  compaction_config.max_summary_lines = 10000;
  compaction_config.max_message_lines = 10000;
  compaction_config.max_message_bytes = 100000;
  compaction_config.max_transcript_bytes = 100000;
  HybridCompactor compactor(compaction_config, summarizer);

  AgentConfig config = make_config();
  config.compaction.context_window = 200;
  config.compaction.trigger_ratio = 0.75;
  config.compaction.enable_llm = true;

  Session session = make_session(data_dir, workspace);
  for (int i = 0; i < 10; ++i) {
    std::ostringstream content;
    for (int line = 0; line < 40; ++line) {
      content << "long history " << i << " line " << line << "\n";
    }
    session.append_message("user", content.str());
  }

  AgentLoop loop(session, provider, ToolRegistry{}, &compactor, config,
                 make_options(workspace, data_dir));
  const AgentRunResult result = loop.run("continue");
  CHECK(result.status == AgentStatus::Completed);
  CHECK_EQ(summarizer->calls, 1);
  CHECK_EQ(compactor.summarizer_calls(), 1);
  CHECK_EQ(count_entries(session, EntryType::Compaction), std::size_t{1});

  const auto roles = usage_roles(session);
  CHECK(std::find(roles.begin(), roles.end(), std::string("compaction")) !=
        roles.end());
  CHECK(std::find(roles.begin(), roles.end(), std::string("supervisor")) !=
        roles.end());
}

void test_opencode_provider_config() {
  const auto root = unique_dir("opencode");
  const nlohmann::json doc = {
      {"provider", {{"kind", "opencode"}}},
  };
  std::string error;
  const AgentConfig parsed =
      kantoku::agent::parse_agent_config(doc, root, &error);
  CHECK(error.empty());
  CHECK(parsed.provider.provider.kind == kantoku::llm::ProviderKind::OpenAi);
  CHECK_EQ(parsed.provider.provider.base_url,
           std::string("https://opencode.ai/zen/v1"));
  CHECK_EQ(parsed.provider.provider.api_key_spec,
           std::string("opencode:opencode"));
  CHECK_EQ(parsed.provider.model, std::string("subq-savant-1.4-free"));
  CHECK_EQ(parsed.roles.supervisor, std::string("subq-savant-1.4-free"));

  AgentConfig overridden = kantoku::agent::default_agent_config(root);
  kantoku::agent::apply_provider_override(overridden, "opencode", false, false,
                                          false);
  CHECK_EQ(overridden.provider.provider.base_url,
           std::string("https://opencode.ai/zen/v1"));
  CHECK_EQ(overridden.provider.provider.api_key_spec,
           std::string("opencode:opencode"));
  CHECK_EQ(overridden.provider.model, std::string("subq-savant-1.4-free"));

  kantoku::agent::apply_provider_override(overridden, "opencode-go", false,
                                          false, false);
  CHECK_EQ(overridden.provider.provider.base_url,
           std::string("https://opencode.ai/zen/go/v1"));
  CHECK_EQ(overridden.provider.provider.api_key_spec,
           std::string("opencode:opencode-go"));
  CHECK_EQ(overridden.provider.model, std::string("deepseek-v4.1-flash"));
}

}  // namespace

int run_agent_tests() {
  test_role_models_and_config_parse();
  test_context_assembler_excludes_old_ephemeral_brief();
  test_read_and_skill_tools();
  test_compactor_mechanical_only_skips_llm();
  test_compactor_uses_llm_when_mechanical_insufficient();
  test_agent_tool_loop_and_persistence();
  test_agent_steering_mid_turn();
  test_agent_mid_stream_interrupt();
  test_agent_follow_up_queue();
  test_agent_compaction_mechanical_no_llm();
  test_agent_compaction_records_compaction_usage();
  test_opencode_provider_config();
  return kantoku_test::failures();
}
