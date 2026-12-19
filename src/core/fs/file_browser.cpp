#include "core/fs/file_browser.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "core/exec/text.h"
#include "platform/platform.h"

namespace kantoku::fs {
namespace {

namespace stdfs = std::filesystem;

std::string lower_ascii(std::string value) {
  for (char& c : value) {
    c = static_cast<char>(
        std::tolower(static_cast<unsigned char>(c)));
  }
  return value;
}

std::string path_utf8(const stdfs::path& path) {
  return kantoku::platform::path_to_utf8(path);
}

std::string base64_encode(std::string_view bytes) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((bytes.size() + 2) / 3) * 4);
  std::size_t index = 0;
  while (index + 3 <= bytes.size()) {
    const unsigned int value =
        (static_cast<unsigned char>(bytes[index]) << 16) |
        (static_cast<unsigned char>(bytes[index + 1]) << 8) |
        static_cast<unsigned char>(bytes[index + 2]);
    out.push_back(kTable[(value >> 18) & 0x3F]);
    out.push_back(kTable[(value >> 12) & 0x3F]);
    out.push_back(kTable[(value >> 6) & 0x3F]);
    out.push_back(kTable[value & 0x3F]);
    index += 3;
  }
  const std::size_t remaining = bytes.size() - index;
  if (remaining == 1) {
    const unsigned int value =
        static_cast<unsigned char>(bytes[index]) << 16;
    out.push_back(kTable[(value >> 18) & 0x3F]);
    out.push_back(kTable[(value >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (remaining == 2) {
    const unsigned int value =
        (static_cast<unsigned char>(bytes[index]) << 16) |
        (static_cast<unsigned char>(bytes[index + 1]) << 8);
    out.push_back(kTable[(value >> 18) & 0x3F]);
    out.push_back(kTable[(value >> 12) & 0x3F]);
    out.push_back(kTable[(value >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

std::string image_mime_for_extension(const std::string& ext) {
  static const std::pair<const char*, const char*> kImages[] = {
      {".png", "image/png"},
      {".jpg", "image/jpeg"},
      {".jpeg", "image/jpeg"},
      {".gif", "image/gif"},
      {".webp", "image/webp"},
      {".bmp", "image/bmp"},
      {".ico", "image/x-icon"},
      {".svg", "image/svg+xml"},
      {".avif", "image/avif"},
      {".tif", "image/tiff"},
      {".tiff", "image/tiff"},
  };
  for (const auto& [extension, mime] : kImages) {
    if (ext == extension) {
      return mime;
    }
  }
  return {};
}

bool bytes_look_binary(std::string_view bytes) {
  if (bytes.empty()) {
    return false;
  }
  std::size_t control = 0;
  for (const char c : bytes) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte == 0) {
      return true;
    }
    if (byte < 0x09 || (byte > 0x0D && byte < 0x20)) {
      ++control;
    }
  }
  return bytes.size() >= 64 && control * 16 > bytes.size();
}

std::string read_chunk(const stdfs::path& path, std::size_t max_bytes,
                       bool* truncated) {
  if (truncated != nullptr) {
    *truncated = false;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return {};
  }
  std::string content;
  content.resize(max_bytes);
  if (max_bytes > 0) {
    in.read(content.data(), static_cast<std::streamsize>(max_bytes));
    const std::streamsize read = in.gcount();
    if (read < 0) {
      content.clear();
    } else {
      content.resize(static_cast<std::size_t>(read));
    }
  }
  if (truncated != nullptr && !in.eof()) {
    *truncated = true;
  }
  return content;
}

}  // namespace

std::string modified_time_iso8601(const stdfs::path& path) {
  std::error_code ec;
  const stdfs::file_time_type file_time = stdfs::last_write_time(path, ec);
  if (ec) {
    return {};
  }
  const auto system_time =
      std::chrono::time_point_cast<std::chrono::seconds>(
          file_time - stdfs::file_time_type::clock::now() +
          std::chrono::system_clock::now());
  const std::time_t ticks = std::chrono::system_clock::to_time_t(system_time);
  std::tm parts{};
#ifdef _WIN32
  gmtime_s(&parts, &ticks);
#else
  gmtime_r(&ticks, &parts);
#endif
  char buffer[32]{};
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &parts);
  return buffer;
}

stdfs::path resolve_path(const stdfs::path& workspace,
                         const std::string& raw) {
  if (raw.empty()) {
    std::error_code ec;
    const stdfs::path absolute = stdfs::absolute(workspace, ec);
    return (ec ? workspace : absolute).lexically_normal();
  }
  stdfs::path path = kantoku::platform::path_from_utf8(raw);
  if (path.is_relative()) {
    path = workspace / path;
  }
  std::error_code ec;
  const stdfs::path absolute = stdfs::absolute(path, ec);
  if (!ec) {
    path = absolute;
  }
  return path.lexically_normal();
}

nlohmann::json list_roots(const stdfs::path& workspace) {
  nlohmann::json roots = nlohmann::json::array();
#ifdef _WIN32
  const DWORD drives = GetLogicalDrives();
  for (int index = 0; index < 26; ++index) {
    if ((drives & (DWORD(1) << index)) == 0) {
      continue;
    }
    const wchar_t letter = static_cast<wchar_t>(L'A' + index);
    const stdfs::path root_path(std::wstring(1, letter) + L":\\");
    const std::string name = std::string(1, static_cast<char>('A' + index)) + ":";
    std::error_code ec;
    if (!stdfs::is_directory(root_path, ec)) {
      continue;
    }
    roots.push_back({{"name", name},
                     {"path", path_utf8(root_path)},
                     {"kind", "drive"}});
  }
#else
  roots.push_back({{"name", "/"}, {"path", "/"}, {"kind", "root"}});
#endif
  std::string home;
  const auto home_env = kantoku::platform::get_env(
#ifdef _WIN32
      "USERPROFILE"
#else
      "HOME"
#endif
  );
  if (home_env.has_value()) {
    home = *home_env;
  }
  std::string workspace_str;
  if (!workspace.empty()) {
    std::error_code ec;
    const stdfs::path absolute = stdfs::absolute(workspace, ec);
    workspace_str = path_utf8((ec ? workspace : absolute).lexically_normal());
  }
  return {{"ok", true},
          {"workspace", workspace_str},
          {"home", home},
          {"roots", std::move(roots)}};
}

nlohmann::json list_directory(const stdfs::path& path, int limit) {
  const stdfs::path canonical =
      kantoku::platform::canonicalize_for_security(path);
  if (kantoku::platform::path_is_in_private_dir(path) ||
      (!canonical.empty() &&
       kantoku::platform::path_is_in_private_dir(canonical))) {
    return {{"ok", false},
            {"path", path_utf8(path)},
            {"error", "path is in the private secrets folder"},
            {"entries", nlohmann::json::array()}};
  }
  std::error_code ec;
  if (!stdfs::exists(path, ec)) {
    return {{"ok", false},
            {"path", path_utf8(path)},
            {"error", "path does not exist"},
            {"entries", nlohmann::json::array()}};
  }
  if (!stdfs::is_directory(path, ec)) {
    return {{"ok", false},
            {"path", path_utf8(path)},
            {"error", "path is not a directory"},
            {"entries", nlohmann::json::array()}};
  }
  if (limit <= 0) {
    limit = 5000;
  }
  struct Entry {
    std::string name;
    std::string lower_name;
    std::string path;
    std::string kind;
    std::string modified_at;
    std::uintmax_t size = 0;
    bool hidden = false;
  };
  std::vector<Entry> entries;
  bool truncated = false;
  stdfs::directory_iterator iterator(
      path, stdfs::directory_options::skip_permission_denied, ec);
  if (ec) {
    return {{"ok", false},
            {"path", path_utf8(path)},
            {"error", "failed to read directory: " + ec.message()},
            {"entries", nlohmann::json::array()}};
  }
  const stdfs::directory_iterator end;
  for (; iterator != end; iterator.increment(ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    std::error_code item_ec;
    const stdfs::directory_entry& directory_entry = *iterator;
    const stdfs::path& entry_path = directory_entry.path();
    const stdfs::path entry_canonical =
        kantoku::platform::canonicalize_for_security(entry_path);
    if (kantoku::platform::path_is_in_private_dir(entry_path) ||
        (!entry_canonical.empty() &&
         kantoku::platform::path_is_in_private_dir(entry_canonical))) {
      continue;
    }
    std::string name = path_utf8(entry_path.filename());
    if (name.empty()) {
      continue;
    }
    if (static_cast<int>(entries.size()) >= limit) {
      truncated = true;
      break;
    }
    Entry entry;
    entry.name = std::move(name);
    entry.lower_name = lower_ascii(entry.name);
    entry.path = path_utf8(entry_path);
    entry.hidden = !entry.name.empty() && entry.name[0] == '.';
    const bool is_dir = stdfs::is_directory(entry_path, item_ec);
    if (is_dir) {
      entry.kind = "dir";
    } else if (stdfs::is_regular_file(entry_path, item_ec)) {
      entry.kind = "file";
      const auto size = stdfs::file_size(entry_path, item_ec);
      if (!item_ec) {
        entry.size = size;
      }
    } else {
      entry.kind = "other";
    }
    entry.modified_at = modified_time_iso8601(entry_path);
    entries.push_back(std::move(entry));
  }
  std::sort(entries.begin(), entries.end(),
            [](const Entry& left, const Entry& right) {
              const bool left_dir = left.kind == "dir";
              const bool right_dir = right.kind == "dir";
              if (left_dir != right_dir) return left_dir;
              return left.lower_name < right.lower_name;
            });
  nlohmann::json items = nlohmann::json::array();
  for (const auto& entry : entries) {
    nlohmann::json item = {{"name", entry.name},
                           {"path", entry.path},
                           {"kind", entry.kind},
                           {"modifiedAt", entry.modified_at},
                           {"hidden", entry.hidden}};
    if (entry.kind == "file") {
      item["size"] = static_cast<std::uintmax_t>(entry.size);
    }
    items.push_back(std::move(item));
  }
  const stdfs::path parent =
      path.has_parent_path() ? path.parent_path() : stdfs::path();
  const bool has_parent = !parent.empty() && parent != path;
  return {{"ok", true},
          {"path", path_utf8(path)},
          {"name", path_utf8(path.filename().empty() ? path : path.filename())},
          {"parent", has_parent ? path_utf8(parent) : std::string()},
          {"entries", std::move(items)},
          {"truncated", truncated}};
}

nlohmann::json read_file(const stdfs::path& path, std::size_t max_text_bytes,
                         std::size_t max_image_bytes) {
  const stdfs::path canonical =
      kantoku::platform::canonicalize_for_security(path);
  if (kantoku::platform::path_is_in_private_dir(path) ||
      (!canonical.empty() &&
       kantoku::platform::path_is_in_private_dir(canonical))) {
    return {{"ok", false},
            {"path", path_utf8(path)},
            {"error", "path is in the private secrets folder"}};
  }
  std::error_code ec;
  if (!stdfs::exists(path, ec)) {
    return {{"ok", false}, {"path", path_utf8(path)}, {"error", "file not found"}};
  }
  if (stdfs::is_directory(path, ec)) {
    return {{"ok", false},
            {"path", path_utf8(path)},
            {"error", "path is a directory"}};
  }
  if (!stdfs::is_regular_file(path, ec)) {
    return {{"ok", false},
            {"path", path_utf8(path)},
            {"error", "path is not a regular file"}};
  }
  const std::uintmax_t raw_size = stdfs::file_size(path, ec);
  const std::size_t size = ec ? 0 : static_cast<std::size_t>(raw_size);
  const std::string name = path_utf8(path.filename());
  const std::string ext = lower_ascii(path.extension().string());
  const std::string modified_at = modified_time_iso8601(path);
  const nlohmann::json base = {{"ok", true},
                               {"path", path_utf8(path)},
                               {"fullPath", path_utf8(path)},
                               {"name", name},
                               {"size", size},
                               {"modifiedAt", modified_at}};

  const std::string image_mime = image_mime_for_extension(ext);
  if (!image_mime.empty()) {
    nlohmann::json result = base;
    result["mime"] = image_mime;
    if (size > max_image_bytes) {
      result["kind"] = "binary";
      result["reason"] = "too_large";
      result["truncated"] = false;
      return result;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      return {{"ok", false},
              {"path", path_utf8(path)},
              {"error", "failed to open image file"}};
    }
    std::string bytes((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
    result["kind"] = "image";
    result["base64"] = base64_encode(bytes);
    result["truncated"] = false;
    return result;
  }

  if (size > max_text_bytes) {
    nlohmann::json result = base;
    const std::string prefix = read_chunk(path, max_text_bytes + 4, nullptr);
    std::string safe = kantoku::platform::truncate_utf8_bytes(prefix, max_text_bytes);
    if (bytes_look_binary(safe)) {
      result["kind"] = "binary";
      result["reason"] = "binary";
      return result;
    }
    result["kind"] = "text";
    result["content"] =
        kantoku::exec::strip_utf8_bom(kantoku::exec::ensure_valid_utf8(safe));
    result["truncated"] = true;
    return result;
  }

  bool truncated = false;
  std::string raw = read_chunk(path, max_text_bytes + 4, &truncated);
  if (raw.size() > max_text_bytes) {
    raw = kantoku::platform::truncate_utf8_bytes(raw, max_text_bytes);
    truncated = true;
  }
  if (bytes_look_binary(raw)) {
    nlohmann::json result = base;
    result["kind"] = "binary";
    result["reason"] = "binary";
    result["truncated"] = false;
    return result;
  }
  nlohmann::json result = base;
  result["kind"] = "text";
  result["content"] =
      kantoku::exec::strip_utf8_bom(kantoku::exec::ensure_valid_utf8(raw));
  result["truncated"] = truncated;
  return result;
}

}  // namespace kantoku::fs
