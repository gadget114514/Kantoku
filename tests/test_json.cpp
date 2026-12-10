#include <string>

#include <nlohmann/json.hpp>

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

  return kantoku_test::failures();
}
