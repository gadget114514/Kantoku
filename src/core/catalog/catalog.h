#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/exec/process.h"

namespace kantoku::catalog {

using Path = std::filesystem::path;

inline constexpr int kCatalogSchemaVersion = 1;

// ---------------------------------------------------------------------------
// catalog_loaders.json
// ---------------------------------------------------------------------------

// One entry from catalog_loaders.json. `program` is resolved when the
// definition file is loaded: a relative path that exists next to the
// definition file becomes absolute, otherwise it is left as-is so the
// process runner can search PATH.
struct CatalogLoaderDef {
  std::string name;
  std::string program;
  std::vector<std::string> args;
  int timeout_sec = 120;
  bool enabled = true;
};

struct LoaderDefsResult {
  std::vector<CatalogLoaderDef> loaders;
  std::vector<std::string> errors;

  bool ok() const { return errors.empty(); }
};

// Parses one catalog_loaders.json document. `base_dir` is the folder that
// relative program paths are resolved against (normally the definition
// file's folder).
LoaderDefsResult parse_loader_defs(const nlohmann::json& document,
                                   const Path& base_dir = {});

// Reads catalog_loaders.json from `path`. A missing file yields no loaders
// and no errors.
LoaderDefsResult load_loader_defs(const Path& path);

nlohmann::json loader_defs_to_json(
    const std::vector<CatalogLoaderDef>& loaders);

bool save_loader_defs(const Path& path,
                      const std::vector<CatalogLoaderDef>& loaders,
                      std::string* error = nullptr);

// ---------------------------------------------------------------------------
// Normalized catalog schema (spec 1.3)
// ---------------------------------------------------------------------------

struct CatalogEndpoint {
  std::string openai;   // OpenAI-compatible base URL
  std::string anthropic;  // Anthropic-compatible base URL
};

struct CatalogAuth {
  std::string type = "bearer";
  std::string env;
  std::string key_url;
  // Optional prefix a provider's keys start with (for the paste hint).
  std::string key_prefix;
  std::string signup;
  bool card = false;
  bool phone = false;
  bool anonymous = false;
};

struct CatalogLimits {
  std::optional<double> rpm;
  std::optional<double> rpd;
  std::optional<double> tpd;
  std::string raw;
};

// Pricing information used to classify how "free" a provider/model is.
// Prices are USD per 1M tokens. Most fields are optional; an adapter may only
// know the raw text.
struct CatalogPricing {
  bool has_pricing = false;
  double input_per_mtok = 0.0;
  double output_per_mtok = 0.0;
  // A free tier exists alongside (or instead of) the paid prices.
  bool free_tier = false;
  // Free credits that expire / are one-time.
  bool credit_trial = false;
  bool expires = false;
  // Explicit classification from the catalog: full|trial|limited|unknown.
  std::string free;
  std::string raw;
};

struct CatalogModel {
  std::string id;
  std::int64_t ctx = 0;
  bool tools = false;
  bool vision = false;
  std::string tier;
  CatalogPricing pricing;
  // Explicit classification from the catalog: full|trial|limited|unknown.
  std::string free;
};

struct CatalogTrust {
  std::string source;
  std::string verified;
  std::vector<std::string> flags;
};

struct CatalogProvider {
  std::string id;
  std::string name;
  // Provider-level tier. The awesome-free-ai-apis adapter maps the source
  // "tier" (permanent/renewable) here; users can override it.
  std::string tier;
  CatalogEndpoint endpoints;
  CatalogAuth auth;
  // Extra request headers sent to the provider. Values may contain the
  // {session_id} placeholder (replaced per request), which lets providers
  // with their own session routing declare it in catalog JSON.
  std::vector<std::pair<std::string, std::string>> headers;
  std::vector<std::string> url_params;
  CatalogLimits limits;
  CatalogPricing pricing;
  // Explicit classification from the catalog: full|trial|limited|unknown.
  std::string free;
  std::vector<CatalogModel> models;
  CatalogTrust trust;
  // UI-only description text. Never send this to an LLM.
  std::string display_notes;

  // Effective values after providers.override.json has been applied.
  bool enabled = true;
  int priority = 0;
  std::string api_key_spec;

  // Name of the catalog/<source>.json file this provider came from. Filled by
  // CatalogStore::reload(); not part of the on-disk catalog schema.
  std::string source_catalog;
};

struct CatalogDocument {
  int schema_version = kCatalogSchemaVersion;
  std::vector<CatalogProvider> providers;
};

// Returns a list of schema violations. An empty list means the document is a
// valid normalized catalog: schema_version, providers[] with id, endpoints
// with at least one https URL, and models[] items with id.
std::vector<std::string> validate_catalog(const nlohmann::json& document);

// Lenient parse of an already-validated document into typed values.
CatalogDocument parse_catalog(const nlohmann::json& document);
CatalogProvider parse_provider(const nlohmann::json& node);
nlohmann::json provider_to_json(const CatalogProvider& provider);
nlohmann::json catalog_to_json(const CatalogDocument& document);

// ---------------------------------------------------------------------------
// "Fully free" classification
// ---------------------------------------------------------------------------
//
// Returns one of "full", "trial", "limited" or "unknown" for a provider (or
// one of its models when `model` is given). The rule is documented in
// doc/free-provider-routing-spec.md §1.3:
//   1. An explicit catalog `free` value (provider/model, or pricing.free) wins.
//   2. Free credits that expire / are one-time      -> "trial".
//   3. Signup needs a card or phone                  -> "limited".
//   4. No paid price for the listed models (all zero/absent) and at least one
//      model, no expiry/credit trial                 -> "full".
//   5. Otherwise                                    -> "unknown".
// Raw pricing/limit text is only used as a hint when no structured field says
// anything ("trial"/"credit"/"expire" -> trial, "card"/"phone" -> limited).
std::string classify_free(const CatalogProvider& provider,
                          const CatalogModel* model = nullptr);
bool is_free_classification(std::string_view value);

// ---------------------------------------------------------------------------
// Loader execution
// ---------------------------------------------------------------------------

struct CatalogDiff {
  std::vector<std::string> added_providers;
  std::vector<std::string> removed_providers;
  // Provider ids whose numeric limits or raw limits text changed.
  std::vector<std::string> changed_limits;

  bool empty() const {
    return added_providers.empty() && removed_providers.empty() &&
           changed_limits.empty();
  }
};

struct LoadResult {
  bool ok = false;
  std::string name;
  CatalogDiff diff;
  std::string error;
  std::string stderr_tail;
  // Validated JSON waiting for commit_load().
  Path staged_path;
};

// Runs `program args --out <temp>` (stdin closed, KANTOKU_CATALOG_NAME set,
// timeout with process-tree kill), validates the output and diffs it against
// the existing catalog/<name>.json. The live file is not touched; call
// commit_load() to atomically replace it.
LoadResult run_loader(const CatalogLoaderDef& def, const Path& catalog_dir,
                      exec::IProcessRunner& runner);

// Runs every enabled definition sequentially.
std::vector<LoadResult> load_all(const std::vector<CatalogLoaderDef>& defs,
                                 const Path& catalog_dir,
                                 exec::IProcessRunner& runner);

// Atomically renames the staged file over catalog/<name>.json.
bool commit_load(LoadResult& result, std::string* error = nullptr);

// Removes the staged file without touching the live catalog.
void discard_load(LoadResult& result);

// ---------------------------------------------------------------------------
// Merged catalog store
// ---------------------------------------------------------------------------

// Reads every catalog/*.json in loader-definition order, merges providers by
// id (first wins), then applies providers.override.json.
class CatalogStore {
 public:
  explicit CatalogStore(Path config_dir);
  CatalogStore(Path config_dir, std::vector<CatalogLoaderDef> loaders);

  void set_loaders(std::vector<CatalogLoaderDef> loaders);

  // Re-reads the loader definitions (when they come from disk), the catalog
  // files and the override file. Existing readers keep working; no restart is
  // needed.
  bool reload(std::string* error = nullptr);

  const std::vector<CatalogProvider>& providers() const { return providers_; }
  const CatalogProvider* find(std::string_view id) const;
  const std::vector<std::string>& warnings() const { return warnings_; }

  const Path& config_dir() const { return config_dir_; }
  Path catalog_dir() const;
  Path override_path() const;

 private:
  Path config_dir_;
  std::vector<CatalogLoaderDef> loaders_;
  bool loaders_from_file_ = true;
  std::vector<CatalogProvider> providers_;
  std::vector<std::string> warnings_;
};

// Same config dir Kantoku uses for its other settings
// (platform::resolve_config_dir()).
Path default_config_dir();
Path catalog_dir_for(const Path& config_dir);
Path loaders_file_for(const Path& config_dir);
Path override_file_for(const Path& config_dir);

}  // namespace kantoku::catalog
