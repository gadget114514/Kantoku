#pragma once

#include <functional>
#include <memory>
#include <string>

namespace kantoku::gui {

// Options for the native WebView shell. The shell is intentionally thin: it
// only hosts the embedded HTML/CSS/JS frontend and bridges JSON messages to
// the C++ core (design §7.1). No local HTTP port is opened.
struct WebViewOptions {
  std::string title = "Kantoku";
  int width = 1280;
  int height = 800;
  // When `url` is non-empty it is loaded; otherwise `html` is rendered.
  std::string url;
  std::string html;
};

// In-process bridge between the OS WebView and the C++ core.
//
// Messages are JSON strings in both directions:
//   * page -> native: window.kantoku.send(jsonString)
//   * native -> page: window.kantoku.receive(jsonString)
class IWebViewHost {
 public:
  virtual ~IWebViewHost() = default;

  virtual bool start(const WebViewOptions& options, std::string* error) = 0;

  // Called on the UI thread whenever the page posts a message.
  virtual void set_message_handler(
      std::function<void(const std::string&)> handler) = 0;

  // Evaluates `window.kantoku.receive(<json>)` in the page.
  virtual bool post_message(const std::string& json) = 0;

  // Runs the platform event loop; returns the process exit code.
  virtual int run() = 0;
  virtual void stop() = 0;
};

std::unique_ptr<IWebViewHost> make_webview_host();

}  // namespace kantoku::gui
