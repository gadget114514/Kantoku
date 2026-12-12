#pragma once

#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/harness/harness.h"

namespace kantoku::harness {

// Embedded JSON documents for the built-in harnesses (supervisor, design,
// coding), in definition order.
std::vector<nlohmann::json> builtin_harness_documents();

// The built-in harnesses parsed into definitions.
std::vector<HarnessDefinition> builtin_harnesses();

// Built-in prompt template by name ("coding", "design", "supervisor"; a
// trailing ".md" is accepted). Returns nullptr when the name is unknown.
const char* builtin_prompt_template(std::string_view name);

}  // namespace kantoku::harness
