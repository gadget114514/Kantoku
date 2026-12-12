#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace awesome_free_ai_apis {

// Result of converting a RitOnchain providers.json document into the
// normalized Kantoku catalog schema.
struct ConvertResult {
  nlohmann::json document;  // {"schema_version":1,"providers":[...]}
  std::vector<std::string> errors;    // schema mismatches (exit code 2)
  std::vector<std::string> warnings;  // skipped/unrepresentable entries

  bool ok() const { return errors.empty(); }
};

// Accepts either a top-level array of providers or an object with a
// "providers" array.
ConvertResult convert_document(const nlohmann::json& source);

// Merges entries from RitOnchain data/models.json into a converted catalog
// document (matching each model's "provider" field to provider["id"]).
void merge_models(nlohmann::json* catalog_document,
                  const nlohmann::json& models_source);

// Converts one source provider object. Returns null when the provider has no
// usable https endpoint (the caller records a warning).
nlohmann::json convert_provider(const nlohmann::json& source,
                                std::vector<std::string>* warnings);

// "groq" -> "GROQ_API_KEY"; non-alphanumeric characters become '_'.
std::string env_name_for_id(std::string_view id);

// Collects "{name}" placeholders from a URL, in first-seen order.
std::vector<std::string> extract_url_params(std::string_view url);

}  // namespace awesome_free_ai_apis
