#pragma once

// Windows WebView2 host used by kantoku.exe.  Kept in its own header so the
// shared webview_host.h stays free of WebView2 / COM types (the macOS and
// Linux shells include it too).

#include <windows.h>

#include <objbase.h>

#include <WebView2.h>
#include <wrl/client.h>

#include <cstddef>
#include <functional>
#include <string>

namespace kantoku::gui {

using MessageHandler = std::function<void(const std::string&)>;

// Windows WebView2 host.  Serves the embedded assets from the private
// `https://kantoku.local` virtual host and refuses every other URL, so the
// page never reaches the network.
class WebViewHost {
 public:
  WebViewHost();
  ~WebViewHost();

  WebViewHost(const WebViewHost&) = delete;
  WebViewHost& operator=(const WebViewHost&) = delete;

  bool initialize(HWND hwnd, const std::wstring& user_data_dir);
  void set_message_handler(MessageHandler handler);
  void post_message(const std::string& json);
  // Reloads the embedded page without recreating the WebView/window.
  void reload();
  void resize();
  void close();

 private:
  HRESULT on_environment_created(HRESULT result,
                                 ICoreWebView2Environment* environment);
  HRESULT on_controller_created(HRESULT result,
                               ICoreWebView2Controller* controller);
  void configure_webview();
  HRESULT handle_web_resource(
      ICoreWebView2WebResourceRequestedEventArgs* args);
  void respond(ICoreWebView2WebResourceRequestedEventArgs* args, int status,
               const wchar_t* reason, const std::wstring& content_type,
               const void* data, std::size_t size, bool apply_csp);
  void navigate(const std::wstring& url);
  void show_error(const wchar_t* context, HRESULT result);

  HWND hwnd_ = nullptr;
  bool closed_ = false;
  MessageHandler message_handler_;
  Microsoft::WRL::ComPtr<ICoreWebView2Environment> environment_;
  Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller_;
  Microsoft::WRL::ComPtr<ICoreWebView2> webview_;
  EventRegistrationToken web_resource_token_{};
  EventRegistrationToken web_message_token_{};
  EventRegistrationToken navigation_starting_token_{};
  EventRegistrationToken new_window_token_{};
};

}  // namespace kantoku::gui
