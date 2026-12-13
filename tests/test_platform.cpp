#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>

#include "platform/platform.h"
#include "test_support.h"

namespace {

using kantoku::platform::FileLock;
using kantoku::platform::Path;

kantoku::platform::Path test_root() {
#ifdef KANTOKU_TEST_TEMP_DIR
  return kantoku::platform::path_from_utf8(KANTOKU_TEST_TEMP_DIR);
#else
  return std::filesystem::current_path() / "test-tmp";
#endif
}

}  // namespace

int run_platform_tests() {
  using namespace kantoku::platform;

  const std::string japanese = "日本語/パス/テスト.txt";
  CHECK_EQ(wide_to_utf8(utf8_to_wide(japanese)), japanese);

  const Path roundtrip = path_from_utf8(japanese);
  CHECK_EQ(path_to_utf8(roundtrip), japanese);

  const Path root = test_root();
  CHECK(ensure_directory(root));

  const Path workspace = root / path_from_utf8("workspace-日本語");
  CHECK(ensure_directory(workspace));

  const Path data_dir = resolve_data_dir(workspace);
  CHECK(data_dir.is_absolute());
  CHECK_EQ(data_dir.filename(), Path(".kantoku"));
  CHECK(ensure_directory(data_dir));
  CHECK(path_exists(data_dir));

  const Path lock_file = root / "kantoku-test.lock";
  FileLock exclusive;
  CHECK(exclusive.acquire(lock_file, FileLock::Mode::Exclusive, true));
  CHECK(exclusive.held());

  FileLock competing;
  CHECK(!competing.acquire(lock_file, FileLock::Mode::Exclusive, false));
  CHECK(!competing.held());

  exclusive.release();
  CHECK(!exclusive.held());
  CHECK(competing.acquire(lock_file, FileLock::Mode::Exclusive, false));
  competing.release();

  kantoku_test::set_env("KANTOKU_TEST_SECRET", "s3cr3t-value-123");
  CHECK_EQ(get_env("KANTOKU_TEST_SECRET").value_or(""), "s3cr3t-value-123");
  CHECK_EQ(resolve_secret("env:KANTOKU_TEST_SECRET").value_or(""),
           "s3cr3t-value-123");
  CHECK_EQ(resolve_secret("${KANTOKU_TEST_SECRET}").value_or(""),
           "s3cr3t-value-123");
  CHECK(!resolve_secret("env:KANTOKU_TEST_SECRET_MISSING").has_value());

  // Private secrets folder: canonical form, text matching and deny-list
  // insertion (no file access needed).
  const Path private_dir = resolve_private_dir();
  CHECK(!private_dir.empty());
  CHECK(path_is_in_private_dir(private_dir));
  CHECK(path_is_in_private_dir(private_dir / "api_keys.json"));
  CHECK(!path_is_in_private_dir(root));
  CHECK(text_mentions_private_dir(path_to_utf8(private_dir)));
  CHECK(text_mentions_private_dir("cat ~/.kantoku/private/api_keys.json"));
  CHECK(text_mentions_private_dir("cat $HOME/.kantoku/private/api_keys.json"));
  CHECK(text_mentions_private_dir("cat ${HOME}/.kantoku/private/api_keys.json"));
  CHECK(text_mentions_private_dir(
      "type %USERPROFILE%\\.kantoku\\private\\api_keys.json"));
  CHECK(!text_mentions_private_dir("echo hello"));
#ifdef _WIN32
  std::string upper = path_to_utf8(private_dir);
  std::transform(upper.begin(), upper.end(), upper.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  CHECK(path_is_in_private_dir(path_from_utf8(upper)));
  CHECK(text_mentions_private_dir("type " + upper + "\\api_keys.json"));
#endif
  std::vector<Path> denied;
  append_private_dir_deny(&denied);
  append_private_dir_deny(&denied);
  CHECK_EQ(denied.size(), std::size_t(1));

  bool missing = false;
  CHECK_EQ(expand_env_references("value=${KANTOKU_TEST_SECRET}", &missing),
           "value=s3cr3t-value-123");
  CHECK(!missing);
  CHECK_EQ(expand_env_references("value=${KANTOKU_TEST_SECRET_MISSING}", &missing),
           "value=${KANTOKU_TEST_SECRET_MISSING}");
  CHECK(missing);

  const std::string redacted =
      redact_secrets("Authorization: Bearer abcdefghijklmnop", {});
  CHECK(redacted.find("abcdefghijklmnop") == std::string::npos);
  CHECK(redacted.find("[REDACTED]") != std::string::npos);
  CHECK(contains_secret_like_value("api_key = \"sk-abcdefghijklmnopqrst\""));
  CHECK(!contains_secret_like_value("plain documentation text"));

  const std::string known = redact_secrets("token is s3cr3t-value-123",
                                           {"s3cr3t-value-123"});
  CHECK(known.find("s3cr3t-value-123") == std::string::npos);

  const Path config_dir = resolve_config_dir();
  CHECK(!config_dir.empty());
  CHECK_EQ(config_dir.filename(), Path("Kantoku"));
  CHECK(path_to_utf8(config_dir).find("Kantoku") != std::string::npos);

  const auto http = make_http_client();
  CHECK(http != nullptr);

#if defined(_WIN32)
  CHECK_EQ(os_name(), std::string("windows"));
#elif defined(__APPLE__)
  CHECK_EQ(os_name(), std::string("macos"));
#elif defined(__linux__)
  CHECK_EQ(os_name(), std::string("linux"));
#endif

  CHECK_EQ(truncate_utf8_bytes("hello", 10), std::string("hello"));
  // "あ" (3 bytes) + "い" (3 bytes): cutting at 4 or 5 must stop at "あ" (3).
  const std::string jp = "\xE3\x81\x82\xE3\x81\x84";
  CHECK_EQ(truncate_utf8_bytes(jp, 4), std::string("\xE3\x81\x82"));
  CHECK_EQ(truncate_utf8_bytes(jp, 5), std::string("\xE3\x81\x82"));
  CHECK_EQ(truncate_utf8_bytes(jp, 2), std::string(""));

  kantoku_test::set_env("KANTOKU_TEST_SECRET", "");

  return kantoku_test::failures();
}
