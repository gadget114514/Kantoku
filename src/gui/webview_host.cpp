#include "gui/webview_host_win.h"

#include <windows.h>
#include <wrl/client.h>
#include <wrl/event.h>

#include <WebView2.h>
#include <shlwapi.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cwctype>
#include <string>
#include <utility>

#include "gui/web_assets.h"
#include "platform/platform.h"

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace kantoku::gui {
namespace {

constexpr wchar_t kHostPrefix[] = L"https://kantoku.local";
constexpr wchar_t kContentSecurityPolicy[] =
    L"default-src 'none'; script-src 'self'; "
    L"style-src 'self' 'unsafe-inline'; "
    L"img-src 'self' data:; font-src 'self'; connect-src 'none'; "
    L"base-uri 'none'; form-action 'none'; frame-ancestors 'none'";

std::wstring lower_copy(std::wstring value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
  return value;
}

bool is_internal_uri(const std::wstring& uri) {
  const std::wstring lower = lower_copy(uri);
  const std::wstring prefix = lower_copy(kHostPrefix);
  if (lower.rfind(prefix, 0) != 0) {
    return false;
  }
  const std::wstring rest = lower.substr(prefix.size());
  return rest.empty() || rest.front() == L'/';
}

bool is_passthrough_scheme(const std::wstring& uri) {
  const std::wstring lower = lower_copy(uri);
  return lower.rfind(L"data:", 0) == 0 || lower.rfind(L"blob:", 0) == 0 ||
         lower.rfind(L"about:", 0) == 0;
}

}  // namespace

WebViewHost::WebViewHost() = default;

WebViewHost::~WebViewHost() { close(); }

bool WebViewHost::initialize(HWND hwnd, const std::wstring& user_data_dir) {
  if (hwnd == nullptr || closed_) {
    return false;
  }
  hwnd_ = hwnd;

  const HRESULT result = CreateCoreWebView2EnvironmentWithOptions(
      nullptr, user_data_dir.c_str(), nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [this](HRESULT environment_result,
                 ICoreWebView2Environment* environment) -> HRESULT {
            return on_environment_created(environment_result, environment);
          })
          .Get());
  if (FAILED(result)) {
    show_error(L"Unable to start the WebView2 environment", result);
    return false;
  }
  return true;
}

void WebViewHost::set_message_handler(MessageHandler handler) {
  message_handler_ = std::move(handler);
}

HRESULT WebViewHost::on_environment_created(
    HRESULT result, ICoreWebView2Environment* environment) {
  if (closed_) {
    return S_OK;
  }
  if (FAILED(result) || environment == nullptr) {
    show_error(L"Unable to create the WebView2 environment", result);
    return S_OK;
  }
  environment_ = environment;

  const HRESULT controller_result = environment_->CreateCoreWebView2Controller(
      hwnd_,
      Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
          [this](HRESULT controller_hresult,
                 ICoreWebView2Controller* controller) -> HRESULT {
            return on_controller_created(controller_hresult, controller);
          })
          .Get());
  if (FAILED(controller_result)) {
    show_error(L"Unable to create the WebView2 controller", controller_result);
  }
  return S_OK;
}

HRESULT WebViewHost::on_controller_created(
    HRESULT result, ICoreWebView2Controller* controller) {
  if (closed_) {
    return S_OK;
  }
  if (FAILED(result) || controller == nullptr) {
    show_error(L"Unable to create the WebView2 controller", result);
    return S_OK;
  }
  controller_ = controller;
  controller_->get_CoreWebView2(&webview_);
  resize();
  configure_webview();
  navigate(kHostPrefix + std::wstring(L"/index.html"));
  return S_OK;
}

void WebViewHost::configure_webview() {
  if (!webview_) {
    return;
  }

  ComPtr<ICoreWebView2Settings> settings;
  if (SUCCEEDED(webview_->get_Settings(&settings)) && settings) {
    settings->put_AreDevToolsEnabled(FALSE);
    settings->put_IsStatusBarEnabled(FALSE);
    settings->put_AreHostObjectsAllowed(FALSE);
  }

  // Everything goes through this handler: embedded assets are served and any
  // other URL is refused, so the WebView cannot reach the network.
  webview_->AddWebResourceRequestedFilter(
      L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
  webview_->add_WebResourceRequested(
      Callback<ICoreWebView2WebResourceRequestedEventHandler>(
          [this](ICoreWebView2*,
                 ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
            return handle_web_resource(args);
          })
          .Get(),
      &web_resource_token_);

  webview_->add_WebMessageReceived(
      Callback<ICoreWebView2WebMessageReceivedEventHandler>(
          [this](ICoreWebView2*,
                 ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
            LPWSTR raw = nullptr;
            const HRESULT result = args->get_WebMessageAsJson(&raw);
            if (FAILED(result)) {
              return result;
            }
            std::wstring message(raw != nullptr ? raw : L"");
            CoTaskMemFree(raw);
            if (message_handler_) {
              message_handler_(platform::wide_to_utf8(message));
            }
            return S_OK;
          })
          .Get(),
      &web_message_token_);

  webview_->add_NavigationStarting(
      Callback<ICoreWebView2NavigationStartingEventHandler>(
          [](ICoreWebView2*,
             ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
            LPWSTR raw = nullptr;
            const HRESULT result = args->get_Uri(&raw);
            if (FAILED(result)) {
              return result;
            }
            const std::wstring uri(raw != nullptr ? raw : L"");
            CoTaskMemFree(raw);
            if (!is_internal_uri(uri)) {
              args->put_Cancel(TRUE);
            }
            return S_OK;
          })
          .Get(),
      &navigation_starting_token_);

  webview_->add_NewWindowRequested(
      Callback<ICoreWebView2NewWindowRequestedEventHandler>(
          [this](ICoreWebView2* sender,
                 ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
            LPWSTR raw = nullptr;
            const HRESULT result = args->get_Uri(&raw);
            if (FAILED(result)) {
              return result;
            }
            const std::wstring uri(raw != nullptr ? raw : L"");
            CoTaskMemFree(raw);
            args->put_Handled(TRUE);
            if (sender != nullptr && is_internal_uri(uri)) {
              sender->Navigate(uri.c_str());
            }
            return S_OK;
          })
          .Get(),
      &new_window_token_);
}

HRESULT WebViewHost::handle_web_resource(
    ICoreWebView2WebResourceRequestedEventArgs* args) {
  if (args == nullptr) {
    return E_INVALIDARG;
  }
  ComPtr<ICoreWebView2WebResourceRequest> request;
  if (FAILED(args->get_Request(&request)) || !request) {
    return E_FAIL;
  }

  LPWSTR raw_uri = nullptr;
  if (FAILED(request->get_Uri(&raw_uri))) {
    return E_FAIL;
  }
  const std::wstring uri(raw_uri != nullptr ? raw_uri : L"");
  CoTaskMemFree(raw_uri);

  if (is_passthrough_scheme(uri)) {
    return S_OK;
  }
  if (!is_internal_uri(uri)) {
    const char body[] = "Forbidden";
    respond(args, 403, L"Forbidden", L"text/plain; charset=utf-8", body,
            sizeof(body) - 1, false);
    return S_OK;
  }

  std::wstring rest = uri.substr(std::wstring(kHostPrefix).size());
  const std::size_t cut = rest.find_first_of(L"?#");
  if (cut != std::wstring::npos) {
    rest.resize(cut);
  }
  std::wstring path = rest;
  while (!path.empty() && path.front() == L'/') {
    path.erase(path.begin());
  }
  if (path.empty() || path.back() == L'/') {
    path += L"index.html";
  }

  const std::string path_utf8 = platform::wide_to_utf8(path);
  if (path_utf8.find("..") != std::string::npos) {
    const char body[] = "Not found";
    respond(args, 404, L"Not Found", L"text/plain; charset=utf-8", body,
            sizeof(body) - 1, false);
    return S_OK;
  }

  const EmbeddedAsset* asset = nullptr;
  for (std::size_t i = 0; i < kEmbeddedAssetCount; ++i) {
    if (path_utf8 == kEmbeddedAssets[i].path) {
      asset = &kEmbeddedAssets[i];
      break;
    }
  }
  if (asset == nullptr) {
    const char body[] = "Not found";
    respond(args, 404, L"Not Found", L"text/plain; charset=utf-8", body,
            sizeof(body) - 1, false);
    return S_OK;
  }

  const std::string mime(asset->mime_type);
  const bool is_html = mime.rfind("text/html", 0) == 0;
  respond(args, 200, L"OK", platform::utf8_to_wide(mime), asset->data,
          asset->size, is_html);
  return S_OK;
}

void WebViewHost::respond(ICoreWebView2WebResourceRequestedEventArgs* args,
                          int status, const wchar_t* reason,
                          const std::wstring& content_type, const void* data,
                          std::size_t size, bool apply_csp) {
  if (!environment_ || args == nullptr) {
    return;
  }

  std::wstring headers = L"Content-Type: " + content_type +
                         L"\r\nCache-Control: no-store\r\n"
                         L"X-Content-Type-Options: nosniff\r\n";
  if (apply_csp) {
    headers += L"Content-Security-Policy: ";
    headers += kContentSecurityPolicy;
    headers += L"\r\n";
  }

  ComPtr<IStream> stream;
  if (size > 0) {
    stream.Attach(SHCreateMemStream(
        static_cast<const BYTE*>(data), static_cast<UINT>(size)));
  } else {
    CreateStreamOnHGlobal(nullptr, TRUE, &stream);
  }
  if (!stream) {
    CreateStreamOnHGlobal(nullptr, TRUE, &stream);
  }
  if (!stream) {
    return;
  }

  ComPtr<ICoreWebView2WebResourceResponse> response;
  if (SUCCEEDED(environment_->CreateWebResourceResponse(
          stream.Get(), status, reason, headers.c_str(), &response)) &&
      response) {
    args->put_Response(response.Get());
  }
}

void WebViewHost::navigate(const std::wstring& url) {
  if (webview_) {
    webview_->Navigate(url.c_str());
  }
}

void WebViewHost::reload() {
  if (webview_) {
    webview_->Reload();
  }
}

void WebViewHost::resize() {
  if (!controller_ || hwnd_ == nullptr) {
    return;
  }
  RECT bounds{};
  GetClientRect(hwnd_, &bounds);
  controller_->put_Bounds(bounds);
}

void WebViewHost::post_message(const std::string& json) {
  if (webview_ && !closed_) {
    webview_->PostWebMessageAsJson(platform::utf8_to_wide(json).c_str());
  }
}

void WebViewHost::close() {
  closed_ = true;
  if (controller_) {
    controller_->Close();
    controller_.Reset();
  }
  webview_.Reset();
  environment_.Reset();
}

void WebViewHost::show_error(const wchar_t* context, HRESULT result) {
  wchar_t detail[64] = L"";
  swprintf_s(detail, L"\nHRESULT: 0x%08lX",
             static_cast<unsigned long>(result));
  MessageBoxW(hwnd_, (std::wstring(context) + detail).c_str(),
              L"Kantoku", MB_OK | MB_ICONERROR);
}

}  // namespace kantoku::gui
