#include "core/supervisor/work_backend.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace kantoku::supervisor {
namespace {

std::string trim_line(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

}  // namespace

std::string parse_report_status(const std::string& text) {
  std::size_t line_start = 0;
  while (line_start <= text.size()) {
    std::size_t line_end = text.find('\n', line_start);
    if (line_end == std::string::npos) {
      line_end = text.size();
    }
    const std::string line =
        trim_line(std::string_view(text).substr(line_start, line_end - line_start));
    if (line.rfind("Status:", 0) == 0) {
      std::string value = trim_line(std::string_view(line).substr(7));
      std::transform(value.begin(), value.end(), value.begin(),
                     [](unsigned char c) {
                       return static_cast<char>(std::toupper(c));
                     });
      if (value == "DONE" || value == "BLOCKED" || value == "FAILED") {
        return value;
      }
      return {};
    }
    if (line_end == text.size()) {
      break;
    }
    line_start = line_end + 1;
  }
  return {};
}

std::string work_state_from_job(JobState state) {
  switch (state) {
    case JobState::Queued:
      return "queued";
    case JobState::Running:
      return "running";
    case JobState::Succeeded:
      return "succeeded";
    case JobState::Failed:
      return "failed";
    case JobState::Cancelled:
      return "failed";
  }
  return "unknown";
}

IWorkBackend* select_work_backend(const std::vector<IWorkBackend*>& backends,
                                  const std::string& requested,
                                  std::string* error) {
  std::string available;
  for (const auto* backend : backends) {
    if (backend == nullptr || !backend->available()) {
      continue;
    }
    if (!available.empty()) {
      available += ", ";
    }
    available += backend->name();
  }

  auto find = [&](const std::string& name) -> IWorkBackend* {
    for (auto* backend : backends) {
      if (backend != nullptr && backend->name() == name) {
        return backend;
      }
    }
    return nullptr;
  };

  if (!requested.empty()) {
    IWorkBackend* backend = find(requested);
    if (backend == nullptr || !backend->available()) {
      if (error != nullptr) {
        *error = "work backend '" + requested + "' is not available";
        if (!available.empty()) {
          *error += "; available: " + available;
        } else {
          *error += "; no work backends are available";
        }
      }
      return nullptr;
    }
    return backend;
  }

  if (IWorkBackend* hancho = find("hancho"); hancho != nullptr &&
      hancho->available()) {
    return hancho;
  }
  if (IWorkBackend* session = find("session"); session != nullptr &&
      session->available()) {
    return session;
  }
  if (error != nullptr) {
    *error = available.empty()
                 ? "no work backends are available"
                 : "no default work backend; available: " + available;
  }
  return nullptr;
}

}  // namespace kantoku::supervisor
