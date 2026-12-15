#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kantoku::platform {

using Path = std::filesystem::path;

std::wstring utf8_to_wide(std::string_view utf8);
std::string wide_to_utf8(std::wstring_view wide);

std::string path_to_utf8(const Path& path);
Path path_from_utf8(std::string_view utf8);

Path resolve_config_dir();
// Directory that contains the running executable. Empty when it cannot be
// resolved. Used to locate bundled helper programs (catalog loaders).
Path executable_dir();
Path resolve_data_dir(const Path& workspace);
// Folder that holds this user's secrets (API keys, auth tokens):
// %USERPROFILE%\.kantoku\private on Windows, $HOME/.kantoku/private elsewhere.
// Every agent tool is always denied access to it.
Path resolve_private_dir();
bool ensure_directory(const Path& path);
bool path_exists(const Path& path);

// Atomically writes `content` to `path` via a temporary file and rename.
// When `restrict_permissions` is true, POSIX temp files are created 0600.
bool write_file_atomic(const Path& path, std::string_view content,
                       std::string* error = nullptr,
                       bool restrict_permissions = false);

// Process-wide mutex serializing read-modify-write updates to config.json.
std::mutex& config_file_mutex();

// Truncates UTF-8 text to at most `max_bytes` without splitting a multi-byte
// code point.
std::string truncate_utf8_bytes(std::string_view text, std::size_t max_bytes);

// Canonical form used for security decisions: absolute, `..` and
// symlinks/junctions resolved where possible, Windows 8.3 short names
// expanded.
Path canonicalize_for_security(const Path& path);

// True when `path` is the private secrets folder or lies inside it. Resolves
// `..`, symlinks/junctions, case differences (Windows) and 8.3 short names.
bool path_is_in_private_dir(const Path& path);

// Best-effort check for shell command text that mentions the private folder
// (absolute path, %USERPROFILE%, %HOME%, ~, $HOME or ${HOME} forms; case- and
// separator-insensitive). Variable indirection and globs are not detected.
bool text_mentions_private_dir(std::string_view text);

// Appends the private folder to a denied-dirs list unless it is already there.
void append_private_dir_deny(std::vector<Path>* dirs);

// Opens `path` with the OS default application (editor, file manager, ...).
// Returns false and fills `error` when the request could not be started.
bool open_in_default_app(const Path& path, std::string* error = nullptr);

// Opens the OS file manager focused on `path` (reveals/selects it when the
// platform supports that). Returns false and fills `error` on failure.
bool reveal_in_file_manager(const Path& path, std::string* error = nullptr);

std::string os_name();

class FileLock {
 public:
  enum class Mode { Shared, Exclusive };

  FileLock() = default;
  ~FileLock();

  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;

  FileLock(FileLock&& other) noexcept;
  FileLock& operator=(FileLock&& other) noexcept;

  bool acquire(const Path& path, Mode mode, bool blocking = true);
  void release();
  bool held() const noexcept { return handle_ != nullptr; }

 private:
  void* handle_ = nullptr;
};

std::optional<std::string> get_env(std::string_view name);
std::string expand_env_references(std::string_view text, bool* missing = nullptr);

std::optional<std::string> resolve_secret(std::string_view spec);

bool credential_store_write(std::string_view target, std::string_view secret);
std::optional<std::string> credential_store_read(std::string_view target);
bool credential_store_delete(std::string_view target);

std::string redact_secrets(std::string_view text,
                           const std::vector<std::string>& known_secrets = {});
bool contains_secret_like_value(std::string_view text);

struct HttpRequest {
  std::string method = "GET";
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  int timeout_ms = 30000;
};

struct HttpResponse {
  int status_code = 0;
  std::string headers;
  std::string body;
  std::string error;
  bool canceled = false;

  bool ok() const {
    return error.empty() && !canceled && status_code >= 200 &&
           status_code < 300;
  }
};

using StreamCallback = std::function<void(std::string_view)>;
using AbortPredicate = std::function<bool()>;

class IHttpClient {
 public:
  virtual ~IHttpClient() = default;
  virtual HttpResponse send(const HttpRequest& request) = 0;

  virtual HttpResponse send_stream(const HttpRequest& request,
                                   const StreamCallback& on_chunk,
                                   const AbortPredicate& is_cancelled) {
    HttpResponse response = send(request);
    if (is_cancelled && is_cancelled()) {
      response.canceled = true;
      response.body.clear();
      return response;
    }
    if (on_chunk && !response.body.empty()) {
      on_chunk(response.body);
    }
    return response;
  }
};

std::unique_ptr<IHttpClient> make_http_client();

// Long-lived child process (stdio transport). The process is placed in a Job
// Object so it is killed when the handle is closed or the parent exits.
struct ChildProcessRequest {
  std::vector<std::string> argv;
  std::vector<std::pair<std::string, std::string>> env_extra;
  bool filter_environment = false;
  std::vector<std::string> env_allowlist;
  Path working_directory;
  bool create_no_window = true;
};

class IChildProcess {
 public:
  virtual ~IChildProcess() = default;

  virtual bool start(const ChildProcessRequest& request,
                     std::string* error) = 0;
  virtual bool write_stdin(std::string_view data, std::string* error) = 0;
  virtual void close_stdin() = 0;
  // Blocking reads. Return >0 bytes read, 0 on EOF, -1 on error.
  virtual int read_stdout(char* buffer, std::size_t size,
                         std::string* error) = 0;
  virtual int read_stderr(char* buffer, std::size_t size,
                         std::string* error) = 0;
  virtual bool running() const = 0;
  // Returns the exit code, or -1 when the timeout expires.
  virtual int wait_exit(int timeout_ms) = 0;
  virtual void terminate(unsigned int exit_code = 1) = 0;
  virtual unsigned int pid() const = 0;
};

std::unique_ptr<IChildProcess> make_child_process();

// Byte stream over a Windows Named Pipe (or the platform equivalent).
class IByteStream {
 public:
  virtual ~IByteStream() = default;
  virtual bool write(std::string_view data, std::string* error) = 0;
  // Blocking read. Return >0 bytes read, 0 on EOF, -1 on error.
  virtual int read(char* buffer, std::size_t size, std::string* error) = 0;
  virtual void close() = 0;
  virtual bool connected() const = 0;
};

std::unique_ptr<IByteStream> connect_named_pipe(std::string_view pipe_name,
                                               int timeout_ms,
                                               std::string* error);

}  // namespace kantoku::platform
