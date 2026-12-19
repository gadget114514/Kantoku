#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KANTOKU_PLUGIN_ABI_VERSION 1u

#ifdef _WIN32
#define KANTOKU_PLUGIN_EXPORT __declspec(dllexport)
#else
#define KANTOKU_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

// Host service callback used by DLL plugins.
//
// Calls a host service named `method` with JSON `params_json`. On success,
// returns 0 and stores a newly allocated JSON result string in *response_json
// (freed with host->free_string(host->host_ctx, *response_json)).
// Returns <0 on internal error.
//
// Supported methods:
//   "http.send"
//     params: {method, url, headers: [[name, value], ...], bodyBase64,
//              timeoutMs}
//     result: {ok, status, bodyBase64, error}
//   "config.get"
//     params: {}
//     result: {ok, document}
//   "config.update"
//     params: {patch}
//     result: {ok, error?}
//   "path.canonicalize"
//     params: {path}
//     result: {ok, path, error?}
typedef int32_t (*kantoku_host_call_fn)(void* host_ctx, const char* method,
                                         const char* params_json,
                                         char** response_json);
typedef void (*kantoku_host_free_string_fn)(void* host_ctx, char* text);

typedef struct kantoku_host_api {
  uint32_t abi_version;
  void* host_ctx;
  kantoku_host_call_fn call;
  kantoku_host_free_string_fn free_string;
} kantoku_host_api;

// A .dll/.so/.dylib tool plugin must export the following C symbols:
//
//   uint32_t kantoku_plugin_abi_version(void);
//       Must return KANTOKU_PLUGIN_ABI_VERSION.
//
//   void* kantoku_plugin_create(const kantoku_host_api* host);
//       Creates one plugin instance and copies the host API. Returns null on
//       failure.
//
//   void kantoku_plugin_destroy(void* instance);
//       Releases the instance created by kantoku_plugin_create.
//
//   int32_t kantoku_plugin_invoke(void* instance, const char* tool_name,
//                                 const char* arguments_json,
//                                 const char* context_json,
//                                 char** response_json);
//       Invokes one tool declared in the plugin manifest. Must return 0 and
//       store a newly allocated JSON response string in *response_json on
//       success (freed with kantoku_plugin_free_string). Return non-zero on
//       fatal invocation failure.
//
//   void kantoku_plugin_free_string(char* text);
//       Frees a string allocated by the plugin (response_json).

typedef uint32_t (*kantoku_plugin_abi_version_fn)(void);
typedef void* (*kantoku_plugin_create_fn)(const kantoku_host_api* host);
typedef void (*kantoku_plugin_destroy_fn)(void* instance);
typedef int32_t (*kantoku_plugin_invoke_fn)(void* instance,
                                             const char* tool_name,
                                             const char* arguments_json,
                                             const char* context_json,
                                             char** response_json);
typedef void (*kantoku_plugin_free_string_fn)(char* text);

#ifdef __cplusplus
}
#endif
