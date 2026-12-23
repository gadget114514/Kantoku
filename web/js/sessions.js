// Left pane, Sessions tab: Project sections with pinned-first ordering and a
// collapsible parent/child Session tree (design 7.2.1).

import { h } from "./dom.js";
import { relativeTime } from "./format.js";
import { t } from "./i18n.js";
import { canReparentSessionInTree } from "./session-tree.js";

let draggingSessionId = null;
let draggingSession = null;
let draggingProjectId = null;

function sessionStatusTitle(session, kind = session.kind) {
  if (kind === "approval")
    return t("sessions.status.approval", "Waiting for approval");
  if (kind === "attention") return t("sessions.status.attention", "Needs attention");
  if (kind === "unread") return t("sessions.status.unread", "Unread output");
  if (kind === "running") return t("sessions.status.running", "Running");
  if (kind === "dormant") return t("sessions.status.dormant", "Dormant");
  if (kind === "archived") return t("sessions.status.archived", "Archived");
  return t("sessions.status.idle", "Idle");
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

  render(
    tree,
    { activeSessionId = "", runningSessionId = "", runningSessionIds = null } = {},
  ) {
    this.byId = tree?.byId || null;
    this.container.replaceChildren();
    if (!tree || tree.groups.length === 0) {
      this.container.append(
        h(
          "div",
          { class: "empty-state" },
          h("div", { class: "empty-title", text: t("sessions.empty", "No sessions yet") }),
          h("div", { class: "empty-hint", text: t("sessions.empty.hint", "Create a session to start supervising.") }),
        ),
      );
      return;
    }
    const running =
      runningSessionIds instanceof Set
        ? runningSessionIds
        : new Set([
            ...(Array.isArray(runningSessionIds) ? runningSessionIds : []),
            ...(runningSessionId ? [runningSessionId] : []),
          ]);
    for (const group of tree.groups) {
      this.container.append(this.renderGroup(group, activeSessionId, running));
    }
  }

  clearDropTargets() {
    this.container
      .querySelectorAll(".drop-target, .pin-drop, .drop-invalid")
      .forEach((node) => node.classList.remove("drop-target", "pin-drop", "drop-invalid"));
  }

  renderGroup(group, activeSessionId, runningSessionIds = new Set()) {
    const section = h("section", {
      class: `project-group${group.unclassified ? " unclassified" : ""}`,
      dataset: { projectId: group.id },
    });

    const caret = h("button", {
      type: "button",
      class: `caret${group.collapsed ? " collapsed" : ""}`,
      "aria-label": group.collapsed
        ? t("sessions.project.expand", "Expand group")
        : t("sessions.project.collapse", "Collapse group"),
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
          title: t("sessions.project.attention", "{count} sessions need attention").replace(
            "{count}",
            String(group.attentionCount),
          ),
          text: `!${group.attentionCount}`,
        })
      : null;
    const unread = group.unreadCount
      ? h("span", {
          class: "mini-count unread",
          title: t("sessions.project.unread", "{count} unread sessions").replace(
            "{count}",
            String(group.unreadCount),
          ),
          text: `●${group.unreadCount}`,
        })
      : null;

    const pin = h("button", {
      type: "button",
      class: `pin${group.pinned ? " pinned" : ""}`,
      title: group.pinned
        ? t("sessions.project.unpin", "Unpin group")
        : t("sessions.project.pin", "Pin group"),
      "aria-label": group.pinned
        ? t("sessions.project.unpin", "Unpin group")
        : t("sessions.project.pin", "Pin group"),
      text: group.pinned ? "★" : "☆",
    });
    pin.addEventListener("click", (event) => {
      event.stopPropagation();
      if (this.onProjectMenu) this.onProjectMenu(group, pin, "pin");
    });
    if (group.pinned && !group.unclassified) {
      pin.draggable = true;
      pin.title = t("sessions.project.reorder", "Drag onto another pinned group to reorder");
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
      title: t("sessions.project.actions", "Group actions"),
      "aria-label": t("sessions.project.actions", "Group actions"),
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
          ? t("sessions.project.unclassifiedTitle", "Sessions directly under the Workspace")
          : `${group.title} (${group.id})`,
      }),
      group.hasGoal
        ? h("span", {
            class: `goal-chip${group.goalAchieved ? " achieved" : ""}`,
            title: group.goal,
            text: group.goalAchieved
              ? t("sessions.project.goalAchieved", "◎ goal achieved")
              : t("sessions.project.goal", "◎ goal"),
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
              ? t("sessions.group.empty.unclassified", "No sessions directly under the Workspace.")
              : t("sessions.group.empty.project", "No sessions in this group."),
          }),
        );
      }
      for (const session of group.sessions) {
        this.appendSessionNode(section, session, activeSessionId, runningSessionIds);
      }
    }
    return section;
  }

  appendSessionNode(section, session, activeSessionId, runningSessionIds = new Set()) {
    const isRunning =
      runningSessionIds instanceof Set
        ? runningSessionIds.has(session.id)
        : runningSessionIds === session.id;
    const clampedDepth = Math.min(session.depth, 12);
    const rowAttrs = {
      class: `session-row${session.id === activeSessionId ? " active" : ""}${clampedDepth > 0 ? " is-child" : ""}`,
      draggable: "true",
      tabindex: "0",
      role: "treeitem",
      dataset: { sessionId: session.id, depth: String(clampedDepth) },
      "aria-level": String(session.depth + 1),
      title: `${session.title}\n${session.id}`,
    };
    if (session.childCount > 0) {
      rowAttrs["aria-expanded"] = String(!session.collapsed);
    }
    const row = h("div", rowAttrs);
    row.style.setProperty("--depth", String(clampedDepth));

    const caret = session.childCount
      ? h("button", {
          type: "button",
          class: `caret${session.collapsed ? " collapsed" : ""}`,
          "aria-label": session.collapsed
            ? t("sessions.session.expand", "Expand session")
            : t("sessions.session.collapse", "Collapse session"),
          text: "▾",
        })
      : h("span", { class: "caret-spacer" });
    if (session.childCount) {
      caret.addEventListener("click", (event) => {
        event.stopPropagation();
        if (this.onToggleSession) this.onToggleSession(session.id);
      });
    }

    let statusKind = session.kind;
    if (
      isRunning &&
      statusKind !== "approval" &&
      statusKind !== "attention"
    ) {
      statusKind = "running";
    }
    const statusTitle =
      isRunning && statusKind === "running"
        ? t("sessions.session.agentRunning", "Agent is running in this session")
        : sessionStatusTitle(session, statusKind);

    const backgroundCount = Number(session.backgroundCount) || 0;
    const subtreeBackgroundCount = Number(session.subtreeBackgroundCount) || 0;
    const visibleBackgroundCount =
      backgroundCount > 0
        ? backgroundCount
        : session.collapsed && subtreeBackgroundCount > 0
          ? subtreeBackgroundCount
          : 0;
    const backgroundCountTitle = t(
      "sessions.session.backgroundCount.title",
      "{count} background task(s) running",
    ).replace("{count}", String(visibleBackgroundCount));
    const hiddenDescendants =
      session.childCount > 0 && session.collapsed
        ? Number(session.descendantCount) || session.childCount
        : 0;
    const collapsedChildTone =
      session.subtreeApproval || session.subtreeAttention
        ? "attention"
        : session.subtreeRunning
          ? "running"
          : session.subtreeUnread
            ? "unread"
            : "";
    const collapsedChildTitle =
      hiddenDescendants > 0
        ? t(
            "sessions.session.collapsedChildren.title",
            "{count} collapsed child session(s)",
          ).replace("{count}", String(hiddenDescendants))
        : "";
    const rowItems = [
      caret,
      h("span", {
        class: `session-status-dot ${statusKind}`,
        title: statusTitle,
        role: "img",
        "aria-label": statusTitle,
      }),
      h("span", { class: "session-title", text: session.title }),
      hiddenDescendants > 0
        ? h("span", {
            class: `chip tiny-chip child-count-chip${collapsedChildTone ? ` ${collapsedChildTone}` : ""}`,
            text: `+${hiddenDescendants}`,
            title: collapsedChildTitle,
            "aria-label": collapsedChildTitle,
          })
        : null,
      visibleBackgroundCount > 0
        ? h("span", {
            class: "chip tiny-chip bg-count-chip",
            text: `⤵${visibleBackgroundCount}`,
            title: backgroundCountTitle,
            "aria-label": backgroundCountTitle,
          })
        : null,
      h("button", {
        type: "button",
        class: `pin row-pin${session.pinned ? " pinned" : ""}`,
        title: session.pinned
          ? t("sessions.session.unpinReorder", "Unpin session (drag onto another pinned session to reorder)")
          : t("sessions.session.pin", "Pin session"),
        "aria-label": session.pinned
          ? t("sessions.session.unpin", "Unpin session")
          : t("sessions.session.pin", "Pin session"),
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
        title: t("sessions.session.actions", "Session actions"),
        "aria-label": t("sessions.session.actions", "Session actions"),
        text: "⋯",
        onclick: (event) => {
          event.stopPropagation();
          if (this.onSessionMenu) this.onSessionMenu(session, event.currentTarget);
        },
      }),
    );
    row.append(...rowItems.filter(Boolean));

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
      const reorder =
        draggingSession?.pinned && session.pinned &&
        draggingSession.projectId === session.projectId;
      if (!reorder && !canReparentSessionInTree(this.byId, draggingSessionId, session.id)) {
        event.preventDefault();
        event.dataTransfer.dropEffect = "none";
        row.classList.remove("drop-target", "pin-drop");
        row.classList.add("drop-invalid");
        return;
      }
      event.preventDefault();
      event.dataTransfer.dropEffect = "move";
      row.classList.remove("drop-invalid");
      row.classList.add(reorder ? "pin-drop" : "drop-target");
    });
    row.addEventListener("dragleave", () => {
      row.classList.remove("drop-target", "pin-drop", "drop-invalid");
    });
    row.addEventListener("drop", (event) => {
      event.preventDefault();
      event.stopPropagation();
      row.classList.remove("drop-target", "pin-drop", "drop-invalid");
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
      if (!canReparentSessionInTree(this.byId, draggingSessionId, session.id)) {
        return;
      }
      if (this.onDropSession) {
        this.onDropSession(draggingSessionId, { parentSessionId: session.id });
      }
    });
    section.append(row);

    if (!session.collapsed) {
      for (const child of session.children) {
        this.appendSessionNode(section, child, activeSessionId, runningSessionIds);
      }
    }
  }
}
