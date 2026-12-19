#include "core/plugins/plugin_abi.h"

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

using nlohmann::json;

struct TestPlugin {
  kantoku_host_api host{};
};

char* allocate_response(const json& payload) {
  const std::string text =
      payload.dump(-1, ' ', false,
                   nlohmann::json::error_handler_t::replace);
  char* out = new char[text.size() + 1];
  std::memcpy(out, text.c_str(), text.size() + 1);
  return out;
}

bool host_call_json(const TestPlugin& plugin, const std::string& method,
                    const json& params, json* result) {
  if (plugin.host.call == nullptr || plugin.host.free_string == nullptr ||
      result == nullptr) {
    return false;
  }
  const std::string params_text =
      params.dump(-1, ' ', false,
                  nlohmann::json::error_handler_t::replace);
  char* response_text = nullptr;
  const int32_t rc = plugin.host.call(
      plugin.host.host_ctx, method.c_str(), params_text.c_str(),
      &response_text);
  if (rc != 0 || response_text == nullptr) {
    if (response_text != nullptr) {
      plugin.host.free_string(plugin.host.host_ctx, response_text);
    }
    return false;
  }
  json parsed = json::parse(response_text, nullptr, false);
  plugin.host.free_string(plugin.host.host_ctx, response_text);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return false;
  }
  *result = parsed;
  return true;
}

}  // namespace

extern "C" KANTOKU_PLUGIN_EXPORT uint32_t kantoku_plugin_abi_version(void) {
  return KANTOKU_PLUGIN_ABI_VERSION;
}

extern "C" KANTOKU_PLUGIN_EXPORT void* kantoku_plugin_create(
    const kantoku_host_api* host) {
  if (host == nullptr || host->abi_version != KANTOKU_PLUGIN_ABI_VERSION ||
      host->call == nullptr || host->free_string == nullptr) {
    return nullptr;
  }
  try {
    auto* plugin = new TestPlugin();
    plugin->host = *host;
    return plugin;
  } catch (...) {
    return nullptr;
  }
}

extern "C" KANTOKU_PLUGIN_EXPORT void kantoku_plugin_destroy(void* instance) {
  delete static_cast<TestPlugin*>(instance);
}

extern "C" KANTOKU_PLUGIN_EXPORT int32_t kantoku_plugin_invoke(
    void* instance, const char* tool_name, const char* arguments_json,
    const char* context_json, char** response_json) {
  if (response_json == nullptr) {
    return -1;
  }
  *response_json = nullptr;
  const auto respond = [&](const json& payload) -> int32_t {
    *response_json = allocate_response(payload);
    return 0;
  };
  if (instance == nullptr) {
    return -1;
  }
  try {
    auto* plugin = static_cast<TestPlugin*>(instance);
    const json arguments =
        json::parse(arguments_json != nullptr ? arguments_json : "null",
                    nullptr, false);
    const json context =
        json::parse(context_json != nullptr ? context_json : "null", nullptr,
                    false);
    if (!arguments.is_object()) {
      return respond({{"ok", false},
                      {"error", "arguments must be an object"},
                      {"errorClass", "invalid_arguments"}});
    }
    if (arguments.value("crash", false)) {
      return 1;
    }
    if (arguments.value("invalid_json", false)) {
      *response_json = nullptr;
      const char* raw = "not json";
      *response_json = new char[std::strlen(raw) + 1];
      std::memcpy(*response_json, raw, std::strlen(raw) + 1);
      return 0;
    }
    if (arguments.value("fail", false)) {
      return respond({{"ok", false},
                      {"error", "boom"},
                      {"errorClass", "io_error"},
                      {"nextActions", {"retry"}}});
    }
    if (arguments.contains("host_config_update") &&
        arguments.at("host_config_update").is_object()) {
      json result;
      const bool ok = host_call_json(
          *plugin, "config.update",
          {{"dataDir", context.value("dataDir", std::string())},
           {"patch", arguments.at("host_config_update")}},
          &result);
      return respond({{"ok", ok},
                      {"content", result.dump()},
                      {"error", ok ? "" : "host config.update failed"},
                      {"errorClass", ok ? "" : "plugin_error"}});
    }
    if (arguments.value("host_config_get", false)) {
      json result;
      const bool ok = host_call_json(
          *plugin, "config.get",
          {{"dataDir", context.value("dataDir", std::string())}}, &result);
      return respond({{"ok", ok},
                      {"content", result.dump()},
                      {"error", ok ? "" : "host config.get failed"},
                      {"errorClass", ok ? "" : "plugin_error"}});
    }
    if (arguments.contains("host_canonicalize") &&
        arguments.at("host_canonicalize").is_string()) {
      json result;
      const bool ok = host_call_json(
          *plugin, "path.canonicalize",
          {{"path", arguments.at("host_canonicalize")}}, &result);
      return respond({{"ok", ok},
                      {"content", result.dump()},
                      {"error", ok ? "" : "host path.canonicalize failed"},
                      {"errorClass", ok ? "" : "plugin_error"}});
    }
    return respond(
        {{"ok", true},
         {"content", arguments.dump() + "|" +
                         context.value("sessionId", std::string()) + "|" +
                         context.value("workspace", std::string())}});
  } catch (const std::exception& exception) {
    return respond({{"ok", false},
                    {"error", exception.what()},
                    {"errorClass", "plugin_error"}});
  } catch (...) {
    return -1;
  }
}

extern "C" KANTOKU_PLUGIN_EXPORT void kantoku_plugin_free_string(char* text) {
  delete[] text;
}
