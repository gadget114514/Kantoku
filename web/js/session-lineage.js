// Pure helpers for the chat-pane lineage bar: ancestor breadcrumbs and direct
// child session summaries.  No DOM access so the calculations can be unit
// tested from Node.

import { sessionStatusKind } from "./session-tree.js";

function lookupNode(treeById, id) {
  if (!id || !treeById) return null;
  if (treeById instanceof Map) return treeById.get(id) || null;
  if (typeof treeById === "object") return treeById[id] || null;
  return null;
}

function entryTitle(node, id) {
  const raw = node?.title ?? node?.purpose ?? id;
  const text = String(raw ?? "").trim();
  return text || String(id || "");
}

function entryKind(node) {
  if (!node || typeof node !== "object") return "idle";
  if (node.kind) return String(node.kind);
  return sessionStatusKind(node);
}

function summary(node, id) {
  return {
    id: String(id || ""),
    title: entryTitle(node, id),
    kind: entryKind(node),
  };
}

function collectDirectChildren(currentId, currentNode, treeById) {
  const rawChildren = Array.isArray(currentNode?.children)
    ? currentNode.children
    : [];
  const entries = [];
  const seen = new Set();
  const pushChild = (value) => {
    const childId =
      typeof value === "string" ? value : String(value?.id ?? value?.sessionId ?? "");
    if (!childId || childId === currentId || seen.has(childId)) return;
    const node =
      (value && typeof value === "object" && (value.id || value.sessionId)
        ? value
        : lookupNode(treeById, childId));
    if (!node) return;
    seen.add(childId);
    entries.push({ id: childId, node });
  };
  if (rawChildren.length > 0) {
    for (const child of rawChildren) pushChild(child);
  } else if (treeById && (treeById instanceof Map || typeof treeById === "object")) {
    const values =
      treeById instanceof Map ? treeById.values() : Object.values(treeById);
    for (const node of values) {
      if (!node || typeof node !== "object") continue;
      const parentId = String(node.parentId ?? node.parentSessionId ?? "");
      if (parentId === currentId) {
        const id = String(node.id ?? node.sessionId ?? "");
        if (id) pushChild({ ...node, id });
      }
    }
  }
  return entries;
}

export function buildSessionLineage(sessionId, treeById) {
  const activeId = String(sessionId || "");
  const currentNode = lookupNode(treeById, activeId);
  if (!activeId || !currentNode) {
    return {
      ancestors: [],
      current: null,
      parent: null,
      children: [],
      runningChildCount: 0,
      attentionChildCount: 0,
      visible: false,
    };
  }

  const visited = new Set([activeId]);
  const ancestors = [];
  let parentId = String(
    currentNode.parentId ?? currentNode.parentSessionId ?? "",
  );
  while (parentId && !visited.has(parentId)) {
    const parentNode = lookupNode(treeById, parentId);
    if (!parentNode) break;
    visited.add(parentId);
    ancestors.push(summary(parentNode, parentId));
    parentId = String(parentNode.parentId ?? parentNode.parentSessionId ?? "");
  }
  ancestors.reverse();

  const children = collectDirectChildren(activeId, currentNode, treeById).map(
    ({ id, node }) => ({
      id,
      title: entryTitle(node, id),
      kind: entryKind(node),
      running: Boolean(node.running),
      attention: Boolean(node.attention),
      approval: Boolean(node.approval),
      unread: Boolean(node.unread),
      backgroundCount: Number(node.backgroundCount) || 0,
    }),
  );

  const runningChildCount = children.filter((child) => child.running).length;
  const attentionChildCount = children.filter(
    (child) => child.attention || child.approval,
  ).length;

  return {
    ancestors,
    current: summary(currentNode, activeId),
    parent: ancestors.length > 0 ? ancestors[ancestors.length - 1] : null,
    children,
    runningChildCount,
    attentionChildCount,
    visible: ancestors.length > 0 || children.length > 0,
  };
}

// Walks all descendants of `sessionId` in depth-first order with cycle
// protection, returning both the full list and any currently active runs.
export function collectDescendants(sessionId, treeById) {
  const rootId = String(sessionId || "");
  const rootNode = lookupNode(treeById, rootId);
  if (!rootId || !rootNode) {
    return {
      descendants: [],
      runningDescendants: [],
      backgroundDescendants: [],
      activeDescendants: [],
    };
  }
  const visited = new Set([rootId]);
  const descendants = [];
  const walk = (parentId, parentNode) => {
    for (const { id, node } of collectDirectChildren(parentId, parentNode, treeById)) {
      if (visited.has(id)) continue;
      visited.add(id);
      const entry = {
        id,
        title: entryTitle(node, id),
        kind: entryKind(node),
        running: Boolean(node.running),
        attention: Boolean(node.attention),
        approval: Boolean(node.approval),
        backgroundCount: Number(node.backgroundCount) || 0,
      };
      descendants.push(entry);
      walk(id, node);
    }
  };
  walk(rootId, rootNode);
  const runningDescendants = descendants.filter((item) => item.running);
  const backgroundDescendants = descendants.filter((item) => item.backgroundCount > 0);
  const activeDescendants = descendants.filter(
    (item) => item.running || item.backgroundCount > 0,
  );
  return {
    descendants,
    runningDescendants,
    backgroundDescendants,
    activeDescendants,
  };
}

function flattenGroupSessions(groups = []) {
  const result = [];
  const walk = (node) => {
    if (!node || !node.id) return;
    result.push(node);
    for (const child of node.children || []) walk(child);
  };
  for (const group of groups || []) {
    for (const root of group?.sessions || []) walk(root);
  }
  return result;
}

// Chooses the next active session after archiving `removedIds`.
// Keeps `activeSessionId` unchanged when it is not being archived.
export function pickNextActiveSessionAfterArchive({
  activeSessionId = "",
  targetSessionId = "",
  removedIds = [],
  treeById = null,
  groups = [],
  sessions = [],
  fallbackParentId = "",
  fallbackProjectId = "",
} = {}) {
  const active = String(activeSessionId || "");
  const removed =
    removedIds instanceof Set
      ? removedIds
      : new Set((removedIds || []).map((id) => String(id || "")));
  if (!active || !removed.has(active)) {
    return active;
  }

  // 1. Walk up from target (or explicit fallbackParentId) to the nearest surviving ancestor.
  const targetId = String(targetSessionId || "");
  const targetNode = lookupNode(treeById, targetId);
  const visited = new Set();
  let ancestorId = String(
    targetNode?.parentId ?? targetNode?.parentSessionId ?? fallbackParentId ?? "",
  );
  while (ancestorId && !visited.has(ancestorId)) {
    visited.add(ancestorId);
    if (!removed.has(ancestorId)) {
      const surviving =
        lookupNode(treeById, ancestorId) ||
        (sessions || []).find((item) => String(item?.sessionId || item?.id || "") === ancestorId);
      if (surviving) return ancestorId;
    }
    const ancestorNode = lookupNode(treeById, ancestorId);
    ancestorId = String(ancestorNode?.parentId ?? ancestorNode?.parentSessionId ?? "");
  }

  // 2. Prefer another surviving session in the same project group.
  const projectId = String(targetNode?.projectId ?? fallbackProjectId ?? "");
  const flatTree = flattenGroupSessions(groups);
  if (projectId) {
    const sameProject = flatTree.find(
      (node) => String(node.projectId || "") === projectId && !removed.has(node.id),
    );
    if (sameProject) return sameProject.id;
  }

  // 3. Fall back to the first surviving session in tree order, then flat session list.
  const firstTree = flatTree.find((node) => !removed.has(node.id));
  if (firstTree) return firstTree.id;

  for (const item of sessions || []) {
    const id = String(item?.sessionId ?? item?.id ?? "");
    if (id && !removed.has(id)) return id;
  }
  return "";
}
