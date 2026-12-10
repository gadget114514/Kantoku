#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "tui/input.h"
#include "tui/model.h"
#include "tui/overlay.h"

namespace kantoku::tui {

enum class FocusPane { Input, Sessions, Timeline };

enum class AppActionKind {
  None,
  Quit,
  SubmitPrompt,
  SteerPrompt,
  ExecuteCommand,
};

struct AppAction {
  AppActionKind kind = AppActionKind::None;
  std::string text;
  std::string command;
  std::string argument;

  static AppAction none() { return {}; }
  static AppAction quit() {
    AppAction action;
    action.kind = AppActionKind::Quit;
    return action;
  }
  static AppAction submit(std::string text) {
    AppAction action;
    action.kind = AppActionKind::SubmitPrompt;
    action.text = std::move(text);
    return action;
  }
  static AppAction steer(std::string text) {
    AppAction action;
    action.kind = AppActionKind::SteerPrompt;
    action.text = std::move(text);
    return action;
  }
  static AppAction execute(std::string command, std::string argument = {}) {
    AppAction action;
    action.kind = AppActionKind::ExecuteCommand;
    action.command = std::move(command);
    action.argument = std::move(argument);
    return action;
  }
};

// Pure, terminal-independent TUI state machine.  Feed it key events and render
// the result with TuiRenderer; this makes the whole interaction testable
// against a virtual screen buffer.
class TuiApp {
 public:
  explicit TuiApp(TuiModel model = {}, int columns = 80, int rows = 24);

  void resize(int columns, int rows);
  int columns() const { return columns_; }
  int rows() const { return rows_; }

  AppAction handle_key(const KeyEvent& key);

  const TuiModel& model() const { return model_; }
  TuiModel& model() { return model_; }
  void set_model(TuiModel model);

  const std::vector<Overlay>& overlays() const { return overlays_; }
  const Overlay* active_overlay() const;
  Overlay* active_overlay();

  bool quit_requested() const { return quit_requested_; }
  void request_quit() { quit_requested_ = true; }

  const std::string& input() const { return input_; }
  std::size_t cursor() const { return cursor_; }
  FocusPane focus() const { return focus_; }
  int session_selected() const { return session_selected_; }
  int timeline_selected() const { return timeline_selected_; }
  int timeline_scroll_from_bottom() const {
    return timeline_scroll_from_bottom_;
  }

  void set_status(std::string status);
  void append_timeline(TimelineView entry);
  void push_overlay(Overlay overlay);
  void close_overlay();
  bool execute_command_line(std::string_view line);

 private:
  void handle_overlay_key(const KeyEvent& key, AppAction* action);
  void handle_input_key(const KeyEvent& key, AppAction* action);
  void handle_sessions_key(const KeyEvent& key, AppAction* action);
  void handle_timeline_key(const KeyEvent& key, AppAction* action);

  void insert_text(std::string_view text);
  void erase_before_cursor();
  void erase_at_cursor();
  void move_cursor_left(bool word);
  void move_cursor_right(bool word);
  void move_cursor_home();
  void move_cursor_end();
  void submit_input(bool steer, AppAction* action);
  void open_command(std::string_view name, std::string_view args,
                    AppAction* action);
  void activate_overlay_item(AppAction* action);
  void activate_palette_item(AppAction* action);
  void move_overlay_selection(int delta);
  void cycle_focus(bool backwards);
  void push_history(std::string line);
  void navigate_history(int direction);
  void scroll_timeline(int delta);

  TuiModel model_;
  int columns_ = 80;
  int rows_ = 24;

  std::string input_;
  std::size_t cursor_ = 0;

  FocusPane focus_ = FocusPane::Input;
  int session_selected_ = 0;
  int timeline_selected_ = 0;
  int timeline_scroll_from_bottom_ = 0;

  std::vector<Overlay> overlays_;
  std::vector<std::string> history_;
  int history_index_ = -1;
  std::string history_draft_;

  bool quit_requested_ = false;
};

}  // namespace kantoku::tui
