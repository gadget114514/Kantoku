#pragma once

#include <memory>
#include <string>

#include "core/llm/provider.h"
#include "core/supervisor/concurrency.h"
#include "core/supervisor/types.h"

namespace kantoku::supervisor {

// Adapts the generic streaming provider to the supervisor's single-turn
// request/response shape.
class ProviderSupervisorLlm : public ISupervisorLlm {
 public:
  ProviderSupervisorLlm(std::shared_ptr<llm::ILlmProvider> provider,
                        std::string model);

  SupervisorResponse respond(const SupervisorPrompt& prompt) override;

 private:
  std::shared_ptr<llm::ILlmProvider> provider_;
  std::string model_;
};

// Applies the per-provider LLM request limit.  When all slots are busy the
// ticket waits in FIFO order (design §5.4).
class QueueingSupervisorLlm : public ISupervisorLlm {
 public:
  QueueingSupervisorLlm(ISupervisorLlm& inner,
                        SupervisorConcurrency& concurrency,
                        std::string provider_key);

  SupervisorResponse respond(const SupervisorPrompt& prompt) override;

 private:
  ISupervisorLlm& inner_;
  SupervisorConcurrency& concurrency_;
  std::string provider_key_;
};

}  // namespace kantoku::supervisor
