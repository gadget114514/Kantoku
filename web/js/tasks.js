// Left pane, Tasks tab: hierarchical task/card list with DAG dependencies,
// completion checkboxes, multi-select bulk actions and an inline detail fold.

import { h } from "./dom.js";
import { filterTaskForest, taskStatusKind } from "./task-tree.js";
import { TASK_ACTIONS, taskActionPlan } from "./task-actions.js";
import { naturalCompare, truncate } from "./format.js";
import { t } from "./i18n.js";

const STATUS_SYMBOL = {
  running: "●",
  attention: "!",
  bad: "✕",
  done: "✓",
  busy: "◔",
  ready: "○",
  idle: "·",
};

function taskStatusLabel(status) {
  const key = String(status || "");
  return t(`tasks.status.${key}`, key);
}

function jsonFold(title, value) {
  if (value == null || (typeof value === "object" && Object.keys(value).length === 0)) {
    return null;
  }
  const text = typeof value === "string" ? value : JSON.stringify(value, null, 2);
  return h(
    "details",
    { class: "fold task-fold" },
    h("summary", {}, h("span", { class: "fold-icon", text: "▸" }), h("span", { class: "fold-title", text: title })),
    h("div", { class: "fold-body" }, h("pre", { class: "json" }, h("code", { text }))),
  );
}

export class TasksView {
  constructor({
    container,
    summaryLabel = null,
    filterInput = null,
    statusSelect = null,
    bulkBar = null,
    onToggle = null,
    onBulkAction = null,
    onTaskAction = null,
    onTaskMenu = null,
    onCreateChild = null,
  } = {}) {
    this.container = container;
    this.summaryLabel = summaryLabel;
    this.filterInput = filterInput;
    this.statusSelect = statusSelect;
    this.bulkBar = bulkBar;
    this.onToggle = onToggle;
    this.onBulkAction = onBulkAction;
    this.onTaskAction = onTaskAction;
    this.onTaskMenu = onTaskMenu;
    this.onCreateChild = onCreateChild;
    this.forest = {
      roots: [],
      summary: { count: 0, open: 0, byStatus: {} },
      edges: [],
      blockers: new Map(),
      byId: new Map(),
    };
    this.expanded = new Set();
    this.selected = new Set();
    this.filterText = "";
    this.filterStatus = "";
    this.visibleIds = new Set();
    if (filterInput) {
      filterInput.addEventListener("input", () => {
        this.filterText = filterInput.value;
        this.paint();
      });
    }
    if (statusSelect) {
      statusSelect.addEventListener("change", () => {
        this.filterStatus = statusSelect.value;
        this.paint();
      });
    }
  }

  render(forest) {
    this.forest = forest;
    // Drop selections for tasks that no longer exist.
    for (const id of [...this.selected]) {
      if (!forest.byId.has(id)) this.selected.delete(id);
    }
    if (this.statusSelect) {
      const current = this.statusSelect.value;
      const statuses = Object.keys(forest.summary.byStatus || {}).sort();
      this.statusSelect.replaceChildren(
        h("option", { value: "", text: t("tasks.filter.all", "All statuses") }),
        ...statuses.map((status) =>
          h("option", {
            value: status,
            text: `${taskStatusLabel(status)} (${forest.summary.byStatus[status]})`,
          }),
        ),
      );
      this.statusSelect.value = statuses.includes(current) ? current : "";
      this.filterStatus = this.statusSelect.value;
    }
    this.paint();
  }

  selectedTasks() {
    return [...this.selected]
      .map((id) => this.forest.byId.get(id))
      .filter(Boolean);
  }

  clearSelection() {
    this.selected.clear();
    this.paint();
  }

  // Expands the ancestors of one task, selects it and scrolls it into view.
  focusTask(id) {
    const task = this.forest.byId.get(id);
    if (!task) return;
    let cursor = task;
    while (cursor) {
      this.expanded.add(cursor.id);
      cursor = cursor.parentId ? this.forest.byId.get(cursor.parentId) : null;
    }
    this.selected.clear();
    this.selected.add(id);
    this.paint();
    const row = this.container.querySelector(
      `[data-task-id="${window.CSS?.escape ? CSS.escape(id) : id}"]`,
    );
    if (row) {
      row.scrollIntoView({ block: "center" });
      row.focus();
    }
  }

  paint() {
    const forest = this.forest;
    if (this.summaryLabel) {
      const summary = forest.summary;
      this.summaryLabel.textContent =
        summary.count === 0
          ? t("tasks.summary.empty", "No tasks")
          : t(
              "tasks.summary",
              "{count} tasks · {open} open{running}{blocked}",
            )
              .replace("{count}", String(summary.count))
              .replace("{open}", String(summary.open))
              .replace(
                "{running}",
                summary.running
                  ? t("tasks.summary.running", " · {count} running").replace(
                      "{count}",
                      String(summary.running),
                    )
                  : "",
              )
              .replace(
                "{blocked}",
                summary.blocked
                  ? t("tasks.summary.blocked", " · {count} blocked").replace(
                      "{count}",
                      String(summary.blocked),
                    )
                  : "",
              );
    }
    this.container.replaceChildren();
    if (forest.summary.count === 0) {
      this.paintBulkBar();
      this.container.append(
        h(
          "div",
          { class: "empty-state" },
          h("div", { class: "empty-title", text: t("tasks.empty", "No tasks yet") }),
          h("div", {
            class: "empty-hint",
            text: t("tasks.empty.hint", "Create a task or import a Markdown card list to get started."),
          }),
        ),
      );
      return;
    }

    this.container.append(this.renderDagSummary(forest));
    const filtered = filterTaskForest(forest, {
      text: this.filterText,
      status: this.filterStatus,
    });
    this.visibleIds = new Set();
    const collect = (task) => {
      this.visibleIds.add(task.id);
      task.children.forEach(collect);
    };
    filtered.roots.forEach(collect);
    if (filtered.roots.length === 0) {
      this.paintBulkBar();
      this.container.append(
        h("div", { class: "empty-state" }, h("div", { class: "empty-hint", text: t("tasks.filter.empty", "No tasks match the filter.") })),
      );
      return;
    }
    for (const task of filtered.roots) this.appendTask(task, 0);
    this.paintBulkBar();
  }

  paintBulkBar() {
    if (!this.bulkBar) return;
    const selected = this.selectedTasks();
    this.bulkBar.replaceChildren();
    this.bulkBar.hidden = selected.length === 0;
    if (selected.length === 0) return;
    const allVisibleSelected =
      this.visibleIds.size > 0 && [...this.visibleIds].every((id) => this.selected.has(id));
    const selectAll = h("input", {
      type: "checkbox",
      class: "task-check",
      checked: allVisibleSelected,
      title: allVisibleSelected
        ? t("tasks.bulk.clear", "Clear selection")
        : t("tasks.bulk.selectAll", "Select all visible tasks"),
      "aria-label": t("tasks.bulk.selectAll", "Select all visible tasks"),
    });
    selectAll.addEventListener("change", () => {
      if (selectAll.checked) {
        for (const id of this.visibleIds) this.selected.add(id);
      } else {
        this.selected.clear();
      }
      this.paint();
    });
    const clear = h("button", {
      type: "button",
      class: "tiny",
      title: t("tasks.bulk.clear", "Clear selection"),
      text: "×",
    });
    clear.addEventListener("click", () => this.clearSelection());
    this.bulkBar.append(
      selectAll,
      h("span", {
        class: "toolbar-label",
        text: t("tasks.bulk.selected", "{count} selected").replace("{count}", String(selected.length)),
      }),
      ...TASK_ACTIONS.map((action) => {
        const count = selected.filter((task) => taskActionPlan(action.id, task)).length;
        const label = t(`tasks.action.${action.id}.label`, action.label);
        const actionTitle = t(`tasks.action.${action.id}.title`, action.title);
        const button = h("button", {
          type: "button",
          class: `small ghost${action.danger ? " danger" : ""}`,
          title: `${actionTitle}${count
            ? t("tasks.bulk.applies", " ({count} of {total})")
                .replace("{count}", String(count))
                .replace("{total}", String(selected.length))
            : t("tasks.bulk.notApplicable", " (no selected task applies)")}`,
          text: label,
        });
        button.disabled = count === 0;
        button.addEventListener("click", () => {
          if (this.onBulkAction) this.onBulkAction(action.id, selected.map((task) => task.id));
        });
        return button;
      }),
      clear,
    );
  }

  renderDagSummary(forest) {
    const edges = forest.edges;
    const summary = h(
      "div",
      { class: "dag-summary" },
      h("span", {
        class: "chip",
        text: t("tasks.dag.edges", "DAG · {count} edges").replace("{count}", String(edges.length)),
      }),
      forest.hasCycle
        ? h("span", { class: "chip bad", text: t("tasks.dag.cycle", "cycle detected") })
        : null,
      forest.blockers.size
        ? h("span", {
            class: "chip warn",
            text: t("tasks.dag.blocked", "{count} blocked").replace("{count}", String(forest.blockers.size)),
          })
        : null,
    );
    if (edges.length === 0) return summary;
    const list = h(
      "div",
      { class: "dag-edges" },
      edges
        .slice()
        .sort((a, b) => naturalCompare(a.task, b.task))
        .map((edge) =>
          h(
            "div",
            { class: "dag-edge" },
            h("span", { class: "dag-node", text: edge.task }),
            h("span", { class: "dag-arrow", text: "→" }),
            h("span", { class: "dag-node muted", text: edge.dependsOn }),
          ),
        ),
    );
    return h(
      "details",
      { class: "dag" },
      h("summary", {}, summary),
      h("div", { class: "dag-body" }, list),
    );
  }

  appendTask(task, depth) {
    const kind = taskStatusKind(task.status);
    const expanded = this.expanded.has(task.id);
    const blockers = this.forest.blockers.get(task.id) || [];
    const selected = this.selected.has(task.id);
    const row = h(
      "div",
      {
        class: `task-row status-${kind}${selected ? " selected" : ""}`,
        dataset: { taskId: task.id },
        tabindex: "0",
      },
      h("input", {
        type: "checkbox",
        class: "task-select",
        checked: selected,
        title: t("tasks.selectForBulk", "Select for bulk actions"),
        "aria-label": t("tasks.selectTask", "Select {id}").replace("{id}", task.id),
        onclick: (event) => {
          event.stopPropagation();
          if (event.target.checked) this.selected.add(task.id);
          else this.selected.delete(task.id);
          this.paint();
        },
      }),
      h("input", {
        type: "checkbox",
        class: "task-check",
        checked: task.status === "done",
        title: task.status === "done" ? t("tasks.reopen", "Reopen task") : t("tasks.markDone", "Mark task done"),
        "aria-label": t("tasks.markDone.id", "Mark {id} done").replace("{id}", task.id),
        onclick: (event) => {
          event.stopPropagation();
          if (this.onToggle) this.onToggle(task, event.target.checked);
        },
      }),
      h("span", {
        class: `status-dot ${kind}`,
        title: String(task.status),
        text: STATUS_SYMBOL[kind] || "○",
      }),
      h("span", { class: "task-id", text: task.id }),
      h("span", { class: "task-title", text: truncate(task.title || t("tasks.untitled", "(untitled)"), 70) }),
      h("span", { class: `chip status-chip ${kind}`, text: taskStatusLabel(task.status) }),
      task.priority ? h("span", { class: "chip", text: `P${task.priority}` }) : null,
      blockers.length
        ? h("span", {
            class: "chip bad",
            title: t("tasks.blockedBy", "Blocked by {list}").replace("{list}", blockers.join(", ")),
            text: `⛓ ${blockers.length}`,
          })
        : (task.dependsOn || []).length
          ? h("span", { class: "chip", title: task.dependsOn.join(", "), text: `⛓ ${task.dependsOn.length}` })
          : null,
      (task.labels || []).slice(0, 2).map((label) => h("span", { class: "chip muted", text: label })),
      task.children.length
        ? h("span", { class: "caret-hint", text: expanded ? "▾" : "▸" })
        : null,
      h("button", {
        type: "button",
        class: "icon-button row-menu",
        title: t("tasks.actions", "Task actions"),
        "aria-label": t("tasks.actions", "Task actions"),
        text: "⋯",
        onclick: (event) => {
          event.stopPropagation();
          if (this.onTaskMenu) this.onTaskMenu(task, event.currentTarget);
        },
      }),
    );
    row.style.setProperty("--depth", String(Math.min(depth, 10)));
    const toggle = () => {
      if (expanded) this.expanded.delete(task.id);
      else this.expanded.add(task.id);
      this.paint();
    };
    row.addEventListener("click", (event) => {
      if (event.target.closest("input") || event.target.closest("button")) return;
      toggle();
    });
    row.addEventListener("keydown", (event) => {
      if (event.key === "Enter" || event.key === " ") {
        event.preventDefault();
        toggle();
      }
    });
    row.addEventListener("contextmenu", (event) => {
      event.preventDefault();
      if (this.onTaskMenu) this.onTaskMenu(task, row);
    });
    this.container.append(row);

    if (expanded) this.container.append(this.renderTaskDetail(task, depth));

    if (expanded) {
      for (const child of task.children) this.appendTask(child, depth + 1);
    }
  }

  renderTaskDetail(task, depth) {
    const detail = h("div", { class: "task-detail" });
    detail.style.setProperty("--depth", String(Math.min(depth, 10)));
    const meta = [];
    if (task.projectId) meta.push(`${t("tasks.detail.project", "project")} ${task.projectId}`);
    if (task.parentId) meta.push(`${t("tasks.detail.parent", "parent")} ${task.parentId}`);
    if (task.linkedSessions && task.linkedSessions.length) {
      meta.push(`${t("tasks.detail.sessions", "sessions")} ${task.linkedSessions.join(", ")}`);
    }
    if (task.updatedAt) meta.push(`${t("tasks.detail.updated", "updated")} ${task.updatedAt}`);
    if (meta.length) detail.append(h("div", { class: "task-meta", text: meta.join(" · ") }));
    if (task.labels && task.labels.length) {
      detail.append(
        h(
          "div",
          { class: "task-labels" },
          task.labels.map((label) => h("span", { class: "chip", text: label })),
        ),
      );
    }
    if (task.dependsOn && task.dependsOn.length) {
      detail.append(
        h(
          "div",
          { class: "task-deps" },
          h("span", { class: "muted", text: t("tasks.detail.dependsOn", "depends on ") }),
          task.dependsOn.map((id) => h("span", { class: "chip", text: id })),
        ),
      );
    }
    const actions = TASK_ACTIONS.filter((action) => taskActionPlan(action.id, task));
    if (actions.length || this.onCreateChild) {
      detail.append(
        h(
          "div",
          { class: "task-actions" },
          ...actions.map((action) => {
            const button = h("button", {
              type: "button",
              class: `small ghost${action.danger ? " danger" : ""}`,
              title: t(`tasks.action.${action.id}.title`, action.title),
              text: `${action.icon} ${t(`tasks.action.${action.id}.label`, action.label)}`,
            });
            button.addEventListener("click", () => {
              if (this.onTaskAction) this.onTaskAction(action.id, task);
            });
            return button;
          }),
          this.onCreateChild
            ? h("button", {
                type: "button",
                class: "small ghost",
                title: t("tasks.createChild.title", "Create a child task"),
                text: t("tasks.createChild", "＋ Child"),
                onclick: () => this.onCreateChild(task),
              })
            : null,
        ),
      );
    }
    const folds = [
      jsonFold(t("tasks.fold.spec", "Spec"), task.spec),
      jsonFold(t("tasks.fold.success", "Success criteria"), task.success),
      jsonFold(t("tasks.fold.execution", "Execution"), task.execution),
      jsonFold(t("tasks.fold.backend", "Backend"), task.backend),
      jsonFold(t("tasks.fold.artifacts", "Artifacts"), task.artifacts),
      task.notes && task.notes.length
        ? h(
            "details",
            { class: "fold task-fold" },
            h("summary", {}, h("span", { class: "fold-icon", text: "▸" }), h("span", { class: "fold-title", text: t("tasks.fold.notes", "Notes ({count})").replace("{count}", String(task.notes.length)) })),
            h(
              "div",
              { class: "fold-body" },
              task.notes.map((note) => h("div", { class: "task-note", text: String(note) })),
            ),
          )
        : null,
    ].filter(Boolean);
    detail.append(...folds);
    if (folds.length === 0) {
      detail.append(h("div", { class: "muted small", text: t("tasks.fold.empty", "No extra details recorded.") }));
    }
    return detail;
  }
}
