#include "tui/renderer.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "tui/commands.h"
#include "tui/model.h"
#include "tui/overlay.h"

namespace kantoku::tui {
namespace {

// ---- Styles --------------------------------------------------------------

Style header_base() {
  Style style;
  style.fg = Color::BrightWhite;
  style.bg = Color::Blue;
  style.bold = true;
  return style;
}

Style header_value() {
  Style style = header_base();
  style.bold = false;
  return style;
}

Style header_accent() {
  Style style = header_base();
  style.fg = Color::BrightYellow;
  return style;
}

Style header_muted() {
  Style style = header_base();
  style.bold = false;
  style.dim = true;
  style.fg = Color::White;
  return style;
}

Style footer_base() {
  Style style;
  style.fg = Color::White;
  style.bg = Color::BrightBlack;
  return style;
}

Style footer_hint() {
  Style style = footer_base();
  style.fg = Color::BrightWhite;
  return style;
}

Style footer_status() {
  Style style = footer_base();
  style.fg = Color::BrightYellow;
  return style;
}

Style border_style() {
  Style style;
  style.fg = Color::BrightBlack;
  return style;
}

Style section_title_style() {
  Style style;
  style.fg = Color::BrightCyan;
  style.bold = true;
  return style;
}

Style dim_style() {
  Style style;
  style.fg = Color::BrightBlack;
  return style;
}

Style group_style() {
  Style style;
  style.fg = Color::Cyan;
  style.bold = true;
  return style;
}

Style accent_style() {
  Style style;
  style.fg = Color::BrightCyan;
  style.bold = true;
  return style;
}

Style selection_style() {
  Style style;
  style.fg = Color::BrightWhite;
  style.bg = Color::BrightBlack;
  style.bold = true;
  return style;
}

Style session_status_style(SessionStatus status) {
  Style style;
  switch (status) {
    case SessionStatus::Idle:
      style.fg = Color::BrightBlack;
      break;
    case SessionStatus::Working:
      style.fg = Color::BrightGreen;
      style.bold = true;
      break;
    case SessionStatus::NeedsAttention:
      style.fg = Color::BrightRed;
      style.bold = true;
      break;
    case SessionStatus::Unread:
      style.fg = Color::BrightYellow;
      break;
    case SessionStatus::Failed:
      style.fg = Color::Red;
      style.bold = true;
      break;
    case SessionStatus::Done:
      style.fg = Color::Green;
      break;
  }
  return style;
}

Style timeline_style(TimelineKind kind) {
  Style style;
  switch (kind) {
    case TimelineKind::User:
      style.fg = Color::BrightCyan;
      style.bold = true;
      break;
    case TimelineKind::Assistant:
      style.fg = Color::BrightGreen;
      style.bold = true;
      break;
    case TimelineKind::Supervisor:
      style.fg = Color::BrightMagenta;
      style.bold = true;
      break;
    case TimelineKind::Tool:
      style.fg = Color::BrightBlack;
      break;
    case TimelineKind::Notice:
      style.fg = Color::BrightBlack;
      style.dim = true;
      break;
    case TimelineKind::Escalation:
      style.fg = Color::BrightRed;
      style.bold = true;
      break;
    case TimelineKind::Triage:
      style.fg = Color::BrightYellow;
      style.bold = true;
      break;
    case TimelineKind::System:
      style.fg = Color::Cyan;
      break;
  }
  return style;
}

// ---- Small drawing helpers ----------------------------------------------

void draw_bar(ScreenBuffer& screen, int row, int width,
              const std::vector<std::pair<std::string, Style>>& left,
              std::string_view right, Style right_style, Style base) {
  screen.fill(0, row, width, 1, " ", base);
  const int right_width = display_width(right);
  const int limit = std::max(0, width - right_width - 2);
  int column = 0;
  for (const auto& piece : left) {
    if (column >= limit) {
      break;
    }
    const std::string part =
        truncate_to_width(piece.first, std::max(0, limit - column));
    if (part.empty()) {
      continue;
    }
    screen.put(column, row, part, piece.second);
    column += display_width(part);
  }
  if (!right.empty()) {
    screen.put(std::max(0, width - right_width - 1), row, right, right_style);
  }
}

std::string context_bar(long used, long limit, int width) {
  std::string bar;
  if (limit <= 0) {
    bar.assign(static_cast<std::size_t>(width), '-');
    return bar;
  }
  const double fraction =
      std::clamp(static_cast<double>(used) / static_cast<double>(limit), 0.0,
                 1.0);
  const int filled =
      static_cast<int>(fraction * width + 0.5);
  for (int index = 0; index < width; ++index) {
    bar += index < filled ? "\u2588" : "\u2591";
  }
  return bar;
}

double context_fraction(long used, long limit) {
  if (limit <= 0) {
    return 0.0;
  }
  return std::clamp(static_cast<double>(used) / static_cast<double>(limit), 0.0,
                    1.0);
}

Style context_style(long used, long limit) {
  Style style = header_accent();
  const double fraction = context_fraction(used, limit);
  if (fraction >= 0.9) {
    style.fg = Color::BrightRed;
  } else if (fraction >= 0.7) {
    style.fg = Color::BrightYellow;
  } else {
    style.fg = Color::BrightGreen;
  }
  return style;
}

// ---- Header / separators -------------------------------------------------

void draw_header(ScreenBuffer& screen, const TuiModel& model) {
  const int width = screen.width();
  const Style base = header_base();
  screen.fill(0, 0, width, 2, " ", base);

  const std::string workspace = model.header.workspace.empty()
                                    ? "(no workspace)"
                                    : model.header.workspace;
  const std::string model_name = model.header.model.empty()
                                     ? "(no model)"
                                     : model.header.model;
  const std::string mode =
      model.header.mode.empty() ? "Supervise" : model.header.mode;
  const std::string right = model_name + "  \u00B7  " + mode + " ";

  std::vector<std::pair<std::string, Style>> first_line = {
      {" Kantoku ", header_accent()},
      {workspace, header_value()},
  };
  if (!model.header.project.empty()) {
    first_line.emplace_back("  \u00B7  " + model.header.project,
                            header_muted());
  }
  draw_bar(screen, 0, width, first_line, right, header_value(), base);

  std::vector<std::pair<std::string, Style>> second_line = {
      {" Sup ", header_muted()},
      {format_token_count(model.header.supervisor_tokens), header_value()},
      {" (" + format_percent(model.header.cache_rate) + " cache)",
       header_muted()},
      {"  \u2502  Workers ", header_muted()},
      {format_token_count(model.header.worker_tokens), header_value()},
      {"  \u2502  Context ", header_muted()},
  };
  if (model.header.context_limit > 0) {
    second_line.emplace_back(
        context_bar(model.header.context_used, model.header.context_limit, 10),
        context_style(model.header.context_used, model.header.context_limit));
    second_line.emplace_back(
        " " + format_percent(context_fraction(model.header.context_used,
                                              model.header.context_limit)),
        header_value());
  } else {
    second_line.emplace_back(
        format_token_count(model.header.context_used), header_value());
  }

  const int attention = attention_session_count(model);
  const int unread = unread_session_count(model);
  const std::string right2 = " ! " + std::to_string(attention) + "  * " +
                             std::to_string(unread) + " ";
  Style right2_style = header_value();
  if (attention > 0) {
    right2_style = header_accent();
  }
  draw_bar(screen, 1, width, second_line, right2, right2_style, base);
}

void draw_separator(ScreenBuffer& screen, int row, int split,
                    std::string_view left_title, std::string_view right_title,
                    bool top, bool bottom, bool junction = true) {
  const int width = screen.width();
  const Style style = border_style();
  screen.hline(0, row, width, "\u2500", style);
  screen.put(0, row, "\u251C", style);
  screen.put(width - 1, row, "\u2524", style);
  if (junction && split > 0 && split < width - 1) {
    screen.put(split, row, top ? "\u252C" : (bottom ? "\u2534" : "\u253C"),
               style);
  }
  int right_column = split > 0 ? split + 3 : 3;
  if (!left_title.empty()) {
    const int limit = split > 0 ? std::max(0, split - 4) : width - 4;
    const std::string title = truncate_to_width(left_title, limit);
    screen.put(3, row, title, section_title_style());
    if (split <= 0) {
      right_column = 3 + display_width(title) + 3;
    }
  }
  if (!right_title.empty() && right_column < width - 2) {
    screen.put(right_column, row,
               truncate_to_width(right_title, width - right_column - 2),
               section_title_style());
  }
}

// ---- Sessions ------------------------------------------------------------

void draw_sessions(ScreenBuffer& screen, const TuiApp& app, int x, int y,
                   int width, int height) {
  if (width <= 0 || height <= 0) {
    return;
  }
  const TuiModel& model = app.model();
  const bool focused = app.focus() == FocusPane::Sessions;

  struct Row {
    bool group = false;
    std::string project;
    int session = -1;
  };
  std::vector<Row> rows;
  std::string last_project;
  bool first = true;
  for (std::size_t index = 0; index < model.sessions.size(); ++index) {
    const SessionView& session = model.sessions[index];
    if (first || session.project != last_project) {
      rows.push_back(
          Row{true, session.project.empty() ? "(unfiled)" : session.project,
              -1});
      last_project = session.project;
      first = false;
    }
    rows.push_back(Row{false, {}, static_cast<int>(index)});
  }

  int selected_row = 0;
  for (std::size_t index = 0; index < rows.size(); ++index) {
    if (rows[index].session == app.session_selected()) {
      selected_row = static_cast<int>(index);
      break;
    }
  }
  const int offset =
      std::clamp(selected_row - height / 2, 0,
                 std::max(0, static_cast<int>(rows.size()) - height));

  ScreenBuffer panel(width, height);
  panel.clear();
  for (int row = 0; row < height && offset + row < static_cast<int>(rows.size());
       ++row) {
    const Row& entry = rows[static_cast<std::size_t>(offset + row)];
    if (entry.group) {
      panel.put(1, row, "\u25BE " + entry.project, group_style());
      continue;
    }
    const SessionView& session =
        model.sessions[static_cast<std::size_t>(entry.session)];
    const bool selected = focused && entry.session == app.session_selected();
    Style base;
    if (selected) {
      panel.fill(0, row, width, 1, " ", selection_style());
      base = selection_style();
    }
    Style symbol = session_status_style(session.status);
    if (selected) {
      symbol.bg = Color::BrightBlack;
    }
    panel.put(0, row, session.current ? "\u25B8" : " ", accent_style());
    panel.put(2, row, std::string(session_status_symbol(session.status)),
              symbol);

    std::string badge;
    Style badge_style = dim_style();
    if (session.unread > 0) {
      badge = std::to_string(session.unread);
      badge_style = selected ? base : Style{};
      badge_style.fg = Color::BrightYellow;
    } else if (session.pinned) {
      badge = "P";
    }
    const int badge_width = display_width(badge);
    const int title_width =
        width - 4 - (badge_width > 0 ? badge_width + 1 : 0);
    const std::string title =
        session.title.empty() ? session.id : session.title;
    panel.put(4, row, truncate_to_width(title, std::max(1, title_width)),
              base);
    if (!badge.empty()) {
      panel.put(width - badge_width - 1, row, badge, badge_style);
    }
  }
  if (rows.empty()) {
    panel.put(1, 0, "(no sessions)", dim_style());
    if (height > 1) {
      panel.put(1, 1, "kantoku-cli -p ... starts one", dim_style());
    }
  }
  screen.blit(panel, x, y);
}

// ---- Timeline ------------------------------------------------------------

struct RenderedLine {
  std::string text;
  Style style;
  int entry = -1;
};

void add_timeline_entry(std::vector<RenderedLine>& lines,
                        const TimelineView& entry, int index, int width) {
  auto add = [&](std::string text, Style style) {
    lines.push_back(
        RenderedLine{std::move(text), std::move(style), index});
  };
  auto add_wrapped = [&](std::string_view prefix, std::string_view body,
                         Style style) {
    const int prefix_width = display_width(prefix);
    const std::vector<std::string> wrapped =
        wrap_text(body, std::max(1, width - prefix_width));
    if (wrapped.empty()) {
      add(std::string(prefix), style);
      return;
    }
    for (std::size_t line = 0; line < wrapped.size(); ++line) {
      if (line == 0) {
        add(std::string(prefix) + wrapped[line], style);
      } else {
        add(std::string(static_cast<std::size_t>(prefix_width), ' ') +
                wrapped[line],
            style);
      }
    }
  };

  std::string meta;
  if (!entry.meta.empty()) {
    meta = "  " + entry.meta;
  }

  switch (entry.kind) {
    case TimelineKind::User:
      add("\u258C " + (entry.title.empty() ? "You" : entry.title) + meta,
          timeline_style(entry.kind));
      add_wrapped("  ", entry.body, Style{});
      break;
    case TimelineKind::Assistant:
      add("\u258C " + (entry.title.empty() ? "Kantoku" : entry.title) + meta,
          timeline_style(entry.kind));
      add_wrapped("  ", entry.body, Style{});
      break;
    case TimelineKind::Supervisor:
      add("\u258C " +
              (entry.title.empty() ? "Supervisor" : entry.title) + meta,
          timeline_style(entry.kind));
      add_wrapped("  ", entry.body, Style{});
      break;
    case TimelineKind::Tool: {
      const std::string title =
          entry.title.empty() ? "tool" : entry.title;
      const bool show_body = !entry.folded || entry.expanded;
      std::string head = "\u25B8 " + title;
      if (entry.folded && !entry.expanded) {
        head += "  [folded]";
      }
      add(std::move(head), timeline_style(entry.kind));
      if (show_body && !entry.body.empty()) {
        add_wrapped("  ", entry.body, dim_style());
      }
      break;
    }
    case TimelineKind::Notice:
      add_wrapped("\u00B7 ",
                  entry.body.empty() ? entry.title : entry.body,
                  timeline_style(entry.kind));
      break;
    case TimelineKind::Escalation: {
      Style head;
      head.fg = Color::BrightWhite;
      head.bg = Color::Red;
      head.bold = true;
      add("! ESCALATION " + (entry.title.empty() ? entry.body : entry.title),
          head);
      if (!entry.body.empty() && !entry.title.empty()) {
        add_wrapped("\u2502 ", entry.body, timeline_style(entry.kind));
      }
      add("\u2570\u2500 Enter: answer   p: pin", dim_style());
      break;
    }
    case TimelineKind::Triage: {
      Style head;
      head.fg = Color::Black;
      head.bg = Color::Yellow;
      head.bold = true;
      add("! TRIAGE " + (entry.title.empty() ? entry.body : entry.title), head);
      if (!entry.body.empty() && !entry.title.empty()) {
        add_wrapped("\u2502 ", entry.body, timeline_style(entry.kind));
      }
      add("\u2570\u2500 Enter: inspect   r: retry", dim_style());
      break;
    }
    case TimelineKind::System:
      add_wrapped("[system] ",
                  entry.body.empty() ? entry.title : entry.body,
                  timeline_style(entry.kind));
      break;
  }
  if (entry.kind != TimelineKind::Tool) {
    lines.push_back(RenderedLine{"", Style{}, -1});
  }
}

void draw_timeline(ScreenBuffer& screen, const TuiApp& app, int x, int y,
                   int width, int height) {
  if (width <= 0 || height <= 0) {
    return;
  }
  const TuiModel& model = app.model();
  std::vector<RenderedLine> lines;
  for (std::size_t index = 0; index < model.timeline.size(); ++index) {
    add_timeline_entry(lines, model.timeline[index],
                       static_cast<int>(index), width);
  }

  const bool focused = app.focus() == FocusPane::Timeline;
  if (focused) {
    for (RenderedLine& line : lines) {
      if (line.entry != app.timeline_selected()) {
        continue;
      }
      if (line.style.bg == Color::Default) {
        line.style.bg = Color::BrightBlack;
        line.style.fg = Color::BrightWhite;
      } else {
        line.style.underline = true;
      }
    }
  }

  int top = 0;
  const int max_top = std::max(0, static_cast<int>(lines.size()) - height);
  if (focused) {
    int first = 0;
    for (std::size_t index = 0; index < lines.size(); ++index) {
      if (lines[index].entry == app.timeline_selected()) {
        first = static_cast<int>(index);
        break;
      }
    }
    top = std::clamp(first - height / 3, 0, max_top);
  } else {
    top = std::clamp(static_cast<int>(lines.size()) - height -
                         app.timeline_scroll_from_bottom(),
                     0, max_top);
  }

  if (lines.empty()) {
    const std::vector<std::pair<std::string, Style>> welcome = {
        {"Welcome to Kantoku", accent_style()},
        {"", Style{}},
        {"/ commands   Tab focus   Ctrl+Q quit", dim_style()},
        {"Resume a session or start the supervisor to see the timeline.",
         dim_style()},
    };
    for (std::size_t index = 0;
         index < welcome.size() && index < static_cast<std::size_t>(height);
         ++index) {
      screen.put(x, y + static_cast<int>(index),
                 truncate_to_width(welcome[index].first, width),
                 welcome[index].second);
    }
    return;
  }

  for (int row = 0; row < height; ++row) {
    const int index = top + row;
    if (index >= static_cast<int>(lines.size())) {
      break;
    }
    screen.put(x, y + row,
               truncate_to_width(lines[static_cast<std::size_t>(index)].text,
                                 width),
               lines[static_cast<std::size_t>(index)].style);
  }
  if (top > 0) {
    screen.put(x + width - 1, y, "\u2191", dim_style());
  }
  if (top + height < static_cast<int>(lines.size())) {
    screen.put(x + width - 1, y + height - 1, "\u2193", dim_style());
  }
}

// ---- Task summary --------------------------------------------------------

void draw_task_summary(ScreenBuffer& screen, const TuiModel& model, int row) {
  const int width = screen.width();
  Style base;
  screen.fill(0, row, width, 1, " ", base);

  int done = 0;
  int total = 0;
  int running = 0;
  int waiting = 0;
  for (const TaskView& task : model.tasks) {
    done += task.done;
    total += task.total;
    if (task.status == "running" || task.status == "queued" ||
        task.status == "verifying") {
      ++running;
    }
    if (task.status == "waiting_decision" || task.status == "blocked" ||
        task.status == "failed" || task.status == "paused") {
      ++waiting;
    }
  }

  std::string left = " Tasks ";
  if (model.tasks.empty()) {
    left += "none";
  } else {
    left += std::to_string(done) + "/" + std::to_string(total) + " done";
  }
  if (running > 0) {
    left += "  \u00B7  " + std::to_string(running) + " running";
  }
  if (waiting > 0) {
    left += "  \u00B7  " + std::to_string(waiting) + " waiting";
  }
  const std::string right = "Workers " + std::to_string(model.workers.size()) +
                            "  \u00B7  Attention " +
                            std::to_string(open_attention_count(model)) + " ";
  draw_bar(screen, row, width, {{left, dim_style()}}, right, dim_style(), base);
}

// ---- Input ---------------------------------------------------------------

struct InputLayout {
  std::vector<std::string> lines;
  int cursor_line = 0;
  int cursor_column = 0;
  int first_line = 0;
  int visible_lines = 1;
};

InputLayout layout_input(const TuiApp& app, int text_width, int max_visible) {
  InputLayout layout;
  const int width = std::max(1, text_width);
  layout.lines = wrap_text(app.input(), width);
  if (layout.lines.empty()) {
    layout.lines.push_back("");
  }

  std::vector<std::string> prefix_lines =
      wrap_text(std::string_view(app.input()).substr(0, app.cursor()), width);
  if (prefix_lines.empty()) {
    prefix_lines.push_back("");
  }
  layout.cursor_line = static_cast<int>(prefix_lines.size()) - 1;
  layout.cursor_column = display_width(prefix_lines.back());

  max_visible = std::clamp(max_visible, 1, 3);
  layout.visible_lines =
      std::min<int>(max_visible, static_cast<int>(layout.lines.size()));
  layout.first_line = std::clamp(
      layout.cursor_line - (max_visible - 1), 0,
      std::max(0, static_cast<int>(layout.lines.size()) - max_visible));
  return layout;
}

void draw_input(ScreenBuffer& screen, const TuiApp& app,
                const InputLayout& layout, int top, int lines) {
  Style prompt_style;
  prompt_style.fg = Color::BrightGreen;
  prompt_style.bold = true;
  Style input_style;
  input_style.fg = Color::BrightWhite;

  for (int row = 0; row < lines; ++row) {
    const int index = layout.first_line + row;
    if (index >= static_cast<int>(layout.lines.size())) {
      break;
    }
    screen.put(0, top + row, index == 0 ? "\u203A " : "  ", prompt_style);
    screen.put(2, top + row,
               truncate_to_width(layout.lines[static_cast<std::size_t>(index)],
                                 screen.width() - 2),
               input_style);
    if (index == layout.cursor_line) {
      int column = std::min(2 + layout.cursor_column, screen.width() - 1);
      Cell cell = screen.at(column, top + row);
      if (cell.continuation && column > 0) {
        cell = screen.at(column - 1, top + row);
        --column;
      }
      Style style = cell.style;
      style.reverse = true;
      style.bold = true;
      screen.set_style(column, top + row, style);
      if (display_width(cell.text) >= 2 && column + 1 < screen.width()) {
        screen.set_style(column + 1, top + row, style);
      }
    }
  }
}

// ---- Footer --------------------------------------------------------------

void draw_footer(ScreenBuffer& screen, const TuiApp& app, int row) {
  const int width = screen.width();
  const Style base = footer_base();
  screen.fill(0, row, width, 1, " ", base);

  std::string hints;
  if (app.active_overlay() != nullptr) {
    hints = " Esc: close   Up/Down: select   Enter: apply   Tab: next ";
  } else {
    switch (app.focus()) {
      case FocusPane::Input:
        hints = " Tab: focus   /: commands   Enter: send   Ctrl+S: steer   Ctrl+Q: quit ";
        break;
      case FocusPane::Sessions:
        hints = " Tab: focus   Up/Down: session   Enter: switch   Esc: input ";
        break;
      case FocusPane::Timeline:
        hints = " Tab: focus   Up/Down: entry   Enter: fold   PgUp/PgDn: scroll ";
        break;
    }
  }

  std::string status = app.model().status;
  if (status.empty()) {
    status = "kantoku tui";
  }
  Style status_style = footer_status();
  if (!status.empty() && status.front() == '!') {
    status_style.fg = Color::BrightRed;
  }
  draw_bar(screen, row, width, {{hints, footer_hint()}}, status + " ",
           status_style, base);
}

// ---- Overlays ------------------------------------------------------------

void draw_overlay(ScreenBuffer& screen, const Overlay& overlay) {
  const int screen_width = screen.width();
  const int screen_height = screen.height();
  int box_width = std::min(74, screen_width - 2);
  box_width = std::max(20, box_width);
  if (box_width > screen_width - 2) {
    box_width = screen_width - 2;
  }
  const int filter_rows = overlay.show_filter ? 1 : 0;

  std::vector<std::string> wrapped_lines;
  for (const std::string& line : overlay.lines) {
    const std::vector<std::string> wrapped =
        wrap_text(line, std::max(1, box_width - 4));
    if (wrapped.empty()) {
      wrapped_lines.push_back("");
    } else {
      wrapped_lines.insert(wrapped_lines.end(), wrapped.begin(), wrapped.end());
    }
  }

  const int item_count =
      static_cast<int>(visible_overlay_indices(overlay).size());
  const int content_count =
      overlay.items.empty() ? static_cast<int>(wrapped_lines.size())
                            : item_count;
  int box_height = std::min(screen_height - 2,
                            std::max(6, content_count + filter_rows + 4));
  box_height = std::max(6, std::min(box_height, screen_height - 2));
  if (box_height < 6) {
    box_height = std::max(3, screen_height - 2);
  }

  const int box_x = std::max(0, (screen_width - box_width) / 2);
  const int box_y = std::max(0, (screen_height - box_height) / 2);
  const int content_start = box_y + 1 + filter_rows;
  const int hint_row = box_y + box_height - 2;
  const int content_rows = std::max(0, hint_row - content_start);

  screen.fill(box_x, box_y, box_width, box_height, " ", Style{});
  screen.box(box_x, box_y, box_width, box_height, true, border_style());

  const std::string title = " " + overlay.title + " ";
  screen.put(box_x + std::max(1, (box_width - display_width(title)) / 2), box_y,
             truncate_to_width(title, box_width - 2), section_title_style());

  if (overlay.show_filter) {
    const std::string text = " filter: " + overlay.filter;
    screen.put(box_x + 1, box_y + 1,
               truncate_to_width(text, box_width - 2), dim_style());
    const int cursor_column =
        std::min(box_x + 1 + display_width(text), box_x + box_width - 2);
    Cell cursor = screen.at(cursor_column, box_y + 1);
    Style cursor_style = cursor.style;
    cursor_style.reverse = true;
    screen.set_style(cursor_column, box_y + 1, cursor_style);
    if (cursor.continuation && cursor_column > 0) {
      screen.set_style(cursor_column - 1, box_y + 1, cursor_style);
    } else if (display_width(cursor.text) >= 2 &&
               cursor_column + 1 < box_x + box_width - 1) {
      screen.set_style(cursor_column + 1, box_y + 1, cursor_style);
    }
  }

  if (!overlay.items.empty()) {
    const std::vector<int> indices = visible_overlay_indices(overlay);
    const int max_scroll = std::max(0, item_count - content_rows);
    int scroll = std::clamp(overlay.scroll, 0, max_scroll);
    if (overlay.selected < scroll) {
      scroll = overlay.selected;
    }
    if (overlay.selected >= scroll + content_rows) {
      scroll = overlay.selected - content_rows + 1;
    }
    scroll = std::clamp(scroll, 0, max_scroll);

    for (int row = 0; row < content_rows; ++row) {
      const int position = scroll + row;
      if (position >= item_count) {
        break;
      }
      const OverlayItem& item =
          overlay.items[static_cast<std::size_t>(indices[position])];
      const bool selected = position == overlay.selected;
      Style style;
      if (selected) {
        style = selection_style();
        screen.fill(box_x + 1, content_start + row, box_width - 2, 1, " ",
                    style);
      }
      if (!item.enabled) {
        style = dim_style();
      }

      int column = box_x + 2;
      std::string prefix;
      if (overlay.show_checks) {
        prefix = item.checked ? "[x] " : "[ ] ";
      } else {
        prefix = selected ? "> " : "  ";
      }
      screen.put(column, content_start + row, prefix, style);
      column += display_width(prefix);

      const int badge_width = display_width(item.badge);
      const int label_limit =
          box_width - 2 - (column - box_x) -
          (badge_width > 0 ? badge_width + 2 : 0);
      const std::string label =
          truncate_to_width(item.label, std::max(1, label_limit));
      screen.put(column, content_start + row, label, style);
      column += display_width(label);

      if (!item.detail.empty() && column + 2 <
                                      box_x + box_width - 2 - badge_width) {
        screen.put(column + 2, content_start + row,
                   truncate_to_width(item.detail,
                                     box_x + box_width - 2 - badge_width -
                                         (column + 3)),
                   selected ? style : dim_style());
      }
      if (!item.badge.empty()) {
        screen.put(box_x + box_width - 2 - badge_width, content_start + row,
                   item.badge, selected ? style : dim_style());
      }
    }
  } else {
    const int max_scroll =
        std::max(0, static_cast<int>(wrapped_lines.size()) - content_rows);
    const int scroll = std::clamp(overlay.scroll, 0, max_scroll);
    for (int row = 0; row < content_rows; ++row) {
      const int index = scroll + row;
      if (index >= static_cast<int>(wrapped_lines.size())) {
        break;
      }
      screen.put(box_x + 2, content_start + row,
                 truncate_to_width(wrapped_lines[static_cast<std::size_t>(index)],
                                   box_width - 4),
                 Style{});
    }
  }

  std::string hint = overlay.hint;
  if (!overlay.filter.empty() && !overlay.items.empty()) {
    hint += "  [" + std::to_string(item_count) + " match" +
            (item_count == 1 ? "" : "es") + "]";
  }
  screen.put(box_x + 2, hint_row, truncate_to_width(hint, box_width - 4),
             dim_style());

  // Dim everything outside the modal so the conversation recedes.
  for (int row = 0; row < screen_height; ++row) {
    for (int column = 0; column < screen_width; ++column) {
      if (column >= box_x && column < box_x + box_width && row >= box_y &&
          row < box_y + box_height) {
        continue;
      }
      Style style = screen.at(column, row).style;
      style.dim = true;
      screen.set_style(column, row, style);
    }
  }
}

}  // namespace

ScreenBuffer TuiRenderer::render(const TuiApp& app) const {
  ScreenBuffer screen(app.columns(), app.rows());
  screen.clear();

  if (screen.width() < 30 || screen.height() < 9) {
    screen.put_centered(0, screen.height() / 2, screen.width(),
                        "Terminal too small", accent_style());
    if (screen.height() > 2) {
      screen.put_centered(0, screen.height() / 2 + 1, screen.width(),
                          "Resize to at least 30x9", dim_style());
    }
    return screen;
  }

  draw_header(screen, app.model());

  int session_width = 0;
  if (screen.width() >= 70) {
    session_width = std::clamp(screen.width() / 4, 24, 40);
  } else if (screen.width() >= 50) {
    session_width = 20;
  }
  const int split = session_width;
  const int timeline_x = split > 0 ? split + 1 : 0;
  const int timeline_width = screen.width() - timeline_x;

  const int max_input_lines = std::clamp(screen.height() - 8, 1, 3);
  const InputLayout input_layout =
      layout_input(app, screen.width() - 2, max_input_lines);
  const int input_height = input_layout.visible_lines;
  const int middle_height = screen.height() - 7 - input_height;
  const int content_top = 3;

  draw_separator(screen, 2, split, "Sessions", "Timeline", true, false);
  draw_separator(screen, content_top + middle_height, split, "Tasks", "",
                 false, true);
  const std::string input_hint = "Enter send  Ctrl+S steer";
  const int input_hint_split =
      std::max(0, screen.width() - display_width(input_hint) - 5);
  draw_separator(screen, content_top + middle_height + 2, input_hint_split,
                 "Input", input_hint, false, false, false);

  if (session_width > 0) {
    draw_sessions(screen, app, 0, content_top, session_width, middle_height);
    screen.vline(split, content_top, middle_height, "\u2502", border_style());
  }
  draw_timeline(screen, app, timeline_x + 1, content_top,
                std::max(1, timeline_width - 2), middle_height);

  draw_task_summary(screen, app.model(), content_top + middle_height + 1);
  draw_input(screen, app, input_layout, content_top + middle_height + 3,
             input_height);
  draw_footer(screen, app, screen.height() - 1);

  if (const Overlay* overlay = app.active_overlay()) {
    draw_overlay(screen, *overlay);
  }
  return screen;
}

}  // namespace kantoku::tui
