#include "core/harness/harness_registry.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <utility>

#include "core/harness/builtin_harnesses.h"
#include "platform/platform.h"

namespace kantoku::harness {
namespace {

using nlohmann::json;

std::vector<std::filesystem::path> harness_files(
    const std::filesystem::path& directory) {
  std::vector<std::filesystem::path> files;
  std::error_code code;
  if (directory.empty() ||
      !std::filesystem::is_directory(directory, code)) {
    return files;
  }
  for (const auto& item : std::filesystem::directory_iterator(directory, code)) {
    if (code) {
      break;
    }
    if (!item.is_regular_file(code)) {
      continue;
    }
    if (item.path().extension() != ".json") {
      continue;
    }
    files.push_back(item.path());
  }
  std::sort(files.begin(), files.end());
  return files;
}

bool read_file(const std::filesystem::path& path, std::string* out) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return false;
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  *out = buffer.str();
  return true;
}

}  // namespace

HarnessRegistry HarnessRegistry::load(const LoadOptions& options,
                                      std::vector<std::string>* errors) {
  HarnessRegistry registry;

  auto report = [errors](const std::string& message) {
    if (errors != nullptr) {
      errors->push_back(message);
    }
  };

  auto add_document = [&registry, &report](const json& document,
                                          const std::string& source) {
    if (!document.is_object()) {
      report(source + ": harness definition must be a JSON object");
      return;
    }
    std::string id;
    if (document.contains("id") && document.at("id").is_string()) {
      id = document.at("id").get<std::string>();
    }
    std::string extends_id;
    if (document.contains("extends") && document.at("extends").is_string()) {
      extends_id = document.at("extends").get<std::string>();
    }

    json merged = document;
    const std::string base_id = extends_id.empty() ? id : extends_id;
    if (!base_id.empty()) {
      const auto found = registry.entries_.find(base_id);
      if (found != registry.entries_.end()) {
        merged = merge_harness_json(found->second.document, document);
      } else if (!extends_id.empty()) {
        report(source + ": extends unknown harness '" + extends_id + "'");
        return;
      }
    }
    merged.erase("extends");

    std::string error;
    auto definition = parse_harness(merged, &error);
    if (!definition.has_value()) {
      report(source + ": " + error);
      return;
    }
    Entry entry;
    entry.definition = std::move(*definition);
    entry.document = std::move(merged);
    registry.entries_[entry.definition.id] = std::move(entry);
  };

  for (const auto& document : builtin_harness_documents()) {
    add_document(document, "builtin");
  }

  auto load_directory = [&add_document, &report](
                            const std::filesystem::path& directory) {
    for (const auto& path : harness_files(directory)) {
      std::string text;
      if (!read_file(path, &text)) {
        report(platform::path_to_utf8(path) + ": failed to read file");
        continue;
      }
      json document;
      try {
        document = json::parse(text);
      } catch (const std::exception& exception) {
        report(platform::path_to_utf8(path) + ": invalid JSON: " +
               exception.what());
        continue;
      }
      add_document(document, platform::path_to_utf8(path));
    }
  };

  if (!options.data_dir.empty()) {
    load_directory(options.data_dir / "harnesses");
  }
  if (options.workspace_trusted && !options.workspace.empty()) {
    load_directory(options.workspace / ".kantoku" / "harnesses");
  }
  return registry;
}

const HarnessDefinition* HarnessRegistry::find(std::string_view id) const {
  const auto found = entries_.find(std::string(id));
  return found == entries_.end() ? nullptr : &found->second.definition;
}

std::vector<const HarnessDefinition*> HarnessRegistry::list() const {
  std::vector<const HarnessDefinition*> result;
  result.reserve(entries_.size());
  for (const auto& [id, entry] : entries_) {
    result.push_back(&entry.definition);
  }
  std::sort(result.begin(), result.end(),
            [](const HarnessDefinition* left, const HarnessDefinition* right) {
              if (left->ui.order != right->ui.order) {
                return left->ui.order < right->ui.order;
              }
              return left->id < right->id;
            });
  return result;
}

}  // namespace kantoku::harness
