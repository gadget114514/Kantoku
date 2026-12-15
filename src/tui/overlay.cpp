#include "tui/overlay.h"

#include <algorithm>
#include <functional>
#include <sstream>

#include "core/exec/text.h"
#include "tui/commands.h"

namespace kantoku::tui {
namespace {

void add_item(Overlay& overlay, std::string id, std::string label,
              std::string detail = {}, std::string badge = {},
              bool checked = false, bool enabled = true) {
  OverlayItem item;
  item.id = std::move(id);
  item.label = std::move(label);
  item.detail = std::move(detail);
  item.badge = std::move(badge);
  item.checked = checked;
  item.enabled = enabled;
  overlay.items.push_back(std::move(item));
}

std::string session_label(const SessionView& session, bool indented) {
  std::string label;
  if (indented) {
    label.assign(static_cast<std::size_t>(std::max(0, session.depth)) * 2, ' ');
    if (session.depth > 0) {
      label += "\u2514 ";
    }
  }
  label += session.title.empty() ? session.id : session.title;
  return label;
}

std::string snippet(std::string_view text, std::size_t limit = 60) {
  std::string trimmed = trim_copy(text);
  std::replace(trimmed.begin(), trimmed.end(), '\n', ' ');
  if (trimmed.size() > limit) {
    trimmed = exec::truncate_utf8_head(trimmed, limit) + "...";
  }
  return trimmed;
}

const SessionView* find_session(const TuiModel& model,
                                const std::string& id) {
  for (const SessionView& session : model.sessions) {
    if (session.id == id) {
      return &session;
    }
  }
  return nullptr;
}

const ProjectView* find_project(const TuiModel& model, const std::string& id) {
  for (const ProjectView& project : model.projects) {
    if (project.id == id) {
      return &project;
    }
  }
  return nullptr;
}

void build_graph_lines(Overlay& overlay, const TuiModel& model) {
  overlay.lines.push_back("Workspace: " +
                          (model.header.workspace.empty()
                               ? std::string("(none)")
                               : model.header.workspace));
  if (model.sessions.empty()) {
    overlay.lines.push_back("(no sessions)");
    return;
  }

  for (const ProjectView& project : model.projects) {
    overlay.lines.push_back("Project " + project.name + " (" +
                            std::to_string(project.sessions) + " sessions)");
  }

  std::vector<bool> visited(model.sessions.size(), false);
  int printed_roots = 0;
  for (std::size_t index = 0; index < model.sessions.size(); ++index) {
    const SessionView& session = model.sessions[index];
    if (session.parent_id.empty()) {
      continue;
    }
    if (find_session(model, session.parent_id) == nullptr) {
      overlay.lines.push_back("  x " + session_label(session, false) +
                              "  (parent " + session.parent_id +
                              " is not loaded)");
      visited[index] = true;
    }
  }

  std::function<void(std::size_t, int)> print =
      [&](std::size_t index, int depth) {
        if (index >= model.sessions.size() || visited[index]) {
          return;
        }
        visited[index] = true;
        const SessionView& session = model.sessions[index];
        std::string prefix(static_cast<std::size_t>(depth) * 2, ' ');
        if (depth > 0) {
          prefix += "\u2514 ";
        }
        std::string symbol(session_status_symbol(session.status));
        overlay.lines.push_back(prefix + symbol + " " +
                                (session.title.empty() ? session.id
                                                       : session.title) +
                                (session.current ? "  [current]" : ""));
        for (std::size_t child = 0; child < model.sessions.size(); ++child) {
          if (model.sessions[child].parent_id == session.id) {
            print(child, depth + 1);
          }
        }
      };

  for (std::size_t index = 0; index < model.sessions.size(); ++index) {
    if (!visited[index] && model.sessions[index].parent_id.empty()) {
      print(index, 0);
      ++printed_roots;
    }
  }
  for (std::size_t index = 0; index < model.sessions.size(); ++index) {
    if (!visited[index]) {
      print(index, 0);
    }
  }
  if (printed_roots == 0 && model.sessions.empty()) {
    overlay.lines.push_back("(no sessions)");
  }
}

}  // namespace

std::string_view overlay_kind_name(OverlayKind kind) {
  switch (kind) {
    case OverlayKind::CommandPalette:
      return "palette";
    case OverlayKind::Workspace:
      return "workspace";
    case OverlayKind::Tree:
      return "tree";
    case OverlayKind::Project:
      return "project";
    case OverlayKind::Move:
      return "move";
    case OverlayKind::Connect:
      return "connect";
    case OverlayKind::Pin:
      return "pin";
    case OverlayKind::Tasks:
      return "tasks";
    case OverlayKind::Graph:
      return "graph";
    case OverlayKind::Triage:
      return "triage";
    case OverlayKind::Mcp:
      return "mcp";
    case OverlayKind::Prune:
      return "prune";
    case OverlayKind::Compact:
      return "compact";
    case OverlayKind::Branch:
      return "branch";
    case OverlayKind::Resume:
      return "resume";
    case OverlayKind::Model:
      return "model";
    case OverlayKind::Help:
      return "help";
    case OverlayKind::Error:
      return "error";
  }
  return "unknown";
}

std::optional<OverlayKind> overlay_kind_for_command(std::string_view name) {
  if (name == "workspace") return OverlayKind::Workspace;
  if (name == "tree") return OverlayKind::Tree;
  if (name == "project") return OverlayKind::Project;
  if (name == "move") return OverlayKind::Move;
  if (name == "connect") return OverlayKind::Connect;
  if (name == "pin") return OverlayKind::Pin;
  if (name == "tasks") return OverlayKind::Tasks;
  if (name == "graph") return OverlayKind::Graph;
  if (name == "triage") return OverlayKind::Triage;
  if (name == "mcp") return OverlayKind::Mcp;
  if (name == "prune") return OverlayKind::Prune;
  if (name == "compact") return OverlayKind::Compact;
  if (name == "branch") return OverlayKind::Branch;
  if (name == "resume") return OverlayKind::Resume;
  if (name == "model") return OverlayKind::Model;
  if (name == "help") return OverlayKind::Help;
  return std::nullopt;
}

std::vector<int> visible_overlay_indices(const Overlay& overlay) {
  std::vector<int> indices;
  const std::string needle = lower_copy(trim_copy(overlay.filter));
  for (std::size_t index = 0; index < overlay.items.size(); ++index) {
    const OverlayItem& item = overlay.items[index];
    if (!item.enabled) {
      continue;
    }
    if (!needle.empty()) {
      const std::string haystack = lower_copy(item.label + " " + item.id +
                                             " " + item.detail + " " +
                                             item.badge);
      if (haystack.find(needle) == std::string::npos) {
        continue;
      }
    }
    indices.push_back(static_cast<int>(index));
  }
  return indices;
}

std::vector<const OverlayItem*> visible_overlay_items(const Overlay& overlay) {
  std::vector<const OverlayItem*> items;
  for (int index : visible_overlay_indices(overlay)) {
    items.push_back(&overlay.items[static_cast<std::size_t>(index)]);
  }
  return items;
}

const OverlayItem* selected_overlay_item(const Overlay& overlay) {
  const std::vector<int> indices = visible_overlay_indices(overlay);
  if (overlay.selected < 0 ||
      overlay.selected >= static_cast<int>(indices.size())) {
    return nullptr;
  }
  return &overlay.items[static_cast<std::size_t>(indices[overlay.selected])];
}

OverlayItem* selected_overlay_item(Overlay& overlay) {
  const std::vector<int> indices = visible_overlay_indices(overlay);
  if (overlay.selected < 0 ||
      overlay.selected >= static_cast<int>(indices.size())) {
    return nullptr;
  }
  return &overlay.items[static_cast<std::size_t>(indices[overlay.selected])];
}

Overlay make_overlay(OverlayKind kind, const TuiModel& model,
                     std::string argument) {
  Overlay overlay;
  overlay.kind = kind;

  switch (kind) {
    case OverlayKind::CommandPalette:
      return make_command_palette();

    case OverlayKind::Workspace: {
      overlay.title = "Workspace";
      overlay.hint = "Up/Down select  Enter open  Esc close";
      overlay.filterable = true;
      for (const WorkspaceView& workspace : model.workspaces) {
        add_item(overlay, workspace.path, workspace.path,
                 workspace.current ? "current" : "",
                 workspace.pinned ? "pinned" : "",
                 workspace.pinned || workspace.current);
      }
      if (overlay.items.empty()) {
        add_item(overlay, model.header.workspace, model.header.workspace,
                 "current", "", true);
      }
      break;
    }

    case OverlayKind::Tree: {
      overlay.title = "Session Tree";
      overlay.hint = "Up/Down select  Enter switch  Esc close";
      overlay.filterable = true;
      for (const SessionView& session : model.sessions) {
        add_item(overlay, session.id, session_label(session, true),
                 session.project,
                 std::string(session_status_symbol(session.status)),
                 session.current);
      }
      if (overlay.items.empty()) {
        add_item(overlay, "", "(no sessions)", "", "", false, false);
      }
      break;
    }

    case OverlayKind::Project: {
      overlay.title = "Project";
      overlay.hint = "Up/Down select  Enter switch  Esc close";
      overlay.filterable = true;
      for (const ProjectView& project : model.projects) {
        add_item(overlay, project.id, project.name,
                 project.goal.empty()
                     ? std::to_string(project.sessions) + " sessions"
                     : project.goal,
                 project.pinned ? "pinned" : "", project.pinned);
      }
      add_item(overlay, "__new__", "+ New project", "create a project section");
      break;
    }

    case OverlayKind::Move: {
      const std::string source =
          argument.empty()
              ? (current_session(model) ? current_session(model)->id : "")
              : argument;
      const SessionView* source_view = find_session(model, source);
      overlay.title = "Move Session";
      overlay.hint = "Up/Down target  Enter move  Esc close";
      overlay.filterable = true;
      overlay.context = source;
      if (!source.empty()) {
        add_item(overlay, "", "Move: " +
                                 (source_view && !source_view->title.empty()
                                      ? source_view->title
                                      : source),
                 source, "", false, false);
      }
      add_item(overlay, "__root__", "Workspace root (no parent)",
               "detach from its current parent");
      for (const SessionView& session : model.sessions) {
        if (session.id == source) {
          continue;
        }
        add_item(overlay, session.id, session_label(session, true),
                 "make this the parent",
                 std::string(session_status_symbol(session.status)));
      }
      break;
    }

    case OverlayKind::Connect: {
      const std::string source =
          argument.empty()
              ? (current_session(model) ? current_session(model)->id : "")
              : argument;
      overlay.title = "Connect Sessions";
      overlay.hint = "Up/Down target  Enter connect  Esc close";
      overlay.filterable = true;
      overlay.context = source;
      if (!source.empty()) {
        add_item(overlay, "", "From: " + source, "", "", false, false);
      }
      for (const SessionView& session : model.sessions) {
        if (session.id == source) {
          continue;
        }
        add_item(overlay, session.id, session_label(session, true),
                 "connect to this session");
      }
      break;
    }

    case OverlayKind::Pin: {
      overlay.title = "Pin";
      overlay.hint = "Up/Down select  Enter toggle  Esc close";
      overlay.filterable = true;
      overlay.show_checks = true;
      for (const WorkspaceView& workspace : model.workspaces) {
        add_item(overlay, "workspace:" + workspace.path,
                 "Workspace " + workspace.path, "", "workspace",
                 workspace.pinned);
      }
      for (const ProjectView& project : model.projects) {
        add_item(overlay, "project:" + project.id, "Project " + project.name,
                 "", "project", project.pinned);
      }
      for (const SessionView& session : model.sessions) {
        add_item(overlay, "session:" + session.id,
                 "Session " + session_label(session, false), session.project,
                 "session", session.pinned);
      }
      if (overlay.items.empty()) {
        add_item(overlay, "", "(nothing to pin)", "", "", false, false);
      }
      break;
    }

    case OverlayKind::Tasks: {
      overlay.title = "Tasks";
      overlay.hint = "Up/Down select  Enter open  Esc close";
      overlay.filterable = true;
      overlay.filter = argument;
      for (const TaskView& task : model.tasks) {
        std::string detail = task.detail;
        if (detail.empty() && task.total > 0) {
          detail = std::to_string(task.done) + "/" +
                   std::to_string(task.total) + " subtasks";
        }
        add_item(overlay, task.id, task.title, detail, task.status);
      }
      if (overlay.items.empty()) {
        add_item(overlay, "", "(no tasks)", "start the supervisor to create tasks",
                 "", false, false);
      }
      break;
    }

    case OverlayKind::Graph:
      overlay.title = "Session Graph";
      overlay.hint = "Esc close";
      build_graph_lines(overlay, model);
      break;

    case OverlayKind::Triage: {
      overlay.title = "Triage & Escalations";
      overlay.hint = "Up/Down select  Enter resolve  Esc close";
      overlay.filterable = true;
      overlay.filter = argument;
      for (const AttentionView& item : model.attention) {
        add_item(overlay, item.id,
                 (item.kind == AttentionView::Kind::Escalation ? "Escalation "
                                                              : "Triage ") +
                     item.id,
                 item.summary.empty() ? item.detail : item.summary,
                 item.task_id.empty() ? item.status : item.task_id);
      }
      if (overlay.items.empty()) {
        add_item(overlay, "", "(nothing needs attention)", "", "", false,
                 false);
      }
      break;
    }

    case OverlayKind::Mcp: {
      overlay.title = "MCP Servers";
      overlay.hint = "Up/Down select  Enter toggle  Esc close";
      overlay.filterable = true;
      overlay.show_checks = true;
      for (const McpServerView& server : model.mcp_servers) {
        add_item(overlay, server.name, server.name,
                 std::to_string(server.tools) + " tools", server.status,
                 server.enabled);
      }
      if (overlay.items.empty()) {
        add_item(overlay, "", "(no MCP servers configured)", "", "", false,
                 false);
      }
      break;
    }

    case OverlayKind::Prune: {
      overlay.title = "Prune Context";
      overlay.hint = "Up/Down select  Enter exclude  Esc close";
      overlay.filterable = true;
      for (std::size_t index = 0; index < model.timeline.size(); ++index) {
        const TimelineView& entry = model.timeline[index];
        if (entry.kind != TimelineKind::Tool) {
          continue;
        }
        const std::string id = entry.source_id.empty()
                                   ? "timeline:" + std::to_string(index)
                                   : entry.source_id;
        add_item(overlay, id, entry.title.empty() ? "tool output" : entry.title,
                 snippet(entry.body), "tool");
      }
      if (overlay.items.empty()) {
        add_item(overlay, "", "(no tool output to prune)", "", "", false,
                 false);
      }
      break;
    }

    case OverlayKind::Compact:
      overlay.title = "Compact Context";
      overlay.hint = "Up/Down select  Enter confirm  Esc close";
      add_item(overlay, "compact", "Compact the current context",
               "old messages become a summary");
      add_item(overlay, "cancel", "Cancel", "leave the context untouched");
      break;

    case OverlayKind::Branch: {
      overlay.title = "Branch";
      overlay.hint = "Up/Down select  Enter branch  Esc close";
      overlay.filterable = true;
      for (std::size_t index = 0; index < model.timeline.size(); ++index) {
        const TimelineView& entry = model.timeline[index];
        if (entry.source_id.empty()) {
          continue;
        }
        add_item(overlay, entry.source_id,
                 std::string(timeline_kind_name(entry.kind)) + ": " +
                     (entry.title.empty() ? snippet(entry.body)
                                          : snippet(entry.title, 40)),
                 snippet(entry.body));
      }
      if (overlay.items.empty()) {
        add_item(overlay, "", "(no branch points)", "", "", false, false);
      }
      break;
    }

    case OverlayKind::Resume: {
      overlay.title = "Resume Session";
      overlay.hint = "Up/Down select  Enter resume  Esc close";
      overlay.filterable = true;
      for (const SessionView& session : model.sessions) {
        add_item(overlay, session.id, session_label(session, false),
                 session.id + (session.project.empty()
                                   ? ""
                                   : "  " + session.project),
                 session.current ? "current" : "",
                 session.current);
      }
      if (overlay.items.empty()) {
        add_item(overlay, "", "(no sessions to resume)", "", "", false, false);
      }
      break;
    }

    case OverlayKind::Model: {
      overlay.title = "Model";
      overlay.hint = "Up/Down select  Enter apply  Esc close";
      overlay.filterable = true;
      for (const std::string& name : model.models) {
        add_item(overlay, name, name,
                 name == model.header.model ? "current" : "", "",
                 name == model.header.model);
      }
      if (overlay.items.empty()) {
        add_item(overlay, model.header.model, model.header.model, "current",
                 "", true);
      }
      break;
    }

    case OverlayKind::Help:
      return make_help_overlay();

    case OverlayKind::Error:
      return make_error_overlay(argument.empty() ? "unknown error" : argument);
  }
  return overlay;
}

Overlay make_command_palette(std::string filter) {
  Overlay overlay;
  overlay.kind = OverlayKind::CommandPalette;
  overlay.title = "Commands";
  overlay.hint = "Type to filter  Enter run  Esc close";
  overlay.filterable = true;
  overlay.show_filter = true;
  overlay.filter = std::move(filter);
  for (const CommandSpec& spec : command_specs()) {
    add_item(overlay, std::string(spec.name), "/" + std::string(spec.name),
             std::string(spec.description),
             spec.takes_argument ? "arg" : "");
  }
  return overlay;
}

Overlay make_help_overlay() {
  Overlay overlay;
  overlay.kind = OverlayKind::Help;
  overlay.title = "Help";
  overlay.hint = "Esc close";
  overlay.lines = {
      "Navigation",
      "  Tab / Shift+Tab   cycle focus: input, sessions, timeline",
      "  Up/Down           history, session or timeline selection",
      "  PgUp / PgDn       scroll the timeline",
      "  Enter             send, open, or fold the selected entry",
      "  Ctrl+S            send as steering input",
      "  Ctrl+Enter        insert a newline",
      "  / (empty input)   open the command palette",
      "  Ctrl+Q            quit",
      "  Ctrl+C            cancel input, close overlay, or quit",
      "",
      "Commands",
  };
  for (const CommandSpec& spec : command_specs()) {
    overlay.lines.push_back("  /" + std::string(spec.name) +
                            (spec.takes_argument ? " <arg>" : "") + "  " +
                            std::string(spec.description));
  }
  return overlay;
}

Overlay make_error_overlay(std::string message) {
  Overlay overlay;
  overlay.kind = OverlayKind::Error;
  overlay.title = "Error";
  overlay.hint = "Esc close";
  overlay.lines.push_back(std::move(message));
  return overlay;
}

}  // namespace kantoku::tui
