// Tiny test helper used by kantoku_catalog_tests: behaves like a catalog
// loader program. Modes:
//   success  write a valid catalog JSON to --out (or stdout without --out)
//   stdout   print the catalog JSON to stdout, ignore --out
//   fail     print to stderr and exit with code 2
//   timeout  sleep for 30 seconds (the runner must kill the process tree)
//   invalid  write JSON that does not match the normalized schema
//   payload  copy the file given by --payload to --out
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>

namespace {

constexpr const char* kValidCatalog = R"json({
  "schema_version": 1,
  "providers": [
    {
      "id": "fake",
      "name": "Fake Provider",
      "endpoints": {"openai": "https://fake.example/v1", "anthropic": null},
      "auth": {"type": "bearer", "env": "FAKE_API_KEY"},
      "models": [{"id": "fake-model"}],
      "limits": {"rpm": 10, "raw": "10 RPM"}
    }
  ]
})json";

constexpr const char* kInvalidCatalog = R"json({
  "providers": [
    {"id": "fake", "endpoints": {"openai": "https://fake.example/v1"}}
  ]
})json";

bool write_text(const std::string& path, const std::string& text) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) {
    return false;
  }
  stream << text;
  return static_cast<bool>(stream);
}

std::string read_text(const std::string& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return {};
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

}  // namespace

int main(int argc, char** argv) {
  std::string mode = "success";
  std::string out;
  std::string payload;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--out" && i + 1 < argc) {
      out = argv[++i];
    } else if (arg == "--mode" && i + 1 < argc) {
      mode = argv[++i];
    } else if (arg == "--payload" && i + 1 < argc) {
      payload = argv[++i];
    }
  }

  if (mode == "fail") {
    std::cerr << "fake loader failure" << std::endl;
    return 2;
  }
  if (mode == "timeout") {
    std::this_thread::sleep_for(std::chrono::seconds(30));
    return 0;
  }

  std::string text = kValidCatalog;
  if (mode == "invalid") {
    text = kInvalidCatalog;
  } else if (mode == "env") {
    const char* name = std::getenv("KANTOKU_CATALOG_NAME");
    const std::string id = name != nullptr ? name : "missing";
    text = R"({"schema_version":1,"providers":[{"id":")" + id +
           R"(","endpoints":{"openai":"https://env.example/v1"}}]})";
  } else if (mode == "payload") {
    text = read_text(payload);
    if (text.empty()) {
      std::cerr << "fake loader: cannot read payload" << std::endl;
      return 3;
    }
  }

  if (mode == "stdout" || out.empty()) {
    std::cout << text << std::endl;
    return 0;
  }
  if (!write_text(out, text)) {
    std::cerr << "fake loader: cannot write --out" << std::endl;
    return 3;
  }
  return 0;
}
