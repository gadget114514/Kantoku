#include "platform/platform.h"

#include <windows.h>
#include <shellapi.h>
#include <wincred.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <regex>

#include <nlohmann/json.hpp>

namespace kantoku::platform {
namespace {

std::wstring trim_windows_wstring(std::wstring value) {
  while (!value.empty() && value.back() == L'\0') {
    value.pop_back();
  }
  return value;
}

std::wstring get_env_wide(const wchar_t* name) {
  DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
  if (size == 0) {
    return {};
  }
  std::wstring buffer(size, L'\0');
  DWORD written = GetEnvironmentVariableW(name, buffer.data(), size);
  if (written == 0) {
    return {};
  }
  buffer.resize(written);
  return buffer;
}

std::string replace_all(std::string haystack, std::string_view needle,
                        std::string_view replacement) {
  if (needle.empty()) {
    return haystack;
  }
  std::string out;
  out.reserve(haystack.size());
  std::size_t pos = 0;
  while (true) {
    const std::size_t found = haystack.find(needle, pos);
    if (found == std::string::npos) {
      out.append(haystack, pos, std::string::npos);
      break;
    }
    out.append(haystack, pos, found - pos);
    out.append(replacement);
    pos = found + needle.size();
  }
  return out;
}

std::string apply_secret_patterns(std::string text) {
  static const std::regex bearer_re(R"((Bearer\s+)[A-Za-z0-9._~+/=-]{8,})",
                                    std::regex::icase);
  static const std::regex sk_re(R"(sk-[A-Za-z0-9_-]{16,})");
  static const std::regex kv_re(
      R"(((?:api[_-]?key|apikey|secret|token|password)\s*[:=]\s*["']?)([A-Za-z0-9._~+/=-]{8,}))",
      std::regex::icase);

  text = std::regex_replace(text, bearer_re, "$1[REDACTED]");
  text = std::regex_replace(text, sk_re, "[REDACTED]");
  text = std::regex_replace(text, kv_re, "$1[REDACTED]");
  return text;
}

constexpr wchar_t kCredentialPrefix[] = L"Kantoku:";

std::wstring credential_target(std::string_view target) {
  return std::wstring(kCredentialPrefix) + utf8_to_wide(target);
}

std::string winhttp_error(const char* stage) {
  std::string message = stage;
  message += " failed (winhttp error ";
  message += std::to_string(GetLastError());
  message += ")";
  return message;
}

class WinHttpClient final : public IHttpClient {
 public:
  HttpResponse send(const HttpRequest& request) override {
    return perform(request, {}, {}, false);
  }

  HttpResponse send_stream(const HttpRequest& request,
                           const StreamCallback& on_chunk,
                           const AbortPredicate& is_cancelled) override {
    return perform(request, on_chunk, is_cancelled, true);
  }

 private:
  HttpResponse perform(const HttpRequest& request, const StreamCallback& on_chunk,
                       const AbortPredicate& is_cancelled, bool streaming) {
    HttpResponse response;

    const auto aborted = [&is_cancelled]() {
      return is_cancelled && is_cancelled();
    };

    if (aborted()) {
      response.canceled = true;
      return response;
    }

    std::wstring wide_url = utf8_to_wide(request.url);
    URL_COMPONENTS components{};
    components.dwStructSize = sizeof(components);
    components.dwSchemeLength = static_cast<DWORD>(-1);
    components.dwHostNameLength = static_cast<DWORD>(-1);
    components.dwUrlPathLength = static_cast<DWORD>(-1);
    components.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!WinHttpCrackUrl(wide_url.c_str(), static_cast<DWORD>(wide_url.size()), 0,
                         &components)) {
      response.error = winhttp_error("WinHttpCrackUrl");
      return response;
    }

    const std::wstring host(components.lpszHostName, components.dwHostNameLength);
    std::wstring path(components.lpszUrlPath, components.dwUrlPathLength);
    if (components.dwExtraInfoLength > 0) {
      path.append(components.lpszExtraInfo, components.dwExtraInfoLength);
    }
    if (path.empty()) {
      path = L"/";
    }

    const bool secure = components.nScheme == INTERNET_SCHEME_HTTPS;

    HINTERNET session =
        WinHttpOpen(L"Kantoku/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session == nullptr) {
      response.error = winhttp_error("WinHttpOpen");
      return response;
    }

    const int timeout = request.timeout_ms > 0 ? request.timeout_ms : 30000;
    WinHttpSetTimeouts(session, timeout, timeout, timeout, timeout);

    HINTERNET connection =
        WinHttpConnect(session, host.c_str(), components.nPort, 0);
    if (connection == nullptr) {
      response.error = winhttp_error("WinHttpConnect");
      WinHttpCloseHandle(session);
      return response;
    }

    const std::wstring method = utf8_to_wide(request.method);
    HINTERNET handle = WinHttpOpenRequest(
        connection, method.c_str(), path.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0);
    if (handle == nullptr) {
      response.error = winhttp_error("WinHttpOpenRequest");
      WinHttpCloseHandle(connection);
      WinHttpCloseHandle(session);
      return response;
    }

    std::wstring header_block;
    for (const auto& [name, value] : request.headers) {
      header_block += utf8_to_wide(name + ": " + value);
      header_block += L"\r\n";
    }

    LPVOID body_data = request.body.empty()
                           ? WINHTTP_NO_REQUEST_DATA
                           : const_cast<char*>(request.body.data());
    const DWORD body_size = static_cast<DWORD>(request.body.size());

    BOOL sent = WinHttpSendRequest(
        handle,
        header_block.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS
                             : header_block.c_str(),
        header_block.empty() ? 0 : static_cast<DWORD>(-1), body_data, body_size,
        body_size, 0);
    if (!sent) {
      response.error = winhttp_error("WinHttpSendRequest");
      WinHttpCloseHandle(handle);
      WinHttpCloseHandle(connection);
      WinHttpCloseHandle(session);
      return response;
    }

    if (!WinHttpReceiveResponse(handle, nullptr)) {
      response.error = winhttp_error("WinHttpReceiveResponse");
      WinHttpCloseHandle(handle);
      WinHttpCloseHandle(connection);
      WinHttpCloseHandle(session);
      return response;
    }

    DWORD status_code = 0;
    DWORD status_size = sizeof(status_code);
    WinHttpQueryHeaders(handle,
                        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_size,
                        WINHTTP_NO_HEADER_INDEX);
    response.status_code = static_cast<int>(status_code);

    DWORD header_size = 0;
    WinHttpQueryHeaders(handle, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                        WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &header_size,
                        WINHTTP_NO_HEADER_INDEX);
    if (header_size > 0) {
      std::wstring raw(header_size / sizeof(wchar_t), L'\0');
      if (WinHttpQueryHeaders(handle, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                              WINHTTP_HEADER_NAME_BY_INDEX, raw.data(),
                              &header_size, WINHTTP_NO_HEADER_INDEX)) {
        response.headers = wide_to_utf8(trim_windows_wstring(raw));
      }
    }

    while (true) {
      if (aborted()) {
        response.canceled = true;
        break;
      }
      DWORD available = 0;
      if (!WinHttpQueryDataAvailable(handle, &available)) {
        response.error = winhttp_error("WinHttpQueryDataAvailable");
        break;
      }
      if (available == 0) {
        break;
      }
      std::string chunk(available, '\0');
      DWORD read = 0;
      if (!WinHttpReadData(handle, chunk.data(), available, &read)) {
        response.error = winhttp_error("WinHttpReadData");
        break;
      }
      chunk.resize(read);
      if (streaming) {
        if (on_chunk) {
          on_chunk(chunk);
        }
      } else {
        response.body.append(chunk);
      }
    }

    WinHttpCloseHandle(handle);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    return response;
  }
};

}  // namespace

std::wstring utf8_to_wide(std::string_view utf8) {
  if (utf8.empty()) {
    return {};
  }
  int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                 static_cast<int>(utf8.size()), nullptr, 0);
  if (size <= 0) {
    size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                               static_cast<int>(utf8.size()), nullptr, 0);
    if (size <= 0) {
      return {};
    }
  }
  std::wstring wide(static_cast<std::size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                      wide.data(), size);
  return wide;
}

std::string wide_to_utf8(std::wstring_view wide) {
  if (wide.empty()) {
    return {};
  }
  int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(),
                                 static_cast<int>(wide.size()), nullptr, 0,
                                 nullptr, nullptr);
  if (size <= 0) {
    return {};
  }
  std::string utf8(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                      utf8.data(), size, nullptr, nullptr);
  return utf8;
}

std::string path_to_utf8(const Path& path) {
  return wide_to_utf8(path.native());
}

Path path_from_utf8(std::string_view utf8) {
  return Path(utf8_to_wide(utf8));
}

Path resolve_config_dir() {
  std::wstring base = get_env_wide(L"LOCALAPPDATA");
  if (base.empty()) {
    const std::wstring profile = get_env_wide(L"USERPROFILE");
    if (!profile.empty()) {
      base = profile + L"\\AppData\\Local";
    }
  }
  if (base.empty()) {
    return Path();
  }
  return Path(base) / L"Kantoku";
}

Path executable_dir() {
  std::wstring buffer(32768, L'\0');
  const DWORD length =
      GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
  if (length == 0 || length >= buffer.size()) {
    return Path();
  }
  buffer.resize(length);
  return Path(buffer).parent_path();
}

Path resolve_data_dir(const Path& workspace) {
  Path base = workspace;
  if (base.empty()) {
    base = std::filesystem::current_path();
  }
  Path data_dir = base / L".kantoku";
  std::error_code ec;
  Path absolute = std::filesystem::absolute(data_dir, ec);
  if (ec) {
    return data_dir.lexically_normal();
  }
  return absolute.lexically_normal();
}

bool ensure_directory(const Path& path) {
  std::error_code ec;
  if (std::filesystem::exists(path, ec)) {
    return std::filesystem::is_directory(path, ec);
  }
  return std::filesystem::create_directories(path, ec) || !ec;
}

bool path_exists(const Path& path) {
  std::error_code ec;
  return std::filesystem::exists(path, ec);
}

bool open_in_default_app(const Path& path, std::string* error) {
  const HINSTANCE result = ShellExecuteW(nullptr, L"open", path.c_str(),
                                         nullptr, nullptr, SW_SHOWNORMAL);
  const auto code = reinterpret_cast<INT_PTR>(result);
  if (code > 32) {
    return true;
  }
  if (error != nullptr) {
    *error = "failed to open " + path_to_utf8(path) + " (ShellExecute error " +
             std::to_string(code) + ")";
  }
  return false;
}

bool reveal_in_file_manager(const Path& path, std::string* error) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    if (error != nullptr) {
      *error = "path does not exist: " + path_to_utf8(path);
    }
    return false;
  }
  const std::wstring arguments = L"/select,\"" + path.native() + L"\"";
  const HINSTANCE result = ShellExecuteW(nullptr, L"open", L"explorer.exe",
                                         arguments.c_str(), nullptr,
                                         SW_SHOWNORMAL);
  const auto code = reinterpret_cast<INT_PTR>(result);
  if (code > 32) {
    return true;
  }
  if (error != nullptr) {
    *error = "failed to open file manager for " + path_to_utf8(path) +
             " (ShellExecute error " + std::to_string(code) + ")";
  }
  return false;
}

std::string os_name() { return "windows"; }

FileLock::~FileLock() { release(); }

FileLock::FileLock(FileLock&& other) noexcept : handle_(other.handle_) {
  other.handle_ = nullptr;
}

FileLock& FileLock::operator=(FileLock&& other) noexcept {
  if (this != &other) {
    release();
    handle_ = other.handle_;
    other.handle_ = nullptr;
  }
  return *this;
}

bool FileLock::acquire(const Path& path, Mode mode, bool blocking) {
  release();

  HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return false;
  }

  DWORD flags = 0;
  if (mode == Mode::Exclusive) {
    flags |= LOCKFILE_EXCLUSIVE_LOCK;
  }
  if (!blocking) {
    flags |= LOCKFILE_FAIL_IMMEDIATELY;
  }

  OVERLAPPED overlapped{};
  if (!LockFileEx(handle, flags, 0, MAXDWORD, MAXDWORD, &overlapped)) {
    CloseHandle(handle);
    return false;
  }

  handle_ = handle;
  return true;
}

void FileLock::release() {
  if (handle_ == nullptr) {
    return;
  }
  HANDLE handle = static_cast<HANDLE>(handle_);
  OVERLAPPED overlapped{};
  UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &overlapped);
  CloseHandle(handle);
  handle_ = nullptr;
}

std::optional<std::string> get_env(std::string_view name) {
  const std::wstring wide_name = utf8_to_wide(name);
  const std::wstring value = get_env_wide(wide_name.c_str());
  if (value.empty()) {
    if (GetEnvironmentVariableW(wide_name.c_str(), nullptr, 0) == 0) {
      return std::nullopt;
    }
  }
  return wide_to_utf8(value);
}

std::string expand_env_references(std::string_view text, bool* missing) {
  if (missing != nullptr) {
    *missing = false;
  }
  std::string result;
  result.reserve(text.size());
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t start = text.find("${", pos);
    if (start == std::string_view::npos) {
      result.append(text.substr(pos));
      break;
    }
    result.append(text.substr(pos, start - pos));
    const std::size_t end = text.find('}', start + 2);
    if (end == std::string_view::npos) {
      result.append(text.substr(start));
      break;
    }
    const std::string_view name = text.substr(start + 2, end - start - 2);
    const auto value = get_env(name);
    if (value.has_value()) {
      result.append(*value);
    } else {
      result.append(text.substr(start, end - start + 1));
      if (missing != nullptr) {
        *missing = true;
      }
    }
    pos = end + 1;
  }
  return result;
}

std::optional<std::string> read_opencode_auth_key(
    const std::filesystem::path& auth_path, std::string_view provider_name) {
  std::error_code code;
  if (auth_path.empty() || !std::filesystem::exists(auth_path, code)) {
    return std::nullopt;
  }
  std::ifstream stream(auth_path, std::ios::binary);
  if (!stream) {
    return std::nullopt;
  }
  try {
    const auto document = nlohmann::json::parse(stream);
    if (!document.is_object()) {
      return std::nullopt;
    }
    const std::string key_name(provider_name);
    if (!document.contains(key_name) || !document.at(key_name).is_object()) {
      return std::nullopt;
    }
    const auto& entry = document.at(key_name);
    if (entry.contains("key") && entry.at("key").is_string()) {
      const auto secret = entry.at("key").get<std::string>();
      if (!secret.empty()) {
        return secret;
      }
    }
  } catch (const std::exception&) {
    return std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::string> resolve_opencode_secret(
    std::string_view provider_name) {
  if (provider_name.empty()) {
    provider_name = "opencode";
  }
  if (provider_name == "opencode-go") {
    if (const auto env_key = get_env("OPENCODE_GO_API_KEY");
        env_key.has_value() && !env_key->empty()) {
      return env_key;
    }
  }
  if (provider_name == "opencode") {
    if (const auto env_key = get_env("OPENCODE_API_KEY");
        env_key.has_value() && !env_key->empty()) {
      return env_key;
    }
  }

  std::vector<std::filesystem::path> candidates;
  if (const auto xdg = get_env("XDG_DATA_HOME");
      xdg.has_value() && !xdg->empty()) {
    candidates.push_back(path_from_utf8(*xdg) / "opencode" / "auth.json");
  }
  if (const auto userprofile = get_env("USERPROFILE");
      userprofile.has_value() && !userprofile->empty()) {
    candidates.push_back(path_from_utf8(*userprofile) / ".local" / "share" /
                         "opencode" / "auth.json");
  }
  if (const auto localappdata = get_env("LOCALAPPDATA");
      localappdata.has_value() && !localappdata->empty()) {
    candidates.push_back(path_from_utf8(*localappdata) / "opencode" /
                         "auth.json");
  }
  for (const auto& candidate : candidates) {
    if (const auto secret = read_opencode_auth_key(candidate, provider_name);
        secret.has_value()) {
      return secret;
    }
  }
  return std::nullopt;
}

std::optional<std::string> resolve_secret(std::string_view spec) {
  if (spec.rfind("env:", 0) == 0) {
    return get_env(spec.substr(4));
  }
  if (spec.rfind("cred:", 0) == 0) {
    return credential_store_read(spec.substr(5));
  }
  if (spec == "opencode") {
    return resolve_opencode_secret("opencode");
  }
  if (spec.rfind("opencode:", 0) == 0) {
    return resolve_opencode_secret(spec.substr(9));
  }
  if (spec.size() >= 4 && spec.substr(0, 2) == "${" && spec.back() == '}') {
    return get_env(spec.substr(2, spec.size() - 3));
  }
  if (!spec.empty()) {
    return get_env(spec);
  }
  return std::nullopt;
}

bool credential_store_write(std::string_view target, std::string_view secret) {
  if (target.empty() || secret.size() > CRED_MAX_CREDENTIAL_BLOB_SIZE) {
    return false;
  }
  const std::wstring wide_target = credential_target(target);
  std::wstring user = L"kantoku";

  CREDENTIALW credential{};
  credential.Type = CRED_TYPE_GENERIC;
  credential.TargetName = const_cast<LPWSTR>(wide_target.c_str());
  credential.UserName = const_cast<LPWSTR>(user.c_str());
  credential.CredentialBlobSize = static_cast<DWORD>(secret.size());
  credential.CredentialBlob =
      reinterpret_cast<LPBYTE>(const_cast<char*>(secret.data()));
  credential.Persist = CRED_PERSIST_LOCAL_MACHINE;

  return CredWriteW(&credential, 0) == TRUE;
}

std::optional<std::string> credential_store_read(std::string_view target) {
  if (target.empty()) {
    return std::nullopt;
  }
  const std::wstring wide_target = credential_target(target);
  PCREDENTIALW credential = nullptr;
  if (!CredReadW(wide_target.c_str(), CRED_TYPE_GENERIC, 0, &credential)) {
    return std::nullopt;
  }
  std::string secret(reinterpret_cast<const char*>(credential->CredentialBlob),
                     credential->CredentialBlobSize);
  CredFree(credential);
  return secret;
}

bool credential_store_delete(std::string_view target) {
  if (target.empty()) {
    return false;
  }
  const std::wstring wide_target = credential_target(target);
  return CredDeleteW(wide_target.c_str(), CRED_TYPE_GENERIC, 0) == TRUE;
}

std::string redact_secrets(std::string_view text,
                           const std::vector<std::string>& known_secrets) {
  std::string result(text);
  for (const auto& secret : known_secrets) {
    if (!secret.empty()) {
      result = replace_all(std::move(result), secret, "[REDACTED]");
    }
  }
  return apply_secret_patterns(std::move(result));
}

bool contains_secret_like_value(std::string_view text) {
  return redact_secrets(text) != text;
}

std::unique_ptr<IHttpClient> make_http_client() {
  return std::make_unique<WinHttpClient>();
}

}  // namespace kantoku::platform
