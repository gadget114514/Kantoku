#include <windows.h>

#include <shellapi.h>

#include <filesystem>
#include <memory>
#include <string>
#include <utility>

#include "core/rpc/rpc_dispatcher.h"
#include "gui/native_bridge.h"
#include "gui/webview_host.h"
#include "platform/platform.h"

namespace {

constexpr wchar_t kWindowClass[] = L"KantokuMainWindow";
constexpr UINT kBridgeOutputMessage = WM_APP + 1;
constexpr UINT kSmokePassMessage = WM_APP + 2;
constexpr UINT_PTR kSmokeTimerId = 1;

struct AppState {
  kantoku::gui::WebViewHost host;
  std::unique_ptr<kantoku::gui::NativeBridge> bridge;
  bool smoke_test = false;
  bool smoke_ok = false;
};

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
    case kBridgeOutputMessage: {
      std::unique_ptr<std::string> payload(
          reinterpret_cast<std::string*>(lparam));
      if (state != nullptr && payload != nullptr) {
        state->host.post_message(*payload);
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
      if (state != nullptr && state->smoke_test &&
          wparam == kSmokeTimerId && !state->smoke_ok) {
        KillTimer(hwnd, kSmokeTimerId);
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
      }
      return 0;
    case WM_DESTROY:
      if (state != nullptr && state->bridge) {
        state->bridge->stop();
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
  std::string session_selector;
  bool smoke_test = false;

  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  for (int i = 1; argv != nullptr && i < argc; ++i) {
    const std::wstring arg(argv[i]);
    if (arg == L"--dir" && i + 1 < argc) {
      workspace = std::filesystem::path(argv[++i]);
    } else if (arg == L"--session" && i + 1 < argc) {
      session_selector = kantoku::platform::wide_to_utf8(argv[++i]);
    } else if (arg == L"--smoke-test") {
      smoke_test = true;
    } else if (arg == L"--data-dir" && i + 1 < argc) {
      const std::filesystem::path explicit_dir(argv[++i]);
      data_dir = explicit_dir.filename() == L".kantoku"
                     ? explicit_dir
                     : kantoku::platform::resolve_data_dir(explicit_dir);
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
  if (data_dir.empty()) {
    data_dir = kantoku::platform::resolve_data_dir(workspace);
  }
  if (data_dir.empty()) {
    MessageBoxW(nullptr, L"Unable to resolve the data directory.", L"Kantoku",
                MB_OK | MB_ICONERROR);
    return 2;
  }
  kantoku::platform::ensure_directory(data_dir);

  const HRESULT com_result =
      CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  kantoku::rpc::RpcDispatcherOptions options;
  options.workspace = workspace;
  options.data_dir = data_dir;
  options.session_id = session_selector;
  auto dispatcher = std::make_unique<kantoku::rpc::RpcDispatcher>(options);

  WNDCLASSEXW window_class{};
  window_class.cbSize = sizeof(window_class);
  window_class.lpfnWndProc = window_proc;
  window_class.hInstance = instance;
  window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  window_class.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  window_class.hbrBackground =
      reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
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
  state.smoke_test = smoke_test;
  SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                    reinterpret_cast<LONG_PTR>(&state));
  state.bridge = std::make_unique<kantoku::gui::NativeBridge>(
      *dispatcher, hwnd, kBridgeOutputMessage,
      [hwnd, smoke_test](const std::string& message) {
        if (smoke_test &&
            message.find("\"name\":\"kantoku-core-rpc\"") !=
                std::string::npos) {
          PostMessageW(hwnd, kSmokePassMessage, 0, 0);
        }
      });
  state.bridge->start();
  state.host.set_message_handler(
      [&state](std::string message) {
        if (state.bridge) {
          state.bridge->submit(std::move(message));
        }
      });

  const std::filesystem::path user_data = data_dir / L"webview2";
  if (!state.host.initialize(hwnd, user_data.wstring())) {
    state.bridge->stop();
    DestroyWindow(hwnd);
    if (SUCCEEDED(com_result)) {
      CoUninitialize();
    }
    return 1;
  }

  ShowWindow(hwnd, SW_SHOW);
  UpdateWindow(hwnd);
  if (smoke_test) {
    SetTimer(hwnd, kSmokeTimerId, 15000, nullptr);
  }

  MSG message{};
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }

  state.bridge->stop();
  state.host.close();
  dispatcher.reset();
  if (SUCCEEDED(com_result)) {
    CoUninitialize();
  }
  if (state.smoke_test) {
    return state.smoke_ok ? 0 : 1;
  }
  return static_cast<int>(message.wParam);
}
