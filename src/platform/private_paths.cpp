// Private secrets folder resolution and the canonicalization helpers used to
// keep every agent tool out of it. Kept in the platform layer so the harness,
// tool layer, RPC and supervisor all share one implementation.

#include "platform/platform.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef _WIN32
#include <process.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace kantoku::platform {
namespace {

std::string home_for_private_dir() {
#ifdef _WIN32
  if (const auto profile = get_env("USERPROFILE");
      profile.has_value() && !profile->empty()) {
    return *profile;
  }
  const auto drive = get_env("HOMEDRIVE");
  const auto path = get_env("HOMEPATH");
  if (drive.has_value() && path.has_value()) {
    return *drive + *path;
  }
#else
  if (const auto home = get_env("HOME");
      home.has_value() && !home->empty()) {
    return *home;
  }
#endif
  std::error_code code;
  const Path current = std::filesystem::current_path(code);
  return code ? std::string() : path_to_utf8(current);
}

// Case-insensitive only where the filesystem is: Windows.
std::string path_key(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (unsigned char c : text) {
    if (c == '\\') {
      out.push_back('/');
      continue;
    }
#ifdef _WIN32
    out.push_back(c < 0x80 ? static_cast<char>(std::tolower(c))
                          : static_cast<char>(c));
#else
    out.push_back(static_cast<char>(c));
#endif
  }
#ifdef _WIN32
  // Trailing separators do not change the folder a path names.
  while (out.size() > 1 && out.back() == '/') {
    out.pop_back();
  }
#endif
  return out;
}

// Command text matching is intentionally case-insensitive on every platform.
std::string match_key(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (unsigned char c : text) {
    if (c == '\\') {
      out.push_back('/');
    } else {
      out.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  return out;
}

bool same_path(const Path& a, const Path& b) {
  return path_key(path_to_utf8(a)) == path_key(path_to_utf8(b));
}

bool path_is_within(const Path& base, const Path& candidate) {
  const std::string base_key = path_key(path_to_utf8(base));
  const std::string candidate_key = path_key(path_to_utf8(candidate));
  if (base_key.empty()) {
    return false;
  }
  if (candidate_key == base_key) {
    return true;
  }
  std::string prefix = base_key;
  if (prefix.back() != '/') {
    prefix.push_back('/');
  }
  return candidate_key.rfind(prefix, 0) == 0;
}

#ifdef _WIN32
Path expand_short_names(const Path& path) {
  std::error_code code;
  Path existing = path;
  std::vector<Path> tail;
  while (!existing.empty() && !std::filesystem::exists(existing, code)) {
    tail.push_back(existing.filename());
    existing = existing.parent_path();
  }
  if (existing.empty()) {
    return path;
  }
  std::wstring buffer(32768, L'\0');
  const DWORD length =
      GetLongPathNameW(existing.c_str(), buffer.data(),
                       static_cast<DWORD>(buffer.size()));
  if (length == 0 || length >= buffer.size()) {
    return path;
  }
  buffer.resize(length);
  Path expanded(buffer);
  for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
    expanded /= *it;
  }
  return expanded;
}
#endif

void add_needle(std::vector<std::string>* needles, std::string value) {
  const std::string key = match_key(value);
  if (key.empty()) {
    return;
  }
  if (std::find(needles->begin(), needles->end(), key) == needles->end()) {
    needles->push_back(key);
  }
}

}  // namespace

Path resolve_private_dir() {
  const std::string home = home_for_private_dir();
  if (home.empty()) {
    return {};
  }
  return path_from_utf8(home) / ".kantoku" / "private";
}

Path canonicalize_for_security(const Path& path) {
  if (path.empty()) {
    return {};
  }
  std::error_code code;
  Path absolute = std::filesystem::absolute(path, code);
  if (code) {
    absolute = path;
  }
  Path canonical = std::filesystem::weakly_canonical(absolute, code);
  if (code) {
    canonical = absolute.lexically_normal();
  }
#ifdef _WIN32
  canonical = expand_short_names(canonical);
#endif
  // Drop trailing separators so "private/" and "private" compare equal.
  while (!canonical.empty() && canonical.filename().empty() &&
         canonical != canonical.root_path() && canonical.has_parent_path()) {
    canonical = canonical.parent_path();
  }
  return canonical.lexically_normal();
}

bool path_is_in_private_dir(const Path& path) {
  const Path private_dir = canonicalize_for_security(resolve_private_dir());
  if (private_dir.empty()) {
    return false;
  }
  return path_is_within(private_dir, canonicalize_for_security(path));
}

bool text_mentions_private_dir(std::string_view text) {
  if (text.empty()) {
    return false;
  }
  const Path raw_private = resolve_private_dir();
  if (raw_private.empty()) {
    return false;
  }
  std::vector<std::string> needles;
  add_needle(&needles, path_to_utf8(raw_private));
  add_needle(&needles, path_to_utf8(canonicalize_for_security(raw_private)));
  add_needle(&needles, "%USERPROFILE%\\.kantoku\\private");
  add_needle(&needles, "$env:USERPROFILE\\.kantoku\\private");
  add_needle(&needles, "${env:USERPROFILE}\\.kantoku\\private");
  add_needle(&needles, "%HOME%\\.kantoku\\private");
  add_needle(&needles, "~/.kantoku/private");
  add_needle(&needles, "$HOME/.kantoku/private");
  add_needle(&needles, "${HOME}/.kantoku/private");
  add_needle(&needles, "$env:HOME/.kantoku/private");
  add_needle(&needles, "${env:HOME}/.kantoku/private");

  const std::string haystack = match_key(text);
  for (const auto& needle : needles) {
    if (haystack.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

void append_private_dir_deny(std::vector<Path>* dirs) {
  if (dirs == nullptr) {
    return;
  }
  const Path private_dir = canonicalize_for_security(resolve_private_dir());
  if (private_dir.empty()) {
    return;
  }
  for (const auto& dir : *dirs) {
    if (same_path(dir, private_dir)) {
      return;
    }
  }
  dirs->push_back(private_dir);
}

bool write_file_atomic(const Path& path, std::string_view content,
                       std::string* error, bool restrict_permissions) {
  static std::atomic<std::uint64_t> temp_seq{0};
  std::error_code code;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), code);
  }
  Path temp = path;
#ifdef _WIN32
  const unsigned long pid = static_cast<unsigned long>(_getpid());
#else
  const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
  temp += ".tmp." + std::to_string(pid) + "." + std::to_string(++temp_seq);
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
      if (error != nullptr) {
        *error = "cannot write " + path_to_utf8(path);
      }
      return false;
    }
    if (!content.empty()) {
      out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    out.flush();
    if (!out) {
      out.close();
      std::filesystem::remove(temp, code);
      if (error != nullptr) {
        *error = "failed while writing " + path_to_utf8(path);
      }
      return false;
    }
  }
#ifndef _WIN32
  if (restrict_permissions) {
    ::chmod(temp.c_str(), 0600);
  }
#else
  (void)restrict_permissions;
#endif
#ifdef _WIN32
  if (MoveFileExW(temp.c_str(), path.c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return true;
  }
  const DWORD err = GetLastError();
  if (err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED) {
    // Readers using std::ifstream on Windows omit FILE_SHARE_DELETE, which
    // blocks MoveFileExW replacement; fall back to in-place write after the
    // temp write succeeded.
    std::ofstream fallback(path, std::ios::binary | std::ios::trunc);
    if (fallback) {
      if (!content.empty()) {
        fallback.write(content.data(),
                       static_cast<std::streamsize>(content.size()));
      }
      fallback.flush();
      if (fallback) {
        std::filesystem::remove(temp, code);
        return true;
      }
    }
  }
  std::filesystem::remove(temp, code);
  if (error != nullptr) {
    *error = "failed to replace " + path_to_utf8(path) + " (error " +
             std::to_string(err) + ")";
  }
  return false;
#else
  std::filesystem::rename(temp, path, code);
  if (code) {
    std::filesystem::remove(temp, code);
    if (error != nullptr) {
      *error = "failed to replace " + path_to_utf8(path) + ": " +
               code.message();
    }
    return false;
  }
  return true;
#endif
}

std::mutex& config_file_mutex() {
  static std::mutex mutex;
  return mutex;
}

std::string truncate_utf8_bytes(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return std::string(text);
  }
  std::size_t end = max_bytes;
  while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
    --end;
  }
  return std::string(text.substr(0, end));
}

}  // namespace kantoku::platform
