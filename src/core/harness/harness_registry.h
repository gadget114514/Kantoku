#pragma once

#include <cstddef>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/harness/harness.h"

namespace kantoku::harness {

struct LoadOptions {
  std::filesystem::path data_dir;
  std::filesystem::path workspace;
  bool workspace_trusted = false;
};

// Merged view over the built-in harnesses, <data_dir>/harnesses/*.json and,
// for trusted workspaces only, <workspace>/.kantoku/harnesses/*.json
// (harness-switching spec §2.1). Later sources override earlier ones field by
// field; invalid documents are skipped and reported through `errors`.
class HarnessRegistry {
 public:
  static HarnessRegistry load(const LoadOptions& options,
                              std::vector<std::string>* errors);

  const HarnessDefinition* find(std::string_view id) const;
  std::vector<const HarnessDefinition*> list() const;  // ui.order, then id
  std::size_t size() const { return entries_.size(); }

 private:
  struct Entry {
    HarnessDefinition definition;
    nlohmann::json document;  // resolved JSON, kept for extends/overrides
  };

  std::map<std::string, Entry> entries_;
};

}  // namespace kantoku::harness
