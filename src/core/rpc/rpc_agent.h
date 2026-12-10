#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

#include "core/agent/agent_config.h"
#include "core/agent/agent_loop.h"
#include "core/agent/compactor.h"
#include "core/llm/provider.h"
#include "core/tools/tool_registry.h"

namespace kantoku::rpc {

// Streamed event emitted while a prompt runs.  `type` is the event subtype
// (agent.text_delta, agent.tool_call, ...) and `params` is its payload.
using RpcEventSink =
    std::function<void(const std::string& type, nlohmann::json params)>;

struct AgentPromptRequest {
  std::string session_id;
  std::string prompt;
  std::string model;
  std::string provider;
  std::string api_key_spec;
  int max_turns = 0;
  std::string run_id;
  std::vector<std::string> allowed_dirs;
  std::vector<std::string> allowed_read_dirs;
  std::vector<std::string> allowed_write_dirs;
  std::vector<std::string> denied_dirs;
  std::function<bool(const std::string& tool,
                     const std::filesystem::path& target_path,
                     const std::string& reason)>
      approve_outside_path;
};

// The agent side of the dispatcher.  The CLI / GUI provide an implementation;
// tests can provide a fake.  Implementations must tolerate steer/follow_up
// being called from another thread while prompt() is running.
class IAgentService {
 public:
  virtual ~IAgentService() = default;

  virtual nlohmann::json prompt(const AgentPromptRequest& request,
                                const RpcEventSink& on_event,
                                std::string* error) = 0;
  virtual bool steer(const std::string& session_id, const std::string& text,
                     std::string* error) = 0;
  virtual bool follow_up(const std::string& session_id,
                         const std::string& text, std::string* error) = 0;
  virtual bool cancel(const std::string& session_id, std::string* error) = 0;
  virtual nlohmann::json status() const = 0;
};

struct SessionAgentServiceOptions {
  std::filesystem::path data_dir;
  std::filesystem::path workspace;
  platform::IHttpClient* http = nullptr;  // not owned
  std::shared_ptr<llm::ILlmProvider> provider;
  agent::AgentConfig config;
  tools::ToolRegistry tools;
  agent::ICompactor* compactor = nullptr;  // not owned
  std::string system_prefix;
};

// Agent service backed by the real AgentLoop: loads the session from disk,
// runs one prompt, streams AgentEvents as RPC events and saves the session.
// At most one prompt runs at a time; steer / follow_up / cancel target it.
class SessionAgentService final : public IAgentService {
 public:
  explicit SessionAgentService(SessionAgentServiceOptions options);

  nlohmann::json prompt(const AgentPromptRequest& request,
                        const RpcEventSink& on_event,
                        std::string* error) override;
  bool steer(const std::string& session_id, const std::string& text,
             std::string* error) override;
  bool follow_up(const std::string& session_id, const std::string& text,
                 std::string* error) override;
  bool cancel(const std::string& session_id, std::string* error) override;
  nlohmann::json status() const override;

  const agent::AgentConfig& config() const { return options_.config; }
  bool update_config(agent::AgentConfig new_config, std::string* error);

 private:
  std::shared_ptr<agent::AgentLoop> active_loop(
      const std::string& session_id, std::string* error) const;

  SessionAgentServiceOptions options_;
  mutable std::mutex mutex_;
  std::shared_ptr<agent::AgentLoop> active_;
  std::string active_session_;
  std::string active_run_;
  int runs_ = 0;
};

}  // namespace kantoku::rpc
