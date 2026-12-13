#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "free_llm_adapter.h"
#include "core/catalog/catalog.h"
#include "core/exec/text.h"
#include "platform/platform.h"

namespace {

namespace catalog = kantoku::catalog;
namespace platform = kantoku::platform;

bool read_file(const std::string& path_text, std::string* out,
               std::string* error) {
  std::ifstream stream(platform::path_from_utf8(path_text), std::ios::binary);
  if (!stream) {
    *error = "cannot read " + path_text;
    return false;
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  *out = buffer.str();
  return true;
}

bool write_file(const std::string& path_text, std::string_view text,
                std::string* error) {
  const platform::Path path = platform::path_from_utf8(path_text);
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

void print_summary(const nlohmann::json& summary) {
  std::cout << summary.dump() << std::endl;
}

int fail(const char* command, const std::string& message, int code) {
  print_summary({{"command", command}, {"ok", false}, {"error", message}});
  return code;
}

int command_fetch(const std::vector<std::string>& args) {
  std::string url =
      "https://raw.githubusercontent.com/nejib1/Free-LLM/main/data/providers.json";
  std::string out;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if ((args[i] == "--url" || args[i] == "--in") && i + 1 < args.size()) {
      url = args[++i];
    } else if (args[i] == "--out" && i + 1 < args.size()) {
      out = args[++i];
    } else if (args[i] == "--file" && i + 1 < args.size()) {
      url = args[++i];
    } else {
      return fail("fetch", "unexpected argument '" + args[i] + "'", 1);
    }
  }
  if (out.empty()) {
    return fail("fetch", "--out is required", 1);
  }

  std::string text;
  if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0) {
    if (url.rfind("https://", 0) != 0) {
      return fail("fetch", "refusing a non-https URL", 2);
    }
    std::unique_ptr<platform::IHttpClient> http =
        platform::make_http_client();
    if (http == nullptr) {
      return fail("fetch", "HTTP client is not available", 1);
    }
    platform::HttpRequest request;
    request.method = "GET";
    request.url = url;
    request.timeout_ms = 60000;
    request.headers.emplace_back("Accept", "application/json");
    const platform::HttpResponse response = http->send(request);
    if (!response.ok()) {
      return fail("fetch",
                  response.error.empty()
                      ? "HTTP " + std::to_string(response.status_code)
                      : response.error,
                  1);
    }
    text = response.body;
  } else {
    std::string error;
    if (!read_file(url, &text, &error)) {
      return fail("fetch", error, 1);
    }
  }

  nlohmann::json source =
      nlohmann::json::parse(kantoku::exec::strip_utf8_bom(text), nullptr,
                            false);
  const free_llm_list::ConvertResult converted =
      free_llm_list::convert_document(source);
  if (!converted.ok()) {
    nlohmann::json summary = {{"command", "fetch"}, {"ok", false}};
    summary["errors"] = converted.errors;
    print_summary(summary);
    return 2;
  }

  std::string error;
  if (!write_file(out, converted.document.dump(2) + "\n", &error)) {
    return fail("fetch", error, 1);
  }
  nlohmann::json summary = {
      {"command", "fetch"},
      {"ok", true},
      {"url", url},
      {"out", out},
      {"providers", converted.document.at("providers").size()},
  };
  if (!converted.warnings.empty()) {
    summary["warnings"] = converted.warnings;
  }
  print_summary(summary);
  return 0;
}

int command_kantoku_normalize(const std::vector<std::string>& args) {
  std::string in;
  std::string out;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--in" && i + 1 < args.size()) {
      in = args[++i];
    } else if (args[i] == "--out" && i + 1 < args.size()) {
      out = args[++i];
    } else {
      return fail("kantoku-normalize",
                  "unexpected argument '" + args[i] + "'", 1);
    }
  }
  if (in.empty() || out.empty()) {
    return fail("kantoku-normalize", "--in and --out are required", 1);
  }

  std::string text;
  std::string error;
  if (!read_file(in, &text, &error)) {
    return fail("kantoku-normalize", error, 1);
  }
  nlohmann::json document =
      nlohmann::json::parse(kantoku::exec::strip_utf8_bom(text), nullptr,
                            false);
  const free_llm_list::ConvertResult converted =
      free_llm_list::convert_document(document);
  if (!converted.ok()) {
    nlohmann::json summary = {{"command", "kantoku-normalize"}, {"ok", false}};
    summary["errors"] = converted.errors;
    print_summary(summary);
    return 2;
  }
  if (!write_file(out, converted.document.dump(2) + "\n", &error)) {
    return fail("kantoku-normalize", error, 1);
  }
  nlohmann::json summary = {
      {"command", "kantoku-normalize"},
      {"ok", true},
      {"in", in},
      {"out", out},
      {"providers", converted.document.at("providers").size()},
  };
  if (!converted.warnings.empty()) {
    summary["warnings"] = converted.warnings;
  }
  print_summary(summary);
  return 0;
}

int command_validate(const std::vector<std::string>& args) {
  std::string in;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--in" && i + 1 < args.size()) {
      in = args[++i];
    } else if (args[i] == "--out" && i + 1 < args.size()) {
      ++i;
    } else if (in.empty() && args[i].rfind("--", 0) != 0) {
      in = args[i];
    } else {
      return fail("validate", "unexpected argument '" + args[i] + "'", 1);
    }
  }
  if (in.empty()) {
    return fail("validate", "a file argument is required", 1);
  }
  std::string text;
  std::string error;
  if (!read_file(in, &text, &error)) {
    return fail("validate", error, 1);
  }
  nlohmann::json document =
      nlohmann::json::parse(kantoku::exec::strip_utf8_bom(text), nullptr,
                            false);
  const std::vector<std::string> errors =
      catalog::validate_catalog(document);
  if (!errors.empty()) {
    nlohmann::json summary = {{"command", "validate"}, {"ok", false}};
    summary["errors"] = errors;
    print_summary(summary);
    return 2;
  }
  print_summary({{"command", "validate"},
                 {"ok", true},
                 {"in", in},
                 {"providers", document.at("providers").size()}});
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    print_summary({{"ok", false},
                   {"error",
                    "usage: free-llm-list <fetch|kantoku-normalize|validate> "
                    "[options]"}});
    return 1;
  }
  const std::string command = argv[1];
  const std::vector<std::string> args(argv + 2, argv + argc);
  if (command == "fetch") {
    return command_fetch(args);
  }
  if (command == "kantoku-normalize") {
    return command_kantoku_normalize(args);
  }
  if (command == "validate") {
    return command_validate(args);
  }
  return fail("free-llm-list", "unknown command '" + command + "'", 1);
}
