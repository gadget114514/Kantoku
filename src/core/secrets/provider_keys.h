#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/secrets/key_store.h"

namespace kantoku::secrets {

// Legacy credential store (Windows Credential Manager, or the file-backed
// POSIX equivalent). Only cred: specs use it now; new keys are written to
// api_keys.json. Tests inject a fake so they never touch the real store.
struct CredentialBackend {
  std::function<std::optional<std::string>(std::string_view target)> read;
  std::function<bool(std::string_view target, std::string_view secret)> write;
  std::function<bool(std::string_view target)> erase;
};

CredentialBackend platform_credential_backend();

// True when `value` references a secret (env:/cred:/key:/opencode/${VAR})
// instead of being a raw pasted key.
bool is_secret_reference(std::string_view value);

struct ProviderKeySave {
  bool ok = false;
  // The value to write into provider.apiKeySpec. Empty for an empty input,
  // which means "keep the existing spec".
  std::string api_key_spec;
  std::string error;
};

struct CredentialMigration {
  bool ok = true;
  int migrated = 0;
  std::vector<std::string> provider_ids;
  std::string error;
};

// Provider Setting key handling plus the one-time cred: -> api_keys.json
// migration. Raw keys never reach the credential backend.
class ProviderSecrets {
 public:
  explicit ProviderSecrets(KeyStore& store, CredentialBackend credentials = {});

  // Raw key -> api_keys.json (<provider_id>) + "key:<provider_id>".
  // Reference -> stored verbatim. Empty input -> no change.
  ProviderKeySave save_key(std::string_view provider_id,
                           std::string_view input);

  // Migrates every cred:kantoku-<id> spec in config.json to api_keys.json +
  // key:<id>. The legacy credential is deleted only after both the key file
  // and config.json were written. Never returns or logs the key itself.
  CredentialMigration migrate_credentials(
      const std::filesystem::path& config_path);

 private:
  KeyStore& store_;
  CredentialBackend credentials_;
};

}  // namespace kantoku::secrets
