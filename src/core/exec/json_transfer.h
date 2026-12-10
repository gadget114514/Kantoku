#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "core/exec/process.h"

namespace kantoku::exec {

using Path = std::filesystem::path;

std::string encode_json_argument(const nlohmann::json& value);

Path write_json_temp_file(const Path& directory, const nlohmann::json& value,
                          std::string_view stem);

ProcessRequest make_json_stdin_request(std::string_view script,
                                       const nlohmann::json& value,
                                       const Path& working_directory = {},
                                       const Path& shell = {},
                                       int timeout_ms = 0);

ProcessRequest make_json_temp_file_request(std::string_view script,
                                           const Path& json_file,
                                           const Path& working_directory = {},
                                           const Path& shell = {},
                                           int timeout_ms = 0);

}  // namespace kantoku::exec
