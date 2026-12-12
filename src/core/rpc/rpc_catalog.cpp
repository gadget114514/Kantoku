#include "core/rpc/rpc_catalog.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <sstream>
#include <utility>

#include "core/exec/process.h"
#include "platform/platform.h"

namespace kantoku::rpc {
namespace {

namespace catalog = kantoku::catalog;

std::string iso_time(std::chrono::system_clock::time_point point) {
  const std::time_t seconds = std::chrono::system_clock::to_time_t(point);
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &seconds);
#else
  gmtime_r(&seconds, &utc);
#endif
  char buffer[32]{};
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
  return buffer;
}

std::chrono::system_clock::time_point to_system_time(
    std::filesystem::file_time_type file_time) {
  using namespace std::chrono;
  return time_point_cast<system_clock::duration>(
      file_time - decltype(file_time)::clock::now() + system_clock::now());
}

std::string read_text_file(const std::filesystem::path& path,
                           bool* found = nullptr) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    if (found != nullptr) {
      *found = false;
    }
    return {};
  }
  if (found != nullptr) {
    *found = true;
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

int provider_count_of_document(const nlohmann::json& document) {
  if (!document.is_object() || !document.contains("providers") ||
      !document.at("providers").is_array()) {
    return 0;
  }
  return static_cast<int>(document.at("providers").size());
}

int provider_count_of_file(const std::filesystem::path& path) {
  bool found = false;
  const std::string text = read_text_file(path, &found);
  if (!found || text.empty()) {
    return 0;
  }
  const nlohmann::json document = nlohmann::json::parse(text, nullptr, false);
  if (document.is_discarded()) {
    return 0;
  }
  return provider_count_of_document(document);
}

nlohmann::json diff_to_json(const catalog::CatalogDiff& diff) {
  return {{"added", diff.added_providers},
          {"removed", diff.removed_providers},
          {"changedLimits", diff.changed_limits}};
}

nlohmann::json load_result_to_json(const catalog::LoadResult& result,
                                   int provider_count) {
  return {{"name", result.name},
          {"ok", result.ok},
          {"staged", !result.staged_path.empty()},
          {"diff", diff_to_json(result.diff)},
          {"error", result.error},
          {"stderrTail", result.stderr_tail},
          {"providerCount", provider_count}};
}

nlohmann::json last_result_summary(const catalog::LoadResult& result,
                                   int provider_count) {
  return {{"ok", result.ok},
          {"error", result.error},
          {"stderrTail", result.stderr_tail},
          {"at", iso_time(std::chrono::system_clock::now())},
          {"diff", diff_to_json(result.diff)},
          {"providerCount", provider_count}};
}

std::vector<std::string> string_list(const nlohmann::json& params,
                                    const char* key) {
  std::vector<std::string> values;
  if (!params.is_object() || !params.contains(key) ||
      !params.at(key).is_array()) {
    return values;
  }
  for (const auto& item : params.at(key)) {
    if (item.is_string()) {
      const std::string value = item.get<std::string>();
      if (!value.empty() &&
          std::find(values.begin(), values.end(), value) == values.end()) {
        values.push_back(value);
      }
    }
  }
  return values;
}

}  // namespace

CatalogRpcService::CatalogRpcService(std::filesystem::path config_dir)
    : config_dir_(std::move(config_dir)) {}

CatalogRpcService::~CatalogRpcService() {
  // Staged loads are uncommitted by definition; drop their temp files.
  std::lock_guard<std::mutex> guard(state_mutex_);
  for (auto& [name, result] : staged_) {
    (void)name;
    catalog::discard_load(result);
  }
  staged_.clear();
}

void CatalogRpcService::set_event_sink(EventSink sink) {
  sink_ = std::move(sink);
}

std::filesystem::path CatalogRpcService::loaders_path() const {
  return catalog::loaders_file_for(config_dir_);
}

std::filesystem::path CatalogRpcService::catalog_dir() const {
  return catalog::catalog_dir_for(config_dir_);
}

void CatalogRpcService::emit(const std::string& type, nlohmann::json params) {
  if (sink_) {
    sink_(type, std::move(params));
  }
}

bool CatalogRpcService::reload_store(std::string* error,
                                     std::vector<std::string>* warnings,
                                     int* provider_count) {
  std::lock_guard<std::mutex> guard(store_mutex_);
  if (!store_) {
    store_ = std::make_unique<catalog::CatalogStore>(config_dir_);
  }
  std::string reload_error;
  const bool ok = store_->reload(&reload_error);
  if (warnings != nullptr) {
    *warnings = store_->warnings();
  }
  if (provider_count != nullptr) {
    *provider_count = static_cast<int>(store_->providers().size());
  }
  if (error != nullptr) {
    *error = ok ? std::string() : reload_error;
  }
  return ok;
}

nlohmann::json CatalogRpcService::list_loaders() {
  const catalog::LoaderDefsResult defs =
      catalog::load_loader_defs(loaders_path());

  std::map<std::string, nlohmann::json> last_results;
  std::vector<std::string> staged_names;
  {
    std::lock_guard<std::mutex> guard(state_mutex_);
    last_results = last_results_;
    for (const auto& [name, result] : staged_) {
      (void)result;
      staged_names.push_back(name);
    }
  }

  nlohmann::json loaders = nlohmann::json::array();
  for (const auto& def : defs.loaders) {
    const std::filesystem::path file = catalog_dir() / (def.name + ".json");
    std::error_code ec;
    nlohmann::json last_updated = nullptr;
    nlohmann::json last_updated_ms = 0;
    int provider_count = 0;
    if (std::filesystem::is_regular_file(file, ec)) {
      const auto stamp = std::filesystem::last_write_time(file, ec);
      if (!ec) {
        const auto point = to_system_time(stamp);
        last_updated = iso_time(point);
        last_updated_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              point.time_since_epoch())
                              .count();
      }
      provider_count = provider_count_of_file(file);
    }
    nlohmann::json entry = {
        {"name", def.name},
        {"enabled", def.enabled},
        {"program", def.program},
        {"args", def.args},
        {"timeoutSec", def.timeout_sec},
        {"providerCount", provider_count},
        {"lastUpdated", std::move(last_updated)},
        {"lastUpdatedMs", std::move(last_updated_ms)},
        {"lastResult", nullptr},
    };
    const auto found = last_results.find(def.name);
    if (found != last_results.end()) {
      entry["lastResult"] = found->second;
    }
    loaders.push_back(std::move(entry));
  }

  std::string reload_error;
  std::vector<std::string> warnings;
  int merged_count = 0;
  const bool store_ok = reload_store(&reload_error, &warnings, &merged_count);

  nlohmann::json result = {
      {"ok", defs.ok() && store_ok},
      {"path", platform::path_to_utf8(loaders_path())},
      {"catalogDir", platform::path_to_utf8(catalog_dir())},
      {"loaders", std::move(loaders)},
      {"errors", defs.errors},
      {"warnings", std::move(warnings)},
      {"providerCount", merged_count},
      {"staged", std::move(staged_names)},
  };
  if (!store_ok) {
    result["storeError"] = reload_error;
  }
  return result;
}

nlohmann::json CatalogRpcService::load(const nlohmann::json& params) {
  const bool all = params.is_object() && params.contains("all") &&
                   params.at("all").is_boolean() && params.at("all").get<bool>();
  const std::vector<std::string> requested = string_list(params, "names");
  if (!all && requested.empty()) {
    return {{"ok", false},
            {"error", "catalog.load needs a names[] array or all:true"},
            {"results", nlohmann::json::array()}};
  }

  std::lock_guard<std::mutex> load_guard(load_mutex_);
  const catalog::LoaderDefsResult defs =
      catalog::load_loader_defs(loaders_path());

  std::vector<catalog::CatalogLoaderDef> targets;
  nlohmann::json unknown = nlohmann::json::array();
  if (all) {
    for (const auto& def : defs.loaders) {
      if (def.enabled) {
        targets.push_back(def);
      }
    }
  } else {
    for (const auto& name : requested) {
      const auto found = std::find_if(
          defs.loaders.begin(), defs.loaders.end(),
          [&name](const catalog::CatalogLoaderDef& def) {
            return def.name == name;
          });
      if (found == defs.loaders.end()) {
        unknown.push_back(name);
      } else {
        targets.push_back(*found);
      }
    }
  }

  auto runner = exec::make_process_runner();
  const std::filesystem::path directory = catalog_dir();
  nlohmann::json results = nlohmann::json::array();
  int index = 0;
  int succeeded = 0;
  for (const auto& def : targets) {
    ++index;
    emit("catalog.progress", {{"name", def.name},
                              {"index", index},
                              {"total", static_cast<int>(targets.size())},
                              {"state", "running"}});
    catalog::LoadResult result = catalog::run_loader(def, directory, *runner);
    int provider_count = 0;
    if (result.ok) {
      provider_count = provider_count_of_file(result.staged_path);
    }
    {
      std::lock_guard<std::mutex> guard(state_mutex_);
      const auto existing = staged_.find(def.name);
      if (existing != staged_.end()) {
        catalog::discard_load(existing->second);
        staged_.erase(existing);
      }
      if (result.ok) {
        staged_[def.name] = result;
      }
      last_results_[def.name] = last_result_summary(result, provider_count);
    }
    if (result.ok) {
      ++succeeded;
    }
    results.push_back(load_result_to_json(result, provider_count));
    emit("catalog.progress", {{"name", def.name},
                              {"index", index},
                              {"total", static_cast<int>(targets.size())},
                              {"state", result.ok ? "done" : "failed"},
                              {"ok", result.ok},
                              {"error", result.error},
                              {"providerCount", provider_count}});
  }

  return {{"ok", unknown.empty() &&
                   succeeded == static_cast<int>(targets.size())},
          {"results", std::move(results)},
          {"loaded", succeeded},
          {"failed", static_cast<int>(targets.size()) - succeeded},
          {"unknown", std::move(unknown)},
          {"errors", defs.errors}};
}

nlohmann::json CatalogRpcService::commit(const nlohmann::json& params) {
  const std::vector<std::string> names = string_list(params, "names");
  if (names.empty()) {
    return {{"ok", false}, {"error", "catalog.commit needs a names[] array"}};
  }

  nlohmann::json committed = nlohmann::json::array();
  nlohmann::json failed = nlohmann::json::array();
  {
    std::lock_guard<std::mutex> guard(state_mutex_);
    for (const auto& name : names) {
      const auto found = staged_.find(name);
      if (found == staged_.end()) {
        failed.push_back(
            {{"name", name}, {"error", "no staged load for '" + name + "'"}});
        continue;
      }
      std::string error;
      if (!catalog::commit_load(found->second, &error)) {
        failed.push_back(
            {{"name", name},
             {"error", error.empty() ? "failed to commit" : error}});
        continue;
      }
      staged_.erase(found);
      committed.push_back(name);
    }
  }

  std::string reload_error;
  std::vector<std::string> warnings;
  int provider_count = 0;
  const bool reloaded = reload_store(&reload_error, &warnings, &provider_count);

  return {{"ok", failed.empty() && reloaded},
          {"committed", std::move(committed)},
          {"failed", std::move(failed)},
          {"reloaded", reloaded},
          {"reloadError", reload_error},
          {"providerCount", provider_count},
          {"warnings", std::move(warnings)}};
}

nlohmann::json CatalogRpcService::discard(const nlohmann::json& params) {
  const std::vector<std::string> names = string_list(params, "names");
  if (names.empty()) {
    return {{"ok", false}, {"error", "catalog.discard needs a names[] array"}};
  }

  nlohmann::json discarded = nlohmann::json::array();
  nlohmann::json not_staged = nlohmann::json::array();
  {
    std::lock_guard<std::mutex> guard(state_mutex_);
    for (const auto& name : names) {
      const auto found = staged_.find(name);
      if (found == staged_.end()) {
        not_staged.push_back(name);
        continue;
      }
      catalog::discard_load(found->second);
      staged_.erase(found);
      discarded.push_back(name);
    }
  }
  return {{"ok", true},
          {"discarded", std::move(discarded)},
          {"notStaged", std::move(not_staged)}};
}

nlohmann::json CatalogRpcService::open_definition() {
  const std::filesystem::path path = loaders_path();
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
      return {{"ok", false},
              {"path", platform::path_to_utf8(path)},
              {"error", "cannot create catalog_loaders.json"}};
    }
    out << catalog::loader_defs_to_json({}).dump(2) << "\n";
    out.close();
  }
  std::string error;
  const bool opened = platform::open_in_default_app(path, &error);
  return {{"ok", opened},
          {"path", platform::path_to_utf8(path)},
          {"error", error}};
}

nlohmann::json CatalogRpcService::reload() {
  const catalog::LoaderDefsResult defs =
      catalog::load_loader_defs(loaders_path());
  std::string reload_error;
  std::vector<std::string> warnings;
  int provider_count = 0;
  const bool reloaded = reload_store(&reload_error, &warnings, &provider_count);
  return {{"ok", defs.ok() && reloaded},
          {"loaderCount", static_cast<int>(defs.loaders.size())},
          {"providerCount", provider_count},
          {"warnings", std::move(warnings)},
          {"errors", defs.errors},
          {"error", reload_error}};
}

}  // namespace kantoku::rpc
