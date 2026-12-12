#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/catalog/catalog.h"

namespace kantoku::rpc {

// Backs the catalog.* RPC family used by the settings dialog "Catalog" tab:
// listing catalog_loaders.json, running loaders into staged files with a diff,
// committing/discarding staged loads and reloading the merged CatalogStore.
//
// Loader processes run synchronously on the calling (bridge worker) thread;
// per-loader progress is pushed through the event sink as `catalog.progress`
// so the web UI can update while the request is still running.
class CatalogRpcService {
 public:
  using EventSink =
      std::function<void(const std::string& type, nlohmann::json params)>;

  explicit CatalogRpcService(std::filesystem::path config_dir);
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

  const std::filesystem::path& config_dir() const { return config_dir_; }

 private:
  std::filesystem::path loaders_path() const;
  std::filesystem::path catalog_dir() const;

  void emit(const std::string& type, nlohmann::json params);

  bool reload_store(std::string* error, std::vector<std::string>* warnings,
                    int* provider_count);

  std::filesystem::path config_dir_;
  EventSink sink_;

  // Serializes loader runs so two catalog.load requests cannot stage the same
  // name concurrently.
  std::mutex load_mutex_;
  // Protects staged_ and last_results_.
  std::mutex state_mutex_;
  std::map<std::string, catalog::LoadResult> staged_;
  std::map<std::string, nlohmann::json> last_results_;
  // Protects store_.
  std::mutex store_mutex_;
  std::unique_ptr<catalog::CatalogStore> store_;
};

}  // namespace kantoku::rpc
