#include "core/secrets/provider_keys.h"

#include <fstream>
#include <set>
#include <sstream>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/exec/text.h"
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

namespace kantoku::secrets {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kCredPrefix = "cred:";
constexpr std::string_view kKantokuPrefix = "kantoku-";
constexpr const char* kSpecFields[] = {"apiKeySpec", "apiKey", "api_key",
                                      "api_key_spec"};

bool is_spec_field(std::string_view key) {
  for (const char* field : kSpecFields) {
    if (key == field) {
      return true;
    }
  }
  return false;
}

std::string read_text_file(const fs::path& path, bool* found) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    if (found != nullptr) {
      *found = false;
    }
    return {};
  }
  if (found != nullptr) {
    *found = true;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

bool write_json_atomic(const fs::path& path, const nlohmann::json& document,
                       std::string* error) {
  std::error_code code;
  if (!path.parent_path().empty()) {
    fs::create_directories(path.parent_path(), code);
  }
  const fs::path temp = path.string() + ".tmp";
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

// Collects every JSON string value stored under an API-key spec field whose
// text is cred:kantoku-<id>.
void collect_credential_specs(nlohmann::json& node,
                              std::vector<nlohmann::json*>* specs) {
  if (node.is_object() || node.is_array()) {
    for (auto it = node.begin(); it != node.end(); ++it) {
      nlohmann::json& value = it.value();
      if (value.is_string()) {
        if (!node.is_object() || !is_spec_field(it.key())) {
          continue;
        }
        const std::string text = value.get<std::string>();
        if (text.rfind(kCredPrefix, 0) == 0 &&
            text.size() > kCredPrefix.size() + kKantokuPrefix.size() &&
            text.compare(kCredPrefix.size(), kKantokuPrefix.size(),
                         kKantokuPrefix) == 0) {
          specs->push_back(&value);
        }
      } else {
        collect_credential_specs(value, specs);
      }
    }
  }
}

}  // namespace

CredentialBackend platform_credential_backend() {
  CredentialBackend backend;
  backend.read = [](std::string_view target) {
    return platform::credential_store_read(target);
  };
  backend.write = [](std::string_view target, std::string_view secret) {
    return platform::credential_store_write(target, secret);
  };
  backend.erase = [](std::string_view target) {
    return platform::credential_store_delete(target);
  };
  return backend;
}

bool is_secret_reference(std::string_view value) {
  return value.rfind("env:", 0) == 0 || value.rfind("cred:", 0) == 0 ||
         value.rfind("key:", 0) == 0 || value == "opencode" ||
         value.rfind("opencode:", 0) == 0 ||
         (value.size() >= 4 && value.substr(0, 2) == "${" &&
          value.back() == '}');
}

ProviderSecrets::ProviderSecrets(KeyStore& store,
                                 CredentialBackend credentials)
    : store_(store), credentials_(std::move(credentials)) {
  // An entirely empty backend means "use the real platform store". A partial
  // backend (tests) keeps its missing operations empty so nothing falls
  // through to the real credential store.
  if (!credentials_.read && !credentials_.write && !credentials_.erase) {
    credentials_ = platform_credential_backend();
  }
}

ProviderKeySave ProviderSecrets::save_key(std::string_view provider_id,
                                          std::string_view input) {
  ProviderKeySave result;
  const std::string value(input);
  if (value.empty()) {
    result.ok = true;
    return result;
  }
  if (is_secret_reference(value)) {
    result.ok = true;
    result.api_key_spec = value;
    return result;
  }
  if (provider_id.empty()) {
    result.error = "provider id must be non-empty";
    return result;
  }
  std::string error;
  if (!store_.set(provider_id, value, &error)) {
    result.error = error.empty() ? "failed to save the API key" : error;
    return result;
  }
  result.ok = true;
  result.api_key_spec = "key:" + std::string(provider_id);
  return result;
}

CredentialMigration ProviderSecrets::migrate_credentials(
    const fs::path& config_path) {
  CredentialMigration result;
  bool found = false;
  const std::string text = read_text_file(config_path, &found);
  if (!found) {
    return result;
  }
  nlohmann::json document =
      nlohmann::json::parse(exec::strip_utf8_bom(text), nullptr, false);
  if (!document.is_object()) {
    result.ok = false;
    result.error = "config.json is not a JSON object";
    return result;
  }

  std::vector<nlohmann::json*> specs;
  collect_credential_specs(document, &specs);

  struct Pending {
    nlohmann::json* spec;
    std::string target;
    std::string provider_id;
  };
  std::vector<Pending> pending;
  std::set<std::string> seen_ids;
  for (nlohmann::json* spec : specs) {
    const std::string value = spec->get<std::string>();
    const std::string target = value.substr(kCredPrefix.size());
    const std::string provider_id = target.substr(kKantokuPrefix.size());
    if (provider_id.empty()) {
      continue;
    }
    std::optional<std::string> secret;
    if (credentials_.read) {
      secret = credentials_.read(target);
    }
    if (!secret.has_value() || secret->empty()) {
      continue;
    }
    std::string error;
    if (!store_.set(provider_id, *secret, &error)) {
      result.ok = false;
      if (result.error.empty()) {
        result.error =
            error.empty() ? "failed to write api_keys.json" : error;
      }
      // The credential is kept: the spec still points at it.
      continue;
    }
    pending.push_back({spec, target, provider_id});
  }

  if (pending.empty()) {
    return result;
  }

  for (const Pending& item : pending) {
    *item.spec = "key:" + item.provider_id;
  }
  std::string write_error;
  if (!write_json_atomic(config_path, document, &write_error)) {
    // config.json still references the credentials, so nothing is deleted.
    result.ok = false;
    result.error =
        write_error.empty() ? "failed to write config.json" : write_error;
    return result;
  }

  std::set<std::string> erased;
  for (const Pending& item : pending) {
    if (!erased.insert(item.target).second) {
      continue;
    }
    if (credentials_.erase && !credentials_.erase(item.target)) {
      result.ok = false;
      if (result.error.empty()) {
        result.error = "failed to delete legacy credential: " + item.target;
      }
    }
    if (seen_ids.insert(item.provider_id).second) {
      result.provider_ids.push_back(item.provider_id);
    }
  }
  result.migrated = static_cast<int>(result.provider_ids.size());
  return result;
}

}  // namespace kantoku::secrets
