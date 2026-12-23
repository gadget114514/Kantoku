// Pure helpers for session branch visualisation and navigation.
// No DOM access so the branch bar, switcher modal and inline branch-point
// controls share the same calculations and can be unit-tested from Node.

import { truncate } from "./format.js";

function normalizeInfo(info = {}) {
  const activeLeaf = String(info?.activeLeaf || "");
  const leaves = Array.isArray(info?.leaves)
    ? info.leaves.filter((leaf) => leaf && typeof leaf === "object")
    : [];
  const branchPoints =
    info?.branchPoints && typeof info.branchPoints === "object"
      ? info.branchPoints
      : {};
  return { activeLeaf, leaves, branchPoints, info: info || {} };
}

export function shortBranchId(id, max = 8) {
  const value = String(id || "").trim();
  if (!value) return "";
  if (!(max > 0)) return "";
  return value.length <= max ? value : `${value.slice(0, max - 1)}…`;
}

export function sortLeavesNewestFirst(leaves = []) {
  return (Array.isArray(leaves) ? leaves : [])
    .map((leaf, index) => ({ leaf, index }))
    .sort((a, b) => {
      const ta = Date.parse(String(a.leaf?.ts || ""));
      const tb = Date.parse(String(b.leaf?.ts || ""));
      const hasA = Number.isFinite(ta);
      const hasB = Number.isFinite(tb);
      if (hasA && hasB && ta !== tb) return tb - ta;
      if (hasA !== hasB) return hasA ? -1 : 1;
      // Backend leaves are emitted in log order; later entries are newer.
      return b.index - a.index;
    })
    .map((item) => item.leaf);
}

export function shouldShowBranchBar(info = {}) {
  const { activeLeaf, leaves, info: raw } = normalizeInfo(info);
  if (leaves.length > 1) return true;
  const latestEntryId = String(
    raw.latestEntryId || (leaves.length > 0 ? leaves[leaves.length - 1]?.entryId : "") || "",
  );
  return Boolean(activeLeaf && latestEntryId && activeLeaf !== latestEntryId);
}

// Returns the branch list ordered newest-first.  When the active leaf points
// at an intermediate entry (branch switched without appending yet) it is not
// part of Session::leaves(), so we add a lightweight synthetic current entry
// to keep the position/switch list complete.
export function formatBranchLeaves(info = {}) {
  const { activeLeaf, leaves, info: raw } = normalizeInfo(info);
  const combined = leaves.map((leaf) => ({ ...leaf }));
  const hasActive = combined.some(
    (leaf) => String(leaf.entryId || "") === activeLeaf,
  );
  if (activeLeaf && !hasActive) {
    combined.push({
      entryId: activeLeaf,
      isActive: true,
      pendingActive: true,
      parentId: null,
      ts: String(raw.activeLeafTs || ""),
      role: "",
      preview: "",
      label: "",
      messageCount:
        Number(raw.branchMessageCount ?? raw.messageCount ?? 0) || 0,
      path: [],
    });
  }
  return sortLeavesNewestFirst(combined);
}

export function formatBranchList(info = {}) {
  const { activeLeaf } = normalizeInfo(info);
  const ordered = formatBranchLeaves(info);
  return ordered.map((leaf) => {
    const entryId = String(leaf.entryId || "");
    const label = String(leaf.label || "");
    return {
      ...leaf,
      entryId,
      isActive: Boolean(leaf.isActive || (activeLeaf && entryId === activeLeaf)),
      label,
      displayLabel: label || shortBranchId(entryId),
      previewText: truncate(String(leaf.preview || ""), 120),
      messageCount: Number(leaf.messageCount) || 0,
    };
  });
}

export function getActiveLeafPosition(info = {}) {
  const { activeLeaf } = normalizeInfo(info);
  const leaves = formatBranchList(info);
  let index = -1;
  if (activeLeaf) {
    index = leaves.findIndex((leaf) => leaf.entryId === activeLeaf);
  }
  if (index < 0) {
    index = leaves.findIndex((leaf) => leaf.isActive);
  }
  const active = index >= 0 ? leaves[index] : null;
  return {
    leaves,
    total: leaves.length,
    index,
    activeIndex: index >= 0 ? index + 1 : 0,
    activeLeaf: active,
    activeLeafId: String(active?.entryId || activeLeaf || ""),
  };
}

export function buildBranchBarModel(info = {}) {
  const { info: raw } = normalizeInfo(info);
  const position = getActiveLeafPosition(info);
  const active = position.activeLeaf;
  const activeLabel =
    active?.label || shortBranchId(position.activeLeafId) || "–";
  const messageCount =
    Number(
      active?.messageCount ??
        raw.branchMessageCount ??
        raw.messageCount ??
        0,
    ) || 0;
  return {
    visible: shouldShowBranchBar(info),
    leaves: position.leaves,
    total: position.total,
    activeIndex: position.activeIndex,
    activeLeaf: active,
    activeLeafId: position.activeLeafId,
    activeLabel,
    messageCount,
  };
}

// ---------------------------------------------------------------------------
// Branch point navigation
// ---------------------------------------------------------------------------

export function branchPointInfo(branchPoints, pointId) {
  const point =
    branchPoints && typeof branchPoints === "object"
      ? branchPoints[String(pointId || "")]
      : null;
  if (!point || typeof point !== "object") return null;
  const children = Array.isArray(point.children)
    ? point.children.map((child) => String(child || "")).filter(Boolean)
    : [];
  if (children.length < 2) return null;
  const rawIndex = Number(point.activeChildIndex);
  const activeChildIndex = Number.isFinite(rawIndex)
    ? Math.min(Math.max(Math.trunc(rawIndex), 0), children.length - 1)
    : 0;
  return {
    pointId: String(pointId || ""),
    children,
    count: children.length,
    activeChildIndex,
    position: activeChildIndex + 1,
  };
}

export function findLeafForChild(childId, leaves = [], activeLeafId = "") {
  const id = String(childId || "");
  if (!id) return null;
  const list = Array.isArray(leaves) ? leaves : [];
  for (const leaf of list) {
    if (!leaf) continue;
    const leafId = String(leaf.entryId || "");
    if (leafId === id) return leaf;
  }
  for (const leaf of list) {
    if (!leaf) continue;
    const paths = [leaf.path, leaf.ancestorIds, leaf.parentIds, leaf.branchPath];
    for (const candidate of paths) {
      if (Array.isArray(candidate) && candidate.map(String).includes(id)) {
        return leaf;
      }
    }
  }
  for (const leaf of list) {
    if (leaf && String(leaf.parentId || "") === id) return leaf;
  }
  return null;
}

export function branchPointNavigation(info = {}, pointId, direction = 1) {
  const { activeLeaf, leaves, branchPoints } = normalizeInfo(info);
  const point = branchPointInfo(branchPoints, pointId);
  if (!point) return null;
  const step =
    direction === -1 || direction === "prev" || direction === "left"
      ? -1
      : 1;
  const nextChildIndex =
    (point.activeChildIndex + step + point.count) % point.count;
  const targetChildId = point.children[nextChildIndex] || "";
  const orderedLeaves = formatBranchList(info);
  const activeLeafId =
    orderedLeaves.find((leaf) => leaf.isActive)?.entryId || activeLeaf;
  let targetLeaf = findLeafForChild(targetChildId, orderedLeaves, activeLeafId);
  if (!targetLeaf && nextChildIndex === point.activeChildIndex) {
    targetLeaf =
      orderedLeaves.find((leaf) => leaf.entryId === activeLeafId) || null;
  }
  const targetLeafId = String(
    targetLeaf?.entryId || targetChildId || "",
  );
  return {
    ...point,
    direction: step,
    nextChildIndex,
    nextPosition: nextChildIndex + 1,
    targetChildId,
    targetLeaf,
    targetLeafId,
  };
}

export function resolveBranchPointTarget(info = {}, pointId, direction = 1) {
  const navigation = branchPointNavigation(info, pointId, direction);
  return navigation ? navigation.targetLeafId : "";
}
