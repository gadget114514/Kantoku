#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

#include "core/agent/agent_config.h"
#include "core/llm/provider.h"
#include "core/session/session.h"

namespace kantoku::topic {

// Two-stage topic-shift detection (harness-switching spec §6.4): a cheap
// code pre-filter decides whether the classifier LLM is worth calling.
enum class PreFilterDecision { Continue, Classify };

struct PreFilterInput {
  std::string input;
  // User turns already in the session (tool results do not count).
  int user_turns = 0;
  bool run_active = false;
  // True while the post-rejection cooldown is still in effect.
  bool cooldown_active = false;
  // False when the effective harness has context.topic_shift == "off".
  bool harness_allows = true;
  agent::TopicShiftSettings settings;
};

// True when the input contains an explicit topic-change marker such as
// "別件", "ところで" or "new topic". Markers bypass the length threshold.
bool has_explicit_marker(std::string_view input);

PreFilterDecision pre_filter(const PreFilterInput& input);

struct TopicClassification {
  bool new_session = false;
  std::string harness = "coding";  // design | coding | supervisor
  std::string title;
  double confidence = 0.0;
};

struct TopicClassifyRequest {
  std::string input;
  std::string session_title;
  std::string recent_summary;
};

class TopicClassifier {
 public:
  virtual ~TopicClassifier() = default;
  virtual TopicClassification classify(const TopicClassifyRequest& request) = 0;
};

// Parses the classifier's JSON leniently (code fences and surrounding prose
// are tolerated). Anything invalid is treated as a "continue" decision.
TopicClassification parse_classification(std::string_view response);

// True when the classification is a new session with at least the configured
// confidence threshold.
bool should_propose(const TopicClassification& classification,
                    const agent::TopicShiftSettings& settings);

// Classifier backed by the configured LLM (model_role "router").
class LlmTopicClassifier final : public TopicClassifier {
 public:
  LlmTopicClassifier(std::shared_ptr<llm::ILlmProvider> provider,
                     std::string model);

  TopicClassification classify(const TopicClassifyRequest& request) override;

 private:
  std::shared_ptr<llm::ILlmProvider> provider_;
  std::string model_;
};

// A pending proposal. `id` is assigned by the RPC layer that stores it.
struct TopicProposal {
  std::string id;
  std::string title;
  std::string harness;
  std::string prompt;
  double confidence = 0.0;
};

// Number of real user turns on the active branch (initial context, tool
// results and ephemeral blocks are excluded).
int user_turn_count(const session::Session& session);

// Context handed to the classifier (and later to the child session): the last
// compaction summary when there is one, otherwise the last few messages.
std::string recent_summary(const session::Session& session,
                           std::size_t max_messages = 6,
                           std::size_t max_chars = 2000);

}  // namespace kantoku::topic
