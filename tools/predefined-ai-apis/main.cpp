#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/catalog/catalog.h"
#include "core/exec/text.h"
#include "platform/platform.h"

namespace {

using kantoku::platform::Path;

bool read_text(const std::string& path_text, std::string* out,
               std::string* error) {
  const Path path = kantoku::platform::path_from_utf8(path_text);
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    *error = "cannot read " + path_text;
    return false;
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  *out = buffer.str();
  return true;
}

bool write_text(const std::string& path_text, std::string_view text,
                std::string* error) {
  const Path path = kantoku::platform::path_from_utf8(path_text);
  std::error_code ec;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) {
    *error = "cannot write " + path_text;
    return false;
  }
  stream.write(text.data(), static_cast<std::streamsize>(text.size()));
  if (!stream) {
    *error = "failed writing " + path_text;
    return false;
  }
  return true;
}

int fail(const char* command, const std::string& message, int code) {
  std::cout << nlohmann::json(
                   {{"command", command}, {"ok", false}, {"error", message}})
                   .dump()
            << std::endl;
  return code;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) {
    args.emplace_back(argv[i]);
  }
  std::string command = "fetch";
  std::size_t idx = 0;
  if (!args.empty() && args[0].rfind("--", 0) != 0) {
    command = args[0];
    idx = 1;
  }
  if (command != "fetch" && command != "kantoku-normalize") {
    return fail("predefined-ai-apis", "unknown command: " + command, 2);
  }

  std::string file_path;
  std::string out_path;
  for (; idx < args.size(); ++idx) {
    if ((args[idx] == "--file" || args[idx] == "--in") &&
        idx + 1 < args.size()) {
      file_path = args[++idx];
    } else if (args[idx] == "--out" && idx + 1 < args.size()) {
      out_path = args[++idx];
    }
  }
  if (file_path.empty() || out_path.empty()) {
    return fail(command.c_str(), "--file/--in and --out are required", 1);
  }

  std::string text;
  std::string error;
  if (!read_text(file_path, &text, &error)) {
    return fail(command.c_str(), error, 1);
  }

  nlohmann::json document;
  try {
    document = nlohmann::json::parse(kantoku::exec::strip_utf8_bom(text));
  } catch (const std::exception& ex) {
    return fail(command.c_str(),
                std::string("invalid JSON: ") + ex.what(), 2);
  }

  if (!document.is_object()) {
    return fail(command.c_str(), "catalog document must be a JSON object", 2);
  }
  if (!document.contains("schema_version")) {
    document["schema_version"] = 1;
  }

  const auto errors = kantoku::catalog::validate_catalog(document);
  if (!errors.empty()) {
    std::cout << nlohmann::json({{"command", command},
                                 {"ok", false},
                                 {"errors", errors}})
                     .dump()
              << std::endl;
    return 2;
  }

  if (!write_text(out_path, document.dump(2) + "\n", &error)) {
    return fail(command.c_str(), error, 1);
  }

  const std::size_t count = document.contains("providers") &&
                                    document.at("providers").is_array()
                                ? document.at("providers").size()
                                : 0;
  std::cout << nlohmann::json({{"command", command},
                               {"ok", true},
                               {"file", file_path},
                               {"out", out_path},
                               {"providers", count}})
                   .dump()
            << std::endl;
  return 0;
}
