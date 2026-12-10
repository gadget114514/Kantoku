// Pure Task lifecycle helpers shared by the Tasks tab bulk bar, per-task menus
// and the keyboard shortcuts.  Keeping the mapping here makes it testable
// without a DOM and keeps every entry point consistent with the TaskStore
// transition table (src/core/task/task.cpp).

export const TASK_STATUSES = [
  "draft",
  "ready",
  "queued",
  "running",
  "verifying",
  "done",
  "blocked",
  "waiting_decision",
  "paused",
  "failed",
  "cancelled",
];

export const TERMINAL_TASK_STATUSES = new Set(["done", "cancelled"]);
export const ACTIVE_TASK_STATUSES = new Set(["queued", "running", "verifying"]);

export const TASK_ACTIONS = [
  {
    id: "dispatch",
    label: "Dispatch",
    icon: "▶",
    title: "Put the task in the worker queue",
  },
  {
    id: "pause",
    label: "Pause",
    icon: "⏸",
    title: "Pause a queued or running task",
  },
  {
    id: "resume",
    label: "Resume",
    icon: "⏵",
    title: "Re-queue a paused task",
  },
  {
    id: "retry",
    label: "Retry",
    icon: "↻",
    title: "Retry a failed or blocked task",
  },
  {
    id: "takeover",
    label: "Takeover",
    icon: "✋",
    title: "Take over and mark the task done manually",
    danger: false,
  },
  {
    id: "cancel",
    label: "Cancel",
    icon: "✕",
    title: "Cancel the task",
    danger: true,
  },
];

export function taskActionById(id) {
  return TASK_ACTIONS.find((action) => action.id === id) || null;
}

// Resolves one action for one task.  Returns null when the action does not
// apply, otherwise { status, complete?, reason } ready for task.status.
export function taskActionPlan(actionId, task) {
  const status = String(task?.status || "draft");
  if (TERMINAL_TASK_STATUSES.has(status)) {
    if (actionId === "retry" && status === "cancelled") {
      return { status: "ready", reason: "Reopened from the Tasks tab" };
    }
    if (actionId === "dispatch" && status === "cancelled") {
      return null;
    }
    return null;
  }
  switch (actionId) {
    case "dispatch":
      if (status === "queued" || status === "running" || status === "verifying") return null;
      return { status: "queued", reason: "Dispatched from the Tasks tab" };
    case "pause":
      if (status === "paused") return null;
      return { status: "paused", reason: "Paused from the Tasks tab" };
    case "resume":
      if (status !== "paused") return null;
      return { status: "queued", reason: "Resumed from the Tasks tab" };
    case "retry":
      if (!["failed", "blocked"].includes(status)) return null;
      return { status: "queued", reason: "Retried from the Tasks tab" };
    case "takeover":
      return {
        status: "done",
        complete: true,
        reason: "Taken over in the GUI",
      };
    case "cancel":
      return { status: "cancelled", reason: "Cancelled from the Tasks tab" };
    default:
      return null;
  }
}

// Splits a selection into tasks the action can touch and the rest.
export function planBulkAction(actionId, tasks = []) {
  const applicable = [];
  const skipped = [];
  for (const task of tasks) {
    const plan = taskActionPlan(actionId, task);
    if (plan) applicable.push({ task, plan });
    else skipped.push(task);
  }
  return { applicable, skipped };
}

export function taskIdsOf(tasks = []) {
  return tasks.map((task) => String(task.id)).filter(Boolean);
}

// Checkbox semantics: marking done completes the task (successors unblock);
// clearing it reopens the task.
export function toggleTaskPlan(task, done) {
  const status = String(task?.status || "draft");
  if (done) {
    if (status === "done" || status === "cancelled") return null;
    return { status: "done", complete: true, reason: "Marked done in the GUI" };
  }
  if (status !== "done") return null;
  return { status: "ready", reason: "Reopened in the GUI" };
}
