#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "core/agent/agent_config.h"
#include "core/harness/builtin_harnesses.h"
#include "core/llm/provider.h"
#include "core/session/session.h"
#include "core/topic/topic_shift.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
namespace agent = kantoku::agent;
namespace llm = kantoku::llm;
namespace topic = kantoku::topic;

fs::path test_root() {
#ifdef KANTOKU_TEST_TEMP_DIR
  const fs::path dir = fs::path(KANTOKU_TEST_TEMP_DIR) / "topic-tests";
#else
  const fs::path dir = fs::current_path() / "topic-test-tmp";
#endif
  std::error_code code;
  fs::remove_all(dir, code);
  fs::create_directories(dir, code);
  return dir;
}

class FakeProvider final : public llm::ILlmProvider {
 public:
  std::string response;
  llm::LlmRequest last_request;

  llm::ProviderKind kind() const override { return llm::ProviderKind::OpenAi; }

  llm::StreamResult stream(const llm::LlmRequest& request,
                           const llm::EventCallback& on_event,
                           const llm::AbortPredicate& is_cancelled) override {
    (void)is_cancelled;
    last_request = request;
    if (on_event && !response.empty()) {
      on_event(llm::LlmEvent::make_text(response));
    }
    llm::StreamResult result;
    result.status = llm::StreamStatus::Completed;
    return result;
  }
};

void test_explicit_markers() {
  CHECK(topic::has_explicit_marker("ところで、別の話をしたい"));
  CHECK(topic::has_explicit_marker("別件ですが"));
  CHECK(topic::has_explicit_marker("New Topic: deploy the docs"));
  CHECK(topic::has_explicit_marker("unrelated question"));
  CHECK(topic::has_explicit_marker("By the way, what about tests?"));
  CHECK(!topic::has_explicit_marker("continue implementing the parser"));
  CHECK(!topic::has_explicit_marker(""));
}

void test_prefilter() {
  agent::TopicShiftSettings settings;
  settings.enabled = true;
  settings.threshold = 0.7;
  settings.cooldown_turns = 3;
  settings.min_input_chars = 20;

  topic::PreFilterInput input;
  input.settings = settings;
  input.input = "please keep working on the same parser task";
  input.user_turns = 2;

  CHECK(topic::pre_filter(input) == topic::PreFilterDecision::Classify);

  topic::PreFilterInput short_input = input;
  short_input.input = "hi";
  CHECK(topic::pre_filter(short_input) == topic::PreFilterDecision::Continue);

  topic::PreFilterInput short_marker = short_input;
  short_marker.input = "ところで";
  CHECK(topic::pre_filter(short_marker) == topic::PreFilterDecision::Classify);

  topic::PreFilterInput early = input;
  early.user_turns = 1;
  CHECK(topic::pre_filter(early) == topic::PreFilterDecision::Continue);

  topic::PreFilterInput running = input;
  running.run_active = true;
  CHECK(topic::pre_filter(running) == topic::PreFilterDecision::Continue);

  topic::PreFilterInput cooldown = input;
  cooldown.cooldown_active = true;
  CHECK(topic::pre_filter(cooldown) == topic::PreFilterDecision::Continue);

  topic::PreFilterInput harness_off = input;
  harness_off.harness_allows = false;
  CHECK(topic::pre_filter(harness_off) ==
        topic::PreFilterDecision::Continue);

  topic::PreFilterInput disabled = input;
  disabled.settings.enabled = false;
  CHECK(topic::pre_filter(disabled) == topic::PreFilterDecision::Continue);
}

void test_supervisor_never_proposes() {
  const std::vector<kantoku::harness::HarnessDefinition> harnesses =
      kantoku::harness::builtin_harnesses();
  const kantoku::harness::HarnessDefinition* supervisor = nullptr;
  for (const auto& definition : harnesses) {
    if (definition.id == "supervisor") {
      supervisor = &definition;
      break;
    }
  }
  CHECK(supervisor != nullptr);
  if (supervisor == nullptr) {
    return;
  }
  CHECK_EQ(supervisor->context.topic_shift, std::string("off"));

  topic::PreFilterInput input;
  input.input = "new topic: completely different work";
  input.user_turns = 10;
  input.harness_allows = supervisor->context.topic_shift != "off";
  CHECK(topic::pre_filter(input) == topic::PreFilterDecision::Continue);
}

void test_parse_classification() {
  topic::TopicClassification parsed = topic::parse_classification(
      R"({"decision":"new_session","harness":"design","title":"Auth rework","confidence":0.8})");
  CHECK(parsed.new_session);
  CHECK_EQ(parsed.harness, std::string("design"));
  CHECK_EQ(parsed.title, std::string("Auth rework"));
  CHECK_EQ(parsed.confidence, 0.8);

  parsed = topic::parse_classification(
      "Here is the answer:\n```json\n{\"decision\":\"new_session\","
      "\"harness\":\"supervisor\",\"title\":\"Plan\",\"confidence\":0.5}\n```\n");
  CHECK(parsed.new_session);
  CHECK_EQ(parsed.harness, std::string("supervisor"));
  CHECK_EQ(parsed.title, std::string("Plan"));

  parsed = topic::parse_classification("not json at all");
  CHECK(!parsed.new_session);

  parsed = topic::parse_classification(R"({"decision":"continue"})");
  CHECK(!parsed.new_session);

  parsed = topic::parse_classification(
      R"({"decision":"new_session","harness":"unknown","confidence":2})");
  CHECK(parsed.new_session);
  CHECK_EQ(parsed.harness, std::string("coding"));
  CHECK_EQ(parsed.title, std::string("New topic"));
  CHECK_EQ(parsed.confidence, 1.0);

  parsed = topic::parse_classification(
      R"({"decision":"new_session","confidence":-1})");
  CHECK_EQ(parsed.confidence, 0.0);
}

void test_should_propose() {
  agent::TopicShiftSettings settings;
  settings.threshold = 0.7;

  topic::TopicClassification classification;
  classification.new_session = true;
  classification.confidence = 0.69;
  CHECK(!topic::should_propose(classification, settings));

  classification.confidence = 0.7;
  CHECK(topic::should_propose(classification, settings));

  classification.new_session = false;
  classification.confidence = 0.99;
  CHECK(!topic::should_propose(classification, settings));

  classification.new_session = true;
  settings.enabled = false;
  CHECK(!topic::should_propose(classification, settings));
}

void test_llm_classifier() {
  auto provider = std::make_shared<FakeProvider>();
  provider->response =
      "```json\n{\"decision\":\"new_session\",\"harness\":\"design\","
      "\"title\":\"Docs\",\"confidence\":0.9}\n```";

  topic::LlmTopicClassifier classifier(provider, "router-model");
  topic::TopicClassifyRequest request;
  request.input = "please write the design document";
  request.session_title = "Parser work";
  request.recent_summary = "user: fix the parser";
  const topic::TopicClassification classification =
      classifier.classify(request);
  CHECK(classification.new_session);
  CHECK_EQ(classification.harness, std::string("design"));
  CHECK_EQ(provider->last_request.model, std::string("router-model"));
  CHECK(provider->last_request.system.find("topic-shift classifier") !=
        std::string::npos);
  CHECK_EQ(provider->last_request.messages.size(), std::size_t(1));
  if (!provider->last_request.messages.empty()) {
    const std::string& content = provider->last_request.messages[0].content;
    CHECK(content.find(request.input) != std::string::npos);
    CHECK(content.find(request.session_title) != std::string::npos);
    CHECK(content.find(request.recent_summary) != std::string::npos);
  }

  provider->response = "garbage";
  const topic::TopicClassification invalid = classifier.classify(request);
  CHECK(!invalid.new_session);

  topic::LlmTopicClassifier no_provider(nullptr, "router-model");
  CHECK(!no_provider.classify(request).new_session);
}

void test_user_turns_and_summary() {
  const fs::path root = test_root() / "session";
  std::error_code code;
  fs::create_directories(root, code);

  kantoku::session::Session session =
      kantoku::session::Session::create_in(root, "Parent work", "", "");
  session.append_message("user", "first question");
  session.append_message("assistant", "first answer");
  session.append_message("user", "[TOOL RESULT read]\nfile contents");
  session.append_message("user", "second question");
  session.append_message("assistant", "second answer");
  CHECK_EQ(topic::user_turn_count(session), 2);

  const std::string summary = topic::recent_summary(session);
  CHECK(summary.find("second question") != std::string::npos);

  session.append_compaction("compacted summary of the earlier work", "", 0);
  CHECK_EQ(topic::recent_summary(session),
           std::string("compacted summary of the earlier work"));
}

void test_roles_and_settings() {
  CHECK(agent::role_from_string("router") == agent::Role::Router);
  CHECK_EQ(std::string(agent::role_name(agent::Role::Router)),
           std::string("router"));

  agent::RoleModels roles;
  roles.default_model = "default";
  roles.compaction = "compaction";
  CHECK_EQ(roles.model_for(agent::Role::Router), std::string("compaction"));
  roles.router = "router";
  CHECK_EQ(roles.model_for(agent::Role::Router), std::string("router"));

  const fs::path dir = test_root() / "config";
  const nlohmann::json document = {
      {"provider", {{"model", "default-model"}}},
      {"roles", {{"router", "router-model"}}},
      {"topic_shift",
       {{"enabled", false},
        {"threshold", 0.55},
        {"cooldownTurns", 5},
        {"minInputChars", 12}}},
  };
  std::string error;
  const agent::AgentConfig config =
      agent::parse_agent_config(document, dir, &error);
  CHECK(error.empty());
  CHECK(!config.topic_shift.enabled);
  CHECK_EQ(config.topic_shift.threshold, 0.55);
  CHECK_EQ(config.topic_shift.cooldown_turns, 5);
  CHECK_EQ(config.topic_shift.min_input_chars, 12);
  CHECK_EQ(config.roles.model_for(agent::Role::Router),
           std::string("router-model"));

  const agent::AgentConfig defaults = agent::default_agent_config(dir);
  CHECK(defaults.topic_shift.enabled);
  CHECK_EQ(defaults.topic_shift.threshold, 0.7);
  CHECK_EQ(defaults.topic_shift.cooldown_turns, 3);
}

}  // namespace

int run_topic_tests() {
  const int before = kantoku_test::failures();
  test_explicit_markers();
  test_prefilter();
  test_supervisor_never_proposes();
  test_parse_classification();
  test_should_propose();
  test_llm_classifier();
  test_user_turns_and_summary();
  test_roles_and_settings();
  return kantoku_test::failures() - before;
}
