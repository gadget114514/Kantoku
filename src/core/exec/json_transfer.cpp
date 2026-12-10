#include "core/exec/json_transfer.h"

#include <atomic>
#include <fstream>
#include <string>

#include "platform/platform.h"

namespace kantoku::exec {
namespace {

std::atomic<unsigned long long> g_temp_counter{0};

std::string sanitize_stem(std::string_view stem) {
  std::string out;
  for (const char c : stem) {
    const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '_';
    out.push_back(safe ? c : '_');
  }
  if (out.empty()) {
    out = "payload";
  }
  return out;
}

}  // namespace

std::string encode_json_argument(const nlohmann::json& value) {
  return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

Path write_json_temp_file(const Path& directory, const nlohmann::json& value,
                          std::string_view stem) {
  platform::ensure_directory(directory);
  const unsigned long long sequence = g_temp_counter.fetch_add(1);
  std::string filename = sanitize_stem(stem);
  filename += "-";
  filename += std::to_string(sequence);
  filename += ".json";

  const Path path = directory / platform::path_from_utf8(filename);
  const std::string encoded = encode_json_argument(value);
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (stream) {
    stream.write(encoded.data(), static_cast<std::streamsize>(encoded.size()));
  }
  return path;
}

ProcessRequest make_json_stdin_request(std::string_view script,
                                       const nlohmann::json& value,
                                       const Path& working_directory,
                                       const Path& shell,
                                       int timeout_ms) {
  ProcessRequest request =
      make_shell_request(script, working_directory, shell, timeout_ms);
  request.stdin_data = encode_json_argument(value);
  request.close_stdin = true;
  return request;
}

ProcessRequest make_json_temp_file_request(std::string_view script,
                                           const Path& json_file,
                                           const Path& working_directory,
                                           const Path& shell,
                                           int timeout_ms) {
  std::string resolved(script);
  const std::string marker = "{{json_file}}";
  const std::size_t position = resolved.find(marker);
  if (position != std::string::npos) {
    resolved.replace(position, marker.size(), json_file.string());
  }
  return make_shell_request(resolved, working_directory, shell, timeout_ms);
}

}  // namespace kantoku::exec
