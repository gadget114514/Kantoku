#pragma once

#include <string_view>
#include <vector>

#include "core/catalog/catalog.h"

namespace kantoku::catalog {

// JSON document embedded at build time from config/builtin-providers.json.
// Source of truth for the built-in provider definitions is that file, not the
// C++ code.
std::string_view builtin_providers_json();

// Built-in providers used before any catalog loader has run. A user override
// at <config_dir>/builtin-providers.json takes precedence over the embedded
// defaults. A missing or invalid override falls back to the embedded defaults;
// the reason is appended to `warnings` when it is not null.
std::vector<CatalogProvider> load_builtin_providers(
    const Path& config_dir, std::vector<std::string>* warnings = nullptr);

}  // namespace kantoku::catalog
