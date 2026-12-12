#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "adapter.h"
#include "core/catalog/catalog.h"
#include "core/exec/process.h"
#include "platform/platform.h"
#include "test_support.h"

#ifndef KANTOKU_FAKE_LOADER_EXE
#define KANTOKU_FAKE_LOADER_EXE ""
#endif
#ifndef KANTOKU_AWESOME_LOADER_EXE
#define KANTOKU_AWESOME_LOADER_EXE ""
#endif
#ifndef KANTOKU_TEST_FIXTURES_DIR
#define KANTOKU_TEST_FIXTURES_DIR ""
#endif
#ifndef KANTOKU_TEST_TEMP_DIR
#define KANTOKU_TEST_TEMP_DIR "catalog-test-tmp"
#endif

namespace fs = std::filesystem;

using kantoku::catalog::CatalogLoaderDef;
using kantoku::catalog::CatalogStore;
using kantoku::catalog::LoadResult;
using kantoku::catalog::LoaderDefsResult;
using kantoku::catalog::load_loader_defs;
using kantoku::catalog::parse_loader_defs;
using kantoku::catalog::save_loader_defs;
using kantoku::catalog::validate_catalog;

namespace {

fs::path fresh_dir(const std::string& name) {
  const fs::path dir = fs::path(KANTOKU_TEST_TEMP_DIR) / name;
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  return dir;
}

std::string read_text(const fs::path& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

void write_text(const fs::path& path, const std::string& text) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << text;
}

nlohmann::json read_json(const fs::path& path) {
  return nlohmann::json::parse(read_text(path));
}

bool contains(const std::vector<std::string>& values,
              const std::string& wanted) {
  return std::find(values.begin(), values.end(), wanted) != values.end();
}

std::size_t count_occurrences(const std::string& text,
                              const std::string& needle) {
  std::size_t count = 0;
  for (std::size_t pos = text.find(needle); pos != std::string::npos;
       pos = text.find(needle, pos + needle.size())) {
    ++count;
  }
  return count;
}

std::unique_ptr<kantoku::exec::IProcessRunner> make_runner() {
  return kantoku::exec::make_process_runner();
}

CatalogLoaderDef fake_loader_def(const std::string& name,
                                 std::vector<std::string> args,
                                 int timeout_sec = 120) {
  CatalogLoaderDef def;
  def.name = name;
  def.program = KANTOKU_FAKE_LOADER_EXE;
  def.args = std::move(args);
  def.timeout_sec = timeout_sec;
  return def;
}

int run_program(const std::vector<std::string>& argv) {
  const auto runner = make_runner();
  kantoku::exec::ProcessRequest request;
  request.argv = argv;
  request.close_stdin = true;
  const kantoku::exec::ProcessResult result = runner->run(request);
  if (result.outcome != kantoku::exec::ProcessOutcome::Exited) {
    return -1;
  }
  return result.exit_code;
}

void test_loader_defs() {
  const fs::path dir = fresh_dir("loader_defs");
  write_text(dir / "tool.exe", "");

  nlohmann::json document = nlohmann::json::parse(R"json({
    "schema_version": 1,
    "loaders": [
      {"name": "local", "program": "tool.exe",
       "args": ["fetch", "--url", "https://example.invalid/list.json"],
       "timeout_sec": 30, "enabled": true},
      {"name": "path-tool", "program": "some-tool", "enabled": false}
    ]
  })json");

  const LoaderDefsResult parsed = parse_loader_defs(document, dir);
  CHECK(parsed.ok());
  CHECK_EQ(parsed.loaders.size(), std::size_t{2});
  CHECK_EQ(parsed.loaders[0].name, std::string("local"));
  CHECK(fs::path(parsed.loaders[0].program).is_absolute());
  CHECK_EQ(parsed.loaders[0].timeout_sec, 30);
  CHECK_EQ(parsed.loaders[0].args.size(), std::size_t{3});
  CHECK(parsed.loaders[0].enabled);
  CHECK_EQ(parsed.loaders[1].program, std::string("some-tool"));
  CHECK_EQ(parsed.loaders[1].timeout_sec, 120);
  CHECK(!parsed.loaders[1].enabled);

  // Duplicate names are rejected.
  nlohmann::json duplicate = document;
  duplicate["loaders"].push_back(
      nlohmann::json{{"name", "local"}, {"program", "x"}});
  CHECK(!parse_loader_defs(duplicate, dir).ok());

  // Names are restricted to [A-Za-z0-9._-].
  nlohmann::json bad_name = document;
  bad_name["loaders"].push_back(
      nlohmann::json{{"name", "bad name"}, {"program", "x"}});
  CHECK(!parse_loader_defs(bad_name, dir).ok());

  // Missing schema_version / loaders array.
  CHECK(!parse_loader_defs(nlohmann::json::parse(R"json({"loaders": []})json"))
             .ok());
  CHECK(!parse_loader_defs(
             nlohmann::json::parse(R"json({"schema_version": 1})json"))
             .ok());

  // Negative timeout.
  nlohmann::json bad_timeout = document;
  bad_timeout["loaders"][1]["timeout_sec"] = -1;
  CHECK(!parse_loader_defs(bad_timeout, dir).ok());

  // Save / load roundtrip.
  const fs::path file = dir / "catalog_loaders.json";
  std::string error;
  CHECK(save_loader_defs(file, parsed.loaders, &error));
  const LoaderDefsResult reloaded = load_loader_defs(file);
  CHECK(reloaded.ok());
  CHECK_EQ(reloaded.loaders.size(), parsed.loaders.size());
  CHECK_EQ(reloaded.loaders[0].name, parsed.loaders[0].name);
  CHECK_EQ(reloaded.loaders[0].program, parsed.loaders[0].program);
  CHECK_EQ(reloaded.loaders[0].args, parsed.loaders[0].args);
  CHECK_EQ(reloaded.loaders[1].enabled, parsed.loaders[1].enabled);

  // A missing file is not an error.
  const LoaderDefsResult missing = load_loader_defs(dir / "missing.json");
  CHECK(missing.ok());
  CHECK(missing.loaders.empty());
}

void test_validation() {
  const nlohmann::json valid = nlohmann::json::parse(R"json({
    "schema_version": 1,
    "providers": [
      {"id": "p1",
       "endpoints": {"openai": "https://api.example/v1", "anthropic": null},
       "models": [{"id": "m1", "ctx": 8192}]}
    ]
  })json");
  CHECK(validate_catalog(valid).empty());

  CHECK(!validate_catalog(nlohmann::json::array()).empty());

  nlohmann::json missing_version = valid;
  missing_version.erase("schema_version");
  CHECK(!validate_catalog(missing_version).empty());

  nlohmann::json wrong_version = valid;
  wrong_version["schema_version"] = 2;
  CHECK(!validate_catalog(wrong_version).empty());

  nlohmann::json missing_id = valid;
  missing_id["providers"][0].erase("id");
  CHECK(!validate_catalog(missing_id).empty());

  nlohmann::json no_https = valid;
  no_https["providers"][0]["endpoints"]["openai"] = "http://plain.example";
  CHECK(!validate_catalog(no_https).empty());

  nlohmann::json no_endpoints = valid;
  no_endpoints["providers"][0].erase("endpoints");
  CHECK(!validate_catalog(no_endpoints).empty());

  nlohmann::json model_without_id = valid;
  model_without_id["providers"][0]["models"][0].erase("id");
  CHECK(!validate_catalog(model_without_id).empty());

  nlohmann::json duplicate_id = valid;
  const nlohmann::json provider_copy = duplicate_id["providers"][0];
  duplicate_id["providers"].push_back(provider_copy);
  CHECK(!validate_catalog(duplicate_id).empty());
}

void test_run_loader_success() {
  const fs::path dir = fresh_dir("run_success");
  const auto runner = make_runner();
  LoadResult result = kantoku::catalog::run_loader(
      fake_loader_def("fake", {"--mode", "success"}), dir, *runner);

  CHECK(result.ok);
  CHECK_EQ(result.name, std::string("fake"));
  CHECK(!result.staged_path.empty());
  CHECK(!fs::exists(dir / "fake.json"));
  CHECK(contains(result.diff.added_providers, "fake"));

  std::string error;
  CHECK(kantoku::catalog::commit_load(result, &error));
  CHECK(fs::exists(dir / "fake.json"));
  CHECK(result.staged_path.empty());

  const nlohmann::json document = read_json(dir / "fake.json");
  CHECK_EQ(document["schema_version"].get<int>(), 1);
  CHECK_EQ(document["providers"][0]["id"].get<std::string>(),
           std::string("fake"));
  CHECK(validate_catalog(document).empty());
}

void test_run_loader_env() {
  const fs::path dir = fresh_dir("run_env");
  const auto runner = make_runner();
  const LoadResult result = kantoku::catalog::run_loader(
      fake_loader_def("envcheck", {"--mode", "env"}), dir, *runner);

  CHECK(result.ok);
  const nlohmann::json staged = read_json(result.staged_path);
  CHECK_EQ(staged["providers"][0]["id"].get<std::string>(),
           std::string("envcheck"));

  LoadResult discard = result;
  kantoku::catalog::discard_load(discard);
  CHECK(!fs::exists(result.staged_path));
}

void test_run_loader_failure_keeps_file() {
  const fs::path dir = fresh_dir("run_fail");
  const std::string old_text = R"json({
    "schema_version": 1,
    "providers": [
      {"id": "old", "endpoints": {"openai": "https://old.example/v1"}}
    ]
  })json";
  write_text(dir / "fake.json", old_text);

  const auto runner = make_runner();
  const LoadResult result = kantoku::catalog::run_loader(
      fake_loader_def("fake", {"--mode", "fail"}), dir, *runner);

  CHECK(!result.ok);
  CHECK(result.error.find("exited with code") != std::string::npos);
  CHECK(result.stderr_tail.find("fake loader failure") != std::string::npos);
  CHECK_EQ(read_text(dir / "fake.json"), old_text);
  CHECK(result.staged_path.empty());

  // No staged temp file is left behind.
  for (const auto& entry : fs::directory_iterator(dir)) {
    CHECK(entry.path().filename().string().find(".staged-") ==
          std::string::npos);
  }
}

void test_run_loader_stdout_fallback() {
  const fs::path dir = fresh_dir("run_stdout");
  const auto runner = make_runner();
  const LoadResult result = kantoku::catalog::run_loader(
      fake_loader_def("fake", {"--mode", "stdout"}), dir, *runner);

  CHECK(result.ok);
  CHECK(!result.staged_path.empty());
  const nlohmann::json staged = read_json(result.staged_path);
  CHECK_EQ(staged["providers"][0]["id"].get<std::string>(),
           std::string("fake"));
}

void test_run_loader_timeout() {
  const fs::path dir = fresh_dir("run_timeout");
  const auto runner = make_runner();
  const LoadResult result = kantoku::catalog::run_loader(
      fake_loader_def("fake", {"--mode", "timeout"}, 1), dir, *runner);

  CHECK(!result.ok);
  CHECK(result.error.find("timed out") != std::string::npos);
  CHECK(result.staged_path.empty());
}

void test_run_loader_invalid_output() {
  const fs::path dir = fresh_dir("run_invalid");
  const auto runner = make_runner();
  const LoadResult result = kantoku::catalog::run_loader(
      fake_loader_def("fake", {"--mode", "invalid"}), dir, *runner);

  CHECK(!result.ok);
  CHECK(result.error.find("validation failed") != std::string::npos);
  CHECK(result.staged_path.empty());
}

void test_diff() {
  const fs::path dir = fresh_dir("diff");
  write_text(dir / "fake.json", R"json({
    "schema_version": 1,
    "providers": [
      {"id": "a", "endpoints": {"openai": "https://a.example"}, "limits": {"rpm": 10}},
      {"id": "b", "endpoints": {"openai": "https://b.example"}, "limits": {"rpm": 5}}
    ]
  })json");
  const fs::path payload = dir / "payload.json";
  write_text(payload, R"json({
    "schema_version": 1,
    "providers": [
      {"id": "a", "endpoints": {"openai": "https://a.example"}, "limits": {"rpm": 20}},
      {"id": "c", "endpoints": {"openai": "https://c.example"}, "limits": {"rpm": 5}}
    ]
  })json");

  const auto runner = make_runner();
  const LoadResult result = kantoku::catalog::run_loader(
      fake_loader_def("fake", {"--mode", "payload", "--payload",
                               kantoku::platform::path_to_utf8(payload)}),
      dir, *runner);

  CHECK(result.ok);
  CHECK_EQ(result.diff.added_providers.size(), std::size_t{1});
  CHECK(contains(result.diff.added_providers, "c"));
  CHECK_EQ(result.diff.removed_providers.size(), std::size_t{1});
  CHECK(contains(result.diff.removed_providers, "b"));
  CHECK_EQ(result.diff.changed_limits.size(), std::size_t{1});
  CHECK(contains(result.diff.changed_limits, "a"));
  CHECK(!result.diff.empty());
}

void test_store_merge_and_overrides() {
  const fs::path config = fresh_dir("store");
  const fs::path catalogs = config / "catalog";
  fs::create_directories(catalogs);

  write_text(catalogs / "first.json", R"json({
    "schema_version": 1,
    "providers": [
      {"id": "dup", "name": "First Dup",
       "endpoints": {"openai": "https://first.example/v1"},
       "models": [{"id": "m1"}, {"id": "m2"}]},
      {"id": "only_first", "endpoints": {"openai": "https://first.example/2"}}
    ]
  })json");
  write_text(catalogs / "second.json", R"json({
    "schema_version": 1,
    "providers": [
      {"id": "dup", "name": "Second Dup",
       "endpoints": {"openai": "https://second.example/v1"}},
      {"id": "only_second", "endpoints": {"openai": "https://second.example/2"}}
    ]
  })json");
  write_text(catalogs / "leftover.json", R"json({
    "schema_version": 1,
    "providers": [
      {"id": "extra", "endpoints": {"openai": "https://extra.example/v1"}}
    ]
  })json");
  write_text(config / "providers.override.json", R"json({
    "schema_version": 1,
    "providers": {
      "dup": {
        "priority": 7,
        "url_params": ["account_id"],
        "tier": "strong",
        "models": {"deny": ["m2"]}
      },
      "only_second": {"enabled": false},
      "ghost": {"enabled": false}
    }
  })json");

  std::vector<CatalogLoaderDef> defs;
  defs.push_back(CatalogLoaderDef{"first", "x", {}, 120, true});
  defs.push_back(CatalogLoaderDef{"second", "y", {}, 120, true});

  CatalogStore store(config, defs);
  std::string error;
  CHECK(store.reload(&error));
  CHECK_EQ(store.providers().size(), std::size_t{4});

  const auto* dup = store.find("dup");
  CHECK(dup != nullptr);
  CHECK_EQ(dup->name, std::string("First Dup"));
  CHECK_EQ(dup->priority, 7);
  CHECK_EQ(dup->tier, std::string("strong"));
  CHECK_EQ(dup->url_params, (std::vector<std::string>{"account_id"}));
  CHECK_EQ(dup->models.size(), std::size_t{1});
  CHECK_EQ(dup->models[0].id, std::string("m1"));

  const auto* only_second = store.find("only_second");
  CHECK(only_second != nullptr);
  CHECK(!only_second->enabled);

  CHECK(store.find("extra") != nullptr);
  CHECK(!store.warnings().empty());

  // reload() picks up file changes without a restart.
  write_text(catalogs / "first.json", R"json({
    "schema_version": 1,
    "providers": [
      {"id": "dup", "name": "First Updated",
       "endpoints": {"openai": "https://first.example/v1"},
       "models": [{"id": "m1"}, {"id": "m2"}]},
      {"id": "only_first", "endpoints": {"openai": "https://first.example/2"}}
    ]
  })json");
  CHECK(store.reload(&error));
  dup = store.find("dup");
  CHECK(dup != nullptr);
  CHECK_EQ(dup->name, std::string("First Updated"));

  // Invalid override JSON fails the reload and keeps the previous view.
  write_text(config / "providers.override.json", "{ not json");
  CHECK(!store.reload(&error));
  CHECK_EQ(store.find("dup")->name, std::string("First Updated"));
}

void test_adapter_convert() {
  const fs::path fixture =
      fs::path(KANTOKU_TEST_FIXTURES_DIR) / "catalog_core_providers.json";
  const nlohmann::json source = read_json(fixture);
  const awesome_free_ai_apis::ConvertResult converted =
      awesome_free_ai_apis::convert_document(source);

  CHECK(converted.ok());
  CHECK_EQ(converted.warnings.size(), std::size_t{1});
  CHECK_EQ(converted.document["schema_version"].get<int>(), 1);
  CHECK(validate_catalog(converted.document).empty());

  const nlohmann::json& providers = converted.document["providers"];
  CHECK_EQ(providers.size(), std::size_t{2});

  const nlohmann::json& alpha = providers[0];
  CHECK_EQ(alpha["id"].get<std::string>(), std::string("alpha-ai"));
  CHECK_EQ(alpha["tier"].get<std::string>(), std::string("permanent"));
  CHECK_EQ(alpha["endpoints"]["openai"].get<std::string>(),
           std::string("https://api.alpha.example/v1/{account_id}"));
  CHECK_EQ(alpha["endpoints"]["anthropic"].get<std::string>(),
           std::string("https://api.alpha.example/anthropic"));
  CHECK_EQ(alpha["auth"]["env"].get<std::string>(),
           std::string("ALPHA_AI_API_KEY"));
  CHECK_EQ(alpha["auth"]["key_url"].get<std::string>(),
           std::string("https://alpha.example/keys"));
  CHECK_EQ(alpha["auth"]["signup"].get<std::string>(),
           std::string("Free account, no card"));
  CHECK(alpha["auth"]["phone"].get<bool>());
  CHECK(!alpha["auth"]["card"].get<bool>());
  CHECK_EQ(alpha["limits"]["rpm"].get<int>(), 30);
  CHECK_EQ(alpha["limits"]["rpd"].get<int>(), 1000);
  CHECK_EQ(alpha["limits"]["tpd"].get<int>(), 200000);
  CHECK(alpha["limits"]["raw"].get<std::string>().find("30 RPM") !=
        std::string::npos);
  CHECK_EQ(alpha["url_params"].size(), std::size_t{1});
  CHECK_EQ(alpha["url_params"][0].get<std::string>(),
           std::string("account_id"));
  CHECK_EQ(alpha["trust"]["source"].get<std::string>(),
           std::string("awesome-free-ai-apis"));
  CHECK_EQ(alpha["trust"]["verified"].get<std::string>(),
           std::string("2026-12-10"));
  CHECK_EQ(alpha["trust"]["flags"][0].get<std::string>(),
           std::string("models-unconfirmed"));
  CHECK_EQ(alpha["display_notes"].get<std::string>(),
           std::string("Alpha notes must stay display-only."));
  CHECK(alpha["models"].is_array());
  CHECK(alpha["models"].empty());

  const nlohmann::json& gamma = providers[1];
  CHECK_EQ(gamma["id"].get<std::string>(), std::string("gamma"));
  CHECK(gamma["endpoints"]["openai"].is_null());
  CHECK_EQ(gamma["endpoints"]["anthropic"].get<std::string>(),
           std::string("https://gamma.example/anthropic"));
  CHECK_EQ(gamma["limits"]["rpm"].get<int>(), 10);
  CHECK_EQ(gamma["trust"]["flags"][0].get<std::string>(),
           std::string("limited-time"));

  // Notes appear only under display_notes, never anywhere else.
  CHECK_EQ(count_occurrences(converted.document.dump(),
                             "Alpha notes must stay display-only."),
           std::size_t{1});

  // The input may also be an object with a providers array.
  const nlohmann::json wrapped = {{"providers", source}};
  const awesome_free_ai_apis::ConvertResult wrapped_result =
      awesome_free_ai_apis::convert_document(wrapped);
  CHECK(wrapped_result.ok());
  CHECK_EQ(wrapped_result.document["providers"].size(), std::size_t{2});

  // A document without providers is a schema mismatch.
  CHECK(!awesome_free_ai_apis::convert_document(nlohmann::json::object()).ok());

  CHECK_EQ(awesome_free_ai_apis::env_name_for_id("z-ai"),
           std::string("Z_AI_API_KEY"));
  CHECK_EQ(awesome_free_ai_apis::env_name_for_id("groq"),
           std::string("GROQ_API_KEY"));
  CHECK_EQ(awesome_free_ai_apis::extract_url_params(
               "https://x.example/{account_id}/v1/{region}/{account_id}"),
           (std::vector<std::string>{"account_id", "region"}));
}

void test_awesome_loader_end_to_end() {
  const fs::path dir = fresh_dir("awesome_loader");
  const fs::path fixture =
      fs::path(KANTOKU_TEST_FIXTURES_DIR) / "catalog_core_providers.json";
  const std::string fixture_arg = kantoku::platform::path_to_utf8(fixture);
  const std::string exe = KANTOKU_AWESOME_LOADER_EXE;

  // Drive the real loader program through the core loader contract:
  // run_loader appends `--out <temp>`, and `kantoku-normalize --in <fixture>`
  // writes the normalized catalog there (no network).
  const auto runner = make_runner();
  CatalogLoaderDef def;
  def.name = "awesome";
  def.program = exe;
  def.args = {"kantoku-normalize", "--in", fixture_arg};
  LoadResult result = kantoku::catalog::run_loader(def, dir, *runner);
  CHECK(result.ok);
  if (result.ok) {
    const nlohmann::json staged = read_json(result.staged_path);
    CHECK_EQ(staged["providers"].size(), std::size_t{2});
    CHECK_EQ(staged["providers"][0]["id"].get<std::string>(),
             std::string("alpha-ai"));
    CHECK_EQ(staged["providers"][1]["id"].get<std::string>(),
             std::string("gamma"));
    CHECK(validate_catalog(staged).empty());
    kantoku::catalog::discard_load(result);
  }

  // validate rejects the raw upstream document...
  CHECK_EQ(run_program({exe, "validate", fixture_arg}), 2);

  // ...and accepts the normalized output.
  const fs::path normalized = dir / "normalized.json";
  const std::string normalized_arg =
      kantoku::platform::path_to_utf8(normalized);
  CHECK_EQ(run_program({exe, "kantoku-normalize", "--in", fixture_arg,
                        "--out", normalized_arg}),
           0);
  CHECK_EQ(run_program({exe, "validate", normalized_arg}), 0);
  CHECK(validate_catalog(read_json(normalized)).empty());
}

}  // namespace

int main() {
  test_loader_defs();
  test_validation();
  test_run_loader_success();
  test_run_loader_env();
  test_run_loader_failure_keeps_file();
  test_run_loader_stdout_fallback();
  test_run_loader_timeout();
  test_run_loader_invalid_output();
  test_diff();
  test_store_merge_and_overrides();
  test_adapter_convert();
  test_awesome_loader_end_to_end();

  const int failures = kantoku_test::failures();
  if (failures != 0) {
    std::cerr << failures << " catalog test check(s) failed\n";
    return 1;
  }
  std::cout << "All kantoku catalog tests passed\n";
  return 0;
}
