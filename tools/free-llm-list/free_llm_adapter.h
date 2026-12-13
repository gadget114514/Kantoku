#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace free_llm_list {

// Result of converting the nejib1/Free-LLM data/providers.json feed into the
// normalized Kantoku catalog schema.
struct ConvertResult {
  nlohmann::json document;  // {"schema_version":1,"providers":[...]}
  std::vector<std::string> errors;    // schema mismatches (exit code 2)
  std::vector<std::string> warnings;  // skipped/unrepresentable entries

  bool ok() const { return errors.empty(); }
};

// Accepts the Free-LLM document (object with a "providers" array).
ConvertResult convert_document(const nlohmann::json& source);

// Converts one source provider. Returns null when the provider has no usable
// https OpenAI-compatible endpoint (the caller records a warning).
nlohmann::json convert_provider(const nlohmann::json& source,
                                std::vector<std::string>* warnings);

// "aethercomputee" -> "AETHERCOMPUTEE_API_KEY".
std::string env_name_for_id(std::string_view id);

// Collects "{name}" placeholders from a URL, in first-seen order.
std::vector<std::string> extract_url_params(std::string_view url);

}  // namespace free_llm_list
