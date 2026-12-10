// Linux WebKitGTK host shell (minimal skeleton).
//
// Builds only on Unix when KANTOKU_ENABLE_GUI=ON and webkit2gtk-4.1 is
// available. The page talks to the core through `window.kantoku.send(...)`;
// native code replies with `window.kantoku.receive(...)`.

#ifndef _WIN32

#include <gtk/gtk.h>
#include <jsc/jsc.h>
#include <webkit2/webkit2.h>

#include <string>
#include <utility>

#include "gui/webview_host.h"

namespace kantoku::gui {
namespace {

constexpr const char kBootstrap[] =
    "window.kantoku = window.kantoku || {};"
    "window.kantoku.send = function(message) {"
    "  window.webkit.messageHandlers.kantoku.postMessage("
    "    typeof message === 'string' ? message : JSON.stringify(message));"
    "};";

}  // namespace

class WebKitGtkHost final : public IWebViewHost {
 public:
  ~WebKitGtkHost() override { stop(); }

  bool start(const WebViewOptions& options, std::string* error) override {
    int argc = 1;
    char name[] = "kantoku-gui";
    char* argv_data[] = {name, nullptr};
    char** argv = argv_data;
    if (!gtk_init_check(&argc, &argv)) {
      if (error != nullptr) {
        *error = "unable to initialize GTK (is DISPLAY set?)";
      }
      return false;
    }

    window_ = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window_), options.title.c_str());
    gtk_window_set_default_size(GTK_WINDOW(window_),
                                options.width > 0 ? options.width : 1280,
                                options.height > 0 ? options.height : 800);
    g_signal_connect(window_, "destroy",
                     G_CALLBACK(+[](GtkWidget*, gpointer) { gtk_main_quit(); }),
                     nullptr);

    manager_ = webkit_user_content_manager_new();
    webkit_user_content_manager_register_script_message_handler(manager_,
                                                                "kantoku");
    g_signal_connect(manager_, "script-message-received::kantoku",
                     G_CALLBACK(&WebKitGtkHost::on_script_message), this);

    WebKitUserScript* script = webkit_user_script_new(
        kBootstrap, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
    webkit_user_content_manager_add_script(manager_, script);
    webkit_user_script_unref(script);

    view_ = WEBKIT_WEB_VIEW(
        webkit_web_view_new_with_user_content_manager(manager_));
    gtk_container_add(GTK_CONTAINER(window_), GTK_WIDGET(view_));
    gtk_widget_show_all(window_);

    if (!options.url.empty()) {
      webkit_web_view_load_uri(view_, options.url.c_str());
    } else {
      webkit_web_view_load_html(view_, options.html.c_str(), nullptr);
    }
    return true;
  }

  void set_message_handler(
      std::function<void(const std::string&)> handler) override {
    message_handler_ = std::move(handler);
  }

  bool post_message(const std::string& json) override {
    if (view_ == nullptr) {
      return false;
    }
    const std::string script =
        "if (window.kantoku && window.kantoku.receive) "
        "window.kantoku.receive(" +
        json + ");";
    webkit_web_view_run_javascript(view_, script.c_str(), nullptr, nullptr,
                                   nullptr);
    return true;
  }

  int run() override {
    gtk_main();
    return 0;
  }

  void stop() override {
    if (window_ != nullptr) {
      gtk_widget_destroy(window_);
      window_ = nullptr;
      view_ = nullptr;
    }
    if (manager_ != nullptr) {
      g_object_unref(manager_);
      manager_ = nullptr;
    }
  }

 private:
  static void on_script_message(WebKitUserContentManager* manager,
                                WebKitJavascriptResult* result,
                                gpointer user_data) {
    (void)manager;
    auto* self = static_cast<WebKitGtkHost*>(user_data);
    JSCValue* value = webkit_javascript_result_get_js_value(result);
    gchar* text = jsc_value_to_string(value);
    if (text != nullptr && self->message_handler_) {
      self->message_handler_(std::string(text));
    }
    g_free(text);
  }

  GtkWidget* window_ = nullptr;
  WebKitWebView* view_ = nullptr;
  WebKitUserContentManager* manager_ = nullptr;
  std::function<void(const std::string&)> message_handler_;
};

std::unique_ptr<IWebViewHost> make_webview_host() {
  return std::make_unique<WebKitGtkHost>();
}

}  // namespace kantoku::gui

#endif  // !_WIN32
