#include "core/exec/log_store.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>

#include "platform/platform.h"

namespace kantoku::exec {
namespace {

std::string sanitize_stream_name(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  for (const char c : name) {
    const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '_';
    out.push_back(safe ? c : '_');
  }
  if (out.empty()) {
    out = "exec";
  }
  return out;
}

std::string timestamp_prefix() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t ticks = std::chrono::system_clock::to_time_t(now);
  std::tm local{};
#ifdef _WIN32
  localtime_s(&local, &ticks);
#else
  localtime_r(&ticks, &local);
#endif
  char buffer[32] = {};
  std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d-%02d%02d%02d",
                local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                local.tm_hour, local.tm_min, local.tm_sec);
  return buffer;
}

}  // namespace

ExecutionLogStore::ExecutionLogStore(Path data_dir)
    : data_dir_(std::move(data_dir)) {}

Path ExecutionLogStore::save(std::string_view stream_name, std::string_view raw,
                             const std::vector<std::string>& known_secrets) {
  const Path directory = logs_dir();
  platform::ensure_directory(directory);

  const std::string masked = platform::redact_secrets(raw, known_secrets);

  const unsigned long long sequence = counter_.fetch_add(1);
  std::string filename = timestamp_prefix();
  filename += "-";
  filename += sanitize_stream_name(stream_name);
  filename += "-";
  filename += std::to_string(sequence);
  filename += ".log";

  Path path = directory / platform::path_from_utf8(filename);
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (stream) {
    stream.write(masked.data(), static_cast<std::streamsize>(masked.size()));
  }
  return path;
}

}  // namespace kantoku::exec
