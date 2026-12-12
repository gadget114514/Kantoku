#include "core/secrets/key_store.h"

#include <fstream>
#include <mutex>
#include <utility>

#include <nlohmann/json.hpp>

#include "platform/platform.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace kantoku::secrets {
namespace {

namespace fs = std::filesystem;

constexpr int kSchemaVersion = 1;
constexpr const char* kKeysFile = "api_keys.json";

// Serializes reads/writes inside this process. The atomic rename keeps the
// file consistent for other processes.
std::mutex& store_mutex() {
  static std::mutex mutex;
  return mutex;
}

nlohmann::json empty_document() {
  return {{"schema_version", kSchemaVersion},
          {"keys", nlohmann::json::object()}};
}

nlohmann::json read_document(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return empty_document();
  }
  nlohmann::json document = nlohmann::json::parse(in, nullptr, false);
  if (!document.is_object()) {
    return empty_document();
  }
  if (!document.contains("schema_version") ||
      !document.at("schema_version").is_number()) {
    document["schema_version"] = kSchemaVersion;
  }
  if (!document.contains("keys") || !document.at("keys").is_object()) {
    document["keys"] = nlohmann::json::object();
  }
  return document;
}

bool write_document_atomic(const fs::path& path,
                           const nlohmann::json& document,
                           std::string* error) {
  std::error_code code;
  if (!path.parent_path().empty()) {
    fs::create_directories(path.parent_path(), code);
  }
  fs::path temp = path;
  temp += ".tmp";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
      if (error != nullptr) {
        *error = "cannot write " + platform::path_to_utf8(path);
      }
      return false;
    }
    out << document.dump(2) << "\n";
    out.flush();
    if (!out) {
      if (error != nullptr) {
        *error = "failed while writing " + platform::path_to_utf8(path);
      }
      return false;
    }
  }
#ifndef _WIN32
  ::chmod(temp.c_str(), 0600);
#endif
#ifdef _WIN32
  if (MoveFileExW(temp.c_str(), path.c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return true;
  }
  if (error != nullptr) {
    *error = "failed to replace " + platform::path_to_utf8(path) + " (error " +
             std::to_string(GetLastError()) + ")";
  }
  return false;
#else
  fs::rename(temp, path, code);
  if (code) {
    if (error != nullptr) {
      *error = "failed to replace " + platform::path_to_utf8(path) + ": " +
               code.message();
    }
    return false;
  }
  return true;
#endif
}

bool valid_id(std::string_view provider_id) {
  return !provider_id.empty();
}

}  // namespace

KeyStore::KeyStore(std::filesystem::path private_dir)
    : private_dir_(private_dir.empty() ? platform::resolve_private_dir()
                                       : std::move(private_dir)) {}

fs::path KeyStore::directory() const { return private_dir_; }

fs::path KeyStore::path() const { return private_dir_ / kKeysFile; }

std::optional<std::string> KeyStore::get(std::string_view provider_id) const {
  if (!valid_id(provider_id)) {
    return std::nullopt;
  }
  std::lock_guard<std::mutex> guard(store_mutex());
  const nlohmann::json document = read_document(path());
  const auto& keys = document.at("keys");
  const std::string id(provider_id);
  if (!keys.contains(id) || !keys.at(id).is_string()) {
    return std::nullopt;
  }
  std::string value = keys.at(id).get<std::string>();
  if (value.empty()) {
    return std::nullopt;
  }
  return value;
}

bool KeyStore::has(std::string_view provider_id) const {
  return get(provider_id).has_value();
}

bool KeyStore::set(std::string_view provider_id, std::string_view key,
                   std::string* error) {
  if (!valid_id(provider_id) || key.empty()) {
    if (error != nullptr) {
      *error = "provider id and key must be non-empty";
    }
    return false;
  }
  std::lock_guard<std::mutex> guard(store_mutex());
  nlohmann::json document = read_document(path());
  document["keys"][std::string(provider_id)] = std::string(key);
  return write_document_atomic(path(), document, error);
}

bool KeyStore::erase(std::string_view provider_id, std::string* error) {
  if (!valid_id(provider_id)) {
    if (error != nullptr) {
      *error = "provider id must be non-empty";
    }
    return false;
  }
  std::lock_guard<std::mutex> guard(store_mutex());
  nlohmann::json document = read_document(path());
  const std::string id(provider_id);
  if (!document.at("keys").contains(id)) {
    return false;
  }
  document["keys"].erase(id);
  return write_document_atomic(path(), document, error);
}

std::optional<std::string> resolve_secret_spec(std::string_view spec) {
  if (spec.rfind("key:", 0) == 0) {
    const std::string provider_id(spec.substr(4));
    KeyStore store;
    return store.get(provider_id);
  }
  return platform::resolve_secret(spec);
}

}  // namespace kantoku::secrets
