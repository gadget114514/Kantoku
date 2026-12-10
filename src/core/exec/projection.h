#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace kantoku::exec {

using Path = std::filesystem::path;

struct ProjectionOptions {
  std::size_t max_bytes = 8192;
  std::size_t head_lines = 20;
  std::size_t tail_lines = 80;

  std::vector<std::string> json_fields;
  bool json_projection = false;

  Path full_log_path;
};

struct ProjectedOutput {
  std::string text;
  bool truncated = false;
  bool json_projected = false;
  std::size_t total_lines = 0;
  std::size_t original_bytes = 0;
  Path full_log_path;

  nlohmann::json to_json() const;
};

ProjectedOutput project_output(std::string_view raw,
                               const ProjectionOptions& options);

}  // namespace kantoku::exec
