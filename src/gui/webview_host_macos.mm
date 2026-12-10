// macOS WKWebView host shell (minimal skeleton).
//
// Builds only on Apple platforms when KANTOKU_ENABLE_GUI=ON. The page talks
// to the core through `window.kantoku.send(...)`; native code replies with
// `window.kantoku.receive(...)`.

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

#include <string>

#include "gui/webview_host.h"

namespace kantoku::gui {
namespace {

NSString* to_nsstring(const std::string& utf8) {
  return [NSString stringWithUTF8String:utf8.c_str()];
}

}  // namespace

// WKScriptMessageHandler subclass holding a pointer to the host's callback.
// The host owns the handler and outlives the web view.
@interface KantokuScriptMessageHandler : NSObject <WKScriptMessageHandler>
@property(nonatomic, assign) std::function<void(const std::string&)>* callback;
@end

@implementation KantokuScriptMessageHandler
- (void)userContentController:(WKUserContentController*)controller
      didReceiveScriptMessage:(WKScriptMessage*)message {
  (void)controller;
  if (self.callback == nullptr || *self.callback == nullptr) {
    return;
  }
  if ([message.body isKindOfClass:[NSString class]]) {
    NSString* body = (NSString*)message.body;
    (*self.callback)(std::string([body UTF8String]));
  }
}
@end

class MacWebViewHost final : public IWebViewHost {
 public:
  ~MacWebViewHost() override { stop(); }

  bool start(const WebViewOptions& options, std::string* error) override {
    @autoreleasepool {
      (void)error;
      [NSApplication sharedApplication];
      [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

      NSRect frame = NSMakeRect(0, 0, options.width, options.height);
      window_ = [[NSWindow alloc]
          initWithContentRect:frame
                    styleMask:(NSWindowStyleMaskTitled |
                               NSWindowStyleMaskClosable |
                               NSWindowStyleMaskResizable)
                      backing:NSBackingStoreBuffered
                        defer:NO];
      [window_ setTitle:to_nsstring(options.title)];

      WKWebViewConfiguration* configuration =
          [[WKWebViewConfiguration alloc] init];
      WKUserContentController* controller =
          [[WKUserContentController alloc] init];
      handler_ = [[KantokuScriptMessageHandler alloc] init];
      handler_.callback = &message_handler_;
      [controller addScriptMessageHandler:handler_ name:@"kantoku"];

      // Expose the page-side half of the bridge.
      NSString* bootstrap =
          @"window.kantoku = window.kantoku || {};"
           "window.kantoku.send = function(message) {"
           "  window.webkit.messageHandlers.kantoku.postMessage("
           "    typeof message === 'string' ? message : JSON.stringify(message));"
           "};";
      WKUserScript* script =
          [[WKUserScript alloc] initWithSource:bootstrap
                                 injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                              forMainFrameOnly:YES];
      [controller addUserScript:script];
      [configuration setUserContentController:controller];

      web_view_ =
          [[WKWebView alloc] initWithFrame:frame configuration:configuration];
      [window_ setContentView:web_view_];
      [window_ makeKeyAndOrderFront:nil];
      [NSApp activateIgnoringOtherApps:YES];

      if (!options.url.empty()) {
        NSURL* url = [NSURL URLWithString:to_nsstring(options.url)];
        if (url != nil) {
          [web_view_ loadRequest:[NSURLRequest requestWithURL:url]];
        }
      } else if (!options.html.empty()) {
        [web_view_ loadHTMLString:to_nsstring(options.html) baseURL:nil];
      }
      return true;
    }
  }

  void set_message_handler(
      std::function<void(const std::string&)> handler) override {
    message_handler_ = std::move(handler);
  }

  bool post_message(const std::string& json) override {
    if (web_view_ == nil) {
      return false;
    }
    // `json` is a JSON document, which is also a valid JS expression.
    NSString* script = [NSString
        stringWithFormat:@"if (window.kantoku && window.kantoku.receive) "
                          "window.kantoku.receive(%@);",
                         to_nsstring(json)];
    [web_view_ evaluateJavaScript:script completionHandler:nil];
    return true;
  }

  int run() override {
    [NSApp run];
    return 0;
  }

  void stop() override {
    if (window_ != nil) {
      [window_ close];
      window_ = nil;
    }
    web_view_ = nil;
    [NSApp stop:nil];
  }

 private:
  NSWindow* window_ = nil;
  WKWebView* web_view_ = nil;
  KantokuScriptMessageHandler* handler_ = nil;
  std::function<void(const std::string&)> message_handler_;
};

std::unique_ptr<IWebViewHost> make_webview_host() {
  return std::make_unique<MacWebViewHost>();
}

}  // namespace kantoku::gui
