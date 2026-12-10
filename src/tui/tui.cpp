#include "tui/tui.h"

#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "tui/ansi.h"
#include "tui/app.h"
#include "tui/host.h"
#include "tui/local_host.h"
#include "tui/renderer.h"
#include "tui/terminal.h"

namespace kantoku::tui {

int run_tui_command(const TuiLaunchOptions& options) {
  LocalHostOptions host_options;
  host_options.workspace = options.workspace;
  host_options.data_dir = options.data_dir;
  host_options.session_selector = options.session;
  host_options.model = options.model;
  host_options.demo = options.demo;

  LocalTuiHost host(host_options);
  std::string error;
  if (!host.initialize(&error)) {
    std::cerr << "tui: " << error << "\n";
    return 2;
  }

  TuiModel model;
  host.load(model);

  std::unique_ptr<Terminal> terminal = make_terminal();
  if (terminal == nullptr || !terminal->start(&error)) {
    std::cerr << "tui: " << (error.empty() ? "terminal unavailable" : error)
              << "\n";
    return 2;
  }

  const TerminalSize initial_size = terminal->size();
  TuiApp app(std::move(model), initial_size.columns, initial_size.rows);
  TuiRenderer renderer;
  DiffWriter writer([&](std::string_view data) { terminal->write(data); });

  writer.begin();
  bool running = true;
  while (running) {
    const TerminalSize size = terminal->size();
    if (size.columns != app.columns() || size.rows != app.rows()) {
      app.resize(size.columns, size.rows);
    }
    writer.render(renderer.render(app));

    const std::optional<KeyEvent> key = terminal->read_key(250);
    if (!key.has_value()) {
      host.refresh(app.model());
      continue;
    }

    const AppAction action = app.handle_key(*key);
    switch (action.kind) {
      case AppActionKind::Quit:
        running = false;
        break;
      case AppActionKind::SubmitPrompt:
        host.on_prompt(app.model(), action.text, false);
        break;
      case AppActionKind::SteerPrompt:
        host.on_prompt(app.model(), action.text, true);
        break;
      case AppActionKind::ExecuteCommand:
        host.on_command(app.model(), UiCommand{action.command, action.argument});
        break;
      case AppActionKind::None:
        break;
    }
    host.refresh(app.model());
    if (app.quit_requested()) {
      running = false;
    }
  }
  writer.end();
  terminal->stop();
  return 0;
}

}  // namespace kantoku::tui
