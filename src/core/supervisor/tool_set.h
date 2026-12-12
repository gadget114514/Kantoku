#pragma once

#include <vector>

#include "core/llm/provider.h"
#include "core/supervisor/action_protocol.h"

namespace kantoku::supervisor {

// The fixed supervisor harness tool set (harness-switching spec §8):
// read, write, edit, dispatch, wait, status, resolve.
std::vector<llm::LlmTool> supervisor_tool_definitions();

// Protocol schema for the supervisor harness. `allow_write` is false when the
// harness resolves write to none, so write/edit stay forbidden.
ProtocolSchema supervisor_protocol_schema(bool allow_write);

}  // namespace kantoku::supervisor
