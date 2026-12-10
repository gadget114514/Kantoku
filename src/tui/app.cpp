#include "tui/app.h"

#include <algorithm>

#include "tui/commands.h"
#include "tui/screen.h"

namespace kantoku::tui {
namespace {

int visible_count(const Overlay& overlay) {
  return static_cast<int>(visible_overlay_indices(overlay).size());
}

}  // namespace

TuiApp::TuiApp(TuiModel model, int columns, int rows)
    : model_(std::move(model)), columns_(std::max(1, columns)),
      rows_(std::max(1, rows)) {
  for (std::size_t index = 0; index < model_.sessions.size(); ++index) {
    if (model_.sessions[index].current) {
      session_selected_ = static_cast<int>(index);
      break;
    }
  }
  if (!model_.timeline.empty()) {
    timeline_selected_ = static_cast<int>(model_.timeline.size()) - 1;
  }
}

void TuiApp::resize(int columns, int rows) {
  columns_ = std::max(1, columns);
  rows_ = std::max(1, rows);
}

void TuiApp::set_model(TuiModel model) {
  model_ = std::move(model);
  session_selected_ = std::clamp(
      session_selected_, 0,
      std::max(0, static_cast<int>(model_.sessions.size()) - 1));
  timeline_selected_ = std::clamp(
      timeline_selected_, 0,
      std::max(0, static_cast<int>(model_.timeline.size()) - 1));
}

const Overlay* TuiApp::active_overlay() const {
  return overlays_.empty() ? nullptr : &overlays_.back();
}

Overlay* TuiApp::active_overlay() {
  return overlays_.empty() ? nullptr : &overlays_.back();
}

void TuiApp::set_status(std::string status) {
  model_.status = std::move(status);
}

void TuiApp::append_timeline(TimelineView entry) {
  model_.timeline.push_back(std::move(entry));
  timeline_selected_ = static_cast<int>(model_.timeline.size()) - 1;
  timeline_scroll_from_bottom_ = 0;
}

void TuiApp::push_overlay(Overlay overlay) {
  overlay.selected = 0;
  overlay.scroll = 0;
  overlays_.push_back(std::move(overlay));
}

void TuiApp::close_overlay() {
  if (!overlays_.empty()) {
    overlays_.pop_back();
  }
}

AppAction TuiApp::handle_key(const KeyEvent& key) {
  AppAction action;
  if (key.type == KeyType::Resize) {
    resize(key.width, key.height);
    return action;
  }
  if (is_control(key, 'Q')) {
    quit_requested_ = true;
    return AppAction::quit();
  }

  if (!overlays_.empty()) {
    handle_overlay_key(key, &action);
  } else {
    switch (focus_) {
      case FocusPane::Input:
        handle_input_key(key, &action);
        break;
      case FocusPane::Sessions:
        handle_sessions_key(key, &action);
        break;
      case FocusPane::Timeline:
        handle_timeline_key(key, &action);
        break;
    }
  }

  if (quit_requested_ && action.kind == AppActionKind::None) {
    return AppAction::quit();
  }
  return action;
}

void TuiApp::handle_overlay_key(const KeyEvent& key, AppAction* action) {
  if (overlays_.empty()) {
    return;
  }
  Overlay& overlay = overlays_.back();

  if (key.type == KeyType::Escape || is_control(key, 'C')) {
    if (key.type == KeyType::Escape && overlay.filterable &&
        !overlay.filter.empty()) {
      overlay.filter.clear();
      overlay.selected = 0;
      overlay.scroll = 0;
      return;
    }
    close_overlay();
    return;
  }

  switch (key.type) {
    case KeyType::Up:
      if (overlay.items.empty()) {
        overlay.scroll = std::max(0, overlay.scroll - 1);
      } else {
        move_overlay_selection(-1);
      }
      break;
    case KeyType::Down:
      if (overlay.items.empty()) {
        ++overlay.scroll;
      } else {
        move_overlay_selection(1);
      }
      break;
    case KeyType::PageUp:
      if (overlay.items.empty()) {
        overlay.scroll = std::max(0, overlay.scroll - 10);
      } else {
        move_overlay_selection(-10);
      }
      break;
    case KeyType::PageDown:
      if (overlay.items.empty()) {
        overlay.scroll += 10;
      } else {
        move_overlay_selection(10);
      }
      break;
    case KeyType::Home:
      overlay.selected = 0;
      overlay.scroll = 0;
      break;
    case KeyType::End:
      overlay.selected = std::max(0, visible_count(overlay) - 1);
      break;
    case KeyType::Tab:
      move_overlay_selection(1);
      break;
    case KeyType::BackTab:
      move_overlay_selection(-1);
      break;
    case KeyType::Enter:
      activate_overlay_item(action);
      break;
    case KeyType::Backspace:
      if (overlay.filterable && !overlay.filter.empty()) {
        const std::size_t previous =
            utf8_prev(overlay.filter, overlay.filter.size());
        overlay.filter.erase(previous);
        overlay.selected = 0;
        overlay.scroll = 0;
      }
      break;
    case KeyType::Character:
      if (overlay.filterable) {
        overlay.filter += key.text;
        overlay.selected = 0;
        overlay.scroll = 0;
      }
      break;
    default:
      break;
  }
}

void TuiApp::move_overlay_selection(int delta) {
  if (overlays_.empty()) {
    return;
  }
  Overlay& overlay = overlays_.back();
  const int count = visible_count(overlay);
  if (count == 0) {
    overlay.selected = 0;
    return;
  }
  overlay.selected = std::clamp(overlay.selected + delta, 0, count - 1);
}

void TuiApp::activate_overlay_item(AppAction* action) {
  if (overlays_.empty()) {
    return;
  }
  Overlay& overlay = overlays_.back();
  if (overlay.kind == OverlayKind::CommandPalette) {
    activate_palette_item(action);
    return;
  }

  OverlayItem* item = selected_overlay_item(overlay);
  if (item == nullptr) {
    return;
  }
  const std::string id = item->id;

  switch (overlay.kind) {
    case OverlayKind::Workspace:
      *action = AppAction::execute("workspace.open", id);
      close_overlay();
      break;
    case OverlayKind::Tree:
      *action = AppAction::execute("session.focus", id);
      close_overlay();
      break;
    case OverlayKind::Project:
      *action = AppAction::execute(id == "__new__" ? "project.new"
                                                   : "project.open",
                                   id == "__new__" ? std::string() : id);
      close_overlay();
      break;
    case OverlayKind::Move:
      *action = AppAction::execute("session.move",
                                   overlay.context + " " + id);
      close_overlay();
      break;
    case OverlayKind::Connect:
      *action = AppAction::execute("session.connect",
                                   overlay.context + " " + id);
      close_overlay();
      break;
    case OverlayKind::Pin:
      item->checked = !item->checked;
      *action = AppAction::execute("pin.toggle", id);
      break;
    case OverlayKind::Tasks:
      *action = AppAction::execute("task.open", id);
      close_overlay();
      break;
    case OverlayKind::Triage:
      *action = AppAction::execute("triage.resolve", id);
      close_overlay();
      break;
    case OverlayKind::Mcp:
      item->checked = !item->checked;
      *action = AppAction::execute("mcp.toggle", id);
      break;
    case OverlayKind::Prune:
      *action = AppAction::execute("context.prune", id);
      close_overlay();
      break;
    case OverlayKind::Compact:
      if (id == "compact") {
        *action = AppAction::execute("context.compact");
      }
      close_overlay();
      break;
    case OverlayKind::Branch:
      *action = AppAction::execute("session.branch", id);
      close_overlay();
      break;
    case OverlayKind::Resume:
      *action = AppAction::execute("session.resume", id);
      close_overlay();
      break;
    case OverlayKind::Model:
      *action = AppAction::execute("model.select", id);
      close_overlay();
      break;
    case OverlayKind::Help:
    case OverlayKind::Graph:
    case OverlayKind::Error:
      close_overlay();
      break;
    case OverlayKind::CommandPalette:
      break;
  }
}

void TuiApp::activate_palette_item(AppAction* action) {
  if (overlays_.empty()) {
    return;
  }
  Overlay& overlay = overlays_.back();
  const OverlayItem* item = selected_overlay_item(overlay);
  if (item == nullptr) {
    return;
  }
  const std::string name = item->id;
  const CommandSpec* spec = find_command(name);
  close_overlay();
  if (spec != nullptr && spec->takes_argument) {
    input_ = "/" + name + " ";
    cursor_ = input_.size();
    focus_ = FocusPane::Input;
    return;
  }
  open_command(name, {}, action);
}

void TuiApp::open_command(std::string_view name, std::string_view args,
                          AppAction* action) {
  const std::string command(name);
  const std::string argument = trim_copy(args);

  if (command == "quit") {
    quit_requested_ = true;
    return;
  }
  if (command == "clear") {
    model_.timeline.clear();
    timeline_selected_ = 0;
    timeline_scroll_from_bottom_ = 0;
    set_status("timeline cleared");
    return;
  }
  if (command == "steer" || command == "followup") {
    if (argument.empty()) {
      push_overlay(make_error_overlay("/" + command + " needs text"));
      return;
    }
    *action = command == "steer" ? AppAction::steer(argument)
                                 : AppAction::submit(argument);
    return;
  }
  if (command == "help") {
    push_overlay(make_help_overlay());
    return;
  }

  // Commands with an argument act immediately instead of opening a picker.
  if (!argument.empty()) {
    if (command == "workspace") {
      *action = AppAction::execute("workspace.open", argument);
      return;
    }
    if (command == "project") {
      *action = AppAction::execute("project.open", argument);
      return;
    }
    if (command == "resume") {
      *action = AppAction::execute("session.resume", argument);
      return;
    }
    if (command == "model") {
      *action = AppAction::execute("model.select", argument);
      return;
    }
    if (command == "pin") {
      *action = AppAction::execute("pin.toggle", argument);
      return;
    }
    if (command == "branch") {
      *action = AppAction::execute("session.branch", argument);
      return;
    }
    if (command == "prune") {
      *action = AppAction::execute("context.prune", argument);
      return;
    }
  }

  const std::optional<OverlayKind> kind = overlay_kind_for_command(command);
  if (!kind.has_value()) {
    push_overlay(make_error_overlay("Unknown command: /" + command));
    return;
  }
  push_overlay(make_overlay(*kind, model_, argument));
}

bool TuiApp::execute_command_line(std::string_view line) {
  std::string text = trim_copy(line);
  if (text.empty()) {
    return false;
  }
  if (text.front() == '/') {
    text.erase(0, 1);
  }
  const std::size_t space = text.find(' ');
  const std::string name = text.substr(0, space);
  const std::string args =
      space == std::string::npos ? std::string() : trim_copy(text.substr(space + 1));
  AppAction ignored;
  open_command(name, args, &ignored);
  return true;
}

void TuiApp::handle_input_key(const KeyEvent& key, AppAction* action) {
  if (is_control(key, 'C')) {
    if (!input_.empty()) {
      input_.clear();
      cursor_ = 0;
    } else {
      quit_requested_ = true;
    }
    return;
  }

  switch (key.type) {
    case KeyType::Character:
      if (input_.empty() && key.text == "/") {
        push_overlay(make_command_palette());
        return;
      }
      insert_text(key.text);
      break;
    case KeyType::Enter:
      if (key.ctrl || key.shift) {
        insert_text("\n");
        return;
      }
      if (!input_.empty()) {
        submit_input(false, action);
      }
      break;
    case KeyType::Control:
      if (key.control == 'S') {
        if (!input_.empty()) {
          submit_input(true, action);
        }
      } else if (key.control == 'J') {
        insert_text("\n");
      } else if (key.control == 'A') {
        move_cursor_home();
      } else if (key.control == 'E') {
        move_cursor_end();
      } else if (key.control == 'U') {
        input_.erase(0, cursor_);
        cursor_ = 0;
      } else if (key.control == 'K') {
        input_.erase(cursor_);
      }
      break;
    case KeyType::Backspace:
      erase_before_cursor();
      break;
    case KeyType::Delete:
      erase_at_cursor();
      break;
    case KeyType::Left:
      move_cursor_left(key.ctrl);
      break;
    case KeyType::Right:
      move_cursor_right(key.ctrl);
      break;
    case KeyType::Home:
      move_cursor_home();
      break;
    case KeyType::End:
      move_cursor_end();
      break;
    case KeyType::Up:
      navigate_history(-1);
      break;
    case KeyType::Down:
      navigate_history(1);
      break;
    case KeyType::PageUp:
      scroll_timeline(5);
      break;
    case KeyType::PageDown:
      scroll_timeline(-5);
      break;
    case KeyType::Tab:
      cycle_focus(false);
      break;
    case KeyType::BackTab:
      cycle_focus(true);
      break;
    case KeyType::Escape:
      if (!input_.empty()) {
        input_.clear();
        cursor_ = 0;
      } else {
        timeline_scroll_from_bottom_ = 0;
      }
      break;
    default:
      break;
  }
}

void TuiApp::handle_sessions_key(const KeyEvent& key, AppAction* action) {
  if (is_control(key, 'C')) {
    focus_ = FocusPane::Input;
    return;
  }
  const int count = static_cast<int>(model_.sessions.size());
  switch (key.type) {
    case KeyType::Up:
      session_selected_ = std::max(0, session_selected_ - 1);
      break;
    case KeyType::Down:
      session_selected_ = std::min(std::max(0, count - 1), session_selected_ + 1);
      break;
    case KeyType::PageUp:
      session_selected_ = std::max(0, session_selected_ - 5);
      break;
    case KeyType::PageDown:
      session_selected_ =
          std::min(std::max(0, count - 1), session_selected_ + 5);
      break;
    case KeyType::Home:
      session_selected_ = 0;
      break;
    case KeyType::End:
      session_selected_ = std::max(0, count - 1);
      break;
    case KeyType::Enter:
      if (session_selected_ >= 0 && session_selected_ < count) {
        for (std::size_t index = 0; index < model_.sessions.size(); ++index) {
          model_.sessions[index].current =
              static_cast<int>(index) == session_selected_;
        }
        const SessionView& session =
            model_.sessions[static_cast<std::size_t>(session_selected_)];
        set_status("session: " +
                   (session.title.empty() ? session.id : session.title));
        *action = AppAction::execute("session.focus", session.id);
      }
      break;
    case KeyType::Tab:
      cycle_focus(false);
      break;
    case KeyType::BackTab:
      cycle_focus(true);
      break;
    case KeyType::Escape:
      focus_ = FocusPane::Input;
      break;
    default:
      break;
  }
}

void TuiApp::handle_timeline_key(const KeyEvent& key, AppAction* action) {
  (void)action;
  if (is_control(key, 'C')) {
    focus_ = FocusPane::Input;
    return;
  }
  const int count = static_cast<int>(model_.timeline.size());
  switch (key.type) {
    case KeyType::Up:
      timeline_selected_ = std::max(0, timeline_selected_ - 1);
      break;
    case KeyType::Down:
      timeline_selected_ = std::min(std::max(0, count - 1),
                                    timeline_selected_ + 1);
      break;
    case KeyType::PageUp:
      timeline_selected_ = std::max(0, timeline_selected_ - 10);
      break;
    case KeyType::PageDown:
      timeline_selected_ = std::min(std::max(0, count - 1),
                                    timeline_selected_ + 10);
      break;
    case KeyType::Home:
      timeline_selected_ = 0;
      break;
    case KeyType::End:
      timeline_selected_ = std::max(0, count - 1);
      break;
    case KeyType::Enter:
      if (timeline_selected_ >= 0 && timeline_selected_ < count) {
        TimelineView& entry =
            model_.timeline[static_cast<std::size_t>(timeline_selected_)];
        if (entry.kind == TimelineKind::Tool) {
          entry.expanded = !entry.expanded;
        } else if (entry.kind == TimelineKind::Escalation ||
                   entry.kind == TimelineKind::Triage) {
          push_overlay(make_overlay(OverlayKind::Triage, model_,
                                    entry.source_id));
        }
      }
      break;
    case KeyType::Tab:
      cycle_focus(false);
      break;
    case KeyType::BackTab:
      cycle_focus(true);
      break;
    case KeyType::Escape:
      focus_ = FocusPane::Input;
      break;
    default:
      break;
  }
}

void TuiApp::insert_text(std::string_view text) {
  input_.insert(cursor_, text);
  cursor_ += text.size();
}

void TuiApp::erase_before_cursor() {
  if (cursor_ == 0) {
    return;
  }
  const std::size_t previous = utf8_prev(input_, cursor_);
  input_.erase(previous, cursor_ - previous);
  cursor_ = previous;
}

void TuiApp::erase_at_cursor() {
  if (cursor_ >= input_.size()) {
    return;
  }
  const std::size_t next = utf8_next(input_, cursor_);
  input_.erase(cursor_, next - cursor_);
}

void TuiApp::move_cursor_left(bool word) {
  if (cursor_ == 0) {
    return;
  }
  std::size_t target = utf8_prev(input_, cursor_);
  if (word) {
    while (target > 0 && input_[target] == ' ') {
      target = utf8_prev(input_, target);
    }
    while (target > 0 && input_[utf8_prev(input_, target)] != ' ') {
      target = utf8_prev(input_, target);
    }
  }
  cursor_ = target;
}

void TuiApp::move_cursor_right(bool word) {
  if (cursor_ >= input_.size()) {
    return;
  }
  std::size_t target = utf8_next(input_, cursor_);
  if (word) {
    while (target < input_.size() && input_[target] != ' ') {
      target = utf8_next(input_, target);
    }
    while (target < input_.size() && input_[target] == ' ') {
      target = utf8_next(input_, target);
    }
  }
  cursor_ = target;
}

void TuiApp::move_cursor_home() { cursor_ = 0; }

void TuiApp::move_cursor_end() { cursor_ = input_.size(); }

void TuiApp::submit_input(bool steer, AppAction* action) {
  if (input_.empty()) {
    return;
  }
  const std::string text = input_;
  input_.clear();
  cursor_ = 0;
  push_history(text);

  if (text.front() == '/') {
    const std::size_t space = text.find(' ');
    const std::string name = text.substr(1, space - 1);
    const std::string args =
        space == std::string::npos ? std::string()
                                  : trim_copy(text.substr(space + 1));
    open_command(name, args, action);
    return;
  }

  TimelineView entry;
  entry.kind = TimelineKind::User;
  entry.title = steer ? "You (steer)" : "You";
  entry.body = text;
  model_.timeline.push_back(std::move(entry));
  timeline_selected_ = static_cast<int>(model_.timeline.size()) - 1;
  timeline_scroll_from_bottom_ = 0;
  *action = steer ? AppAction::steer(text) : AppAction::submit(text);
}

void TuiApp::cycle_focus(bool backwards) {
  int value = static_cast<int>(focus_);
  value += backwards ? -1 : 1;
  constexpr int kCount = 3;
  value = ((value % kCount) + kCount) % kCount;
  focus_ = static_cast<FocusPane>(value);
}

void TuiApp::push_history(std::string line) {
  if (line.empty()) {
    return;
  }
  if (history_.empty() || history_.back() != line) {
    history_.push_back(std::move(line));
  }
  history_index_ = -1;
  history_draft_.clear();
}

void TuiApp::navigate_history(int direction) {
  if (history_.empty()) {
    return;
  }
  if (history_index_ == -1) {
    if (direction > 0) {
      return;
    }
    history_draft_ = input_;
    history_index_ = static_cast<int>(history_.size()) - 1;
  } else {
    const int next = history_index_ + direction;
    if (next < 0) {
      history_index_ = -1;
      input_ = history_draft_;
      cursor_ = input_.size();
      return;
    }
    if (next >= static_cast<int>(history_.size())) {
      history_index_ = -1;
      input_ = history_draft_;
      cursor_ = input_.size();
      return;
    }
    history_index_ = next;
  }
  input_ = history_[static_cast<std::size_t>(history_index_)];
  cursor_ = input_.size();
}

void TuiApp::scroll_timeline(int delta) {
  timeline_scroll_from_bottom_ =
      std::clamp(timeline_scroll_from_bottom_ + delta, 0, 100000);
}

}  // namespace kantoku::tui
