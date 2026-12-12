#include "core/catalog/catalog.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>

#include "core/exec/text.h"
#include "platform/platform.h"

namespace kantoku::catalog {
namespace {

std::string read_text_file(const Path& path, bool* found = nullptr) {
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

std::vector<std::string> string_array(const nlohmann::json& node) {
  std::vector<std::string> values;
  if (!node.is_array()) {
    return values;
  }
  for (const auto& item : node) {
    if (item.is_string()) {
      values.push_back(item.get<std::string>());
    }
  }
  return values;
}

void apply_model_overrides(CatalogProvider& provider,
                           const nlohmann::json& models,
                           std::vector<std::string>& warnings) {
  if (!models.is_object()) {
    warnings.push_back("override for '" + provider.id +
                       "': models must be an object");
    return;
  }

  std::vector<std::string> deny;
  std::vector<std::string> allow;
  if (models.contains("deny")) {
    if (models.at("deny").is_array()) {
      deny = string_array(models.at("deny"));
    } else {
      warnings.push_back("override for '" + provider.id +
                         "': models.deny must be an array");
    }
  }
  if (models.contains("allow")) {
    if (models.at("allow").is_array()) {
      allow = string_array(models.at("allow"));
    } else {
      warnings.push_back("override for '" + provider.id +
                         "': models.allow must be an array");
    }
  }

  if (!deny.empty() || !allow.empty()) {
    std::vector<CatalogModel> kept;
    for (auto& model : provider.models) {
      if (std::find(deny.begin(), deny.end(), model.id) != deny.end()) {
        continue;
      }
      if (!allow.empty() &&
          std::find(allow.begin(), allow.end(), model.id) == allow.end()) {
        continue;
      }
      kept.push_back(std::move(model));
    }
    provider.models = std::move(kept);
  }

  if (models.contains("tier")) {
    const nlohmann::json& tier = models.at("tier");
    if (tier.is_string()) {
      const std::string value = tier.get<std::string>();
      for (auto& model : provider.models) {
        model.tier = value;
      }
    } else if (tier.is_object()) {
      for (auto& model : provider.models) {
        if (tier.contains(model.id) && tier.at(model.id).is_string()) {
          model.tier = tier.at(model.id).get<std::string>();
        }
      }
    } else {
      warnings.push_back("override for '" + provider.id +
                         "': models.tier must be a string or object");
    }
  }
}

void apply_provider_override(CatalogProvider& provider,
                             const nlohmann::json& override_node,
                             std::vector<std::string>& warnings) {
  if (!override_node.is_object()) {
    warnings.push_back("override for '" + provider.id +
                       "' must be an object");
    return;
  }

  if (override_node.contains("enabled")) {
    if (override_node.at("enabled").is_boolean()) {
      provider.enabled = override_node.at("enabled").get<bool>();
    } else {
      warnings.push_back("override for '" + provider.id +
                         "': enabled must be a boolean");
    }
  }
  if (override_node.contains("priority")) {
    if (override_node.at("priority").is_number_integer()) {
      provider.priority = override_node.at("priority").get<int>();
    } else {
      warnings.push_back("override for '" + provider.id +
                         "': priority must be an integer");
    }
  }
  if (override_node.contains("api_key_spec")) {
    if (override_node.at("api_key_spec").is_string()) {
      provider.api_key_spec =
          override_node.at("api_key_spec").get<std::string>();
    } else {
      warnings.push_back("override for '" + provider.id +
                         "': api_key_spec must be a string");
    }
  }
  if (override_node.contains("url_params")) {
    if (override_node.at("url_params").is_array()) {
      provider.url_params = string_array(override_node.at("url_params"));
    } else {
      warnings.push_back("override for '" + provider.id +
                         "': url_params must be an array");
    }
  }
  if (override_node.contains("tier")) {
    if (override_node.at("tier").is_string()) {
      provider.tier = override_node.at("tier").get<std::string>();
    } else {
      warnings.push_back("override for '" + provider.id +
                         "': tier must be a string");
    }
  }
  if (override_node.contains("models")) {
    apply_model_overrides(provider, override_node.at("models"), warnings);
  }
}

struct OverrideEntry {
  std::string id;
  nlohmann::json node;
};

std::vector<OverrideEntry> parse_override_entries(
    const nlohmann::json& document, std::string* error) {
  std::vector<OverrideEntry> entries;
  if (!document.is_object()) {
    *error = "providers.override.json root must be an object";
    return entries;
  }
  if (document.contains("schema_version") &&
      document.at("schema_version").is_number_integer() &&
      document.at("schema_version").get<int>() != kCatalogSchemaVersion) {
    *error = "providers.override.json has unsupported schema_version " +
             document.at("schema_version").dump();
    return entries;
  }
  if (!document.contains("providers")) {
    return entries;
  }
  const nlohmann::json& providers = document.at("providers");
  if (providers.is_object()) {
    for (auto it = providers.begin(); it != providers.end(); ++it) {
      entries.push_back({it.key(), it.value()});
    }
  } else if (providers.is_array()) {
    for (std::size_t index = 0; index < providers.size(); ++index) {
      const nlohmann::json& item = providers.at(index);
      if (!item.is_object() || !item.contains("id") ||
          !item.at("id").is_string()) {
        *error = "providers.override.json providers[" +
                 std::to_string(index) + "] must be an object with an id";
        return {};
      }
      entries.push_back({item.at("id").get<std::string>(), item});
    }
  } else {
    *error = "providers.override.json providers must be an object or array";
    return entries;
  }
  return entries;
}

}  // namespace

CatalogStore::CatalogStore(Path config_dir)
    : config_dir_(std::move(config_dir)) {}

CatalogStore::CatalogStore(Path config_dir,
                           std::vector<CatalogLoaderDef> loaders)
    : config_dir_(std::move(config_dir)),
      loaders_(std::move(loaders)),
      loaders_from_file_(false) {}

void CatalogStore::set_loaders(std::vector<CatalogLoaderDef> loaders) {
  loaders_ = std::move(loaders);
  loaders_from_file_ = false;
}

bool CatalogStore::reload(std::string* error) {
  std::vector<CatalogLoaderDef> loaders = loaders_;
  if (loaders_from_file_) {
    LoaderDefsResult defs =
        load_loader_defs(loaders_file_for(config_dir_));
    if (!defs.ok()) {
      if (error != nullptr) {
        *error = "catalog_loaders.json: ";
        for (std::size_t i = 0; i < defs.errors.size(); ++i) {
          if (i != 0) {
            *error += "; ";
          }
          *error += defs.errors[i];
        }
      }
      return false;
    }
    loaders = std::move(defs.loaders);
  }

  std::vector<CatalogProvider> providers;
  std::vector<std::string> warnings;
  std::map<std::string, std::string> provider_source;
  std::set<std::string> definition_names;

  const auto merge_document = [&](const nlohmann::json& document,
                                  const std::string& source_name) {
    if (!document.is_object() || !document.contains("providers") ||
        !document.at("providers").is_array()) {
      warnings.push_back("catalog '" + source_name +
                         "' has no providers array; skipped");
      return;
    }
    for (const auto& item : document.at("providers")) {
      if (!item.is_object() || !item.contains("id") ||
          !item.at("id").is_string()) {
        warnings.push_back("catalog '" + source_name +
                           "' contains a provider without an id; skipped");
        continue;
      }
      CatalogProvider provider = parse_provider(item);
      provider.source_catalog = source_name;
      const auto existing = provider_source.find(provider.id);
      if (existing != provider_source.end()) {
        warnings.push_back("provider '" + provider.id + "' from catalog '" +
                           source_name + "' ignored (already provided by '" +
                           existing->second + "')");
        continue;
      }
      provider_source[provider.id] = source_name;
      providers.push_back(std::move(provider));
    }
  };

  const auto load_catalog_file = [&](const std::string& name,
                                     const Path& path) {
    bool found = false;
    const std::string text = read_text_file(path, &found);
    if (!found) {
      return;
    }
    nlohmann::json document;
    try {
      document = nlohmann::json::parse(exec::strip_utf8_bom(text));
    } catch (const std::exception& exception) {
      warnings.push_back("catalog '" + name + "' is not valid JSON: " +
                         exception.what());
      return;
    }
    merge_document(document, name);
  };

  const Path catalogs = catalog_dir();
  for (const auto& loader : loaders) {
    definition_names.insert(loader.name);
    const Path path = catalogs / (loader.name + ".json");
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
      continue;
    }
    load_catalog_file(loader.name, path);
  }

  // Pick up catalog files that have no loader definition (for example a
  // file left over after a definition was renamed); definition order wins.
  std::vector<Path> leftovers;
  std::error_code ec;
  if (std::filesystem::exists(catalogs, ec)) {
    for (const auto& entry :
         std::filesystem::directory_iterator(catalogs, ec)) {
      if (ec) {
        break;
      }
      if (!entry.is_regular_file() || entry.path().extension() != ".json") {
        continue;
      }
      const std::string name = entry.path().stem().string();
      if (definition_names.find(name) != definition_names.end()) {
        continue;
      }
      if (!name.empty() && name.front() == '.') {
        continue;  // staged temp files
      }
      leftovers.push_back(entry.path());
    }
  }
  std::sort(leftovers.begin(), leftovers.end());
  for (const auto& path : leftovers) {
    load_catalog_file(path.stem().string(), path);
  }

  const Path overrides_path = override_path();
  bool overrides_found = false;
  const std::string overrides_text =
      read_text_file(overrides_path, &overrides_found);
  if (overrides_found) {
    nlohmann::json document;
    try {
      document = nlohmann::json::parse(exec::strip_utf8_bom(overrides_text));
    } catch (const std::exception& exception) {
      if (error != nullptr) {
        *error = std::string("providers.override.json is not valid JSON: ") +
                 exception.what();
      }
      return false;
    }
    std::string override_error;
    const std::vector<OverrideEntry> entries =
        parse_override_entries(document, &override_error);
    if (!override_error.empty()) {
      if (error != nullptr) {
        *error = override_error;
      }
      return false;
    }
    std::map<std::string, CatalogProvider*> by_id;
    for (auto& provider : providers) {
      by_id[provider.id] = &provider;
    }
    for (const auto& entry : entries) {
      const auto found = by_id.find(entry.id);
      if (found == by_id.end()) {
        warnings.push_back("override for unknown provider '" + entry.id +
                           "' ignored");
        continue;
      }
      apply_provider_override(*found->second, entry.node, warnings);
    }
  }

  loaders_ = std::move(loaders);
  providers_ = std::move(providers);
  warnings_ = std::move(warnings);
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

const CatalogProvider* CatalogStore::find(std::string_view id) const {
  for (const auto& provider : providers_) {
    if (provider.id == id) {
      return &provider;
    }
  }
  return nullptr;
}

Path CatalogStore::catalog_dir() const {
  return catalog_dir_for(config_dir_);
}

Path CatalogStore::override_path() const {
  return override_file_for(config_dir_);
}

}  // namespace kantoku::catalog
