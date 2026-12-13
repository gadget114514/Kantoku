#include "core/catalog/builtin_providers.h"

#include <fstream>
#include <sstream>
#include <system_error>

#include <nlohmann/json.hpp>

#include "core/exec/text.h"
#include "platform/platform.h"

namespace kantoku::catalog {
namespace {

bool read_text_file(const Path& path, std::string* out) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return false;
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  *out = buffer.str();
  return true;
}

std::vector<CatalogProvider> parse_builtin_document(const std::string& text,
                                                    std::string* error) {
  const nlohmann::json document =
      nlohmann::json::parse(exec::strip_utf8_bom(text), nullptr, false);
  if (document.is_discarded() || !document.is_object()) {
    *error = "invalid JSON document";
    return {};
  }
  const auto errors = validate_catalog(document);
  if (!errors.empty()) {
    *error = errors.front();
    return {};
  }
  return parse_catalog(document).providers;
}

}  // namespace

std::vector<CatalogProvider> load_builtin_providers(
    const Path& config_dir, std::vector<std::string>* warnings) {
  const auto warn = [warnings](std::string message) {
    if (warnings != nullptr) {
      warnings->push_back(std::move(message));
    }
  };
  const auto try_file = [&warn](const Path& path,
                                const char* label) -> std::optional<std::vector<CatalogProvider>> {
    std::error_code code;
    if (path.empty() || !std::filesystem::exists(path, code) || code) {
      return std::nullopt;
    }
    std::string text;
    if (!read_text_file(path, &text)) {
      warn(std::string(label) + ": cannot read the file; using the embedded defaults");
      return std::nullopt;
    }
    std::string error;
    std::vector<CatalogProvider> providers =
        parse_builtin_document(text, &error);
    if (!providers.empty()) {
      return providers;
    }
    warn(std::string(label) + ": " + error + "; using the embedded defaults");
    return std::nullopt;
  };

  if (!config_dir.empty()) {
    if (auto providers =
            try_file(config_dir / "builtin-providers.json",
                     "builtin-providers.json")) {
      return *providers;
    }
  }
  const Path app_dir = platform::executable_dir();
  if (!app_dir.empty()) {
    if (auto providers = try_file(app_dir / "builtin-providers.json",
                                  "application builtin-providers.json")) {
      return *providers;
    }
  }

  std::string error;
  std::vector<CatalogProvider> providers =
      parse_builtin_document(std::string(builtin_providers_json()), &error);
  if (providers.empty()) {
    warn("embedded builtin-providers.json: " + error);
  }
  return providers;
}

}  // namespace kantoku::catalog
