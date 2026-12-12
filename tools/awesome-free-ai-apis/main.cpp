#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "adapter.h"
#include "core/catalog/catalog.h"
#include "core/exec/text.h"
#include "platform/platform.h"

namespace {

using kantoku::platform::Path;

constexpr const char* kDefaultUrl =
    "https://raw.githubusercontent.com/RitOnchain/awesome-free-ai-apis/"
    "main/data/providers.json";

void print_summary(const nlohmann::json& summary) {
  std::cout << summary.dump() << std::endl;
}

bool read_file(const std::string& path_text, std::string* out,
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

bool write_file(const std::string& path_text, std::string_view text,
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

int fail(const char* command, const std::string& error, int exit_code) {
  print_summary({{"command", command}, {"ok", false}, {"error", error}});
  return exit_code;
}

int command_fetch(const std::vector<std::string>& args) {
  std::string url = kDefaultUrl;
  std::string out;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--url" && i + 1 < args.size()) {
      url = args[++i];
    } else if (args[i] == "--out" && i + 1 < args.size()) {
      out = args[++i];
    } else {
      return fail("fetch", "unexpected argument '" + args[i] + "'", 1);
    }
  }
  if (out.empty()) {
    return fail("fetch", "--out is required", 1);
  }

  std::unique_ptr<kantoku::platform::IHttpClient> http =
      kantoku::platform::make_http_client();
  if (!http) {
    return fail("fetch", "HTTP client is unavailable", 3);
  }
  kantoku::platform::HttpRequest request;
  request.method = "GET";
  request.url = url;
  request.timeout_ms = 60000;
  request.headers.emplace_back("Accept", "application/json");
  const kantoku::platform::HttpResponse response = http->send(request);
  if (!response.ok()) {
    std::string error = response.error;
    if (error.empty()) {
      error = "HTTP status " + std::to_string(response.status_code);
    }
    return fail("fetch", error, 3);
  }

  nlohmann::json document;
  try {
    document =
        nlohmann::json::parse(kantoku::exec::strip_utf8_bom(response.body));
  } catch (const std::exception& exception) {
    return fail("fetch",
                std::string("response is not valid JSON: ") + exception.what(),
                3);
  }

  awesome_free_ai_apis::ConvertResult converted =
      awesome_free_ai_apis::convert_document(document);
  if (!converted.ok()) {
    nlohmann::json summary = {{"command", "fetch"}, {"ok", false}};
    summary["errors"] = converted.errors;
    print_summary(summary);
    return 2;
  }

  // Best-effort: fetch sibling data/models.json so catalog providers ship with
  // their model lists before an API key is configured.
  {
    std::string models_url;
    const std::string suffix = "/providers.json";
    if (url.size() > suffix.size() &&
        url.compare(url.size() - suffix.size(), suffix.size(), suffix) == 0) {
      models_url = url.substr(0, url.size() - suffix.size()) + "/models.json";
    }
    if (!models_url.empty()) {
      kantoku::platform::HttpRequest models_req;
      models_req.method = "GET";
      models_req.url = models_url;
      models_req.timeout_ms = 60000;
      models_req.headers.emplace_back("Accept", "application/json");
      const kantoku::platform::HttpResponse models_res = http->send(models_req);
      if (models_res.ok()) {
        try {
          const nlohmann::json models_doc = nlohmann::json::parse(
              kantoku::exec::strip_utf8_bom(models_res.body));
          awesome_free_ai_apis::merge_models(&converted.document, models_doc);
        } catch (const std::exception&) {
          // Ignore malformed models.json; providers.json still succeeds.
        }
      }
    }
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
      return fail("kantoku-normalize", "unexpected argument '" + args[i] + "'", 1);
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
  nlohmann::json document;
  try {
    document = nlohmann::json::parse(kantoku::exec::strip_utf8_bom(text));
  } catch (const std::exception& exception) {
    return fail("kantoku-normalize",
                std::string("input is not valid JSON: ") + exception.what(),
                2);
  }

  const awesome_free_ai_apis::ConvertResult converted =
      awesome_free_ai_apis::convert_document(document);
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
    } else if (in.empty() && args[i].rfind("--", 0) != 0) {
      in = args[i];
    } else if (args[i] == "--out" && i + 1 < args.size()) {
      ++i;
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
  nlohmann::json document;
  try {
    document = nlohmann::json::parse(kantoku::exec::strip_utf8_bom(text));
  } catch (const std::exception& exception) {
    return fail("validate",
                std::string("input is not valid JSON: ") + exception.what(),
                2);
  }

  const std::vector<std::string> errors =
      kantoku::catalog::validate_catalog(document);
  if (!errors.empty()) {
    nlohmann::json summary = {{"command", "validate"}, {"ok", false}};
    summary["errors"] = errors;
    print_summary(summary);
    return 2;
  }
  nlohmann::json summary = {
      {"command", "validate"},
      {"ok", true},
      {"in", in},
      {"providers", document.at("providers").size()},
  };
  print_summary(summary);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    print_summary({{"ok", false},
                   {"error", "usage: awesome-free-ai-apis "
                             "<fetch|kantoku-normalize|validate> [options]"}});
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
  print_summary(
      {{"ok", false}, {"error", "unknown command '" + command + "'"}});
  return 1;
}
