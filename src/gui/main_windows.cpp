// Windows entry point for kantoku.exe (design 7.1 / 9.2).
//
// The cross-platform WebKit shell used by `kantoku-gui` lives in main.cpp;
// this file is Windows-only and hosts the WebView2 window, the in-process
// JSON-RPC bridge and the embedded three-pane frontend.

#include <windows.h>

#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/agent/agent_config.h"
#include "core/agent/compactor.h"
#include "core/fs/file_browser.h"
#include "core/harness/harness_registry.h"
#include "core/llm/model_catalog.h"
#include "core/llm/provider.h"
#include "core/mcp/mcp_config.h"
#include "core/mcp/mcp_manager.h"
#include "core/mcp/mcp_tools.h"
#include "core/plugins/plugin_host.h"
#include "core/recall/recall.h"
#include "core/rpc/rpc_agent.h"
#include "core/rpc/rpc_dispatcher.h"
#include "core/secrets/key_store.h"
#include "core/secrets/provider_keys.h"
#include "core/tools/builtin_tools.h"
#include "core/tools/recall_tool.h"
#include "core/tools/session_tools.h"
#include "core/tools/tool_registry.h"
#include "gui/native_bridge.h"
#include "gui/pty_host.h"
#include "gui/webview_host_win.h"
#include "platform/platform.h"

namespace {

constexpr wchar_t kWindowClass[] = L"KantokuMainWindow";
constexpr UINT kBridgeOutputMessage = WM_APP + 1;
constexpr UINT kSmokePassMessage = WM_APP + 2;
constexpr UINT kSwitchWorkspaceMessage = WM_APP + 3;
constexpr UINT_PTR kSmokeTimerId = 1;

struct WorkspaceSwitchRequest {
  std::filesystem::path path;
  bool create = false;
};

// GUI-only JSON-RPC methods handled by the native host before the message
// reaches the core dispatcher (which knows nothing about windows or dialogs):
//   gui.workspace.open  - reopen a known workspace path, or folder picker +
//                         in-place runtime swap
//   gui.folder.pick     - folder picker returning the chosen path
//   gui.config.get      - read provider settings (without returning secrets)
//   gui.config.save     - persist provider settings + store raw keys in the key store
//   gui.context.prune   - append a context_edit entry (non-destructive prune)
//   gui.session.label   - append a label entry to a session
std::mutex g_gui_log_mutex;
std::mutex g_gui_state_mutex;

bool path_is_within_root(const std::filesystem::path& root,
                         const std::filesystem::path& candidate) {
  if (root.empty()) {
    return false;
  }
  const std::string root_str =
      kantoku::platform::path_to_utf8(
          kantoku::platform::canonicalize_for_security(root));
  const std::string cand_str =
      kantoku::platform::path_to_utf8(
          kantoku::platform::canonicalize_for_security(candidate));
  if (root_str.empty()) {
    return false;
  }
  auto lower = [](std::string s) {
    for (char& c : s) {
      if (c == '\\') c = '/';
      else c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
  };
  const std::string r = lower(root_str);
  const std::string c = lower(cand_str);
  if (c == r) {
    return true;
  }
  std::string prefix = r;
  if (prefix.back() != '/') {
    prefix.push_back('/');
  }
  return c.rfind(prefix, 0) == 0;
}

// The GUI log is rotated once it passes this size, so the recall index (which
// reads every file under logs/) stays bounded. Archives keep their timestamp
// in the name and the newest kGuiLogKeepArchives are kept.
constexpr std::uintmax_t kGuiLogMaxBytes = 10ULL * 1024 * 1024;
constexpr std::size_t kGuiLogKeepArchives = 3;
constexpr std::string_view kGuiLogArchivePrefix = "kantoku-gui-";

void rotate_gui_log(const std::filesystem::path& log_dir) {
  namespace fs = std::filesystem;
  const fs::path current = log_dir / "kantoku-gui.log";
  std::error_code err;
  const std::uintmax_t size = fs::file_size(current, err);
  if (err || size < kGuiLogMaxBytes) {
    return;
  }
  const std::time_t tt = std::chrono::system_clock::to_time_t(
      std::chrono::system_clock::now());
  std::tm utc{};
  gmtime_s(&utc, &tt);
  char stamp[32]{};
  std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &utc);
  fs::path archive =
      log_dir / (std::string(kGuiLogArchivePrefix) + stamp + ".log");
  for (int n = 1; fs::exists(archive, err); ++n) {
    archive = log_dir / (std::string(kGuiLogArchivePrefix) + stamp + "-" +
                         std::to_string(n) + ".log");
  }
  fs::rename(current, archive, err);
  if (err) {
    return;
  }
  std::vector<fs::path> archives;
  for (const auto& entry : fs::directory_iterator(log_dir, err)) {
    const std::string name =
        kantoku::platform::path_to_utf8(entry.path().filename());
    if (name.rfind(kGuiLogArchivePrefix, 0) == 0 &&
        entry.path().extension() == ".log") {
      archives.push_back(entry.path());
    }
  }
  // Names carry a UTC timestamp, so lexical order is age order.
  std::sort(archives.begin(), archives.end());
  while (archives.size() > kGuiLogKeepArchives) {
    fs::remove(archives.front(), err);
    archives.erase(archives.begin());
  }
}

void gui_log(const std::filesystem::path& data_dir, std::string_view tag,
             std::string_view text) {
  if (data_dir.empty()) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_gui_log_mutex);
  const std::filesystem::path log_dir = data_dir / "logs";
  std::error_code err;
  std::filesystem::create_directories(log_dir, err);
  rotate_gui_log(log_dir);
  std::ofstream out(log_dir / "kantoku-gui.log",
                    std::ios::binary | std::ios::app);
  if (!out) {
    return;
  }
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm utc{};
  gmtime_s(&utc, &tt);
  char stamp[32]{};
  std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%S", &utc);
  // Milliseconds keep fast steps (workspace switch, RPC round trips) apart.
  const auto millis =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          now.time_since_epoch())
          .count() %
      1000;
  out << stamp << '.' << std::setw(3) << std::setfill('0') << millis << "Z ["
      << tag << "] " << text << "\n";
}

std::string dump_json_safe(const nlohmann::json& value) {
  return value.dump(-1, ' ', false,
                    nlohmann::json::error_handler_t::replace);
}

bool should_log_rpc_message(std::string_view text) {
  return text.find("\"agent.") != std::string_view::npos ||
         text.find("\"session.") != std::string_view::npos ||
         text.find("\"gui.") != std::string_view::npos ||
         text.find("\"error\"") != std::string_view::npos ||
         text.find("\"server.") != std::string_view::npos;
}

// RPC payloads can be megabytes (session.read pages, tool output). The log
// only needs enough to identify the message, so keep the first
// kGuiLogPayloadMaxChars code points and note how much was dropped.
constexpr std::size_t kGuiLogPayloadMaxChars = 512;

std::string clip_gui_log_payload(std::string_view text) {
  std::size_t chars = 0;
  std::size_t cut = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    const auto byte = static_cast<unsigned char>(text[i]);
    if ((byte & 0xC0) == 0x80) {
      continue;  // continuation byte of the current code point
    }
    if (chars == kGuiLogPayloadMaxChars) {
      cut = i;
      break;
    }
    ++chars;
  }
  if (cut == 0) {
    return std::string(text);
  }
  std::string out(text.substr(0, cut));
  out += "...(truncated, total ";
  out += std::to_string(text.size());
  out += " bytes)";
  return out;
}

std::string redact_gui_log_payload(std::string_view text) {
  if (text.find("apiKeyInput") == std::string_view::npos) {
    return std::string(text);
  }
  nlohmann::json doc = nlohmann::json::parse(text, nullptr, false);
  if (doc.is_object() && doc.contains("params") &&
      doc["params"].is_object() && doc["params"].contains("apiKeyInput")) {
    doc["params"]["apiKeyInput"] = "[REDACTED]";
    return doc.dump();
  }
  return std::string(text);
}

std::string provider_kind_label(const kantoku::agent::AgentConfig& cfg) {
  if (cfg.provider.provider.kind == kantoku::llm::ProviderKind::Anthropic) {
    return "anthropic";
  }
  const std::string& spec = cfg.provider.provider.api_key_spec;
  if (cfg.provider.provider.base_url.find("zen/go") != std::string::npos ||
      spec == "opencode:opencode-go" || spec == "key:opencode-go") {
    return "opencode-go";
  }
  if (cfg.provider.provider.base_url.find("opencode.ai") !=
          std::string::npos ||
      spec.rfind("opencode", 0) == 0 || spec == "key:opencode") {
    return "opencode";
  }
  return "openai";
}

void configure_open_dialog(IFileOpenDialog* dialog, DWORD extra_flags,
                           const wchar_t* title,
                           const std::filesystem::path& initial_dir) {
  DWORD options = 0;
  dialog->GetOptions(&options);
  dialog->SetOptions(options | extra_flags | FOS_FORCEFILESYSTEM |
                     FOS_PATHMUSTEXIST);
  if (title != nullptr) {
    dialog->SetTitle(title);
  }
  std::error_code dir_error;
  if (!initial_dir.empty() &&
      std::filesystem::exists(initial_dir, dir_error)) {
    IShellItem* folder_item = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(initial_dir.c_str(), nullptr,
                                               IID_PPV_ARGS(&folder_item))) &&
        folder_item != nullptr) {
      dialog->SetFolder(folder_item);
      folder_item->Release();
    }
  }
}

std::filesystem::path pick_folder_dialog(
    HWND hwnd, const wchar_t* title,
    const std::filesystem::path& initial_dir = {}) {
  std::filesystem::path chosen;
  IFileOpenDialog* dialog = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))) &&
      dialog != nullptr) {
    configure_open_dialog(dialog, FOS_PICKFOLDERS, title, initial_dir);
    if (SUCCEEDED(dialog->Show(hwnd))) {
      IShellItem* item = nullptr;
      if (SUCCEEDED(dialog->GetResult(&item)) && item != nullptr) {
        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
          chosen = path;
          CoTaskMemFree(path);
        }
        item->Release();
      }
    }
    dialog->Release();
  }
  return chosen;
}

std::vector<std::filesystem::path> pick_files_dialog(
    HWND hwnd, const wchar_t* title,
    const std::filesystem::path& initial_dir = {}, bool multiple = true) {
  std::vector<std::filesystem::path> chosen;
  IFileOpenDialog* dialog = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))) &&
      dialog != nullptr) {
    DWORD flags = FOS_FILEMUSTEXIST;
    if (multiple) {
      flags |= FOS_ALLOWMULTISELECT;
    }
    configure_open_dialog(dialog, flags, title, initial_dir);
    if (SUCCEEDED(dialog->Show(hwnd))) {
      IShellItemArray* items = nullptr;
      if (SUCCEEDED(dialog->GetResults(&items)) && items != nullptr) {
        DWORD count = 0;
        items->GetCount(&count);
        for (DWORD i = 0; i < count; ++i) {
          IShellItem* item = nullptr;
          if (SUCCEEDED(items->GetItemAt(i, &item)) && item != nullptr) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
              chosen.emplace_back(path);
              CoTaskMemFree(path);
            }
            item->Release();
          }
        }
        items->Release();
      }
    }
    dialog->Release();
  }
  return chosen;
}

std::optional<std::string> handle_gui_async_message(
    const std::string& message, kantoku::rpc::RpcDispatcher& dispatcher) {
  nlohmann::json request = nlohmann::json::parse(message, nullptr, false);
  if (request.is_discarded() || !request.is_object()) {
    return std::nullopt;
  }
  const std::string method = request.value("method", "");
  if (method != "gui.dir.list" && method != "gui.config.get" &&
      method != "gui.config.save" && method != "gui.state.get" &&
      method != "gui.state.save" && method != "gui.claude_md.read" &&
      method != "gui.models.list" && method != "gui.context.prune" &&
      method != "gui.session.label" && method != "gui.md.list" &&
      method != "gui.md.read" && method != "gui.locale.get") {
    return std::nullopt;
  }

  const nlohmann::json id =
      request.contains("id") ? request["id"] : nlohmann::json(nullptr);
  const nlohmann::json params =
      request.contains("params") && request["params"].is_object()
          ? request["params"]
          : nlohmann::json::object();

  auto post_json = [](const nlohmann::json& value) -> std::optional<std::string> {
    return value.dump();
  };
  struct HostShim {
    std::optional<std::string>* out = nullptr;
    void post_message(std::string text) { *out = std::move(text); }
  };
  std::optional<std::string> reply;
  HostShim host{&reply};
  (void)post_json;

  if (method == "gui.context.prune" || method == "gui.session.label") {
    nlohmann::json response = {{"jsonrpc", "2.0"}, {"id", id}};
    const auto reply_error = [&](int code, const std::string& text) {
      response["error"] = {{"code", code}, {"message", text}};
      host.post_message(dump_json_safe(response));
    };
    const std::string session_id = params.value("sessionId", "");
    const std::string target_id =
        params.value("targetId", params.value("entryId", ""));
    if (session_id.empty() || target_id.empty()) {
      reply_error(-32602, "sessionId and targetId are required");
      return reply;
    }
    const auto known = dispatcher.sessions().session(session_id);
    if (!known.has_value() || known->path().empty()) {
      reply_error(-32001, "session not found: " + session_id);
      return reply;
    }
    // Re-read the file instead of using the SessionManager copy: earlier
    // GUI-side edits are only on disk, and appending to a stale copy would
    // drop them.
    auto session = kantoku::session::Session::load(known->path());
    if (!session.has_value()) {
      reply_error(-32000, "failed to load session: " + session_id);
      return reply;
    }
    std::string entry_id;
    if (method == "gui.context.prune") {
      const bool exclude = params.value("exclude", true);
      const nlohmann::json replacement =
          params.contains("replacement") ? params["replacement"]
                                         : nlohmann::json();
      entry_id = session->append_context_edit(target_id, replacement, exclude);
    } else {
      const std::string note = params.value("note", "");
      if (note.empty()) {
        reply_error(-32602, "note is required");
        return reply;
      }
      entry_id = session->append_label(target_id, note);
    }
    std::string save_error;
    if (!session->save(&save_error)) {
      reply_error(-32000, save_error.empty() ? "failed to save session"
                                             : save_error);
      return reply;
    }
    response["result"] = {{"ok", true},
                          {"sessionId", session_id},
                          {"targetId", target_id},
                          {"entryId", entry_id}};
    host.post_message(dump_json_safe(response));
    return reply;
  }

  if (method == "gui.locale.get") {
    wchar_t locale_name[LOCALE_NAME_MAX_LENGTH]{};
    GetUserDefaultLocaleName(locale_name, LOCALE_NAME_MAX_LENGTH);
    const LANGID language = GetUserDefaultUILanguage();
    std::string locale = "en";
    switch (PRIMARYLANGID(language)) {
      case LANG_JAPANESE:
        locale = "ja";
        break;
      case LANG_SPANISH:
        locale = "es";
        break;
      default:
        break;
    }
    nlohmann::json response = {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result",
         {{"ok", true},
          {"locale", locale},
          {"language", kantoku::platform::path_to_utf8(locale_name)}}}};
    host.post_message(dump_json_safe(response));
    return reply;
  }

  if (method == "gui.config.get") {
    std::lock_guard<std::mutex> guard(g_gui_state_mutex);
    const auto loaded =
        kantoku::agent::load_agent_config(dispatcher.data_dir());
    const auto& cfg = loaded.config;
    const auto resolved = kantoku::secrets::resolve_secret_spec(
        cfg.provider.provider.api_key_spec);
    nlohmann::json response = {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result",
         {{"ok", loaded.ok},
          {"providerKind", provider_kind_label(cfg)},
          {"baseUrl", cfg.provider.provider.base_url},
          {"model", cfg.provider.model},
          {"apiKeySpec", cfg.provider.provider.api_key_spec},
          {"autoTitle", cfg.auto_title},
          {"comfyuiEnabled", cfg.comfyui_enabled},
          {"contextWindow", cfg.compaction.context_window},
          {"apiKeyResolved", resolved.has_value() && !resolved->empty()}}}};
    host.post_message(dump_json_safe(response));
    return reply;
  }

  if (method == "gui.config.save") {
    std::lock_guard<std::mutex> guard(g_gui_state_mutex);
    nlohmann::json response = {{"jsonrpc", "2.0"}, {"id", id}};
    const auto reply_error = [&](int code, const std::string& text) {
      response["error"] = {{"code", code}, {"message", text}};
      host.post_message(dump_json_safe(response));
    };
    const std::string kind = params.value("providerKind", "opencode");
    const std::string base_url = params.value("baseUrl", "");
    const std::string model = params.value("model", "");
    const std::string raw_key = params.value("apiKeyInput", "");

    const std::filesystem::path cfg_path =
        dispatcher.data_dir() / "config.json";
    {
      std::lock_guard<std::mutex> cfg_guard(
          kantoku::platform::config_file_mutex());
      nlohmann::json doc = nlohmann::json::object();
      std::error_code io_err;
      if (std::filesystem::exists(cfg_path, io_err)) {
        std::ifstream in(cfg_path, std::ios::binary);
        if (in) {
          auto parsed = nlohmann::json::parse(in, nullptr, false);
          if (parsed.is_object()) {
            doc = std::move(parsed);
          }
        }
      }

      nlohmann::json provider_node =
          doc.contains("provider") && doc["provider"].is_object()
              ? doc["provider"]
              : nlohmann::json::object();
      provider_node["kind"] = kind;
      if (!base_url.empty()) {
        provider_node["baseUrl"] = base_url;
      } else {
        provider_node.erase("baseUrl");
      }
      if (!model.empty()) {
        provider_node["model"] = model;
        doc["model"] = model;
      }
      if (!raw_key.empty()) {
        kantoku::secrets::KeyStore key_store;
        kantoku::secrets::ProviderSecrets provider_secrets(key_store);
        const kantoku::secrets::ProviderKeySave saved =
            provider_secrets.save_key(kind, raw_key);
        if (!saved.ok) {
          reply_error(-32000,
                      saved.error.empty() ? "failed to store API key"
                                          : saved.error);
          return reply;
        }
        if (!saved.api_key_spec.empty()) {
          provider_node["apiKeySpec"] = saved.api_key_spec;
        }
      }
      doc["provider"] = std::move(provider_node);
      if (params.contains("autoTitle") && params["autoTitle"].is_boolean()) {
        doc["autoTitle"] = params["autoTitle"].get<bool>();
      }
      if (params.contains("comfyuiEnabled") &&
          params["comfyuiEnabled"].is_boolean()) {
        const bool enabled = params["comfyuiEnabled"].get<bool>();
        doc["comfyuiEnabled"] = enabled;
        nlohmann::json plugins_node =
            doc.contains("plugins") && doc["plugins"].is_object()
                ? doc["plugins"]
                : nlohmann::json::object();
        if (!plugins_node.contains("comfyui") ||
            !plugins_node["comfyui"].is_object()) {
          plugins_node["comfyui"] = nlohmann::json::object();
        }
        plugins_node["comfyui"]["enabled"] = enabled;
        doc["plugins"] = std::move(plugins_node);
      }
      if (params.contains("contextWindow") &&
          params["contextWindow"].is_number()) {
        const double requested = params["contextWindow"].get<double>();
        if (requested > 0.0) {
          const std::int64_t clamped = std::clamp<std::int64_t>(
              static_cast<std::int64_t>(requested), 1024, 10000000);
          nlohmann::json compaction =
              doc.contains("compaction") && doc["compaction"].is_object()
                  ? doc["compaction"]
                  : nlohmann::json::object();
          compaction["contextWindow"] = clamped;
          doc["compaction"] = std::move(compaction);
        }
      }

      std::string write_err;
      if (!kantoku::platform::write_file_atomic(cfg_path, doc.dump(2) + "\n",
                                                &write_err)) {
        reply_error(-32000, write_err.empty() ? "failed to write config.json"
                                              : write_err);
        return reply;
      }
    }

    const auto reloaded =
        kantoku::agent::load_agent_config(dispatcher.data_dir());
    if (!reloaded.ok) {
      reply_error(-32000, reloaded.error);
      return reply;
    }
    if (auto* agent = dynamic_cast<kantoku::rpc::SessionAgentService*>(
            dispatcher.agent_service())) {
      std::string update_err;
      if (!agent->update_config(reloaded.config, &update_err)) {
        reply_error(-32000, update_err.empty() ? "failed to apply provider"
                                               : update_err);
        return reply;
      }
    }
    dispatcher.set_default_model(reloaded.config.provider.model);
    const auto resolved = kantoku::secrets::resolve_secret_spec(
        reloaded.config.provider.provider.api_key_spec);
    response["result"] = {
        {"ok", true},
        {"providerKind", provider_kind_label(reloaded.config)},
        {"baseUrl", reloaded.config.provider.provider.base_url},
        {"model", reloaded.config.provider.model},
        {"apiKeySpec", reloaded.config.provider.provider.api_key_spec},
        {"autoTitle", reloaded.config.auto_title},
        {"comfyuiEnabled", reloaded.config.comfyui_enabled},
        {"contextWindow", reloaded.config.compaction.context_window},
        {"apiKeyResolved", resolved.has_value() && !resolved->empty()}};
    host.post_message(dump_json_safe(response));
    return reply;
  }

  if (method == "gui.state.get") {
    std::lock_guard<std::mutex> guard(g_gui_state_mutex);
    const std::filesystem::path state_path =
        dispatcher.data_dir() / "gui-state.json";
    nlohmann::json doc = {{"lastActiveSessions", nlohmann::json::object()},
                          {"sessions", nlohmann::json::object()},
                          {"inputHistory", nlohmann::json::array()},
                          {"sessionInputHistory", nlohmann::json::object()},
                          {"autoContext", nlohmann::json::object()},
                          {"globalPermissions", nlohmann::json::object()},
                          {"projectSettings", nlohmann::json::object()}};
    std::error_code io_err;
    if (std::filesystem::exists(state_path, io_err)) {
      std::ifstream in(state_path, std::ios::binary);
      if (in) {
        auto parsed = nlohmann::json::parse(in, nullptr, false);
        if (parsed.is_object()) {
          if (parsed.contains("lastActiveSessions") &&
              parsed["lastActiveSessions"].is_object()) {
            doc["lastActiveSessions"] = parsed["lastActiveSessions"];
          }
          if (parsed.contains("sessions") && parsed["sessions"].is_object()) {
            doc["sessions"] = parsed["sessions"];
          }
          if (parsed.contains("inputHistory") &&
              parsed["inputHistory"].is_array()) {
            doc["inputHistory"] = parsed["inputHistory"];
          }
          if (parsed.contains("sessionInputHistory") &&
              parsed["sessionInputHistory"].is_object()) {
            doc["sessionInputHistory"] = parsed["sessionInputHistory"];
          }
          if (parsed.contains("autoContext") &&
              parsed["autoContext"].is_object()) {
            doc["autoContext"] = parsed["autoContext"];
          }
          if (parsed.contains("globalPermissions") &&
              parsed["globalPermissions"].is_object()) {
            doc["globalPermissions"] = parsed["globalPermissions"];
          }
          if (parsed.contains("projectSettings") &&
              parsed["projectSettings"].is_object()) {
            doc["projectSettings"] = parsed["projectSettings"];
          }
        }
      }
    }
    nlohmann::json response = {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result",
         {{"ok", true},
          {"path", kantoku::platform::path_to_utf8(state_path)},
          {"state", std::move(doc)}}}};
    host.post_message(dump_json_safe(response));
    return reply;
  }

  if (method == "gui.state.save") {
    std::lock_guard<std::mutex> guard(g_gui_state_mutex);
    nlohmann::json response = {{"jsonrpc", "2.0"}, {"id", id}};
    const std::filesystem::path state_path =
        dispatcher.data_dir() / "gui-state.json";
    nlohmann::json doc = {{"lastActiveSessions", nlohmann::json::object()},
                          {"sessions", nlohmann::json::object()},
                          {"inputHistory", nlohmann::json::array()},
                          {"sessionInputHistory", nlohmann::json::object()},
                          {"autoContext", nlohmann::json::object()},
                          {"globalPermissions", nlohmann::json::object()},
                          {"projectSettings", nlohmann::json::object()}};
    if (params.contains("lastActiveSessions") &&
        params["lastActiveSessions"].is_object()) {
      doc["lastActiveSessions"] = params["lastActiveSessions"];
    }
    if (params.contains("sessions") && params["sessions"].is_object()) {
      doc["sessions"] = params["sessions"];
    }
    if (params.contains("inputHistory") && params["inputHistory"].is_array()) {
      doc["inputHistory"] = params["inputHistory"];
    }
    if (params.contains("sessionInputHistory") &&
        params["sessionInputHistory"].is_object()) {
      doc["sessionInputHistory"] = params["sessionInputHistory"];
    }
    if (params.contains("autoContext") && params["autoContext"].is_object()) {
      doc["autoContext"] = params["autoContext"];
    }
    if (params.contains("globalPermissions") &&
        params["globalPermissions"].is_object()) {
      doc["globalPermissions"] = params["globalPermissions"];
    }
    if (params.contains("projectSettings") &&
        params["projectSettings"].is_object()) {
      doc["projectSettings"] = params["projectSettings"];
    }
    std::string write_err;
    if (!kantoku::platform::write_file_atomic(state_path, doc.dump(2) + "\n",
                                              &write_err)) {
      response["error"] = {{"code", -32000},
                           {"message", write_err.empty()
                                           ? "failed to write gui-state.json"
                                           : write_err}};
      host.post_message(dump_json_safe(response));
      return reply;
    }
    response["result"] = {{"ok", true},
                          {"path", kantoku::platform::path_to_utf8(state_path)}};
    host.post_message(dump_json_safe(response));
    return reply;
  }

  if (method == "gui.dir.list") {
    std::filesystem::path target =
        params.contains("path") && params["path"].is_string() &&
                !params["path"].get<std::string>().empty()
            ? kantoku::platform::path_from_utf8(params["path"].get<std::string>())
            : dispatcher.data_dir().parent_path();
    std::error_code ec;
    target = kantoku::platform::canonicalize_for_security(target);
    if (kantoku::platform::path_is_in_private_dir(target)) {
      nlohmann::json denied = {
          {"jsonrpc", "2.0"},
          {"id", id},
          {"result",
           {{"ok", false},
            {"error", "path is in the private secrets folder"},
            {"dirs", nlohmann::json::array()}}}};
      host.post_message(dump_json_safe(denied));
      return reply;
    }
    nlohmann::json dirs = nlohmann::json::array();
    if (std::filesystem::is_directory(target, ec)) {
      std::vector<std::pair<std::string, std::filesystem::path>> found;
      for (const auto& entry : std::filesystem::directory_iterator(
               target,
               std::filesystem::directory_options::skip_permission_denied,
               ec)) {
        if (ec) break;
        std::error_code item_ec;
        if (!entry.is_directory(item_ec)) continue;
        if (kantoku::platform::path_is_in_private_dir(entry.path())) continue;
        std::string name =
            kantoku::platform::path_to_utf8(entry.path().filename());
        if (name.empty()) continue;
        found.emplace_back(std::move(name), entry.path());
        if (found.size() >= 200) break;
      }
      std::sort(found.begin(), found.end(),
                [](const auto& a, const auto& b) { return a.first < b.first; });
      for (const auto& [name, dir_path] : found) {
        bool has_children = false;
        std::error_code child_ec;
        for (const auto& sub : std::filesystem::directory_iterator(
                 dir_path,
                 std::filesystem::directory_options::skip_permission_denied,
                 child_ec)) {
          if (child_ec) break;
          std::error_code sub_ec;
          if (sub.is_directory(sub_ec) &&
              !kantoku::platform::path_is_in_private_dir(sub.path())) {
            has_children = true;
            break;
          }
        }
        dirs.push_back(
            {{"name", name},
             {"path", kantoku::platform::path_to_utf8(dir_path)},
             {"hasChildren", has_children}});
      }
    }
    nlohmann::json response = {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result",
         {{"ok", true},
          {"path", kantoku::platform::path_to_utf8(target)},
          {"dirs", std::move(dirs)}}}};
    host.post_message(dump_json_safe(response));
    return reply;
  }

  if (method == "gui.md.list") {
    std::filesystem::path root = dispatcher.workspace();
    if (root.empty()) {
      root = dispatcher.data_dir().parent_path();
    }
    std::error_code ec;
    root = kantoku::platform::canonicalize_for_security(root);
    nlohmann::json response = {{"jsonrpc", "2.0"}, {"id", id}};
    if (root.empty() || kantoku::platform::path_is_in_private_dir(root)) {
      response["result"] = {{"ok", false},
                            {"error", "workspace path is unavailable"},
                            {"files", nlohmann::json::array()}};
      host.post_message(dump_json_safe(response));
      return reply;
    }

    const auto lower = [](std::string value) {
      for (char& c : value) {
        c = static_cast<char>(
            std::tolower(static_cast<unsigned char>(c)));
      }
      return value;
    };
    const auto skip_dir = [&](const std::string& raw) {
      const std::string name = lower(raw);
      if (name == "build" || name.rfind("build-", 0) == 0) return true;
      return name == ".git" || name == ".kantoku" || name == ".tools" ||
             name == ".hancho" || name == ".vs" || name == ".cache" ||
             name == ".venv" || name == "venv" || name == "__pycache__" ||
             name == "node_modules" || name == "dist" || name == "webview2" ||
             name == "_deps" || name == "out" || name == "bin" ||
             name == "obj" || name == "target" || name == "coverage";
    };

    std::vector<nlohmann::json> files;
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    while (!ec && it != end && files.size() < 500) {
      const std::filesystem::path& path = it->path();
      std::error_code item_ec;
      if (it->is_directory(item_ec)) {
        if (skip_dir(kantoku::platform::path_to_utf8(path.filename()))) {
          it.disable_recursion_pending();
        }
      } else if (it->is_regular_file(item_ec)) {
        const std::string ext = lower(path.extension().string());
        if (ext == ".md" || ext == ".markdown") {
          const auto rel = std::filesystem::relative(path, root, item_ec);
          if (!item_ec) {
            nlohmann::json item = {
                {"path", kantoku::platform::path_to_utf8(rel)},
                {"fullPath", kantoku::platform::path_to_utf8(path)},
                {"name", kantoku::platform::path_to_utf8(path.filename())},
                {"modifiedAt", kantoku::fs::modified_time_iso8601(path)}};
            const auto size = std::filesystem::file_size(path, item_ec);
            if (!item_ec) {
              item["size"] = static_cast<std::uintmax_t>(size);
            }
            files.push_back(std::move(item));
          }
        }
      }
      it.increment(ec);
      if (ec) {
        ec.clear();
        break;
      }
    }
    std::sort(files.begin(), files.end(),
              [](const nlohmann::json& left, const nlohmann::json& right) {
                return left.value("path", std::string()) <
                       right.value("path", std::string());
              });
    const bool truncated = files.size() >= 500;
    response["result"] = {
        {"ok", true},
        {"root", kantoku::platform::path_to_utf8(root)},
        {"files", std::move(files)},
        {"truncated", truncated}};    host.post_message(dump_json_safe(response));
    return reply;
  }

  if (method == "gui.md.read") {
    std::filesystem::path root = dispatcher.workspace();
    if (root.empty()) {
      root = dispatcher.data_dir().parent_path();
    }
    std::error_code ec;
    root = kantoku::platform::canonicalize_for_security(root);
    nlohmann::json response = {{"jsonrpc", "2.0"}, {"id", id}};
    const std::string requested = params.value("path", "");
    if (requested.empty() || root.empty()) {
      response["result"] = {{"ok", false}, {"error", "path is required"}};
      host.post_message(dump_json_safe(response));
      return reply;
    }
    std::filesystem::path candidate =
        kantoku::platform::path_from_utf8(requested);
    if (candidate.is_relative()) {
      candidate = root / candidate;
    }
    candidate = kantoku::platform::canonicalize_for_security(candidate);
    if (kantoku::platform::path_is_in_private_dir(candidate)) {
      response["result"] = {{"ok", false},
                            {"error", "path is in the private secrets folder"}};
      host.post_message(dump_json_safe(response));
      return reply;
    }
    if (!path_is_within_root(root, candidate)) {
      response["result"] = {{"ok", false},
                            {"error", "path escapes the workspace boundary"}};
      host.post_message(dump_json_safe(response));
      return reply;
    }
    const std::string ext = [](std::string value) {
      for (char& c : value) {
        c = static_cast<char>(
            std::tolower(static_cast<unsigned char>(c)));
      }
      return value;
    }(candidate.extension().string());
    if (ext != ".md" && ext != ".markdown") {
      response["result"] = {{"ok", false},
                            {"error", "only Markdown files can be opened"}};
      host.post_message(dump_json_safe(response));
      return reply;
    }
    if (!std::filesystem::is_regular_file(candidate, ec)) {
      response["result"] = {{"ok", false},
                            {"error", "file not found"},
                            {"path", kantoku::platform::path_to_utf8(candidate)}};
      host.post_message(dump_json_safe(response));
      return reply;
    }
    std::ifstream in(candidate, std::ios::binary);
    if (!in) {
      response["result"] = {{"ok", false},
                            {"error", "failed to open the Markdown file"}};
      host.post_message(dump_json_safe(response));
      return reply;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    std::string content = buffer.str();
    bool truncated = false;
    constexpr std::size_t kMaxBytes = 512 * 1024;
    if (content.size() > kMaxBytes) {
      content = kantoku::platform::truncate_utf8_bytes(content, kMaxBytes);
      content += "\n\n... [truncated]";
      truncated = true;
    }
    const auto rel = std::filesystem::relative(candidate, root, ec);
    response["result"] = {
        {"ok", true},
        {"path", kantoku::platform::path_to_utf8(ec ? candidate : rel)},
        {"name", kantoku::platform::path_to_utf8(candidate.filename())},
        {"content", std::move(content)},
        {"truncated", truncated}};
    host.post_message(dump_json_safe(response));
    return reply;
  }

  if (method == "gui.models.list") {
    auto loaded = kantoku::agent::load_agent_config(dispatcher.data_dir());
    auto cfg = loaded.config;
    const std::string provider =
        params.contains("provider") && params["provider"].is_string()
            ? params["provider"].get<std::string>()
            : std::string();
    if (!provider.empty()) {
      bool resolved_catalog = false;
      if (provider != "opencode" && provider != "opencode-go" &&
          provider != "openai" && provider != "anthropic") {
        const auto resolved = dispatcher.handle(
            {{"jsonrpc", "2.0"},
             {"id", "gui-models-resolve"},
             {"method", "provider.resolve"},
             {"params", {{"providerId", provider}}}});
        if (resolved.has_value() && resolved->contains("result") &&
            resolved->at("result").value("ok", false)) {
          const auto& r = resolved->at("result");
          cfg.provider.provider.kind =
              r.value("kind", std::string("openai")) == "anthropic"
                  ? kantoku::llm::ProviderKind::Anthropic
                  : kantoku::llm::ProviderKind::OpenAi;
          cfg.provider.provider.base_url = r.value("baseUrl", std::string());
          if (r.value("anonymous", false)) {
            cfg.provider.provider.api_key_spec.clear();
          } else if (r.contains("apiKeySpec") && r["apiKeySpec"].is_string()) {
            cfg.provider.provider.api_key_spec =
                r["apiKeySpec"].get<std::string>();
          }
          resolved_catalog = true;
        }
      }
      if (!resolved_catalog) {
        kantoku::agent::apply_provider_override(cfg, provider, false, false,
                                                false);
      }
    }
    if (params.contains("baseUrl") && params["baseUrl"].is_string() &&
        !params["baseUrl"].get<std::string>().empty()) {
      cfg.provider.provider.base_url = params["baseUrl"].get<std::string>();
    }
    if (params.contains("apiKeyInput") && params["apiKeyInput"].is_string() &&
        !params["apiKeyInput"].get<std::string>().empty()) {
      const std::string raw_key_input =
          params["apiKeyInput"].get<std::string>();
      const bool is_spec =
          raw_key_input.rfind("env:", 0) == 0 ||
          raw_key_input.rfind("cred:", 0) == 0 ||
          raw_key_input.rfind("key:", 0) == 0 ||
          raw_key_input == "opencode" ||
          raw_key_input.rfind("opencode:", 0) == 0 ||
          (raw_key_input.size() >= 4 && raw_key_input.rfind("${", 0) == 0 &&
           raw_key_input.back() == '}');
      if (is_spec) {
        cfg.provider.provider.api_key_spec = raw_key_input;
      } else {
        const std::string target_id =
            !provider.empty() ? provider : provider_kind_label(cfg);
        kantoku::secrets::KeyStore key_store;
        kantoku::secrets::ProviderSecrets provider_secrets(key_store);
        const auto saved =
            provider_secrets.save_key(target_id, raw_key_input);
        if (saved.ok && !saved.api_key_spec.empty()) {
          cfg.provider.provider.api_key_spec = saved.api_key_spec;
        }
      }
    }
    auto http = kantoku::platform::make_http_client();
    nlohmann::json response = {{"jsonrpc", "2.0"}, {"id", id}};
    if (!http) {
      response["result"] = {{"ok", false},
                            {"models", nlohmann::json::array()},
                            {"error", "HTTP client unavailable"}};
      host.post_message(dump_json_safe(response));
      return reply;
    }
    const auto listed = kantoku::llm::fetch_models(
        cfg.provider.provider.kind, cfg.provider.provider, *http);
    response["result"] = {{"ok", listed.ok},
                          {"providerKind", provider_kind_label(cfg)},
                          {"model", cfg.provider.model},
                          {"models", listed.models},
                          {"error", listed.error}};
    host.post_message(dump_json_safe(response));
    return reply;
  }

  if (method == "gui.claude_md.read") {
    std::filesystem::path base_dir =
        params.contains("dir") && params["dir"].is_string() &&
                !params["dir"].get<std::string>().empty()
            ? kantoku::platform::path_from_utf8(params["dir"].get<std::string>())
            : dispatcher.data_dir().parent_path();
    base_dir = kantoku::platform::canonicalize_for_security(base_dir);
    const std::filesystem::path claude_path =
        kantoku::platform::canonicalize_for_security(base_dir / "CLAUDE.md");
    if (kantoku::platform::path_is_in_private_dir(base_dir) ||
        kantoku::platform::path_is_in_private_dir(claude_path)) {
      nlohmann::json response = {
          {"jsonrpc", "2.0"},
          {"id", id},
          {"result",
           {{"ok", false},
            {"found", false},
            {"error", "path is in the private secrets folder"}}}};
      host.post_message(dump_json_safe(response));
      return reply;
    }
    const bool in_workspace =
        (path_is_within_root(dispatcher.workspace(), base_dir) &&
         path_is_within_root(dispatcher.workspace(), claude_path)) ||
        (path_is_within_root(dispatcher.data_dir().parent_path(), base_dir) &&
         path_is_within_root(dispatcher.data_dir().parent_path(), claude_path));
    if (!in_workspace) {
      nlohmann::json response = {
          {"jsonrpc", "2.0"},
          {"id", id},
          {"result",
           {{"ok", false},
            {"found", false},
            {"error", "path escapes the workspace boundary"}}}};
      host.post_message(dump_json_safe(response));
      return reply;
    }
    std::error_code io_err;
    bool found = false;
    std::string content;
    if (std::filesystem::is_regular_file(claude_path, io_err)) {
      std::ifstream in(claude_path, std::ios::binary);
      if (in) {
        std::ostringstream buf;
        buf << in.rdbuf();
        content = buf.str();
        if (content.size() > 16384) {
          content = kantoku::platform::truncate_utf8_bytes(content, 16384);
          content += "\n... [truncated]";
        }
        found = true;
      }
    }
    nlohmann::json response = {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result",
         {{"ok", true},
          {"found", found},
          {"path", kantoku::platform::path_to_utf8(claude_path)},
          {"content", std::move(content)}}}};
    host.post_message(dump_json_safe(response));
    return reply;
  }

  return std::nullopt;
}

// All workspace-bound services, rebuilt when the window switches to another
// workspace in place (no process relaunch).
struct GuiRuntime {
  std::filesystem::path workspace;
  std::filesystem::path data_dir;
  kantoku::agent::AgentConfig config;
  kantoku::harness::HarnessRegistry harness_registry;
  std::unique_ptr<kantoku::platform::IHttpClient> http;
  std::shared_ptr<kantoku::llm::ILlmProvider> provider;
  std::shared_ptr<kantoku::llm::ILlmProvider> compaction_provider;
  std::unique_ptr<kantoku::agent::HybridCompactor> compactor;
  kantoku::tools::ToolRegistry tool_registry;
  std::unique_ptr<kantoku::plugins::PluginHost> plugin_host;
  std::unique_ptr<kantoku::mcp::McpManager> mcp_manager;
  std::shared_ptr<kantoku::recall::RecallService> recall;
  kantoku::rpc::RpcDispatcherOptions options;
  std::unique_ptr<kantoku::rpc::RpcDispatcher> dispatcher;
  std::unique_ptr<kantoku::rpc::SessionAgentService> agent_service;
  std::string model;
};

std::unique_ptr<GuiRuntime> build_gui_runtime(
    const std::filesystem::path& workspace,
    const std::filesystem::path& data_dir, const std::string& session_selector,
    const std::string& provider_override, const std::string& model_override) {
  auto runtime = std::make_unique<GuiRuntime>();
  runtime->workspace = workspace;
  runtime->data_dir = data_dir;

  const auto loaded = kantoku::agent::load_agent_config(data_dir);
  runtime->config = loaded.ok
                        ? loaded.config
                        : kantoku::agent::default_agent_config(data_dir);
  if (!provider_override.empty()) {
    kantoku::agent::apply_provider_override(
        runtime->config, provider_override, false, false,
        !model_override.empty());
  }

  std::vector<std::string> harness_errors;
  kantoku::mcp::WorkspaceTrustStore trust_store(
      kantoku::platform::resolve_config_dir());
  const bool workspace_trusted = trust_store.is_trusted(workspace);
  runtime->harness_registry = kantoku::harness::HarnessRegistry::load(
      {data_dir, workspace, workspace_trusted}, &harness_errors);

  if (loaded.ok) {
    runtime->http = kantoku::platform::make_http_client();
    if (runtime->http != nullptr) {
      auto created = kantoku::llm::make_provider(runtime->config.provider.provider,
                                                 *runtime->http);
      if (created != nullptr) {
        runtime->provider =
            std::shared_ptr<kantoku::llm::ILlmProvider>(std::move(created));
        runtime->compaction_provider = runtime->provider;
        if (runtime->config.compaction.has_endpoint) {
          auto separate = kantoku::llm::make_provider(
              runtime->config.compaction.endpoint.provider, *runtime->http);
          if (separate != nullptr) {
            runtime->compaction_provider =
                std::shared_ptr<kantoku::llm::ILlmProvider>(
                    std::move(separate));
          }
        }
      }
    }
  }

  if (runtime->http != nullptr) {
    std::string compaction_model =
        runtime->config.roles.model_for(kantoku::agent::Role::Compaction);
    if (compaction_model.empty()) {
      compaction_model = runtime->config.provider.model;
    }
    std::shared_ptr<kantoku::agent::ILlmSummarizer> summarizer;
    if (runtime->config.compaction.enable_llm &&
        runtime->compaction_provider != nullptr) {
      summarizer = std::make_shared<kantoku::agent::ProviderSummarizer>(
          runtime->compaction_provider, compaction_model);
    }
    kantoku::agent::HybridCompactionConfig compaction_config;
    compaction_config.keep_recent_messages =
        runtime->config.compaction.keep_recent_messages;
    compaction_config.max_summary_lines =
        runtime->config.compaction.max_summary_lines;
    runtime->compactor = std::make_unique<kantoku::agent::HybridCompactor>(
        compaction_config, summarizer);

    kantoku::tools::BuiltinToolOptions tool_options;
    tool_options.read_max_lines = runtime->config.tools.read_max_lines;
    tool_options.skills_dir = runtime->config.tools.skills_dir;
    if (tool_options.skills_dir.empty()) {
      tool_options.skills_dir = data_dir / "skills";
    }
    kantoku::tools::register_builtin_tools(runtime->tool_registry,
                                           tool_options);
  }

  kantoku::mcp::McpManagerOptions mcp_options;
  mcp_options.user_config_dir = kantoku::platform::resolve_config_dir();
  mcp_options.workspace = workspace;
  mcp_options.data_dir = data_dir;
  // McpManager consults WorkspaceTrustStore dynamically so trust changes take
  // effect immediately without restarting the GUI.
  mcp_options.workspace_trusted = false;
  runtime->mcp_manager =
      std::make_unique<kantoku::mcp::McpManager>(mcp_options);
  kantoku::mcp::register_mcp_tools(runtime->tool_registry,
                                   *runtime->mcp_manager);

  // The log index is built on first search, not here, so switching workspace
  // does not wait for a large logs folder.
  runtime->recall =
      std::make_shared<kantoku::recall::RecallService>(data_dir);
  kantoku::tools::register_memory_tool(runtime->tool_registry,
                                       runtime->recall);

  runtime->options.workspace = workspace;
  runtime->options.data_dir = data_dir;
  runtime->options.workspace_trusted = workspace_trusted;
  runtime->options.session_id = session_selector;
  runtime->options.model = model_override;
  if (runtime->options.model.empty()) {
    runtime->options.model =
        runtime->config.roles.model_for(kantoku::agent::Role::Supervisor);
    if (runtime->options.model.empty()) {
      runtime->options.model = runtime->config.provider.model;
    }
  }
  runtime->model = runtime->options.model;
  runtime->options.mcp = runtime->mcp_manager.get();
  runtime->options.recall = runtime->recall.get();
  runtime->options.harness_registry = runtime->harness_registry;
  runtime->dispatcher =
      std::make_unique<kantoku::rpc::RpcDispatcher>(runtime->options);
  // Requests that waited for or held the dispatcher's state lock are logged
  // with the method name, so a slow request can be blamed on the one holding
  // the lock.
  runtime->dispatcher->set_lock_observer(
      [data_dir = runtime->options.data_dir](std::string_view method,
                                             std::int64_t wait_ms,
                                             std::int64_t hold_ms) {
        gui_log(data_dir, "rpc.lock",
                std::string(method) + " wait=" + std::to_string(wait_ms) +
                    "ms hold=" + std::to_string(hold_ms) + "ms");
      });
  kantoku::tools::SessionToolDeps session_tool_deps;
  session_tool_deps.handle = [dispatcher_ptr = runtime->dispatcher.get()](
                                 const std::string& action,
                                 const nlohmann::json& params) {
    return dispatcher_ptr->session_action(action, params);
  };
  kantoku::tools::register_session_tools(runtime->tool_registry,
                                         std::move(session_tool_deps));
  kantoku::plugins::PluginHostOptions plugin_options;
  plugin_options.config_dir = kantoku::platform::resolve_config_dir();
  plugin_options.data_dir = data_dir;
  plugin_options.workspace = workspace;
  plugin_options.workspace_trusted = workspace_trusted;
  plugin_options.http = runtime->http.get();
  runtime->plugin_host = std::make_unique<kantoku::plugins::PluginHost>(
      std::move(plugin_options));
  runtime->plugin_host->register_tools(runtime->tool_registry);
  for (const auto& warning : runtime->plugin_host->warnings()) {
    gui_log(data_dir, "plugins", warning);
  }
  if (runtime->http != nullptr) {
    std::filesystem::path skills_dir = runtime->config.tools.skills_dir;
    if (skills_dir.empty()) {
      skills_dir = data_dir / "skills";
    }
    const auto skills = kantoku::tools::scan_skills(skills_dir);
    kantoku::rpc::SessionAgentServiceOptions agent_options;
    agent_options.data_dir = data_dir;
    agent_options.workspace = workspace;
    agent_options.http = runtime->http.get();
    agent_options.provider = runtime->provider;
    agent_options.config = runtime->config;
    agent_options.tools = runtime->tool_registry;
    agent_options.harness_registry = runtime->harness_registry;
    agent_options.skill_index_lines = kantoku::tools::skill_index_lines(skills);
    agent_options.compactor = runtime->compactor.get();
    agent_options.system_prefix = kantoku::agent::build_static_system_prefix(
        kantoku::platform::path_to_utf8(workspace),
        kantoku::tools::skill_index_lines(skills));
    runtime->agent_service =
        std::make_unique<kantoku::rpc::SessionAgentService>(
            std::move(agent_options));
    runtime->dispatcher->set_agent_service(runtime->agent_service.get());
  }
  gui_log(data_dir, "config",
          "provider=" + provider_kind_label(runtime->config) +
              " base_url=" + runtime->config.provider.provider.base_url +
              " model=" + runtime->options.model +
              " api_key_spec=" +
              runtime->config.provider.provider.api_key_spec +
              " agent_ready=" +
              (runtime->agent_service != nullptr ? "true" : "false"));
#if defined(KANTOKU_ENABLE_PTY)
  runtime->dispatcher->set_pty_host_factory(
      [] { return kantoku::gui::make_pty_host(); });
#endif
  return runtime;
}

bool handle_gui_dialog_message(const std::string& message, HWND hwnd,
                               const std::filesystem::path& current_workspace,
                               kantoku::gui::WebViewHost& host) {
  nlohmann::json request = nlohmann::json::parse(message, nullptr, false);
  if (request.is_discarded() || !request.is_object()) {
    return false;
  }
  const std::string method = request.value("method", "");
  if (method != "gui.workspace.open" && method != "gui.folder.pick" &&
      method != "gui.file.pick") {
    return false;
  }

  const nlohmann::json id =
      request.contains("id") ? request["id"] : nlohmann::json(nullptr);
  const nlohmann::json params =
      request.contains("params") && request["params"].is_object()
          ? request["params"]
          : nlohmann::json::object();

  if (method == "gui.file.pick") {
    const std::wstring title =
        params.contains("title") && params["title"].is_string()
            ? kantoku::platform::utf8_to_wide(params["title"].get<std::string>())
            : L"Select files to attach";
    const std::filesystem::path initial_dir =
        params.contains("initialDir") && params["initialDir"].is_string()
            ? kantoku::platform::path_from_utf8(
                  params["initialDir"].get<std::string>())
            : std::filesystem::path{};
    const bool multiple = params.value("multiple", true);
    const auto chosen =
        pick_files_dialog(hwnd, title.c_str(), initial_dir, multiple);
    nlohmann::json response = {{"jsonrpc", "2.0"}, {"id", id}};
    if (chosen.empty()) {
      response["result"] = {{"ok", false}, {"cancelled", true}};
    } else {
      nlohmann::json paths = nlohmann::json::array();
      for (const auto& p : chosen) {
        paths.push_back(kantoku::platform::path_to_utf8(p));
      }
      response["result"] = {{"ok", true}, {"paths", std::move(paths)}};
    }
    host.post_message(dump_json_safe(response));
    return true;
  }

  if (method == "gui.folder.pick") {
    const std::wstring title =
        params.contains("title") && params["title"].is_string()
            ? kantoku::platform::utf8_to_wide(params["title"].get<std::string>())
            : L"Select folder";
    const std::filesystem::path initial_dir =
        params.contains("initialDir") && params["initialDir"].is_string()
            ? kantoku::platform::path_from_utf8(
                  params["initialDir"].get<std::string>())
            : std::filesystem::path{};
    const std::filesystem::path chosen =
        pick_folder_dialog(hwnd, title.c_str(), initial_dir);
    nlohmann::json response = {{"jsonrpc", "2.0"}, {"id", id}};
    if (chosen.empty()) {
      response["result"] = {{"ok", false}, {"cancelled", true}};
    } else {
      response["result"] = {{"ok", true},
                            {"path", kantoku::platform::path_to_utf8(chosen)}};
    }
    host.post_message(dump_json_safe(response));
    return true;
  }

  const bool create_mode = params.value("create", false);
  const std::filesystem::path workspace_initial_dir =
      params.contains("initialDir") && params["initialDir"].is_string()
          ? kantoku::platform::path_from_utf8(
                params["initialDir"].get<std::string>())
          : std::filesystem::path{};

  // A known workspace can be reopened directly; only fall back to the folder
  // picker when no path was supplied or the recorded path is gone.
  std::filesystem::path chosen;
  if (!create_mode && params.contains("path") && params["path"].is_string()) {
    const std::string requested = params["path"].get<std::string>();
    if (!requested.empty()) {
      const std::filesystem::path candidate =
          kantoku::platform::path_from_utf8(requested);
      std::error_code candidate_error;
      if (std::filesystem::is_directory(candidate, candidate_error)) {
        chosen = candidate;
      }
    }
  }
  if (chosen.empty()) {
    chosen = pick_folder_dialog(
        hwnd, create_mode ? L"New Workspace folder" : L"Open Workspace folder",
        workspace_initial_dir);
  }

  nlohmann::json response = {{"jsonrpc", "2.0"}, {"id", id}};
  if (chosen.empty()) {
    response["result"] = {{"opened", false}};
    host.post_message(dump_json_safe(response));
    return true;
  }

  // Picking the workspace that is already open is a no-op: relaunching would
  // only close and recreate the same window.
  const bool same_workspace =
      !create_mode && !current_workspace.empty() &&
      path_is_within_root(chosen, current_workspace) &&
      path_is_within_root(current_workspace, chosen);
  if (same_workspace) {
    response["result"] = {{"opened", false}, {"sameWorkspace", true}};
    host.post_message(dump_json_safe(response));
    return true;
  }

  // The window stays alive: the UI thread builds a new workspace runtime,
  // swaps the RPC bridge and posts gui.workspace_changed to the page (no
  // process relaunch, no page reload).
  std::error_code path_error;
  if (create_mode) {
    std::filesystem::create_directories(chosen, path_error);
  }
  auto* switch_request = new WorkspaceSwitchRequest{chosen, create_mode};
  response["result"] = {{"opened", true},
                        {"path", kantoku::platform::path_to_utf8(chosen)},
                        {"reloading", true}};
  host.post_message(dump_json_safe(response));
  if (PostMessageW(hwnd, kSwitchWorkspaceMessage, 0,
                   reinterpret_cast<LPARAM>(switch_request)) == 0) {
    delete switch_request;
  }
  return true;
}


struct DetachedRuntime {
  std::unique_ptr<GuiRuntime> runtime;
  std::unique_ptr<kantoku::gui::NativeBridge> bridge;
};

struct AppState {
  kantoku::gui::WebViewHost host;
  std::unique_ptr<GuiRuntime> runtime;
  std::unique_ptr<kantoku::gui::NativeBridge> bridge;
  // Runtimes whose workspace was left while work was still in progress.
  // Their bridge is detached (no host traffic), but worker threads, agent
  // turns, subagent calls, child processes and external connections keep
  // running until the app exits or the workspace is opened again.
  std::vector<DetachedRuntime> detached;
  std::filesystem::path data_dir;
  // Set when --data-dir was supplied: keep that location when switching
  // workspaces instead of resolving <workspace>/.kantoku again.
  bool data_dir_explicit = false;
  std::string provider_override;
  std::string model_override;
  bool smoke_test = false;
  bool smoke_ok = false;
};

// Per-request timing: a request's start is recorded when it enters the bridge,
// and rpc.timing is logged when its response leaves. Covers every method, so
// slow round trips can be attributed to a method.
std::mutex g_rpc_timing_mutex;
std::map<std::string, std::pair<std::string, std::chrono::steady_clock::time_point>>
    g_rpc_started;

void note_rpc_request(const std::string& message) {
  const nlohmann::json doc = nlohmann::json::parse(message, nullptr, false);
  if (!doc.is_object() || !doc.contains("id") || !doc.contains("method") ||
      !doc["method"].is_string()) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_rpc_timing_mutex);
  g_rpc_started[doc["id"].dump()] = {doc["method"].get<std::string>(),
                                     std::chrono::steady_clock::now()};
}

void log_rpc_response(const std::filesystem::path& data_dir,
                      const std::string& message) {
  const nlohmann::json doc = nlohmann::json::parse(message, nullptr, false);
  if (!doc.is_object() || !doc.contains("id")) {
    return;
  }
  std::pair<std::string, std::chrono::steady_clock::time_point> entry;
  {
    std::lock_guard<std::mutex> lock(g_rpc_timing_mutex);
    const auto found = g_rpc_started.find(doc["id"].dump());
    if (found == g_rpc_started.end()) {
      return;
    }
    entry = found->second;
    g_rpc_started.erase(found);
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - entry.second)
                           .count();
  gui_log(data_dir, "rpc.timing",
          entry.first + " " + std::to_string(elapsed) + "ms");
}

kantoku::gui::NativeBridge::OutgoingObserver make_bridge_observer(
    AppState& state, HWND hwnd) {
  const std::filesystem::path data_dir = state.data_dir;
  const bool smoke_test = state.smoke_test;
  return [data_dir, hwnd, smoke_test](const std::string& message) {
    log_rpc_response(data_dir, message);
    if (should_log_rpc_message(message)) {
      gui_log(data_dir, "rpc.out", clip_gui_log_payload(message));
    }
    if (smoke_test &&
        message.find("\"name\":\"kantoku-core-rpc\"") != std::string::npos) {
      PostMessageW(hwnd, kSmokePassMessage, 0, 0);
    }
  };
}

void install_host_handler(AppState& state, HWND hwnd) {
  state.host.set_message_handler([&state, hwnd](std::string message) {
    if (should_log_rpc_message(message)) {
      gui_log(state.data_dir, "rpc.in",
              clip_gui_log_payload(redact_gui_log_payload(message)));
    }
    const std::filesystem::path current_workspace =
        state.runtime ? state.runtime->workspace : std::filesystem::path{};
    if (handle_gui_dialog_message(message, hwnd, current_workspace,
                                  state.host)) {
      return;
    }
    if (state.bridge) {
      note_rpc_request(message);
      state.bridge->submit(std::move(message));
    }
  });
}

void attach_bridge(AppState& state, HWND hwnd) {
  if (!state.runtime || !state.runtime->dispatcher) {
    return;
  }
  GuiRuntime* bound_runtime = state.runtime.get();
  state.bridge = std::make_unique<kantoku::gui::NativeBridge>(
      *bound_runtime->dispatcher, hwnd, kBridgeOutputMessage,
      make_bridge_observer(state, hwnd),
      [bound_runtime](const std::string& message)
          -> std::optional<std::string> {
        if (bound_runtime == nullptr || !bound_runtime->dispatcher) {
          return std::nullopt;
        }
        return handle_gui_async_message(message, *bound_runtime->dispatcher);
      });
  state.bridge->start();
  install_host_handler(state, hwnd);
}

bool same_workspace_path(const std::filesystem::path& a,
                         const std::filesystem::path& b) {
  return path_is_within_root(a, b) && path_is_within_root(b, a);
}

// Tells the page that the active workspace runtime changed. The page resets
// its workspace-scoped state and reloads its data in place (web/app.js), so
// the embedded page is not reloaded.
void notify_workspace_changed(AppState& state) {
  const std::filesystem::path workspace =
      state.runtime ? state.runtime->workspace : std::filesystem::path{};
  nlohmann::json event = {
      {"jsonrpc", "2.0"},
      {"method", "event"},
      {"params",
       {{"type", "gui.workspace_changed"},
        {"workspace", kantoku::platform::path_to_utf8(workspace)},
        {"dataDir", kantoku::platform::path_to_utf8(state.data_dir)}}}};
  state.host.post_message(dump_json_safe(event));
}

// Logs how long a workspace switch blocked the UI thread, so slow switches can
// be attributed to the runtime build or to the rest of the switch.
struct SwitchTimer {
  std::filesystem::path data_dir;
  std::string outcome = "aborted";
  std::chrono::steady_clock::time_point started =
      std::chrono::steady_clock::now();

  ~SwitchTimer() {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    gui_log(data_dir, "workspace.timing",
            outcome + " total=" + std::to_string(elapsed) + "ms");
  }
};

void switch_workspace(AppState& state, HWND hwnd,
                      const WorkspaceSwitchRequest& request) {
  if (request.path.empty()) {
    return;
  }
  SwitchTimer timer{state.data_dir};

  std::filesystem::path next_data_dir;
  if (state.data_dir_explicit) {
    next_data_dir = state.data_dir;
  } else {
    next_data_dir = kantoku::platform::resolve_data_dir(request.path);
  }
  if (next_data_dir.empty()) {
    return;
  }
  kantoku::platform::ensure_directory(next_data_dir);

  // Leaving a workspace with a running turn: keep the runtime and its worker
  // threads alive, but stop routing its messages to the newly loaded page.
  if (state.bridge) {
    state.bridge->detach();
    state.detached.push_back(
        {std::move(state.runtime), std::move(state.bridge)});
    constexpr std::size_t kMaxDetachedRuntimes = 4;
    while (state.detached.size() > kMaxDetachedRuntimes) {
      if (state.detached.front().bridge) {
        state.detached.front().bridge->stop();
      }
      state.detached.erase(state.detached.begin());
    }
  } else if (state.runtime) {
    state.runtime.reset();
  }

  // Switching back to a workspace whose run is still in progress resumes the
  // same runtime (and its live stream) instead of building a second one.
  for (auto it = state.detached.begin(); it != state.detached.end(); ++it) {
    if (!it->runtime ||
        !same_workspace_path(it->runtime->workspace, request.path)) {
      continue;
    }
    DetachedRuntime resumed = std::move(*it);
    state.detached.erase(it);
    state.runtime = std::move(resumed.runtime);
    state.bridge = std::move(resumed.bridge);
    state.data_dir = state.runtime->data_dir;
    const auto observer = make_bridge_observer(state, hwnd);
    if (state.bridge) {
      state.bridge->reattach(hwnd, observer);
    } else {
      attach_bridge(state, hwnd);
    }
    install_host_handler(state, hwnd);
    gui_log(state.data_dir, "workspace",
            "resumed " + kantoku::platform::path_to_utf8(request.path));
    timer.outcome = "resumed";
    notify_workspace_changed(state);
    return;
  }

  const auto build_started = std::chrono::steady_clock::now();
  auto runtime = build_gui_runtime(request.path, next_data_dir, "",
                                   state.provider_override,
                                   state.model_override);
  gui_log(next_data_dir, "workspace.timing",
          "runtime_build=" +
              std::to_string(
                  std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - build_started)
                      .count()) +
              "ms");
  if (!runtime) {
    return;
  }
  timer.outcome = "built";

  state.runtime = std::move(runtime);
  state.data_dir = next_data_dir;
  attach_bridge(state, hwnd);
  gui_log(state.data_dir, "workspace",
          "switched to " + kantoku::platform::path_to_utf8(request.path));

  notify_workspace_changed(state);
}

void save_window_placement(HWND hwnd, const std::filesystem::path& data_dir) {
  if (hwnd == nullptr || data_dir.empty()) {
    return;
  }
  WINDOWPLACEMENT wp{};
  wp.length = sizeof(wp);
  if (!GetWindowPlacement(hwnd, &wp)) {
    return;
  }
  const RECT& rc = wp.rcNormalPosition;
  if (rc.right - rc.left < 200 || rc.bottom - rc.top < 150) {
    return;
  }
  const nlohmann::json doc = {
      {"left", static_cast<long>(rc.left)},
      {"top", static_cast<long>(rc.top)},
      {"right", static_cast<long>(rc.right)},
      {"bottom", static_cast<long>(rc.bottom)},
      {"maximized", wp.showCmd == SW_SHOWMAXIMIZED},
  };
  std::string err;
  kantoku::platform::write_file_atomic(data_dir / "window-state.json",
                                       doc.dump(2) + "\n", &err);
}

int load_window_placement(HWND hwnd, const std::filesystem::path& data_dir) {
  if (hwnd == nullptr || data_dir.empty()) {
    return SW_SHOW;
  }
  std::ifstream in(data_dir / "window-state.json", std::ios::binary);
  if (!in) {
    return SW_SHOW;
  }
  const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
  if (!doc.is_object()) {
    return SW_SHOW;
  }
  if (!doc.contains("left") || !doc.contains("top") ||
      !doc.contains("right") || !doc.contains("bottom")) {
    return SW_SHOW;
  }
  RECT rc{};
  rc.left = doc.value("left", 0L);
  rc.top = doc.value("top", 0L);
  rc.right = doc.value("right", 0L);
  rc.bottom = doc.value("bottom", 0L);
  if (rc.right - rc.left < 320 || rc.bottom - rc.top < 240) {
    return SW_SHOW;
  }
  // Ensure at least part of the saved rectangle is on a connected monitor.
  if (MonitorFromRect(&rc, MONITOR_DEFAULTTONULL) == nullptr) {
    return SW_SHOW;
  }
  WINDOWPLACEMENT wp{};
  wp.length = sizeof(wp);
  GetWindowPlacement(hwnd, &wp);
  wp.rcNormalPosition = rc;
  const bool maximized = doc.value("maximized", false);
  wp.showCmd = maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
  SetWindowPlacement(hwnd, &wp);
  return maximized ? SW_SHOWMAXIMIZED : SW_SHOW;
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam,
                             LPARAM lparam) {
  auto* state =
      reinterpret_cast<AppState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  switch (message) {
    case WM_SIZE:
      if (state != nullptr) {
        state->host.resize();
      }
      return 0;
    case WM_EXITSIZEMOVE:
      if (state != nullptr && !state->smoke_test) {
        save_window_placement(hwnd, state->data_dir);
      }
      return 0;
    case WM_CLOSE:
      if (state != nullptr && !state->smoke_test) {
        save_window_placement(hwnd, state->data_dir);
      }
      break;
    case kBridgeOutputMessage: {
      std::unique_ptr<std::string> payload(
          reinterpret_cast<std::string*>(lparam));
      if (state != nullptr && payload != nullptr) {
        state->host.post_message(*payload);
      }
      return 0;
    }
    case kSwitchWorkspaceMessage: {
      std::unique_ptr<WorkspaceSwitchRequest> request(
          reinterpret_cast<WorkspaceSwitchRequest*>(lparam));
      if (state != nullptr && request != nullptr) {
        // The switch blocks this thread until the new runtime is ready, so
        // no WM_SETCURSOR runs in between and the busy cursor stays shown.
        SetCursor(LoadCursorW(nullptr, IDC_WAIT));
        switch_workspace(*state, hwnd, *request);
      }
      return 0;
    }
    case kSmokePassMessage:
      if (state != nullptr && state->smoke_test && !state->smoke_ok) {
        state->smoke_ok = true;
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
      }
      return 0;
    case WM_TIMER:
      if (state != nullptr && state->smoke_test && wparam == kSmokeTimerId &&
          !state->smoke_ok) {
        KillTimer(hwnd, kSmokeTimerId);
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
      }
      return 0;
    case WM_DESTROY:
      if (state != nullptr && state->bridge) {
        state->bridge->stop();
      }
      if (state != nullptr) {
        for (auto& detached : state->detached) {
          if (detached.bridge) {
            detached.bridge->stop();
          }
        }
        state->detached.clear();
      }
      KillTimer(hwnd, kSmokeTimerId);
      PostQuitMessage(0);
      return 0;
    default:
      break;
  }
  return DefWindowProcW(hwnd, message, wparam, lparam);
}

void show_usage() {
  MessageBoxW(
      nullptr,
      L"Usage: kantoku.exe [--dir <workspace>] [--session <id>] "
      L"[--data-dir <dir>]",
      L"Kantoku", MB_OK | MB_ICONINFORMATION);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

  std::filesystem::path workspace = std::filesystem::current_path();
  std::filesystem::path data_dir;
  bool workspace_explicit = false;
  bool data_dir_explicit = false;
  std::string session_selector;
  std::string provider_override;
  std::string model_override;
  bool smoke_test = false;

  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  for (int i = 1; argv != nullptr && i < argc; ++i) {
    const std::wstring arg(argv[i]);
    if (arg == L"--dir" && i + 1 < argc) {
      workspace = std::filesystem::path(argv[++i]);
      workspace_explicit = true;
    } else if (arg == L"--session" && i + 1 < argc) {
      session_selector = kantoku::platform::wide_to_utf8(argv[++i]);
    } else if (arg == L"--provider" && i + 1 < argc) {
      provider_override = kantoku::platform::wide_to_utf8(argv[++i]);
      _putenv_s("KANTOKU_PROVIDER", provider_override.c_str());
    } else if (arg == L"--model" && i + 1 < argc) {
      model_override = kantoku::platform::wide_to_utf8(argv[++i]);
    } else if (arg == L"--smoke-test") {
      smoke_test = true;
    } else if (arg == L"--data-dir" && i + 1 < argc) {
      const std::filesystem::path explicit_dir(argv[++i]);
      data_dir = explicit_dir.filename() == L".kantoku"
                     ? explicit_dir
                     : kantoku::platform::resolve_data_dir(explicit_dir);
      data_dir_explicit = true;
    } else if (arg == L"--help" || arg == L"-h") {
      show_usage();
      if (argv != nullptr) {
        LocalFree(argv);
      }
      return 0;
    }
  }
  if (argv != nullptr) {
    LocalFree(argv);
  }

  std::error_code path_error;
  workspace = std::filesystem::absolute(workspace, path_error);
  if (path_error) {
    workspace = std::filesystem::current_path();
  }
  // Without --dir or --data-dir the workspace is %USERPROFILE%\.kantoku\workspace,
  // not the current directory (a launch from a read-only folder such as a
  // Visual Studio install must not try to create its data there).
  if (!workspace_explicit && !data_dir_explicit) {
    if (const wchar_t* profile = _wgetenv(L"USERPROFILE");
        profile != nullptr && *profile != L'\0') {
      workspace = std::filesystem::path(profile) / L".kantoku" / L"workspace";
      kantoku::platform::ensure_directory(workspace);
    }
  }
  if (data_dir.empty()) {
    data_dir = kantoku::platform::resolve_data_dir(workspace);
  }
  if (data_dir.empty()) {
    MessageBoxW(nullptr, L"Unable to resolve the data directory.", L"Kantoku",
                MB_OK | MB_ICONERROR);
    return 2;
  }
  kantoku::platform::ensure_directory(data_dir);
  gui_log(data_dir, "startup",
          "workspace=" + kantoku::platform::path_to_utf8(workspace) +
              " data_dir=" + kantoku::platform::path_to_utf8(data_dir));

  // One-time migration of legacy cred:kantoku-<id> specs to api_keys.json.
  // Runs before the config is loaded so the rest of startup already sees the
  // key:<id> specs. Errors never block startup.
  {
    kantoku::secrets::KeyStore key_store;
    kantoku::secrets::ProviderSecrets provider_secrets(key_store);
    const kantoku::secrets::CredentialMigration migration =
        provider_secrets.migrate_credentials(data_dir / "config.json");
    if (migration.migrated > 0) {
      std::string ids;
      for (const std::string& id : migration.provider_ids) {
        if (!ids.empty()) {
          ids += ", ";
        }
        ids += id;
      }
      gui_log(data_dir, "secrets",
              "migrated " + std::to_string(migration.migrated) +
                  " credential(s) to api_keys.json: " + ids);
    }
    if (!migration.ok && !migration.error.empty()) {
      gui_log(data_dir, "secrets",
              "credential migration failed: " + migration.error);
    }
  }

  const HRESULT com_result =
      CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  auto runtime = build_gui_runtime(workspace, data_dir, session_selector,
                                   provider_override, model_override);

  WNDCLASSEXW window_class{};
  window_class.cbSize = sizeof(window_class);
  window_class.lpfnWndProc = window_proc;
  window_class.hInstance = instance;
  window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  window_class.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
  if (window_class.hIcon == nullptr) {
    window_class.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  }
  window_class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  window_class.lpszClassName = kWindowClass;
  if (RegisterClassExW(&window_class) == 0) {
    if (SUCCEEDED(com_result)) {
      CoUninitialize();
    }
    return 1;
  }

  RECT window_rect{0, 0, 1280, 800};
  AdjustWindowRectEx(&window_rect, WS_OVERLAPPEDWINDOW, FALSE, 0);
  HWND hwnd = CreateWindowExW(
      0, kWindowClass, L"Kantoku", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
      CW_USEDEFAULT, window_rect.right - window_rect.left,
      window_rect.bottom - window_rect.top, nullptr, nullptr, instance,
      nullptr);
  if (hwnd == nullptr) {
    if (SUCCEEDED(com_result)) {
      CoUninitialize();
    }
    return 1;
  }

  AppState state;
  state.runtime = std::move(runtime);
  state.data_dir = data_dir;
  state.data_dir_explicit = data_dir_explicit;
  state.provider_override = provider_override;
  state.model_override = model_override;
  state.smoke_test = smoke_test;
  SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                    reinterpret_cast<LONG_PTR>(&state));
  attach_bridge(state, hwnd);

  const std::filesystem::path user_data = data_dir / L"webview2";
  if (!state.host.initialize(hwnd, user_data.wstring())) {
    state.bridge->stop();
    DestroyWindow(hwnd);
    if (SUCCEEDED(com_result)) {
      CoUninitialize();
    }
    return 1;
  }

  const int initial_show_cmd =
      smoke_test ? SW_SHOW : load_window_placement(hwnd, data_dir);
  ShowWindow(hwnd, initial_show_cmd);
  UpdateWindow(hwnd);
  if (smoke_test) {
    SetTimer(hwnd, kSmokeTimerId, 15000, nullptr);
  }

  MSG message{};
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }

  if (state.bridge) {
    state.bridge->stop();
    state.bridge.reset();
  }
  for (auto& detached : state.detached) {
    if (detached.bridge) {
      detached.bridge->stop();
    }
  }
  state.detached.clear();
  state.runtime.reset();
  state.host.close();
  if (SUCCEEDED(com_result)) {
    CoUninitialize();
  }
  if (state.smoke_test) {
    return state.smoke_ok ? 0 : 1;
  }
  return static_cast<int>(message.wParam);
}
