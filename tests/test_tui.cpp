#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/task/task.h"
#include "platform/platform.h"
#include "tui/ansi.h"
#include "tui/app.h"
#include "tui/commands.h"
#include "tui/input.h"
#include "tui/local_host.h"
#include "tui/model.h"
#include "tui/overlay.h"
#include "tui/renderer.h"
#include "tui/screen.h"
#include "test_support.h"

namespace {

using namespace kantoku::tui;

// ---- Fixtures / helpers --------------------------------------------------

TuiModel sample_model() {
  TuiModel model;
  model.header.workspace = "D:/ws/Kantoku";
  model.header.project = "kantoku";
  model.header.model = "gpt-demo";
  model.header.mode = "Supervise";
  model.header.supervisor_tokens = 18400;
  model.header.worker_tokens = 142000;
  model.header.cache_rate = 0.84;
  model.header.context_used = 45000;
  model.header.context_limit = 100000;

  model.workspaces = {
      WorkspaceView{"D:/ws/Kantoku", true, true},
      WorkspaceView{"D:/ws/Other", true, false},
  };
  model.projects = {
      ProjectView{"kantoku", "kantoku", "Ship the TUI", true, 2},
      ProjectView{"research", "research", "", false, 0},
  };

  SessionView root;
  root.id = "s1";
  root.title = "Auth Refactor";
  root.project = "kantoku";
  root.status = SessionStatus::Working;
  root.current = true;
  root.pinned = true;

  SessionView child;
  child.id = "s2";
  child.title = "Bug Triage";
  child.project = "kantoku";
  child.status = SessionStatus::NeedsAttention;
  child.unread = 2;
  child.parent_id = "s1";
  child.depth = 1;

  SessionView docs;
  docs.id = "s3";
  docs.title = "Docs";
  docs.project = "research";
  docs.status = SessionStatus::Idle;

  model.sessions = {root, child, docs};
  model.timeline = {
      TimelineView{TimelineKind::User, "You",
                   "Auth リファクタリングを進めて", "", "e1", false, false},
      TimelineView{TimelineKind::Supervisor, "Supervisor",
                   "4 カードに分割して投入した。", "", "e2", false, false},
      TimelineView{TimelineKind::Tool, "dispatch (4 jobs)",
                   "queued T-12.1 .. T-12.4", "", "e3", true, false},
      TimelineView{TimelineKind::Assistant, "Kantoku",
                   "T-12.1 and T-12.2 are done.", "", "e4", false, false},
      TimelineView{TimelineKind::Escalation, "E-03 (T-12.3)",
                   "Build failed twice (LNK2019).", "", "E-03", false, false},
  };
  model.tasks = {
      TaskView{"T-12", "Auth refactor", "running", 2, 4, ""},
      TaskView{"T-12.1", "Split store", "done", 1, 1, ""},
  };
  model.attention = {
      AttentionView{AttentionView::Kind::Escalation, "E-03", "T-12.3",
                    "Build failed twice (LNK2019)", "pin-dep / revert / stop",
                    "open"},
  };
  model.mcp_servers = {McpServerView{"local", "connected", 6, true}};
  model.workers = {WorkerView{"J-44", "opencode", "running", 18000}};
  model.models = {"gpt-demo", "claude-demo"};
  return model;
}

KeyEvent make_key(KeyType type) {
  KeyEvent key;
  key.type = type;
  return key;
}

KeyEvent character(std::string text) {
  KeyEvent key;
  key.type = KeyType::Character;
  key.text = std::move(text);
  return key;
}

KeyEvent control(char letter) {
  KeyEvent key;
  key.type = KeyType::Control;
  key.control = letter;
  key.ctrl = true;
  return key;
}

void type_text(TuiApp& app, std::string_view text) {
  std::size_t offset = 0;
  while (offset < text.size()) {
    const Utf8Glyph glyph = decode_utf8_at(text, offset);
    if (glyph.bytes == 0) {
      break;
    }
    app.handle_key(character(encode_utf8(glyph.codepoint)));
    offset += static_cast<std::size_t>(glyph.bytes);
  }
}

bool any_line_contains(const ScreenBuffer& screen, std::string_view needle) {
  for (const std::string& line : screen.lines()) {
    if (line.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

bool has_reverse_cell(const ScreenBuffer& screen) {
  for (int row = 0; row < screen.height(); ++row) {
    for (int column = 0; column < screen.width(); ++column) {
      if (screen.at(column, row).style.reverse) {
        return true;
      }
    }
  }
  return false;
}

// ---- Virtual screen: applies the ANSI subset emitted by ansi.cpp ---------

std::vector<int> numeric_params(std::string_view text) {
  std::vector<int> values;
  int current = 0;
  bool digits = false;
  for (char ch : text) {
    if (ch >= '0' && ch <= '9') {
      current = current * 10 + (ch - '0');
      digits = true;
    } else if (ch == ';') {
      values.push_back(digits ? current : 0);
      current = 0;
      digits = false;
    }
  }
  if (digits) {
    values.push_back(current);
  }
  return values;
}

void apply_ansi(ScreenBuffer& screen, std::string_view text) {
  int row = 0;
  int column = 0;
  std::size_t offset = 0;
  while (offset < text.size()) {
    if (text[offset] == '\x1b') {
      if (offset + 1 < text.size() && text[offset + 1] == '[') {
        std::size_t end = offset + 2;
        while (end < text.size() &&
               !(text[end] >= 0x40 && text[end] <= 0x7E)) {
          ++end;
        }
        if (end >= text.size()) {
          break;
        }
        const char final_byte = text[end];
        const std::string parameters(
            text.substr(offset + 2, end - (offset + 2)));
        const std::vector<int> values = numeric_params(parameters);
        if (final_byte == 'H') {
          row = (values.size() > 0 ? values[0] : 1) - 1;
          column = (values.size() > 1 ? values[1] : 1) - 1;
        } else if (final_byte == 'J' && !values.empty() && values[0] == 2) {
          screen.clear();
        }
        offset = end + 1;
        continue;
      }
      ++offset;
      continue;
    }

    const Utf8Glyph glyph = decode_utf8_at(text, offset);
    if (glyph.bytes == 0) {
      break;
    }
    if (glyph.codepoint >= 0x20 && glyph.codepoint != 0x7F) {
      screen.put(column, row, encode_utf8(glyph.codepoint));
      column += std::max(1, codepoint_width(glyph.codepoint));
    }
    offset += static_cast<std::size_t>(glyph.bytes);
  }
}

void check_diff_round_trip(const std::vector<ScreenBuffer>& frames) {
  ScreenBuffer virtual_screen(frames.front().width(), frames.front().height());
  ScreenBuffer previous = virtual_screen;
  for (const ScreenBuffer& frame : frames) {
    if (previous.width() != frame.width() ||
        previous.height() != frame.height()) {
      virtual_screen.resize(frame.width(), frame.height());
      virtual_screen.clear();
      previous = ScreenBuffer(frame.width(), frame.height());
    }
    const DiffFrame diff = diff_screens(previous, frame);
    apply_ansi(virtual_screen, ansi::serialize(diff));
    CHECK_EQ(virtual_screen.lines(), frame.lines());
    previous = frame;
  }
}

// ---- Tests --------------------------------------------------------------

void run_screen_tests() {
  ScreenBuffer buffer(10, 3);
  buffer.put(0, 0, "hello");
  CHECK_EQ(buffer.row_text(0), "hello");
  buffer.put(1, 1, "日本語");
  CHECK_EQ(display_width("日本語"), 6);
  CHECK_EQ(display_width("abc"), 3);
  CHECK_EQ(buffer.row_text(1), " 日本語");
  CHECK_EQ(buffer.at(1, 1).text, "日");
  CHECK(buffer.at(2, 1).continuation);
  CHECK_EQ(truncate_to_width("日本語", 4), "日本");

  buffer.resize(5, 2);
  CHECK_EQ(buffer.width(), 5);
  CHECK_EQ(buffer.height(), 2);
  CHECK_EQ(buffer.row_text(0), "hello");

  ScreenBuffer wide(5, 1);
  wide.put(3, 0, "日");
  CHECK_EQ(wide.row_text(0), "   日");
  wide.resize(4, 1);
  CHECK_EQ(wide.row_text(0), "");

  const std::vector<std::string> wrapped = wrap_text("hello world", 5);
  CHECK_EQ(wrapped.size(), static_cast<std::size_t>(2));
  CHECK_EQ(wrapped[0], "hello");
  CHECK_EQ(wrapped[1], "world");

  const std::vector<std::string> cjk = wrap_text("日本語です", 5);
  CHECK_EQ(cjk.size(), static_cast<std::size_t>(3));
  CHECK_EQ(cjk[0], "日本");
  CHECK_EQ(cjk[1], "語で");
  CHECK_EQ(cjk[2], "す");

  ScreenBuffer boxed(8, 4);
  boxed.box(0, 0, 8, 4, true);
  CHECK_EQ(boxed.at(0, 0).text, "╔");
  CHECK_EQ(boxed.at(7, 3).text, "╝");
  CHECK_EQ(boxed.at(1, 0).text, "═");
}

void run_diff_tests() {
  ScreenBuffer a(20, 3);
  ScreenBuffer b(20, 3);
  CHECK(diff_screens(a, b).empty());

  Style bold;
  bold.bold = true;
  b.put(5, 1, "hey", bold);
  DiffFrame diff = diff_screens(a, b);
  CHECK_EQ(diff.runs.size(), static_cast<std::size_t>(1));
  CHECK_EQ(diff.runs[0].row, 1);
  CHECK_EQ(diff.runs[0].column, 5);
  CHECK_EQ(diff.runs[0].text, "hey");
  CHECK(diff.runs[0].style.bold);

  // Unchanged text after the changed run stays out of the diff.
  b.put(0, 0, "aa");
  b.put(8, 1, "zz");
  diff = diff_screens(a, b);
  CHECK_EQ(diff.runs.size(), static_cast<std::size_t>(3));

  // Style-only changes are emitted too.
  ScreenBuffer styled = a;
  styled.put(0, 0, "x", bold);
  diff = diff_screens(a, styled);
  CHECK_EQ(diff.runs.size(), static_cast<std::size_t>(1));
  CHECK(diff.runs[0].style.bold);

  // A size change forces a full redraw.
  ScreenBuffer smaller(10, 2);
  smaller.put(0, 0, "abc");
  diff = diff_screens(a, smaller);
  CHECK(!diff.empty());

  std::vector<ScreenBuffer> frames;
  ScreenBuffer first(30, 6);
  first.put(0, 0, "hello");
  first.put(3, 2, "日本語");
  Style red;
  red.fg = Color::Red;
  first.put(10, 4, "styled", red);
  frames.push_back(first);

  ScreenBuffer second = first;
  second.put(1, 0, "H");
  second.put(10, 4, "STYLED", red);
  second.put(20, 5, "tail");
  frames.push_back(second);

  ScreenBuffer third(20, 3);
  third.put(0, 1, "resized", red);
  frames.push_back(third);

  check_diff_round_trip(frames);
}

void run_diff_writer_tests() {
  ScreenBuffer first(12, 3);
  first.put(0, 0, "abc");
  ScreenBuffer second = first;
  second.put(0, 0, "abd");

  std::string output;
  DiffWriter writer([&](std::string_view chunk) { output.append(chunk); });
  writer.begin();
  CHECK(output.find("\x1b[?1049h") != std::string::npos);
  CHECK(output.find("\x1b[?25l") != std::string::npos);
  const std::size_t after_begin = output.size();
  writer.render(first);
  CHECK(output.size() > after_begin);
  const std::size_t after_first = output.size();
  writer.render(first);
  CHECK_EQ(output.size(), after_first);
  writer.render(second);
  CHECK(output.size() > after_first);
  writer.end();
  CHECK(output.find("\x1b[?1049l") != std::string::npos);
}

void run_input_parser_tests() {
  std::vector<KeyEvent> keys = parse_keys("a");
  CHECK_EQ(keys.size(), static_cast<std::size_t>(1));
  CHECK(keys[0].type == KeyType::Character);
  CHECK_EQ(keys[0].text, "a");

  keys = parse_keys("\x1b[A");
  CHECK_EQ(keys.size(), static_cast<std::size_t>(1));
  CHECK(keys[0].type == KeyType::Up);

  keys = parse_keys("\x1b[1;5C");
  CHECK(keys[0].type == KeyType::Right);
  CHECK(keys[0].ctrl);

  keys = parse_keys("\x1b[3~");
  CHECK(keys[0].type == KeyType::Delete);

  keys = parse_keys("\x1b[6~");
  CHECK(keys[0].type == KeyType::PageDown);

  keys = parse_keys("\t");
  CHECK(keys[0].type == KeyType::Tab);

  keys = parse_keys("\x1b");
  CHECK(keys[0].type == KeyType::Escape);

  keys = parse_keys("日");
  CHECK(keys[0].type == KeyType::Character);
  CHECK_EQ(keys[0].text, "日");

  keys = parse_keys("\x13");
  CHECK(keys[0].type == KeyType::Control);
  CHECK_EQ(keys[0].control, 'S');

  keys = parse_keys("\x1bx");
  CHECK(keys[0].type == KeyType::Character);
  CHECK(keys[0].alt);
  CHECK_EQ(keys[0].text, "x");

  KeyParser parser;
  CHECK(parser.feed("\x1b[").empty());
  const std::vector<KeyEvent> rest = parser.feed("A");
  CHECK_EQ(rest.size(), static_cast<std::size_t>(1));
  CHECK(rest[0].type == KeyType::Up);
}

void run_app_input_tests() {
  TuiApp app(sample_model(), 80, 24);
  type_text(app, "hello");
  CHECK_EQ(app.input(), "hello");

  app.handle_key(make_key(KeyType::Left));
  type_text(app, "X");
  CHECK_EQ(app.input(), "hellXo");
  app.handle_key(make_key(KeyType::Backspace));
  CHECK_EQ(app.input(), "hello");
  app.handle_key(make_key(KeyType::End));

  type_text(app, " 日本");
  CHECK_EQ(app.input(), "hello 日本");
  app.handle_key(make_key(KeyType::Backspace));
  CHECK_EQ(app.input(), "hello 日");

  AppAction action = app.handle_key(make_key(KeyType::Enter));
  CHECK(action.kind == AppActionKind::SubmitPrompt);
  CHECK_EQ(action.text, "hello 日");
  CHECK(app.input().empty());
  CHECK(!app.model().timeline.empty());
  CHECK(app.model().timeline.back().kind == TimelineKind::User);

  app.handle_key(make_key(KeyType::Up));
  CHECK_EQ(app.input(), "hello 日");
  app.handle_key(make_key(KeyType::Down));
  CHECK(app.input().empty());

  type_text(app, "steer me");
  action = app.handle_key(control('S'));
  CHECK(action.kind == AppActionKind::SteerPrompt);
  CHECK_EQ(action.text, "steer me");

  // Typed commands with an argument act immediately once the palette has
  // prefilled the command.
  TuiApp command_app(sample_model(), 100, 30);
  type_text(command_app, "/");
  type_text(command_app, "model");
  command_app.handle_key(make_key(KeyType::Enter));
  CHECK_EQ(command_app.input(), "/model ");
  type_text(command_app, "gpt-demo");
  const AppAction command_action =
      command_app.handle_key(make_key(KeyType::Enter));
  CHECK(command_action.kind == AppActionKind::ExecuteCommand);
  CHECK_EQ(command_action.command, "model.select");
  CHECK_EQ(command_action.argument, "gpt-demo");

  type_text(app, "line one");
  KeyEvent ctrl_enter = make_key(KeyType::Enter);
  ctrl_enter.ctrl = true;
  app.handle_key(ctrl_enter);
  type_text(app, "line two");
  CHECK(app.input().find('\n') != std::string::npos);

  const int scroll_before = app.timeline_scroll_from_bottom();
  app.handle_key(make_key(KeyType::PageUp));
  CHECK(app.timeline_scroll_from_bottom() > scroll_before);
  app.handle_key(make_key(KeyType::PageDown));
  CHECK_EQ(app.timeline_scroll_from_bottom(), scroll_before);

  KeyEvent resize;
  resize.type = KeyType::Resize;
  resize.width = 50;
  resize.height = 20;
  app.handle_key(resize);
  CHECK_EQ(app.columns(), 50);
  CHECK_EQ(app.rows(), 20);
}

void run_app_focus_tests() {
  TuiApp app(sample_model(), 100, 30);
  CHECK(app.focus() == FocusPane::Input);
  app.handle_key(make_key(KeyType::Tab));
  CHECK(app.focus() == FocusPane::Sessions);
  app.handle_key(make_key(KeyType::Down));
  AppAction action = app.handle_key(make_key(KeyType::Enter));
  CHECK(action.kind == AppActionKind::ExecuteCommand);
  CHECK_EQ(action.command, "session.focus");
  CHECK_EQ(action.argument, "s2");
  CHECK(app.model().sessions[1].current);

  app.handle_key(make_key(KeyType::Tab));
  CHECK(app.focus() == FocusPane::Timeline);
  app.handle_key(make_key(KeyType::Home));
  CHECK_EQ(app.timeline_selected(), 0);
  app.handle_key(make_key(KeyType::Down));
  app.handle_key(make_key(KeyType::Down));
  CHECK_EQ(app.timeline_selected(), 2);
  const bool before = app.model().timeline[2].expanded;
  app.handle_key(make_key(KeyType::Enter));
  CHECK(app.model().timeline[2].expanded != before);

  // Enter on an escalation opens the triage overlay.
  app.handle_key(make_key(KeyType::Home));
  for (int step = 0; step < 4; ++step) {
    app.handle_key(make_key(KeyType::Down));
  }
  CHECK_EQ(app.timeline_selected(), 4);
  app.handle_key(make_key(KeyType::Enter));
  CHECK(app.active_overlay() != nullptr);
  if (app.active_overlay() != nullptr) {
    CHECK(app.active_overlay()->kind == OverlayKind::Triage);
  }
  app.handle_key(make_key(KeyType::Escape));
  CHECK(app.active_overlay() != nullptr);
  CHECK(app.active_overlay()->filter.empty());
  app.handle_key(make_key(KeyType::Escape));
  CHECK(app.active_overlay() == nullptr);

  app.handle_key(make_key(KeyType::Tab));
  CHECK(app.focus() == FocusPane::Input);

  app.handle_key(make_key(KeyType::Tab));
  app.handle_key(control('C'));
  CHECK(app.focus() == FocusPane::Input);
}

void run_app_quit_tests() {
  TuiApp app;
  AppAction action = app.handle_key(control('Q'));
  CHECK(action.kind == AppActionKind::Quit);

  TuiApp app2;
  type_text(app2, "abc");
  app2.handle_key(control('C'));
  CHECK(app2.input().empty());
  action = app2.handle_key(control('C'));
  CHECK(action.kind == AppActionKind::Quit);
}

void run_overlay_tests() {
  const TuiRenderer renderer;
  for (const CommandSpec& spec : command_specs()) {
    const std::string name(spec.name);
    if (name == "quit" || name == "steer" || name == "followup" ||
        name == "clear" || name == "help") {
      continue;
    }
    TuiApp app(sample_model(), 100, 30);
    app.execute_command_line("/" + name);
    CHECK(app.active_overlay() != nullptr);
    if (app.active_overlay() == nullptr) {
      continue;
    }
    const std::optional<OverlayKind> expected = overlay_kind_for_command(name);
    CHECK(expected.has_value());
    if (expected.has_value()) {
      CHECK(app.active_overlay()->kind == *expected);
    }
    const ScreenBuffer screen = renderer.render(app);
    CHECK(any_line_contains(screen, app.active_overlay()->title));
    CHECK(screen.at(0, 0).style.dim);
    app.handle_key(make_key(KeyType::Escape));
    CHECK(app.active_overlay() == nullptr);
  }

  // Every overlay kind renders cleanly at several sizes.
  for (OverlayKind kind : {OverlayKind::CommandPalette, OverlayKind::Workspace,
                           OverlayKind::Tree, OverlayKind::Project,
                           OverlayKind::Move, OverlayKind::Connect,
                           OverlayKind::Pin, OverlayKind::Tasks,
                           OverlayKind::Graph, OverlayKind::Triage,
                           OverlayKind::Mcp, OverlayKind::Prune,
                           OverlayKind::Compact, OverlayKind::Branch,
                           OverlayKind::Resume, OverlayKind::Model,
                           OverlayKind::Help, OverlayKind::Error}) {
    TuiApp app(sample_model(), 100, 30);
    app.push_overlay(make_overlay(kind, app.model(), "s1"));
    const ScreenBuffer screen = renderer.render(app);
    CHECK_EQ(screen.width(), 100);
    CHECK_EQ(screen.height(), 30);
    CHECK(any_line_contains(screen, app.active_overlay()->title));
    app.close_overlay();
    CHECK(app.active_overlay() == nullptr);
  }
}

void run_palette_tests() {
  TuiApp app(sample_model(), 100, 30);
  type_text(app, "/");
  CHECK(app.active_overlay() != nullptr);
  CHECK(app.active_overlay()->kind == OverlayKind::CommandPalette);

  type_text(app, "tasks");
  AppAction action = app.handle_key(make_key(KeyType::Enter));
  CHECK(action.kind == AppActionKind::None);
  CHECK(app.active_overlay() != nullptr);
  CHECK(app.active_overlay()->kind == OverlayKind::Tasks);

  // Escape with a non-empty filter clears the filter first.
  TuiApp app2(sample_model(), 100, 30);
  type_text(app2, "/");
  type_text(app2, "res");
  CHECK_EQ(app2.active_overlay()->filter, "res");
  app2.handle_key(make_key(KeyType::Escape));
  CHECK(app2.active_overlay() != nullptr);
  CHECK(app2.active_overlay()->filter.empty());
  app2.handle_key(make_key(KeyType::Escape));
  CHECK(app2.active_overlay() == nullptr);

  // Argument-taking commands drop into the input instead of running blind.
  TuiApp app3(sample_model(), 100, 30);
  type_text(app3, "/");
  type_text(app3, "resume");
  action = app3.handle_key(make_key(KeyType::Enter));
  CHECK(action.kind == AppActionKind::None);
  CHECK(app3.active_overlay() == nullptr);
  CHECK_EQ(app3.input(), "/resume ");

  // Unknown commands produce an error overlay.
  TuiApp app4(sample_model(), 100, 30);
  app4.execute_command_line("/nope");
  CHECK(app4.active_overlay() != nullptr);
  CHECK(app4.active_overlay()->kind == OverlayKind::Error);
}

void run_overlay_selection_tests() {
  TuiApp app(sample_model(), 100, 30);
  app.execute_command_line("/tasks");
  AppAction action = app.handle_key(make_key(KeyType::Enter));
  CHECK(action.kind == AppActionKind::ExecuteCommand);
  CHECK_EQ(action.command, "task.open");
  CHECK_EQ(action.argument, "T-12");
  CHECK(app.active_overlay() == nullptr);

  TuiApp pin_app(sample_model(), 100, 30);
  pin_app.execute_command_line("/pin");
  action = pin_app.handle_key(make_key(KeyType::Enter));
  CHECK(action.kind == AppActionKind::ExecuteCommand);
  CHECK_EQ(action.command, "pin.toggle");
  CHECK(pin_app.active_overlay() != nullptr);
  CHECK(pin_app.active_overlay()->show_checks);

  TuiApp move_app(sample_model(), 100, 30);
  move_app.execute_command_line("/move");
  action = move_app.handle_key(make_key(KeyType::Enter));
  CHECK(action.kind == AppActionKind::ExecuteCommand);
  CHECK_EQ(action.command, "session.move");
  CHECK(action.argument.find("s1") != std::string::npos);
}

void run_renderer_tests() {
  const TuiRenderer renderer;
  TuiApp app(sample_model(), 100, 30);
  ScreenBuffer screen = renderer.render(app);
  CHECK_EQ(screen.width(), 100);
  CHECK_EQ(screen.height(), 30);

  CHECK(any_line_contains(screen, "Kantoku"));
  CHECK(any_line_contains(screen, "D:/ws/Kantoku"));
  CHECK(any_line_contains(screen, "gpt-demo"));
  CHECK(any_line_contains(screen, "Supervise"));
  CHECK(any_line_contains(screen, "cache"));
  CHECK(any_line_contains(screen, "Sessions"));
  CHECK(any_line_contains(screen, "Timeline"));
  CHECK(any_line_contains(screen, "Auth Refactor"));
  CHECK(any_line_contains(screen, "Bug Triage"));
  CHECK(any_line_contains(screen, "dispatch (4 jobs)"));
  CHECK(any_line_contains(screen, "[folded]"));
  CHECK(any_line_contains(screen, "ESCALATION"));
  CHECK(any_line_contains(screen, "Tasks"));
  CHECK(any_line_contains(screen, "3/5 done"));
  CHECK(any_line_contains(screen, "Enter: send"));
  CHECK(any_line_contains(screen, "›"));

  // The session status symbols are rendered.
  bool saw_working = false;
  bool saw_attention = false;
  for (const std::string& line : screen.lines()) {
    if (line.find("●") != std::string::npos) {
      saw_working = true;
    }
    if (line.find("!") != std::string::npos &&
        line.find("Bug Triage") != std::string::npos) {
      saw_attention = true;
    }
  }
  CHECK(saw_working);
  CHECK(saw_attention);

  // The input cursor is drawn as a reverse-video cell.
  TuiApp input_app(sample_model(), 100, 30);
  type_text(input_app, "abc");
  const ScreenBuffer input_screen = renderer.render(input_app);
  CHECK(has_reverse_cell(input_screen));

  // Narrow terminal hides the session panel but still renders the timeline.
  TuiApp narrow(sample_model(), 45, 16);
  const ScreenBuffer narrow_screen = renderer.render(narrow);
  CHECK_EQ(narrow_screen.width(), 45);
  CHECK(any_line_contains(narrow_screen, "Timeline"));
  CHECK(any_line_contains(narrow_screen, "ESCALATION"));

  // Tiny terminals degrade to a message instead of drawing out of bounds.
  TuiApp tiny(sample_model(), 20, 5);
  const ScreenBuffer tiny_screen = renderer.render(tiny);
  CHECK(any_line_contains(tiny_screen, "Terminal too small"));

  // Resizing reflows the layout.
  TuiApp resized(sample_model(), 120, 40);
  ScreenBuffer large = renderer.render(resized);
  CHECK_EQ(large.width(), 120);
  CHECK_EQ(large.height(), 40);
  resized.resize(60, 18);
  ScreenBuffer small = renderer.render(resized);
  CHECK_EQ(small.width(), 60);
  CHECK_EQ(small.height(), 18);
  CHECK(!small.lines().empty());
}

void run_local_host_tests() {
  namespace fs = std::filesystem;
  const fs::path root = fs::path(KANTOKU_TEST_TEMP_DIR) / "local-host";
  std::error_code code;
  fs::remove_all(root, code);
  fs::create_directories(root, code);
  const fs::path data_dir = root / ".kantoku";

  auto session = kantoku::session::Session::create_in(
      data_dir, "Test Session", kantoku::platform::path_to_utf8(root));
  session.append_message("user", "hello from the session");
  session.append_message("assistant", "hi there");
  session.save();

  kantoku::task::TaskStore store(data_dir);
  std::string error;
  CHECK(store.initialize(&error));
  kantoku::task::Task task;
  task.id = "T-1";
  task.title = "Demo task";
  task.status = kantoku::task::TaskStatus::Ready;
  store.create_task(task, &error);
  const auto escalation = store.create_escalation(
      "T-1", "Which way?", "Pick a direction", {"left", "right"},
      nlohmann::json::object(), &error);

  LocalHostOptions options;
  options.workspace = root;
  options.data_dir = data_dir;
  LocalTuiHost host(options);
  CHECK(host.initialize(&error));
  TuiModel model;
  host.load(model);

  CHECK_EQ(model.sessions.size(), static_cast<std::size_t>(1));
  CHECK_EQ(model.sessions[0].title, "Test Session");
  CHECK(!model.timeline.empty());
  CHECK_EQ(model.tasks.size(), static_cast<std::size_t>(1));
  CHECK_EQ(model.attention.size(), static_cast<std::size_t>(1));

  host.on_command(model, UiCommand{"pin.toggle",
                                   "session:" + model.sessions[0].id});
  CHECK(fs::exists(data_dir / "tui-state.json"));
  host.on_command(model, UiCommand{"model.select", "test-model"});

  // Pins and the selected model survive a restart.
  LocalTuiHost second(options);
  CHECK(second.initialize(&error));
  TuiModel reloaded;
  second.load(reloaded);
  CHECK(reloaded.sessions[0].pinned);
  CHECK_EQ(reloaded.header.model, "test-model");

  // Shell passthrough appends a folded tool entry.
  const std::size_t before = model.timeline.size();
  host.on_prompt(model, "!echo KANTOKU_TUI_SHELL", false);
  CHECK(model.timeline.size() > before);
  CHECK(model.timeline.back().kind == TimelineKind::Tool);
  CHECK(model.timeline.back().body.find("KANTOKU_TUI_SHELL") !=
        std::string::npos);

  // Answering an escalation removes it from the attention list.
  if (!escalation.id.empty()) {
    host.on_command(model, UiCommand{"triage.resolve", escalation.id});
    const auto answered = store.get_escalation(escalation.id);
    CHECK(answered.has_value());
    if (answered.has_value()) {
      CHECK(answered->answered);
    }
  }

  // Demo mode seeds content when the workspace is empty.
  const fs::path demo_root = root / "demo";
  fs::create_directories(demo_root, code);
  LocalHostOptions demo_options;
  demo_options.workspace = demo_root;
  demo_options.data_dir = demo_root / ".kantoku";
  demo_options.demo = true;
  LocalTuiHost demo_host(demo_options);
  CHECK(demo_host.initialize(&error));
  TuiModel demo_model;
  demo_host.load(demo_model);
  CHECK(!demo_model.sessions.empty());
  CHECK(!demo_model.timeline.empty());
  CHECK(!demo_model.tasks.empty());

  TuiApp demo_app(demo_model, 100, 30);
  const ScreenBuffer demo_screen = TuiRenderer().render(demo_app);
  CHECK(any_line_contains(demo_screen, "Auth Refactor"));
  CHECK(any_line_contains(demo_screen, "ESCALATION"));
}

void run_local_host_move_persistence_tests() {
  namespace fs = std::filesystem;
  const fs::path root = fs::path(KANTOKU_TEST_TEMP_DIR) / "local-host-move";
  std::error_code code;
  fs::remove_all(root, code);
  fs::create_directories(root, code);
  const fs::path data_dir = root / ".kantoku";

  auto parent = kantoku::session::Session::create_in(
      data_dir, "Parent Session", kantoku::platform::path_to_utf8(root));
  CHECK(parent.save());

  auto child = kantoku::session::Session::create_in(
      data_dir, "Child Session", kantoku::platform::path_to_utf8(root));
  child.header().parentSessionId = parent.header().id;
  CHECK(child.save());

  const std::string parent_id = parent.header().id;
  const std::string child_id = child.header().id;
  const fs::path child_path = child.path();

  LocalHostOptions options;
  options.workspace = root;
  options.data_dir = data_dir;

  std::string error;
  LocalTuiHost host(options);
  CHECK(host.initialize(&error));
  TuiModel model;
  host.load(model);

  auto find_session = [](const TuiModel& m,
                         const std::string& id) -> const SessionView* {
    for (const SessionView& s : m.sessions) {
      if (s.id == id) {
        return &s;
      }
    }
    return nullptr;
  };

  const SessionView* child_before = find_session(model, child_id);
  CHECK(child_before != nullptr);
  if (child_before != nullptr) {
    CHECK_EQ(child_before->parent_id, parent_id);
    CHECK_EQ(child_before->depth, 1);
  }

  // Detach child session to workspace root via session.move.
  host.on_command(model, UiCommand{"session.move", child_id + " __root__"});
  host.refresh(model);

  const SessionView* child_after = find_session(model, child_id);
  CHECK(child_after != nullptr);
  if (child_after != nullptr) {
    CHECK(child_after->parent_id.empty());
    CHECK_EQ(child_after->depth, 0);
  }

  // Reload the session file directly and verify header().parentSessionId is empty.
  auto reloaded_session = kantoku::session::Session::load(child_path, &error);
  CHECK(reloaded_session.has_value());
  if (reloaded_session.has_value()) {
    CHECK(reloaded_session->header().parentSessionId.empty());
  }

  // Reload in a fresh LocalTuiHost and verify the detached state persists.
  LocalTuiHost reloaded_host(options);
  CHECK(reloaded_host.initialize(&error));
  TuiModel reloaded_model;
  reloaded_host.load(reloaded_model);

  const SessionView* child_reloaded = find_session(reloaded_model, child_id);
  CHECK(child_reloaded != nullptr);
  if (child_reloaded != nullptr) {
    CHECK(child_reloaded->parent_id.empty());
    CHECK_EQ(child_reloaded->depth, 0);
  }
}

}  // namespace

int run_tui_tests() {
  run_screen_tests();
  run_diff_tests();
  run_diff_writer_tests();
  run_input_parser_tests();
  run_app_input_tests();
  run_app_focus_tests();
  run_app_quit_tests();
  run_overlay_tests();
  run_palette_tests();
  run_overlay_selection_tests();
  run_renderer_tests();
  run_local_host_tests();
  run_local_host_move_persistence_tests();
  return kantoku_test::failures();
}
