#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/catalog/catalog.h"
#include "platform/platform.h"

namespace kantoku::rpc {

// Key-store boundary used by the catalog onboarding RPC. The defaults (empty
// functions) use secrets::KeyStore; tests inject a fake so they never touch the
// real private folder.
struct CatalogKeyStore {
  std::function<bool(std::string_view provider_id, std::string_view secret)>
      write;
  std::function<std::optional<std::string>(std::string_view provider_id)> read;
  std::function<bool(std::string_view provider_id)> erase;
};

// Everything the catalog RPC needs beyond the catalog directory itself.
struct CatalogRpcOptions {
  std::filesystem::path config_dir;
  // Where config.json lives (catalog.use writes the provider settings there,
  // the same file the settings dialog "Provider Setting" tab saves).
  std::filesystem::path data_dir;
  // HTTP client used by catalog.probe. Not owned. A platform client is
  // created on demand when this is null.
  platform::IHttpClient* http = nullptr;
  CatalogKeyStore keys;
  // Resolves a secret spec (opencode:/env:/cred:/key:/${VAR}) for the built-in
  // provider entries. Defaults to secrets::resolve_secret_spec; tests inject a
  // fake so they never touch the real credential stores.
  std::function<std::optional<std::string>(std::string_view spec)> resolve_secret;
  // Opens a key page URL. Defaults to the OS default browser.
  std::function<bool(std::string_view url, std::string* error)> open_url;
  // Called after catalog.use persisted config.json so the live agent can pick
  // the change up. Returns false and fills `error` when a restart is needed.
  std::function<bool(std::string* error)> apply_provider_config;
};

// True for the built-in provider ids loaded from builtin-providers.json
// (opencode, opencode-go, openai, anthropic by default). Built-in ids always
// win over a catalog provider with the same id.

// Backs the catalog.* RPC family used by the settings dialog "Catalog" tab:
// listing catalog_loaders.json, running loaders into staged files with a diff,
// committing/discarding staged loads, reloading the merged CatalogStore, and
// the onboarding flow (provider list, key page / key storage, capability
// probe, activating a provider).
//
// Loader processes run synchronously on the calling (bridge worker) thread;
// per-loader progress is pushed through the event sink as `catalog.progress`
// so the web UI can update while the request is still running.
class CatalogRpcService {
 public:
  using EventSink =
      std::function<void(const std::string& type, nlohmann::json params)>;

  explicit CatalogRpcService(CatalogRpcOptions options);
  ~CatalogRpcService();

  CatalogRpcService(const CatalogRpcService&) = delete;
  CatalogRpcService& operator=(const CatalogRpcService&) = delete;

  void set_event_sink(EventSink sink);

  nlohmann::json list_loaders();
  nlohmann::json load(const nlohmann::json& params);
  nlohmann::json commit(const nlohmann::json& params);
  nlohmann::json discard(const nlohmann::json& params);
  nlohmann::json open_definition();
  nlohmann::json reload();

  // Onboarding (spec §2).
  nlohmann::json providers(const nlohmann::json& params);
  nlohmann::json open_key_page(const nlohmann::json& params);
  nlohmann::json open_url(const nlohmann::json& params);
  nlohmann::json models(const nlohmann::json& params);
  nlohmann::json set_key(const nlohmann::json& params);
  nlohmann::json delete_key(const nlohmann::json& params);
  nlohmann::json probe(const nlohmann::json& params);
  nlohmann::json use(const nlohmann::json& params);

  // Merged provider list (built-in providers + imported catalog providers)
  // used by the New Session dialog. Each entry has one common shape; see
  // doc/rpc-protocol.md `provider.list`.
  nlohmann::json provider_list(const nlohmann::json& params);
  // Resolves a provider.list entry id to the agent settings it needs
  // (kind/baseUrl/apiKeySpec/model). Used by agent.prompt for catalog ids.
  nlohmann::json resolve_provider(const nlohmann::json& params);
  // provider.settings.get / provider.settings.set: per-provider URL, API
  // compatibility, key spec/default model, stored in
  // <config>/provider-settings.json. set may also store a raw API key and
  // optionally apply the settings to the active config.json.
  nlohmann::json provider_settings_get(const nlohmann::json& params);
  nlohmann::json provider_settings_set(const nlohmann::json& params);
  // provider.hide {providerId, hidden=true}: removes (or restores) a
  // provider.list entry from the provider pickers. Persisted in config.json
  // "hiddenProviders"; the catalog data itself is untouched.
  nlohmann::json set_hidden(const nlohmann::json& params);

  // True when id names one of the built-in providers loaded at construction
  // from builtin-providers.json.
  bool is_builtin_provider_id(std::string_view id) const;

  const std::filesystem::path& config_dir() const { return options_.config_dir; }

 private:
  std::filesystem::path loaders_path() const;
  // Writes catalog_loaders.json with the bundled default loader definitions
  // when the file does not exist yet.
  void ensure_default_loader_defs();
  std::filesystem::path catalog_dir() const;
  std::filesystem::path capability_cache_path() const;
  std::filesystem::path config_path() const;
  std::filesystem::path provider_settings_path() const;

  std::string saved_settings_key(const nlohmann::json& entry) const;
  void apply_saved_provider_settings(nlohmann::json& entry,
                                     const nlohmann::json& saved) const;

  void emit(const std::string& type, nlohmann::json params);

  bool reload_store(std::string* error, std::vector<std::string>* warnings,
                    int* provider_count);
  // Loads the store on first use (cheap no-op afterwards).
  bool ensure_store(std::string* error);
  // Loads capability_cache.json on first use. Caller must hold store_mutex_.
  void ensure_capability_cache();

  // Key helpers: use the injected store when present, otherwise KeyStore.
  bool key_write(std::string_view provider_id, std::string_view secret);
  std::optional<std::string> key_read(std::string_view provider_id);
  bool key_erase(std::string_view provider_id);
  std::optional<std::string> resolve_secret(std::string_view spec) const;

  bool env_detected(const catalog::CatalogProvider& provider) const;

  platform::IHttpClient* http_client();

  CatalogRpcOptions options_;
  EventSink sink_;

  // Built-in providers loaded from builtin-providers.json (embedded default
  // plus an optional user override in the config dir).
  std::vector<catalog::CatalogProvider> builtin_providers_;

  std::unique_ptr<platform::IHttpClient> owned_http_;
  platform::IHttpClient* http_ = nullptr;

  // Serializes loader runs so two catalog.load requests cannot stage the same
  // name concurrently.
  std::mutex load_mutex_;
  // Protects staged_ and last_results_.
  std::mutex state_mutex_;
  std::map<std::string, catalog::LoadResult> staged_;
  std::map<std::string, nlohmann::json> last_results_;
  // Protects store_ and the capability cache document.
  std::mutex store_mutex_;
  // Serializes the read-modify-write of provider-settings.json.
  std::mutex settings_mutex_;
  std::unique_ptr<catalog::CatalogStore> store_;
  nlohmann::json capability_cache_;
  bool capability_cache_loaded_ = false;
};

}  // namespace kantoku::rpc
