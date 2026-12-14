// Left pane, Sessions tab: Project sections with pinned-first ordering and a
// collapsible parent/child Session tree (design 7.2.1).

import { h } from "./dom.js";
import { relativeTime } from "./format.js";

let draggingSessionId = null;
let draggingSession = null;
let draggingProjectId = null;

function sessionStatusTitle(session) {
  if (session.kind === "attention") return "Needs attention";
  if (session.kind === "unread") return "Unread output";
  if (session.kind === "running") return "Running";
  if (session.kind === "dormant") return "Dormant";
  if (session.kind === "archived") return "Archived";
  return "Idle";
}


export class SessionsView {
  constructor({
    container,
    onSelect = null,
    onSessionMenu = null,
    onProjectMenu = null,
    onToggleSession = null,
    onToggleProject = null,
    onDropSession = null,
    onNewProject = null,
    onPin = null,
    onReorderPin = null,
  } = {}) {
    this.container = container;
    this.onSelect = onSelect;
    this.onSessionMenu = onSessionMenu;
    this.onProjectMenu = onProjectMenu;
    this.onToggleSession = onToggleSession;
    this.onToggleProject = onToggleProject;
    this.onDropSession = onDropSession;
    this.onNewProject = onNewProject;
    this.onPin = onPin;
    this.onReorderPin = onReorderPin;
  }

  render(tree, { activeSessionId = "", runningSessionId = "" } = {}) {
    this.container.replaceChildren();
    if (!tree || tree.groups.length === 0) {
      this.container.append(
        h(
          "div",
          { class: "empty-state" },
          h("div", { class: "empty-title", text: "No sessions yet" }),
          h("div", { class: "empty-hint", text: "Create a session to start supervising." }),
        ),
      );
      return;
    }
    for (const group of tree.groups) {
      this.container.append(this.renderGroup(group, activeSessionId, runningSessionId));
    }
  }

  clearDropTargets() {
    this.container
      .querySelectorAll(".drop-target, .pin-drop")
      .forEach((node) => node.classList.remove("drop-target", "pin-drop"));
  }

  renderGroup(group, activeSessionId, runningSessionId = "") {
    const section = h("section", {
      class: `project-group${group.unclassified ? " unclassified" : ""}`,
      dataset: { projectId: group.id },
    });

    const caret = h("button", {
      type: "button",
      class: `caret${group.collapsed ? " collapsed" : ""}`,
      "aria-label": group.collapsed ? "Expand project" : "Collapse project",
      "aria-expanded": String(!group.collapsed),
      text: "▾",
    });
    caret.addEventListener("click", (event) => {
      event.stopPropagation();
      if (this.onToggleProject) this.onToggleProject(group.id);
    });

    const attention = group.attentionCount
      ? h("span", {
          class: "mini-count attention",
          title: `${group.attentionCount} sessions need attention`,
          text: `!${group.attentionCount}`,
        })
      : null;
    const unread = group.unreadCount
      ? h("span", {
          class: "mini-count unread",
          title: `${group.unreadCount} unread sessions`,
          text: `●${group.unreadCount}`,
        })
      : null;

    const pin = h("button", {
      type: "button",
      class: `pin${group.pinned ? " pinned" : ""}`,
      title: group.pinned ? "Unpin project" : "Pin project",
      "aria-label": group.pinned ? "Unpin project" : "Pin project",
      text: group.pinned ? "★" : "☆",
    });
    pin.addEventListener("click", (event) => {
      event.stopPropagation();
      if (this.onProjectMenu) this.onProjectMenu(group, pin, "pin");
    });
    if (group.pinned && !group.unclassified) {
      pin.draggable = true;
      pin.title = "Drag onto another pinned project to reorder";
      pin.addEventListener("dragstart", (event) => {
        draggingProjectId = group.id;
        event.dataTransfer.effectAllowed = "move";
        try {
          event.dataTransfer.setData("text/plain", `project:${group.id}`);
        } catch {
          // Older engines may refuse custom data; module state still works.
        }
      });
      pin.addEventListener("dragend", () => {
        draggingProjectId = null;
        this.clearDropTargets();
      });
    }

    const menu = h("button", {
      type: "button",
      class: "icon-button",
      title: "Project actions",
      "aria-label": "Project actions",
      text: "⋯",
    });
    menu.addEventListener("click", (event) => {
      event.stopPropagation();
      if (this.onProjectMenu) this.onProjectMenu(group, menu);
    });

    const head = h(
      "div",
      {
        class: "project-head",
        tabindex: "0",
        role: "button",
        "aria-expanded": String(!group.collapsed),
      },
      caret,
      h("span", {
        class: `project-name${group.unclassified ? " muted" : ""}`,
        text: group.title,
        title: group.unclassified
          ? "Sessions directly under the Workspace"
          : `${group.title} (${group.id})`,
      }),
      group.hasGoal
        ? h("span", {
            class: `goal-chip${group.goalAchieved ? " achieved" : ""}`,
            title: group.goal,
            text: group.goalAchieved ? "◎ goal achieved" : "◎ goal",
          })
        : null,
      h("span", { class: "project-counts" }, attention, unread),
      h("span", { class: "project-count muted", text: String(group.sessionCount) }),
      group.unclassified ? null : pin,
      menu,
    );
    head.addEventListener("click", () => {
      if (this.onToggleProject) this.onToggleProject(group.id);
    });
    head.addEventListener("contextmenu", (event) => {
      event.preventDefault();
      if (this.onProjectMenu) this.onProjectMenu(group, head);
    });
    head.addEventListener("keydown", (event) => {
      if (event.key === "Enter" || event.key === " ") {
        event.preventDefault();
        if (this.onToggleProject) this.onToggleProject(group.id);
      }
    });
    head.addEventListener("dragover", (event) => {
      if (draggingProjectId && draggingProjectId !== group.id && group.pinned) {
        event.preventDefault();
        event.dataTransfer.dropEffect = "move";
        head.classList.add("pin-drop");
        return;
      }
      if (!draggingSessionId) return;
      event.preventDefault();
      head.classList.add("drop-target");
    });
    head.addEventListener("dragleave", () => {
      head.classList.remove("drop-target");
      head.classList.remove("pin-drop");
    });
    head.addEventListener("drop", (event) => {
      event.preventDefault();
      head.classList.remove("drop-target");
      head.classList.remove("pin-drop");
      if (draggingProjectId && draggingProjectId !== group.id && group.pinned) {
        if (this.onReorderPin) this.onReorderPin("project", draggingProjectId, group.id);
        draggingProjectId = null;
        return;
      }
      if (draggingSessionId && this.onDropSession) {
        this.onDropSession(draggingSessionId, {
          projectId: group.unclassified ? "" : group.id,
        });
      }
    });
    section.append(head);

    if (group.hasGoal && !group.collapsed) {
      section.append(
        h("div", {
          class: `project-goal${group.goalAchieved ? " achieved" : ""}`,
          title: group.goal,
          text: group.goal,
        }),
      );
    }

    if (!group.collapsed) {
      if (group.sessions.length === 0) {
        section.append(
          h("div", {
            class: "group-empty",
            text: group.unclassified
              ? "No sessions directly under the Workspace."
              : "No sessions in this project.",
          }),
        );
      }
      for (const session of group.sessions) {
        this.appendSessionNode(section, session, activeSessionId, runningSessionId);
      }
    }
    return section;
  }

  appendSessionNode(section, session, activeSessionId, runningSessionId = "") {
    const row = h("div", {
      class: `session-row${session.id === activeSessionId ? " active" : ""}`,
      draggable: "true",
      tabindex: "0",
      role: "treeitem",
      dataset: { sessionId: session.id },
      "aria-level": String(session.depth + 1),
      "aria-expanded": String(!session.collapsed),
      title: `${session.title}\n${session.id}`,
    });
    row.style.setProperty("--depth", String(Math.min(session.depth, 12)));

    const caret = session.childCount
      ? h("button", {
          type: "button",
          class: `caret${session.collapsed ? " collapsed" : ""}`,
          "aria-label": session.collapsed ? "Expand session" : "Collapse session",
          text: "▾",
        })
      : h("span", { class: "caret-spacer" });
    if (session.childCount) {
      caret.addEventListener("click", (event) => {
        event.stopPropagation();
        if (this.onToggleSession) this.onToggleSession(session.id);
      });
    }

    const rowItems = [
      caret,
      h("span", {
        class: `status-dot ${session.kind}${
          session.id === runningSessionId ? " agent-running" : ""
        }`,
        title:
          session.id === runningSessionId
            ? "Agent is running in this session"
            : sessionStatusTitle(session),
        text: session.symbol,
      }),
      h("span", { class: "session-title", text: session.title }),
      h("button", {
        type: "button",
        class: `pin row-pin${session.pinned ? " pinned" : ""}`,
        title: session.pinned
          ? "Unpin session (drag onto another pinned session to reorder)"
          : "Pin session",
        "aria-label": session.pinned ? "Unpin session" : "Pin session",
        text: session.pinned ? "★" : "☆",
        onclick: (event) => {
          event.stopPropagation();
          if (this.onPin) this.onPin(session, !session.pinned);
        },
      }),
    ];
    if (session.taskIds && session.taskIds.length) {
      rowItems.push(h("span", { class: "chip tiny-chip", text: `☑${session.taskIds.length}` }));
    }
    if (session.updatedAt) {
      rowItems.push(h("span", { class: "session-time", text: relativeTime(session.updatedAt) }));
    }
    rowItems.push(
      h("button", {
        type: "button",
        class: "icon-button row-menu",
        title: "Session actions",
        "aria-label": "Session actions",
        text: "⋯",
        onclick: (event) => {
          event.stopPropagation();
          if (this.onSessionMenu) this.onSessionMenu(session, event.currentTarget);
        },
      }),
    );
    row.append(...rowItems);

    row.addEventListener("click", (event) => {
      if (event.target.closest(".caret") || event.target.closest(".icon-button")) return;
      if (this.onSelect) this.onSelect(session.id);
    });
    row.addEventListener("dblclick", (event) => {
      if (event.target.closest(".caret") || event.target.closest(".icon-button")) return;
      if (this.onToggleSession && session.childCount) this.onToggleSession(session.id);
    });
    row.addEventListener("keydown", (event) => {
      if (event.key === "Enter" || event.key === " ") {
        event.preventDefault();
        if (this.onSelect) this.onSelect(session.id);
      } else if (event.key === "ArrowRight" && session.childCount && session.collapsed) {
        event.preventDefault();
        if (this.onToggleSession) this.onToggleSession(session.id);
      } else if (event.key === "ArrowLeft" && session.childCount && !session.collapsed) {
        event.preventDefault();
        if (this.onToggleSession) this.onToggleSession(session.id);
      }
    });
    row.addEventListener("contextmenu", (event) => {
      event.preventDefault();
      if (this.onSessionMenu) this.onSessionMenu(session, row);
    });
    row.addEventListener("dragstart", (event) => {
      draggingSessionId = session.id;
      draggingSession = session;
      event.dataTransfer.effectAllowed = "move";
      try {
        event.dataTransfer.setData("text/plain", session.id);
      } catch {
        // Older engines may refuse custom data; the module variable is enough.
      }
      row.classList.add("dragging");
    });
    row.addEventListener("dragend", () => {
      draggingSessionId = null;
      draggingSession = null;
      row.classList.remove("dragging");
      this.clearDropTargets();
    });
    row.addEventListener("dragover", (event) => {
      if (!draggingSessionId || draggingSessionId === session.id) return;
      event.preventDefault();
      event.dataTransfer.dropEffect = "move";
      const reorder =
        draggingSession?.pinned && session.pinned &&
        draggingSession.projectId === session.projectId;
      row.classList.add(reorder ? "pin-drop" : "drop-target");
    });
    row.addEventListener("dragleave", () => {
      row.classList.remove("drop-target");
      row.classList.remove("pin-drop");
    });
    row.addEventListener("drop", (event) => {
      event.preventDefault();
      event.stopPropagation();
      row.classList.remove("drop-target");
      row.classList.remove("pin-drop");
      if (!draggingSessionId || draggingSessionId === session.id) return;
      const reorder =
        draggingSession?.pinned && session.pinned &&
        draggingSession.projectId === session.projectId;
      if (reorder && this.onReorderPin) {
        this.onReorderPin("session", draggingSessionId, session.id);
        draggingSessionId = null;
        draggingSession = null;
        return;
      }
      if (this.onDropSession) {
        this.onDropSession(draggingSessionId, { parentSessionId: session.id });
      }
    });
    section.append(row);

    if (!session.collapsed) {
      for (const child of session.children) {
        this.appendSessionNode(section, child, activeSessionId);
      }
    }
  }
}
