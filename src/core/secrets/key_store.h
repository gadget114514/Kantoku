#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace kantoku::secrets {

// Plain-JSON API key store:
//   <private dir>/api_keys.json
//   {"schema_version":1,"keys":{"<providerId>":"<key>"}}
//
// The private dir is platform::resolve_private_dir()
// (%USERPROFILE%\.kantoku\private). Every agent tool is always denied access
// to that folder, so keys can only be managed through the settings UI / RPC.
// Writes are atomic (temp file + rename) and the file is created on first use.
class KeyStore {
 public:
  // `private_dir` is for tests; an empty value means the real private folder.
  explicit KeyStore(std::filesystem::path private_dir = {});

  std::filesystem::path directory() const;
  std::filesystem::path path() const;

  std::optional<std::string> get(std::string_view provider_id) const;
  bool has(std::string_view provider_id) const;
  bool set(std::string_view provider_id, std::string_view key,
           std::string* error = nullptr);
  bool erase(std::string_view provider_id, std::string* error = nullptr);

 private:
  std::filesystem::path private_dir_;
};

// Resolves a secret spec: key:<providerId> through the KeyStore, everything
// else (env:, cred:, opencode, ${VAR}) through platform::resolve_secret.
std::optional<std::string> resolve_secret_spec(std::string_view spec);

}  // namespace kantoku::secrets
