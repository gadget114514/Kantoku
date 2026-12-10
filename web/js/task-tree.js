// Pure builders for the Tasks tab: hierarchy (parentId), dependency DAG and
// the open-task summary used for the tab badge.

import { naturalCompare } from "./format.js";

export const TERMINAL_TASK_STATUSES = new Set(["done", "cancelled"]);

export function isTaskTerminal(status) {
  return TERMINAL_TASK_STATUSES.has(String(status));
}

export function taskStatusKind(status) {
  const value = String(status || "draft");
  if (value === "running") return "running";
  if (value === "waiting_decision") return "attention";
  if (value === "blocked" || value === "failed") return "bad";
  if (value === "done") return "done";
  if (value === "paused" || value === "cancelled") return "idle";
  if (value === "queued" || value === "verifying") return "busy";
  return "ready";
}

function detectCycle(tasks, byId) {
  const indegree = new Map(tasks.map((task) => [task.id, 0]));
  const dependents = new Map(tasks.map((task) => [task.id, []]));
  for (const task of tasks) {
    for (const dependency of task.dependsOn || []) {
      if (!byId.has(dependency) || dependency === task.id) continue;
      indegree.set(task.id, (indegree.get(task.id) || 0) + 1);
      dependents.get(dependency).push(task.id);
    }
  }
  const queue = [...indegree.entries()].filter(([, value]) => value === 0).map(([id]) => id);
  let visited = 0;
  while (queue.length > 0) {
    const id = queue.shift();
    visited += 1;
    for (const next of dependents.get(id) || []) {
      indegree.set(next, indegree.get(next) - 1);
      if (indegree.get(next) === 0) queue.push(next);
    }
  }
  return visited < tasks.length;
}

export function buildTaskForest(tasks = []) {
  const byId = new Map(tasks.map((task) => [task.id, { ...task, children: [] }]));
  const roots = [];
  for (const task of byId.values()) {
    const parent = task.parentId ? byId.get(task.parentId) : null;
    if (parent && parent !== task) parent.children.push(task);
    else roots.push(task);
  }

  const sortRecursive = (list) => {
    list.sort(
      (a, b) =>
        (Number(b.priority) || 0) - (Number(a.priority) || 0) ||
        naturalCompare(a.id, b.id),
    );
    list.forEach((task) => sortRecursive(task.children));
  };
  sortRecursive(roots);

  const summary = { count: tasks.length, open: 0, running: 0, blocked: 0, byStatus: {} };
  const edges = [];
  const blockers = new Map();
  for (const task of tasks) {
    const status = String(task.status || "draft");
    summary.byStatus[status] = (summary.byStatus[status] || 0) + 1;
    if (!isTaskTerminal(status)) summary.open += 1;
    if (status === "running") summary.running += 1;
    if (status === "blocked") summary.blocked += 1;
    for (const dependency of task.dependsOn || []) {
      edges.push({ task: task.id, dependsOn: dependency });
    }
    const pending = (task.dependsOn || []).filter((dependency) => {
      const target = byId.get(dependency);
      return target && !isTaskTerminal(target.status);
    });
    if (pending.length > 0) blockers.set(task.id, pending);
  }

  return { roots, summary, edges, blockers, byId, hasCycle: detectCycle(tasks, byId) };
}

export function filterTaskForest(forest, { text = "", status = "" } = {}) {
  const query = text.trim().toLowerCase();
  const matches = (task) => {
    if (status && String(task.status) !== status) return false;
    if (!query) return true;
    return (
      task.id.toLowerCase().includes(query) ||
      String(task.title || "").toLowerCase().includes(query) ||
      (task.labels || []).some((label) => label.toLowerCase().includes(query))
    );
  };
  const keep = new Set();
  for (const task of forest.byId.values()) {
    if (!matches(task)) continue;
    keep.add(task.id);
    let parent = task.parentId ? forest.byId.get(task.parentId) : null;
    while (parent) {
      keep.add(parent.id);
      parent = parent.parentId ? forest.byId.get(parent.parentId) : null;
    }
  }
  const prune = (list) =>
    list
      .filter((task) => keep.has(task.id))
      .map((task) => ({ ...task, children: prune(task.children) }));
  return { roots: prune(forest.roots), count: keep.size };
}
