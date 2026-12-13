#include "core/catalog/catalog.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <utility>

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

namespace kantoku::catalog {
namespace {

constexpr std::size_t kStderrTailLimit = 2000;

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

bool write_text_file(const Path& path, std::string_view text,
                     std::string* error) {
  std::error_code ec;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) {
    if (error != nullptr) {
      *error = "cannot open " + platform::path_to_utf8(path) + " for writing";
    }
    return false;
  }
  stream.write(text.data(), static_cast<std::streamsize>(text.size()));
  if (!stream) {
    if (error != nullptr) {
      *error = "failed to write " + platform::path_to_utf8(path);
    }
    return false;
  }
  return true;
}

std::string trim(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end &&
         std::isspace(static_cast<unsigned char>(text[begin]))) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

std::string tail_of(std::string_view text, std::size_t limit) {
  if (text.size() <= limit) {
    return std::string(text);
  }
  return std::string(text.substr(text.size() - limit));
}

bool valid_loader_name(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  for (const char c : name) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (!(std::isalnum(uc) || c == '.' || c == '_' || c == '-')) {
      return false;
    }
  }
  return true;
}

Path resolve_program(std::string_view program, const Path& base_dir) {
  Path path = platform::path_from_utf8(program);
  if (path.is_absolute() || base_dir.empty()) {
    return path;
  }
  Path candidate = base_dir / path;
  std::error_code ec;
  if (std::filesystem::exists(candidate, ec)) {
    return std::filesystem::absolute(candidate, ec).lexically_normal();
  }
  return path;
}

std::string unique_suffix() {
  static std::uint64_t counter = 0;
  const auto ticks = std::chrono::steady_clock::now().time_since_epoch();
  const auto value =
      static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(ticks).count()) +
      ++counter;
  return std::to_string(value);
}

std::map<std::string, nlohmann::json> limits_by_provider(
    const nlohmann::json& document) {
  std::map<std::string, nlohmann::json> limits;
  if (!document.is_object() || !document.contains("providers") ||
      !document.at("providers").is_array()) {
    return limits;
  }
  for (const auto& provider : document.at("providers")) {
    if (!provider.is_object() || !provider.contains("id") ||
        !provider.at("id").is_string()) {
      continue;
    }
    const std::string id = provider.at("id").get<std::string>();
    limits[id] = provider.contains("limits") ? provider.at("limits")
                                             : nlohmann::json::object();
  }
  return limits;
}

std::vector<std::string> provider_ids_in_order(
    const nlohmann::json& document) {
  std::vector<std::string> ids;
  if (!document.is_object() || !document.contains("providers") ||
      !document.at("providers").is_array()) {
    return ids;
  }
  for (const auto& provider : document.at("providers")) {
    if (provider.is_object() && provider.contains("id") &&
        provider.at("id").is_string()) {
      ids.push_back(provider.at("id").get<std::string>());
    }
  }
  return ids;
}

CatalogDiff compute_diff(const nlohmann::json& previous,
                         const nlohmann::json& next) {
  CatalogDiff diff;
  const std::map<std::string, nlohmann::json> old_limits =
      limits_by_provider(previous);
  const std::map<std::string, nlohmann::json> new_limits =
      limits_by_provider(next);

  for (const auto& id : provider_ids_in_order(next)) {
    const auto found = old_limits.find(id);
    if (found == old_limits.end()) {
      if (std::find(diff.added_providers.begin(), diff.added_providers.end(),
                    id) == diff.added_providers.end()) {
        diff.added_providers.push_back(id);
      }
    } else {
      const auto updated = new_limits.find(id);
      if (updated != new_limits.end() && found->second != updated->second &&
          std::find(diff.changed_limits.begin(), diff.changed_limits.end(),
                    id) == diff.changed_limits.end()) {
        diff.changed_limits.push_back(id);
      }
    }
  }
  for (const auto& id : provider_ids_in_order(previous)) {
    if (new_limits.find(id) == new_limits.end() &&
        std::find(diff.removed_providers.begin(), diff.removed_providers.end(),
                  id) == diff.removed_providers.end()) {
      diff.removed_providers.push_back(id);
    }
  }
  return diff;
}

bool atomic_replace(const Path& from, const Path& to, std::string* error) {
#ifdef _WIN32
  if (MoveFileExW(from.c_str(), to.c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return true;
  }
  if (error != nullptr) {
    *error = "failed to replace " + platform::path_to_utf8(to) +
             " (error " + std::to_string(GetLastError()) + ")";
  }
  return false;
#else
  std::error_code ec;
  std::filesystem::rename(from, to, ec);
  if (ec) {
    if (error != nullptr) {
      *error = "failed to replace " + platform::path_to_utf8(to) + ": " +
               ec.message();
    }
    return false;
  }
  return true;
#endif
}

}  // namespace

LoaderDefsResult parse_loader_defs(const nlohmann::json& document,
                                   const Path& base_dir) {
  LoaderDefsResult result;
  if (!document.is_object()) {
    result.errors.emplace_back("catalog_loaders.json root must be an object");
    return result;
  }
  if (!document.contains("schema_version") ||
      !document.at("schema_version").is_number_integer()) {
    result.errors.emplace_back("missing integer schema_version");
  } else if (document.at("schema_version").get<int>() !=
             kCatalogSchemaVersion) {
    result.errors.emplace_back(
        "unsupported schema_version " +
        document.at("schema_version").dump() + " (expected " +
        std::to_string(kCatalogSchemaVersion) + ")");
  }
  if (!document.contains("loaders") ||
      !document.at("loaders").is_array()) {
    result.errors.emplace_back("missing loaders array");
    return result;
  }

  for (std::size_t index = 0; index < document.at("loaders").size();
       ++index) {
    const std::string prefix = "loaders[" + std::to_string(index) + "]";
    const nlohmann::json& entry = document.at("loaders").at(index);
    if (!entry.is_object()) {
      result.errors.emplace_back(prefix + " must be an object");
      continue;
    }

    CatalogLoaderDef def;
    if (!entry.contains("name") || !entry.at("name").is_string()) {
      result.errors.emplace_back(prefix + ": missing name");
      continue;
    }
    def.name = entry.at("name").get<std::string>();
    if (!valid_loader_name(def.name)) {
      result.errors.emplace_back(prefix + ": invalid name '" + def.name +
                                 "' (allowed: A-Z a-z 0-9 . _ -)");
      continue;
    }
    for (const auto& existing : result.loaders) {
      if (existing.name == def.name) {
        result.errors.emplace_back(prefix + ": duplicate loader name '" +
                                   def.name + "'");
        break;
      }
    }

    if (!entry.contains("program") || !entry.at("program").is_string() ||
        entry.at("program").get<std::string>().empty()) {
      result.errors.emplace_back(prefix + ": missing program");
      continue;
    }
    def.program = platform::path_to_utf8(
        resolve_program(entry.at("program").get<std::string>(), base_dir));

    if (entry.contains("args")) {
      if (!entry.at("args").is_array()) {
        result.errors.emplace_back(prefix + ": args must be an array");
        continue;
      }
      bool args_ok = true;
      for (const auto& arg : entry.at("args")) {
        if (!arg.is_string()) {
          result.errors.emplace_back(prefix +
                                     ": args must contain strings");
          args_ok = false;
          break;
        }
        def.args.push_back(arg.get<std::string>());
      }
      if (!args_ok) {
        continue;
      }
    }

    if (entry.contains("timeout_sec")) {
      if (!entry.at("timeout_sec").is_number_integer() ||
          entry.at("timeout_sec").get<int>() < 0) {
        result.errors.emplace_back(
            prefix + ": timeout_sec must be a non-negative integer");
        continue;
      }
      def.timeout_sec = entry.at("timeout_sec").get<int>();
    }

    if (entry.contains("enabled")) {
      if (!entry.at("enabled").is_boolean()) {
        result.errors.emplace_back(prefix + ": enabled must be a boolean");
        continue;
      }
      def.enabled = entry.at("enabled").get<bool>();
    }

    result.loaders.push_back(std::move(def));
  }
  return result;
}

LoaderDefsResult load_loader_defs(const Path& path) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    return {};
  }
  bool found = false;
  const std::string text = read_text_file(path, &found);
  if (!found) {
    LoaderDefsResult result;
    result.errors.emplace_back("cannot read " + platform::path_to_utf8(path));
    return result;
  }
  nlohmann::json document;
  try {
    document = nlohmann::json::parse(exec::strip_utf8_bom(text));
  } catch (const std::exception& exception) {
    LoaderDefsResult result;
    result.errors.emplace_back(
        std::string("catalog_loaders.json is not valid JSON: ") +
        exception.what());
    return result;
  }
  return parse_loader_defs(document, path.parent_path());
}

nlohmann::json loader_defs_to_json(
    const std::vector<CatalogLoaderDef>& loaders) {
  nlohmann::json document = nlohmann::json::object();
  document["schema_version"] = kCatalogSchemaVersion;
  nlohmann::json entries = nlohmann::json::array();
  for (const auto& loader : loaders) {
    nlohmann::json entry = nlohmann::json::object();
    entry["name"] = loader.name;
    entry["program"] = loader.program;
    entry["args"] = loader.args;
    entry["timeout_sec"] = loader.timeout_sec;
    entry["enabled"] = loader.enabled;
    entries.push_back(std::move(entry));
  }
  document["loaders"] = std::move(entries);
  return document;
}

bool save_loader_defs(const Path& path,
                      const std::vector<CatalogLoaderDef>& loaders,
                      std::string* error) {
  return write_text_file(path, loader_defs_to_json(loaders).dump(2) + "\n",
                         error);
}

LoadResult run_loader(const CatalogLoaderDef& def, const Path& catalog_dir,
                      exec::IProcessRunner& runner) {
  LoadResult result;
  result.name = def.name;

  std::error_code ec;
  std::filesystem::create_directories(catalog_dir, ec);
  if (ec) {
    result.error = "cannot create catalog directory " +
                   platform::path_to_utf8(catalog_dir) + ": " + ec.message();
    return result;
  }

  const Path staged =
      catalog_dir / ("." + def.name + ".staged-" + unique_suffix() + ".json");
  const Path target = catalog_dir / (def.name + ".json");

  std::vector<std::string> argv;
  argv.reserve(def.args.size() + 4);
  const std::string app_dir =
      platform::path_to_utf8(platform::executable_dir());
  const auto expand_app_dir = [&app_dir](std::string value) {
    constexpr std::string_view kToken = "{app_dir}";
    std::size_t token = value.find(kToken);
    while (token != std::string::npos) {
      value.replace(token, kToken.size(), app_dir);
      token = value.find(kToken, token + app_dir.size());
    }
    return value;
  };
  std::string program = expand_app_dir(def.program);
#ifdef _WIN32
  // Loader definitions are platform-neutral (no .exe suffix in the JSON).
  if (!program.empty() && std::filesystem::path(program).extension().empty()) {
    std::error_code extension_ec;
    const std::string with_exe = program + ".exe";
    if (std::filesystem::exists(platform::path_from_utf8(with_exe),
                                extension_ec) &&
        !extension_ec) {
      program = with_exe;
    }
  }
#endif
  argv.push_back(program);
  for (const auto& arg : def.args) {
    argv.push_back(expand_app_dir(arg));
  }
  argv.push_back("--out");
  argv.push_back(platform::path_to_utf8(staged));

  exec::ProcessRequest request;
  request.argv = std::move(argv);
  request.close_stdin = true;
  request.env_extra.emplace_back("KANTOKU_CATALOG_NAME", def.name);
  request.timeout_ms = def.timeout_sec > 0 ? def.timeout_sec * 1000 : 0;

  const exec::ProcessResult process = runner.run(request);
  result.stderr_tail = tail_of(process.std_err, kStderrTailLimit);

  const auto cleanup = [&staged]() {
    std::error_code remove_ec;
    std::filesystem::remove(staged, remove_ec);
  };

  if (!process.spawned()) {
    result.error = "failed to start loader '" + def.program + "'";
    if (!process.error.empty()) {
      result.error += ": " + process.error;
    }
    cleanup();
    return result;
  }
  if (process.timed_out()) {
    result.error = "loader timed out after " +
                   std::to_string(def.timeout_sec) + "s";
    cleanup();
    return result;
  }
  if (process.exit_code != 0) {
    result.error = "loader exited with code " +
                   std::to_string(process.exit_code);
    cleanup();
    return result;
  }

  std::string output;
  bool out_file_found = false;
  std::error_code file_ec;
  if (std::filesystem::exists(staged, file_ec)) {
    output = read_text_file(staged, &out_file_found);
  }
  if (!out_file_found || trim(output).empty()) {
    output = process.std_out;
  }
  output = trim(exec::strip_utf8_bom(output));
  if (output.empty()) {
    result.error = "loader produced no output";
    cleanup();
    return result;
  }

  nlohmann::json document;
  try {
    document = nlohmann::json::parse(output);
  } catch (const std::exception& exception) {
    result.error =
        std::string("loader output is not valid JSON: ") + exception.what();
    cleanup();
    return result;
  }

  const std::vector<std::string> validation = validate_catalog(document);
  if (!validation.empty()) {
    result.error = "catalog validation failed";
    for (const auto& message : validation) {
      result.error += "; " + message;
    }
    cleanup();
    return result;
  }

  std::string write_error;
  if (!write_text_file(staged, document.dump(2) + "\n", &write_error)) {
    result.error = write_error;
    cleanup();
    return result;
  }

  nlohmann::json previous = nlohmann::json::object();
  bool previous_found = false;
  const std::string previous_text = read_text_file(target, &previous_found);
  if (previous_found) {
    try {
      previous = nlohmann::json::parse(exec::strip_utf8_bom(previous_text));
    } catch (const std::exception&) {
      previous = nlohmann::json::object();
    }
  }
  result.diff = compute_diff(previous, document);

  result.ok = true;
  result.staged_path = staged;
  return result;
}

std::vector<LoadResult> load_all(const std::vector<CatalogLoaderDef>& defs,
                                 const Path& catalog_dir,
                                 exec::IProcessRunner& runner) {
  std::vector<LoadResult> results;
  for (const auto& def : defs) {
    if (!def.enabled) {
      continue;
    }
    results.push_back(run_loader(def, catalog_dir, runner));
  }
  return results;
}

bool commit_load(LoadResult& result, std::string* error) {
  if (!result.ok || result.staged_path.empty()) {
    if (error != nullptr) {
      *error = "no staged catalog to commit";
    }
    return false;
  }
  const Path target =
      result.staged_path.parent_path() / (result.name + ".json");
  if (!atomic_replace(result.staged_path, target, error)) {
    return false;
  }
  result.staged_path.clear();
  return true;
}

void discard_load(LoadResult& result) {
  if (!result.staged_path.empty()) {
    std::error_code ec;
    std::filesystem::remove(result.staged_path, ec);
    result.staged_path.clear();
  }
}

Path default_config_dir() { return platform::resolve_config_dir(); }

Path catalog_dir_for(const Path& config_dir) {
  return config_dir / "catalog";
}

Path loaders_file_for(const Path& config_dir) {
  return config_dir / "catalog_loaders.json";
}

Path override_file_for(const Path& config_dir) {
  return config_dir / "providers.override.json";
}

}  // namespace kantoku::catalog
