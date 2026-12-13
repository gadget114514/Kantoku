#pragma once

#include <string_view>

namespace kantoku::catalog {

// JSON document embedded at build time from config/catalog-loaders.json.
// Default catalog loader definitions used to seed catalog_loaders.json in the
// user config dir on first use.
std::string_view default_catalog_loaders_json();

}  // namespace kantoku::catalog
