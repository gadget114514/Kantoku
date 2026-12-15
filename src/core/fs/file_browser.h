#pragma once

#include <cstddef>
#include <filesystem>
#include <string>

#include <nlohmann/json.hpp>

namespace kantoku::fs {

// Filesystem root list (drives on Windows, "/" elsewhere) plus the workspace
// and home shortcuts. The workspace is reported separately as the primary
// root; roots still allow browsing the whole filesystem.
nlohmann::json list_roots(const std::filesystem::path& workspace);

// Lists one directory. Directories and files are returned with name, full
// path, kind, modifiedAt and (for files) size. Hidden entries are flagged.
nlohmann::json list_directory(const std::filesystem::path& path,
                              int limit = 5000);

// Reads a file for the right-pane viewer. Text files return UTF-8 content
// (capped at max_text_bytes); common images return base64 + mime. Other
// binaries are reported as kind "binary".
nlohmann::json read_file(const std::filesystem::path& path,
                         std::size_t max_text_bytes = 1024 * 1024,
                         std::size_t max_image_bytes = 8 * 1024 * 1024);

// ISO-8601 UTC timestamp for a file's last write time ("", on error).
std::string modified_time_iso8601(const std::filesystem::path& path);

// Normalizes a user/relative path against `workspace` (absolute + lexically
// normal, without requiring the target to exist).
std::filesystem::path resolve_path(const std::filesystem::path& workspace,
                                   const std::string& raw);

}  // namespace kantoku::fs
