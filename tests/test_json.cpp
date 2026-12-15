#include <string>

#include <nlohmann/json.hpp>

#include "core/exec/json_utf8.h"
#include "core/exec/text.h"
#include "core/rpc/rpc_protocol.h"
#include "test_support.h"

int run_json_tests() {
  nlohmann::json document = {
      {"name", "Kantoku"},
      {"version", 1},
      {"nested", {{"enabled", true}, {"count", 3}}},
  };

  const std::string serialized = document.dump();
  const nlohmann::json parsed = nlohmann::json::parse(serialized);

  CHECK_EQ(parsed.at("name").get<std::string>(), std::string("Kantoku"));
  CHECK_EQ(parsed.at("version").get<int>(), 1);
  CHECK(parsed.at("nested").at("enabled").get<bool>());
  CHECK_EQ(parsed.at("nested").at("count").get<int>(), 3);

  CHECK(parsed.contains("nested"));
  CHECK(!parsed.contains("missing"));

  const std::string from_text = R"({"a": [1, 2, 3], "b": "日本語"})";
  const nlohmann::json text_json = nlohmann::json::parse(from_text);
  CHECK_EQ(text_json.at("a").size(), std::size_t{3});
  CHECK_EQ(text_json.at("b").get<std::string>(), std::string("日本語"));

  // Windows ANSI output (for example CP932) must never make JSON encoding
  // throw with type_error.316.
  std::string invalid = "before";
  invalid.push_back(static_cast<char>(0x83));
  invalid.push_back('.');
  invalid += "after";
  const std::string repaired = kantoku::exec::ensure_valid_utf8(invalid);
  const nlohmann::json with_bad = {{"text", invalid}};
  const std::string safe =
      with_bad.dump(-1, ' ', false,
                    nlohmann::json::error_handler_t::replace);
  CHECK(!safe.empty());
  const std::string line =
      kantoku::rpc::encode_line({{"text", repaired}});
  CHECK(line.find("text") != std::string::npos);
  const std::string direct_line = kantoku::rpc::encode_line(with_bad);
  CHECK(direct_line.find("text") != std::string::npos);

  const nlohmann::json nested = {
      {"messages",
       nlohmann::json::array({{{"role", "user"}, {"content", invalid}}})}};
  const auto issue = kantoku::exec::find_invalid_utf8(nested);
  CHECK(issue.has_value());
  if (issue.has_value()) {
    CHECK_EQ(issue->path, std::string("$.messages[0].content"));
    CHECK_EQ(issue->index, std::size_t{6});
    CHECK_EQ(static_cast<unsigned int>(issue->byte), 0x83u);
  }
  std::string warning;
  const std::string nested_dump = kantoku::exec::dump_json_with_diagnostics(
      nested, "request body", &warning);
  CHECK(!nested_dump.empty());
  CHECK(warning.find("messages[0].content") != std::string::npos);
  CHECK(warning.find("byte 6") != std::string::npos);

  const std::string sample = "a日本語b";
  for (std::size_t limit = 0; limit <= sample.size(); ++limit) {
    const std::string head =
        kantoku::exec::truncate_utf8_head(sample, limit);
    const std::string tail =
        kantoku::exec::truncate_utf8_tail(sample, limit);
    CHECK(head.size() <= limit);
    CHECK(tail.size() <= limit);
    CHECK(!kantoku::exec::find_invalid_utf8(
               nlohmann::json{{"head", head}, {"tail", tail}})
               .has_value());
  }
  CHECK_EQ(kantoku::exec::truncate_utf8_head(sample, 2), std::string("a"));
  CHECK_EQ(kantoku::exec::truncate_utf8_head(sample, 5),
           std::string("a日"));
  CHECK_EQ(kantoku::exec::truncate_utf8_tail(sample, 2), std::string("b"));

  return kantoku_test::failures();
}
