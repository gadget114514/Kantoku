// Session graph for the right pane (design 7.2 / 6.0.6).
//
// Nodes are Sessions, edges are port connections (plus the implicit
// parent -> child link).  Each node shows its status and the latest output
// version, so the supervisor can see who produced what without opening every
// session.  The layout is a pure function and can be unit tested in Node.

import { h } from "./dom.js";
import { codePointLength, sliceCodePoints } from "./format.js";
import { t } from "./i18n.js";
import { sessionStatusKind, statusSymbolFor } from "./session-tree.js";

function nodeStatusLabel(status) {
  const key = String(status || "idle");
  return t(`sessions.status.${key}`, key);
}

const SVG_NS = "http://www.w3.org/2000/svg";
const NODE_WIDTH = 172;
const NODE_HEIGHT = 48;
const COLUMN_GAP = 34;
const ROW_GAP = 16;
const MARGIN_X = 14;
const MARGIN_Y = 34;

function svg(tag, attributes = {}, ...children) {
  const node = document.createElementNS(SVG_NS, tag);
  for (const [key, value] of Object.entries(attributes || {})) {
    if (value == null || value === false) continue;
    node.setAttribute(key, String(value));
  }
  for (const child of children.flat(Infinity)) {
    if (child == null || child === false) continue;
    node.append(child instanceof Node ? child : document.createTextNode(String(child)));
  }
  return node;
}

// Splits "sess_1.out.summary" / "sess_1.in.review" into its parts.  The
// dispatcher serializes edges as these endpoint strings.
export function parseGraphEndpoint(value) {
  if (value && typeof value === "object") {
    return {
      session: String(value.session || ""),
      direction: "",
      port: Array.isArray(value.select) ? value.select.join(",") : "",
      select: value.select || [],
    };
  }
  const text = String(value || "");
  const marker = text.lastIndexOf(".out.");
  const inMarker = text.lastIndexOf(".in.");
  if (marker >= 0) {
    return { session: text.slice(0, marker), direction: "out", port: text.slice(marker + 5), select: [] };
  }
  if (inMarker >= 0) {
    return { session: text.slice(0, inMarker), direction: "in", port: text.slice(inMarker + 4), select: [] };
  }
  return { session: text, direction: "", port: "", select: [] };
}

function toIdSet(value) {
  if (value instanceof Set) return value;
  if (Array.isArray(value)) return new Set(value.map((item) => String(item || "")).filter(Boolean));
  return new Set();
}

function toBackgroundCountMap(value) {
  const counts = new Map();
  const add = (id, amount) => {
    const key = String(id || "");
    const num = Number(amount) || 0;
    if (!key || num <= 0) return;
    counts.set(key, (counts.get(key) || 0) + num);
  };
  if (value instanceof Map) {
    for (const [id, count] of value.entries()) add(id, count);
  } else if (Array.isArray(value)) {
    for (const item of value) {
      if (typeof item === "string") add(item, 1);
      else if (item && typeof item === "object") {
        add(item.sessionId ?? item.id ?? "", item.count ?? 1);
      }
    }
  } else if (value && typeof value === "object") {
    for (const [id, count] of Object.entries(value)) add(id, count);
  }
  return counts;
}

function statusKind(node) {
  return sessionStatusKind(node);
}

function statusSymbol(kind) {
  return statusSymbolFor(kind);
}

export function latestOutput(node) {
  const versions = [];
  const outputs = node.outValues || {};
  for (const [port, item] of Object.entries(outputs)) {
    versions.push({ port, version: Number(item?.version) || 0 });
  }
  versions.sort((a, b) => b.version - a.version || a.port.localeCompare(b.port));
  return {
    version: Math.max(Number(node.outputVersion) || 0, versions[0]?.version || 0),
    ports: versions,
  };
}

// Counts ports that currently hold data: output ports with a published value
// (version > 0 or a non-empty value) and input ports with received entries.
export function nodePortContents(node) {
  const outValues = node?.outValues && typeof node.outValues === "object" ? node.outValues : {};
  let out = 0;
  for (const item of Object.values(outValues)) {
    if (!item || typeof item !== "object") continue;
    const version = Number(item.version) || 0;
    const value = item.value;
    const hasValue =
      value !== null &&
      value !== undefined &&
      !(typeof value === "string" && value.trim() === "") &&
      !(Array.isArray(value) && value.length === 0);
    if (version > 0 || hasValue) out += 1;
  }
  const inValues = node?.inValues && typeof node.inValues === "object" ? node.inValues : {};
  let input = 0;
  for (const list of Object.values(inValues)) {
    if (Array.isArray(list) && list.length > 0) input += 1;
  }
  return { in: input, out, total: input + out, hasAny: input + out > 0 };
}

// Pure layout: returns one group per Project with positioned nodes and edges.
export function layoutSessionGraph({
  nodes = [],
  edges = [],
  projects = [],
  projectFilter = "",
  positions = null,
  runningSessionIds = [],
  approvalSessionIds = [],
  backgroundRunCounts = null,
} = {}) {
  const runningSet = toIdSet(runningSessionIds);
  const approvalSet = toIdSet(approvalSessionIds);
  const bgCounts = toBackgroundCountMap(backgroundRunCounts);
  const byId = new Map();
  const normalized = nodes.map((raw) => {
    const id = String(raw.sessionId || "");
    const node = {
      id,
      title: String(raw.purpose || id),
      projectId: raw.projectId == null ? "" : String(raw.projectId),
      parentId: String(raw.parentSessionId || ""),
      status: String(raw.status || "idle"),
      attention: Boolean(raw.attention),
      approval: Boolean(raw.approval) || approvalSet.has(id),
      running: Boolean(raw.running) || runningSet.has(id),
      unread: Boolean(raw.unread),
      backgroundCount: bgCounts.get(id) || Number(raw.backgroundCount) || 0,
      pinned: Boolean(raw.pinned),
      pinOrder: Number(raw.pinOrder) || 0,
      outputVersion: Number(raw.outputVersion) || 0,
      lastSeenOutputVersion: Number(raw.lastSeenOutputVersion) || 0,
      ports: raw.ports || { in: [], out: [] },
      outValues: raw.outValues || {},
      inValues: raw.inValues || {},
      layoutX: Number.isFinite(raw.layoutX) ? raw.layoutX : null,
      layoutY: Number.isFinite(raw.layoutY) ? raw.layoutY : null,
      updatedAt: raw.updatedAt || "",
      raw,
    };
    node.kind = statusKind(node);
    node.symbol = statusSymbol(node.kind);
    node.output = latestOutput(node);
    node.portContents = nodePortContents(node);
    byId.set(id, node);
    return node;
  });

  const projectById = new Map((projects || []).map((project) => [String(project.id), project]));
  const grouped = new Map();
  for (const node of normalized) {
    if (projectFilter && node.projectId !== projectFilter) continue;
    if (!grouped.has(node.projectId)) grouped.set(node.projectId, []);
    grouped.get(node.projectId).push(node);
  }

  const explicitEdges = (edges || []).map((edge) => {
    const from = parseGraphEndpoint(edge.from);
    const to = parseGraphEndpoint(edge.to);
    const broken = Boolean(edge.broken);
    return {
      fromSession: from.session,
      fromPort: from.port,
      toSession: to.session,
      toPort: to.port,
      when: String(edge.when || ""),
      broken,
      brokenReason: broken ? String(edge.brokenReason || "") : "",
    };
  });

  const groups = [];
  for (const [projectId, members] of grouped) {
    const memberIds = new Set(members.map((node) => node.id));
    const depthOf = new Map();
    for (const node of members) depthOf.set(node.id, 0);
    for (let pass = 0; pass < members.length; pass += 1) {
      let changed = false;
      for (const node of members) {
        if (!node.parentId || !memberIds.has(node.parentId)) continue;
        const next = Math.min(20, (depthOf.get(node.parentId) || 0) + 1);
        if (next > depthOf.get(node.id)) {
          depthOf.set(node.id, next);
          changed = true;
        }
      }
      if (!changed) break;
    }

    const columns = new Map();
    for (const node of members) {
      const depth = depthOf.get(node.id) || 0;
      if (!columns.has(depth)) columns.set(depth, []);
      columns.get(depth).push(node);
    }
    const positioned = [];
    let maxX = 0;
    let maxY = 0;
    for (const [depth, column] of [...columns.entries()].sort((a, b) => a[0] - b[0])) {
      column.sort(
        (a, b) =>
          (a.pinned === b.pinned ? 0 : a.pinned ? -1 : 1) ||
          a.pinOrder - b.pinOrder ||
          a.title.localeCompare(b.title),
      );
      column.forEach((node, index) => {
        node.x = MARGIN_X + depth * (NODE_WIDTH + COLUMN_GAP);
        node.y = MARGIN_Y + index * (NODE_HEIGHT + ROW_GAP);
        maxX = Math.max(maxX, node.x + NODE_WIDTH);
        maxY = Math.max(maxY, node.y + NODE_HEIGHT);
        positioned.push(node);
      });
    }

    const edgeModels = [];
    for (const node of positioned) {
      if (!node.parentId || !memberIds.has(node.parentId)) continue;
      const from = byId.get(node.parentId);
      if (!from) continue;
      edgeModels.push({
        kind: "parent",
        from,
        to: node,
        label: "",
        broken: false,
        brokenReason: "",
      });
    }
    for (const edge of explicitEdges) {
      const from = byId.get(edge.fromSession);
      const to = byId.get(edge.toSession);
      if (!from || !to || !memberIds.has(from.id) || !memberIds.has(to.id)) continue;
      edgeModels.push({
        kind: "port",
        from,
        to,
        fromPort: edge.fromPort,
        toPort: edge.toPort,
        label: `${edge.fromPort}→${edge.toPort}`,
        when: edge.when,
        broken: edge.broken,
        brokenReason: edge.brokenReason,
      });
    }

    const project = projectById.get(projectId) || null;
    const group = {
      projectId,
      title: project ? project.title : projectId ? projectId : "Unclassified",
      unclassified: !project,
      pinned: Boolean(project?.pinned),
      nodes: positioned,
      edges: edgeModels,
      width: maxX + MARGIN_X,
      height: maxY + 20,
    };
    const nodePositions = {};
    for (const node of positioned) {
      if (Number.isFinite(node.layoutX) && Number.isFinite(node.layoutY)) {
        nodePositions[node.id] = { x: node.layoutX, y: node.layoutY };
      }
    }
    if (Object.keys(nodePositions).length > 0) {
      applyPositionOverrides(group, nodePositions);
    }
    if (positions && typeof positions === "object") {
      applyPositionOverrides(group, positions);
    }
    groups.push(group);
  }

  groups.sort((a, b) => {
    if (a.unclassified !== b.unclassified) return a.unclassified ? 1 : -1;
    if (a.pinned !== b.pinned) return a.pinned ? -1 : 1;
    return a.title.localeCompare(b.title);
  });
  return { groups, nodeCount: normalized.length };
}

// Applies saved drag position overrides ({ [sessionId]: { x, y } }) to a
// laid-out group and expands its bounding box so dragged nodes stay visible.
export function applyPositionOverrides(group, positions = {}) {
  if (!group || !Array.isArray(group.nodes)) return group;
  const map = positions && typeof positions === "object" ? positions : {};
  for (const node of group.nodes) {
    const saved = map[node.id];
    if (saved && Number.isFinite(saved.x) && Number.isFinite(saved.y)) {
      node.x = Math.max(0, saved.x);
      node.y = Math.max(0, saved.y);
    }
    group.width = Math.max(group.width, node.x + NODE_WIDTH + MARGIN_X + 30);
    group.height = Math.max(group.height, node.y + NODE_HEIGHT + 20);
  }
  return group;
}

export function edgeTooltip(edge, { editable = false } = {}) {
  if (!edge) return "";
  const fromTitle = edge.from?.title || edge.from?.id || "";
  const toTitle = edge.to?.title || edge.to?.id || "";
  const header = fromTitle || toTitle ? `${fromTitle} → ${toTitle}` : "";
  const lines = [];
  if (header) lines.push(header);
  if (edge.broken) {
    lines.push(
      edge.brokenReason
        ? t("graph.edge.brokenReason", "Broken: {reason}").replace(
            "{reason}",
            String(edge.brokenReason),
          )
        : t("graph.edge.broken", "Broken edge"),
    );
  }
  if (editable) {
    lines.push("click to edit / disconnect");
  }
  return edge.broken || editable ? lines.join("\n") : "";
}

const EDGE_CLEARANCE = 8;
const EDGE_EPS = 0.5;

function dedupeSorted(values) {
  const sorted = [...values].filter(Number.isFinite).sort((a, b) => a - b);
  const out = [];
  for (const value of sorted) {
    if (!out.length || Math.abs(value - out[out.length - 1]) > 0.01) {
      out.push(value);
    }
  }
  return out;
}

function nearestIndex(values, target) {
  let best = 0;
  let bestDelta = Infinity;
  for (let index = 0; index < values.length; index += 1) {
    const delta = Math.abs(values[index] - target);
    if (delta < bestDelta) {
      best = index;
      bestDelta = delta;
    }
  }
  return best;
}

function simplifyPolyline(points) {
  const out = [];
  for (const point of points) {
    const last = out[out.length - 1];
    if (!last || Math.hypot(point.x - last.x, point.y - last.y) > 0.01) {
      out.push({ x: point.x, y: point.y });
    }
  }
  for (let index = 1; index < out.length - 1;) {
    const a = out[index - 1];
    const b = out[index];
    const c = out[index + 1];
    const cross = (b.x - a.x) * (c.y - b.y) - (b.y - a.y) * (c.x - b.x);
    const dot = (b.x - a.x) * (c.x - b.x) + (b.y - a.y) * (c.y - b.y);
    // Keep backtracking middle points (for example a detour that bends out
    // and returns) even though they are collinear.
    if (Math.abs(cross) < 0.01 && dot >= 0) {
      out.splice(index, 1);
    } else {
      index += 1;
    }
  }
  return out;
}

function fallbackRoute(sx, sy, tx, ty) {
  const bend = Math.max(sx, tx) + 26;
  return simplifyPolyline([
    { x: sx, y: sy },
    { x: bend, y: sy },
    { x: bend, y: ty },
    { x: tx, y: ty },
  ]);
}

function routeFallback(from, to) {
  const sx = from.x + NODE_WIDTH;
  const sy = from.y + NODE_HEIGHT / 2;
  const tx = to.x;
  const ty = to.y + NODE_HEIGHT / 2;
  return fallbackRoute(sx, sy, tx, ty);
}

// Orthogonal A* router over obstacle-edge grid lines. The path leaves the
// source's right port and enters the target's left port while staying clear of
// every node box (with EDGE_CLEARANCE padding).
export function routeEdgePoints(from, to, obstacles = []) {
  if (
    !from ||
    !to ||
    !Number.isFinite(from.x) ||
    !Number.isFinite(from.y) ||
    !Number.isFinite(to.x) ||
    !Number.isFinite(to.y)
  ) {
    return [];
  }
  if (from === to) return routeFallback(from, to);

  const sx = from.x + NODE_WIDTH;
  const sy = from.y + NODE_HEIGHT / 2;
  const tx = to.x;
  const ty = to.y + NODE_HEIGHT / 2;
  const rects = [];
  for (const node of obstacles || []) {
    if (!node || !Number.isFinite(node.x) || !Number.isFinite(node.y)) continue;
    rects.push({
      left: node.x - EDGE_CLEARANCE,
      right: node.x + NODE_WIDTH + EDGE_CLEARANCE,
      top: node.y - EDGE_CLEARANCE,
      bottom: node.y + NODE_HEIGHT + EDGE_CLEARANCE,
    });
  }
  const start = { x: sx + EDGE_CLEARANCE, y: sy };
  const goal = { x: tx - EDGE_CLEARANCE, y: ty };
  const insideRect = (rect, x, y) =>
    x > rect.left + EDGE_EPS &&
    x < rect.right - EDGE_EPS &&
    y > rect.top + EDGE_EPS &&
    y < rect.bottom - EDGE_EPS;
  const pointFree = (point) =>
    !rects.some((rect) => insideRect(rect, point.x, point.y));
  if (!pointFree(start) || !pointFree(goal)) {
    return fallbackRoute(sx, sy, tx, ty);
  }

  const xsRaw = [start.x, goal.x];
  const ysRaw = [start.y, goal.y];
  for (const rect of rects) {
    xsRaw.push(rect.left, rect.right);
    ysRaw.push(rect.top, rect.bottom);
  }
  let minX = Math.min(start.x, goal.x, ...xsRaw);
  let maxX = Math.max(start.x, goal.x, ...xsRaw);
  let minY = Math.min(start.y, goal.y, ...ysRaw);
  let maxY = Math.max(start.y, goal.y, ...ysRaw);
  xsRaw.push(minX - 16, maxX + 16);
  ysRaw.push(minY - 16, maxY + 16);
  const xs = dedupeSorted(xsRaw);
  const ys = dedupeSorted(ysRaw);
  const cols = xs.length;
  const rows = ys.length;
  const total = cols * rows;

  const pointFreeAt = (ix, iy) => {
    const x = xs[ix];
    const y = ys[iy];
    return !rects.some((rect) => insideRect(rect, x, y));
  };
  const blockedH = new Uint8Array((cols - 1) * rows);
  for (let iy = 0; iy < rows; iy += 1) {
    const y = ys[iy];
    for (let ix = 0; ix < cols - 1; ix += 1) {
      const x1 = xs[ix];
      const x2 = xs[ix + 1];
      blockedH[iy * (cols - 1) + ix] = rects.some(
        (rect) =>
          y > rect.top + EDGE_EPS &&
          y < rect.bottom - EDGE_EPS &&
          x2 > rect.left + EDGE_EPS &&
          x1 < rect.right - EDGE_EPS,
      )
        ? 1
        : 0;
    }
  }
  const blockedV = new Uint8Array(cols * Math.max(0, rows - 1));
  for (let ix = 0; ix < cols; ix += 1) {
    const x = xs[ix];
    for (let iy = 0; iy < rows - 1; iy += 1) {
      const y1 = ys[iy];
      const y2 = ys[iy + 1];
      blockedV[ix * (rows - 1) + iy] = rects.some(
        (rect) =>
          x > rect.left + EDGE_EPS &&
          x < rect.right - EDGE_EPS &&
          y2 > rect.top + EDGE_EPS &&
          y1 < rect.bottom - EDGE_EPS,
      )
        ? 1
        : 0;
    }
  }

  const startX = nearestIndex(xs, start.x);
  const startY = nearestIndex(ys, start.y);
  const goalX = nearestIndex(xs, goal.x);
  const goalY = nearestIndex(ys, goal.y);
  const startKey = startY * cols + startX;
  const goalKey = goalY * cols + goalX;

  const gScore = new Float64Array(total).fill(Infinity);
  const cameFrom = new Int32Array(total).fill(-1);
  const closed = new Uint8Array(total);
  const heap = [];
  const heapPush = (key, f) => {
    heap.push([f, key]);
    let index = heap.length - 1;
    while (index > 0) {
      const parent = (index - 1) >> 1;
      if (heap[parent][0] <= heap[index][0]) break;
      [heap[parent], heap[index]] = [heap[index], heap[parent]];
      index = parent;
    }
  };
  const heapPop = () => {
    const top = heap[0];
    const last = heap.pop();
    if (heap.length > 0) {
      heap[0] = last;
      let index = 0;
      for (;;) {
        const left = index * 2 + 1;
        const right = left + 1;
        let smallest = index;
        if (left < heap.length && heap[left][0] < heap[smallest][0]) {
          smallest = left;
        }
        if (right < heap.length && heap[right][0] < heap[smallest][0]) {
          smallest = right;
        }
        if (smallest === index) break;
        [heap[smallest], heap[index]] = [heap[index], heap[smallest]];
        index = smallest;
      }
    }
    return top;
  };
  const heuristic = (ix, iy) =>
    Math.abs(xs[ix] - xs[goalX]) + Math.abs(ys[iy] - ys[goalY]);

  gScore[startKey] = 0;
  heapPush(startKey, heuristic(startX, startY));
  let found = false;
  while (heap.length > 0) {
    const [, key] = heapPop();
    if (closed[key]) continue;
    closed[key] = 1;
    if (key === goalKey) {
      found = true;
      break;
    }
    const ix = key % cols;
    const iy = Math.floor(key / cols);
    const candidates = [];
    if (ix > 0 && !blockedH[iy * (cols - 1) + (ix - 1)]) {
      candidates.push([ix - 1, iy]);
    }
    if (ix < cols - 1 && !blockedH[iy * (cols - 1) + ix]) {
      candidates.push([ix + 1, iy]);
    }
    if (iy > 0 && !blockedV[ix * (rows - 1) + (iy - 1)]) {
      candidates.push([ix, iy - 1]);
    }
    if (iy < rows - 1 && !blockedV[ix * (rows - 1) + iy]) {
      candidates.push([ix, iy + 1]);
    }
    for (const [nx, ny] of candidates) {
      const nextKey = ny * cols + nx;
      if (closed[nextKey] || !pointFreeAt(nx, ny)) continue;
      const cost =
        Math.abs(xs[nx] - xs[ix]) + Math.abs(ys[ny] - ys[iy]);
      const tentative = gScore[key] + cost;
      if (tentative < gScore[nextKey]) {
        gScore[nextKey] = tentative;
        cameFrom[nextKey] = key;
        heapPush(nextKey, tentative + heuristic(nx, ny));
      }
    }
  }
  if (!found) return fallbackRoute(sx, sy, tx, ty);

  const route = [];
  for (let key = goalKey; key !== -1; key = cameFrom[key]) {
    route.push({ x: xs[key % cols], y: ys[Math.floor(key / cols)] });
    if (key === startKey) break;
  }
  route.reverse();
  return simplifyPolyline([
    { x: sx, y: sy },
    ...route,
    { x: tx, y: ty },
  ]);
}

function cubicBezierPoint(spec, t) {
  const mt = 1 - t;
  const a = mt * mt * mt;
  const b = 3 * mt * mt * t;
  const c = 3 * mt * t * t;
  const d = t * t * t;
  return {
    x: a * spec.p0.x + b * spec.c1.x + c * spec.c2.x + d * spec.p3.x,
    y: a * spec.p0.y + b * spec.c1.y + c * spec.c2.y + d * spec.p3.y,
  };
}

function sampleBezier(spec, steps = 32) {
  const points = [];
  for (let index = 0; index <= steps; index += 1) {
    points.push(cubicBezierPoint(spec, index / steps));
  }
  return points;
}

function directBezierSpec(from, to) {
  const x1 = from.x + NODE_WIDTH;
  const y1 = from.y + NODE_HEIGHT / 2;
  const x2 = to.x;
  const y2 = to.y + NODE_HEIGHT / 2;
  if (x2 >= x1 + 8) {
    const mid = (x1 + x2) / 2;
    return {
      p0: { x: x1, y: y1 },
      c1: { x: mid, y: y1 },
      c2: { x: mid, y: y2 },
      p3: { x: x2, y: y2 },
    };
  }
  const bend = Math.max(x1, x2) + 26;
  return {
    p0: { x: x1, y: y1 },
    c1: { x: bend, y: y1 },
    c2: { x: bend, y: y2 },
    p3: { x: x2, y: y2 },
  };
}

function directBezierPath(spec) {
  return `M ${spec.p0.x} ${spec.p0.y} C ${spec.c1.x} ${spec.c1.y}, ${spec.c2.x} ${spec.c2.y}, ${spec.p3.x} ${spec.p3.y}`;
}

function directBezierClear(spec, from, to, obstacles) {
  const samples = sampleBezier(spec, 48);
  for (const node of obstacles || []) {
    if (!node || !Number.isFinite(node.x) || !Number.isFinite(node.y)) continue;
    const pad = node === from || node === to ? 0 : 4;
    const left = node.x - pad;
    const right = node.x + NODE_WIDTH + pad;
    const top = node.y - pad;
    const bottom = node.y + NODE_HEIGHT + pad;
    for (const point of samples) {
      if (
        point.x > left + 0.5 &&
        point.x < right - 0.5 &&
        point.y > top + 0.5 &&
        point.y < bottom - 0.5
      ) {
        return false;
      }
    }
  }
  return true;
}

function svgPathFromPoints(points, radius = 14) {
  if (!Array.isArray(points) || points.length === 0) return "";
  if (points.length === 1) {
    return `M ${points[0].x} ${points[0].y}`;
  }
  const kappa = 0.5522847498;
  let d = `M ${points[0].x} ${points[0].y}`;
  for (let index = 1; index < points.length - 1; index += 1) {
    const prev = points[index - 1];
    const current = points[index];
    const next = points[index + 1];
    const len1 = Math.hypot(current.x - prev.x, current.y - prev.y);
    const len2 = Math.hypot(next.x - current.x, next.y - current.y);
    if (len1 < 0.01 || len2 < 0.01) continue;
    const ux = (current.x - prev.x) / len1;
    const uy = (current.y - prev.y) / len1;
    const vx = (next.x - current.x) / len2;
    const vy = (next.y - current.y) / len2;
    const r = Math.min(radius, len1 / 2, len2 / 2);
    const before = { x: current.x - ux * r, y: current.y - uy * r };
    const after = { x: current.x + vx * r, y: current.y + vy * r };
    const c1 = {
      x: before.x + ux * r * kappa,
      y: before.y + uy * r * kappa,
    };
    const c2 = {
      x: after.x - vx * r * kappa,
      y: after.y - vy * r * kappa,
    };
    d += ` L ${before.x} ${before.y} C ${c1.x} ${c1.y}, ${c2.x} ${c2.y}, ${after.x} ${after.y}`;
  }
  const last = points[points.length - 1];
  d += ` L ${last.x} ${last.y}`;
  return d;
}

const MAX_ROUTE_DETOUR_RATIO = 3.0;

function polylineLength(points) {
  let total = 0;
  for (let index = 1; index < (points || []).length; index += 1) {
    total += Math.hypot(
      points[index].x - points[index - 1].x,
      points[index].y - points[index - 1].y,
    );
  }
  return total;
}

// Returns both the SVG path and a polyline representation for hit testing /
// labels. Forward/adjacent connections use a direct cubic Bezier when it stays
// clear of all node boxes. If an obstacle-avoiding route becomes long relative
// to the straight-line distance between the ports, use the original direct
// cubic Bezier algorithm; otherwise draw the A* route with rounded cubic
// Bezier segments.
export function edgeGeometry(from, to, obstacles = []) {
  if (
    !from ||
    !to ||
    !Number.isFinite(from.x) ||
    !Number.isFinite(from.y) ||
    !Number.isFinite(to.x) ||
    !Number.isFinite(to.y)
  ) {
    return { points: [], path: "" };
  }
  if (from !== to) {
    const direct = directBezierSpec(from, to);
    if (directBezierClear(direct, from, to, obstacles)) {
      return {
        points: sampleBezier(direct, 32),
        path: directBezierPath(direct),
      };
    }
    const points = routeEdgePoints(from, to, obstacles);
    const straightDistance = Math.hypot(
      direct.p3.x - direct.p0.x,
      direct.p3.y - direct.p0.y,
    );
    const routeLength = polylineLength(points);
    if (
      straightDistance > 0 &&
      routeLength > straightDistance * MAX_ROUTE_DETOUR_RATIO
    ) {
      return {
        points: sampleBezier(direct, 32),
        path: directBezierPath(direct),
      };
    }
    return { points, path: svgPathFromPoints(points) };
  }
  const points = routeEdgePoints(from, to, obstacles);
  return { points, path: svgPathFromPoints(points) };
}

function pointOnPolyline(points, fraction = 0.5) {
  if (!Array.isArray(points) || points.length === 0) return { x: 0, y: 0 };
  if (points.length === 1) return { ...points[0] };
  let total = 0;
  const lengths = [];
  for (let index = 1; index < points.length; index += 1) {
    const length = Math.hypot(
      points[index].x - points[index - 1].x,
      points[index].y - points[index - 1].y,
    );
    lengths.push(length);
    total += length;
  }
  let remaining = total * Math.max(0, Math.min(1, fraction));
  for (let index = 0; index < lengths.length; index += 1) {
    const length = lengths[index];
    if (remaining <= length || index === lengths.length - 1) {
      const ratio = length > 0 ? Math.min(1, remaining / length) : 0;
      return {
        x: points[index].x + (points[index + 1].x - points[index].x) * ratio,
        y: points[index].y + (points[index + 1].y - points[index].y) * ratio,
      };
    }
    remaining -= length;
  }
  return { ...points[points.length - 1] };
}

let markerCounter = 0;

const BUILTIN_OUT_PORTS = [
  { name: "summary", kind: "summary" },
  { name: "decisions", kind: "decisions" },
  { name: "artifacts", kind: "artifact" },
  { name: "openIssues", kind: "text" },
];

const BUILTIN_IN_PORTS = [
  { name: "instructions", kind: "text" },
  { name: "children", kind: "summary" },
];

export function normalizePortName(name) {
  const text = String(name || "").trim();
  if (text.startsWith("out.")) return text.slice(4);
  if (text.startsWith("in.")) return text.slice(3);
  return text;
}

// Lists selectable port options for one side ("out" or "in") of a graph node:
// declared node.ports first, followed by standard builtin ports not already listed.
export function nodePortOptions(node, direction = "out") {
  const rawList = Array.isArray(node?.ports?.[direction]) ? node.ports[direction] : [];
  const builtins = direction === "in" ? BUILTIN_IN_PORTS : BUILTIN_OUT_PORTS;
  const seen = new Set();
  const options = [];
  const pushPort = (entry, builtin) => {
    const rawName = typeof entry === "string" ? entry : entry?.name;
    const name = normalizePortName(rawName);
    if (!name || seen.has(name)) return;
    seen.add(name);
    const kind = typeof entry === "object" && entry?.kind ? String(entry.kind) : "";
    const description =
      typeof entry === "object" && entry?.description ? String(entry.description) : "";
    options.push({
      value: name,
      name,
      kind,
      description,
      builtin,
      label: kind
        ? t("graph.port.label", "{name} ({kind})")
            .replace("{name}", name)
            .replace("{kind}", kind === "in" ? t("graph.port.in", "in") : kind === "out" ? t("graph.port.out", "out") : kind)
        : name,
    });
  };
  for (const item of rawList) pushPort(item, false);
  for (const item of builtins) pushPort(item, true);
  return options;
}

export function connectionPortOptions(fromNode, toNode) {
  const fromPorts = nodePortOptions(fromNode, "out");
  const toPorts = nodePortOptions(toNode, "in");
  return {
    fromPorts,
    toPorts,
    defaultFromPort: fromPorts[0]?.value || "summary",
    defaultToPort: toPorts[0]?.value || "instructions",
  };
}

export function buildConnectParams(
  fromSession,
  toSession,
  { fromPort = "", toPort = "", approved = true } = {},
) {
  const params = { fromSession, toSession, approved };
  const cleanFrom = normalizePortName(fromPort);
  const cleanTo = normalizePortName(toPort);
  if (cleanFrom) params.fromPort = cleanFrom;
  if (cleanTo) params.toPort = cleanTo;
  return params;
}

// Returns true when `candidateId` is a descendant of `ancestorId` in `nodeById`
// (Map<id, { parentId }> or plain object). Guards against cycles.
export function isDescendantSession(nodeById, candidateId, ancestorId) {
  if (!nodeById || !candidateId || !ancestorId) return false;
  const get = (id) => (nodeById instanceof Map ? nodeById.get(id) : nodeById[id]);
  const visited = new Set();
  let current = String(candidateId);
  const target = String(ancestorId);
  while (current && !visited.has(current)) {
    visited.add(current);
    const entry = get(current);
    const parentId = String(entry?.parentId ?? entry?.parentSessionId ?? "");
    if (!parentId) return false;
    if (parentId === target) return true;
    current = parentId;
  }
  return false;
}

// Resolves a graph node drag-drop onto either a project group header or
// another node. Returns `{ kind, sessionId, params }` for a `session.move`
// RPC, or `null` when the drag should remain a plain position move.
export function resolveNodeDropAction(
  node,
  target,
  { altKey = false, nodeById = null } = {},
) {
  if (!node || !node.id || !target) return null;
  const sessionId = String(node.id);
  const currentProjectId = node.projectId == null ? "" : String(node.projectId);
  const currentParentId = String(node.parentId ?? node.parentSessionId ?? "");

  if (target.kind === "project") {
    const projectId = target.projectId == null ? "" : String(target.projectId);
    // Already a root session in this project: nothing to move.
    if (projectId === currentProjectId && !currentParentId) return null;
    return { kind: "project", sessionId, params: { projectId } };
  }

  if (target.kind === "node") {
    if (!altKey) return null;
    const parentSessionId = String(target.sessionId || "");
    if (!parentSessionId || parentSessionId === sessionId) return null;
    if (parentSessionId === currentParentId) return null;
    if (nodeById && isDescendantSession(nodeById, parentSessionId, sessionId)) return null;
    return { kind: "parent", sessionId, params: { parentSessionId } };
  }

  return null;
}

export class GraphView {
  // onConnect(fromSessionId, toSessionId, { fromPort, toPort }) is called when
  // the user drops a drag-connection onto another node and confirms ports in
  // the picker; onDisconnect(edge) when a port edge is clicked;
  // onSessionMenu(node, anchor, event) when a node is right-clicked;
  // onMoveSession(sessionId, target) when a node is Alt-dropped onto another
  // node ({ parentSessionId }) or dropped onto a project header ({ projectId }).
  // All are optional: without them the graph is view-only.
  constructor({
    container,
    onSelectSession = null,
    onSessionMenu = null,
    onConnect = null,
    onDisconnect = null,
    onMoveSession = null,
    onSetLayout = null,
    onResetLayout = null,
  } = {}) {
    this.container = container;
    this.onSelectSession = onSelectSession;
    this.onSessionMenu = onSessionMenu;
    this.onConnect = onConnect;
    this.onDisconnect = onDisconnect;
    this.onMoveSession = onMoveSession;
    this.onSetLayout = onSetLayout;
    this.onResetLayout = onResetLayout;
    this.positions = {};
    this.data = { nodes: [], edges: [], projects: [] };
    this.nodeById = new Map();
    this.closePicker = null;
    this.projectFilter = "";
  }

  render({
    nodes = [],
    edges = [],
    projects = [],
    activeSessionId = "",
    runningSessionIds = [],
    approvalSessionIds = [],
    backgroundRunCounts = null,
  } = {}) {
    this.data = {
      nodes,
      edges,
      projects,
      runningSessionIds,
      approvalSessionIds,
      backgroundRunCounts,
    };
    this.positions = {};
    for (const raw of nodes || []) {
      const id = String(raw?.sessionId || "");
      if (id && Number.isFinite(raw.layoutX) && Number.isFinite(raw.layoutY)) {
        this.positions[id] = { x: raw.layoutX, y: raw.layoutY };
      }
    }
    this.activeSessionId = activeSessionId;
    this.paint();
  }

  syncRawNodeLayout(sessionId, layout) {
    for (const raw of this.data.nodes || []) {
      if (!raw || String(raw.sessionId || "") !== sessionId) continue;
      if (layout && Number.isFinite(layout.layoutX) && Number.isFinite(layout.layoutY)) {
        raw.layoutX = layout.layoutX;
        raw.layoutY = layout.layoutY;
      } else {
        delete raw.layoutX;
        delete raw.layoutY;
      }
    }
  }

  setProjectFilter(projectId = "") {
    this.projectFilter = projectId;
    this.paint();
  }

  paint() {
    this.container.replaceChildren();
    const { groups } = layoutSessionGraph({ ...this.data, projectFilter: this.projectFilter });
    this.nodeById = new Map();
    for (const group of groups) {
      for (const node of group.nodes) this.nodeById.set(node.id, node);
    }
    if (this.projectFilter) {
      const project = (this.data.projects || []).find((item) => item.id === this.projectFilter);
      const clear = h("button", {
        type: "button",
        class: "chip",
        title: t("graph.showAll.title", "Show every group"),
        text: t("graph.showAll", "× show all"),
      });
      clear.addEventListener("click", () => this.setProjectFilter(""));
      this.container.append(
        h(
          "div",
          { class: "graph-filter" },
          h("span", {
            class: "chip warn",
            text: t("graph.project", "group: {name}").replace("{name}", project?.title || this.projectFilter),
          }),
          clear,
        ),
      );
    }
    if (groups.length === 0) {
      this.container.append(
        h(
          "div",
          { class: "empty-state" },
          h("div", { class: "empty-title", text: t("graph.empty", "No sessions in the graph") }),
          h("div", { class: "empty-hint", text: t("graph.empty.hint", "Create a session to see it here.") }),
        ),
      );
      return;
    }
    const hasBrokenEdges = groups.some((group) => group.edges.some((edge) => edge.broken));
    const legend = h(
      "div",
      { class: "graph-legend" },
      h("span", { class: "chip", text: t("graph.legend.node", "node = session") }),
      h("span", { class: "chip", text: t("graph.legend.port", "solid = port edge") }),
      h("span", { class: "chip", text: t("graph.legend.portData", "◈ = port has data") }),
      h("span", { class: "chip", text: t("graph.legend.parent", "dashed = parent") }),
      hasBrokenEdges
        ? h("span", { class: "chip bad", text: t("graph.legend.broken", "red = broken edge") })
        : null,
      this.onConnect
        ? h("span", { class: "chip", text: t("graph.legend.connect", "drag ● → node = connect") })
        : null,
      this.onDisconnect
        ? h("span", { class: "chip", text: t("graph.legend.edit", "click edge = edit") })
        : null,
      this.onSessionMenu
        ? h("span", { class: "chip", text: t("graph.legend.actions", "right-click node = actions") })
        : null,
      this.onMoveSession
        ? h("span", { class: "chip", text: t("graph.legend.move", "Alt+drag → node = child · drag → header = move") })
        : null,
      Object.keys(this.positions).length ? this.resetButton() : null,
    );
    this.container.append(legend);
    for (const group of groups) this.container.append(this.renderGroup(group));
  }

  renderGroup(group) {
    applyPositionOverrides(group, this.positions);
    const edgeViews = [];
    const markerId = `graph-arrow-${++markerCounter}`;
    const brokenMarkerId = `graph-arrow-broken-${markerCounter}`;
    const canvas = svg(
      "svg",
      {
        class: "graph-svg",
        viewBox: `0 0 ${Math.max(group.width, 260)} ${Math.max(group.height, 90)}`,
        width: Math.max(group.width, 260),
        height: Math.max(group.height, 90),
        role: "img",
        "aria-label": t("graph.aria.group", "{title} session graph").replace(
          "{title}",
          String(group.title || ""),
        ),
      },
      svg(
        "defs",
        {},
        svg(
          "marker",
          {
            id: markerId,
            viewBox: "0 0 10 10",
            refX: 9,
            refY: 5,
            markerWidth: 6,
            markerHeight: 6,
            orient: "auto-start-reverse",
          },
          svg("path", { d: "M 0 0 L 10 5 L 0 10 z", class: "graph-arrow-head" }),
        ),
        svg(
          "marker",
          {
            id: brokenMarkerId,
            viewBox: "0 0 10 10",
            refX: 9,
            refY: 5,
            markerWidth: 6,
            markerHeight: 6,
            orient: "auto-start-reverse",
          },
          svg("path", { d: "M 0 0 L 10 5 L 0 10 z", class: "graph-arrow-head broken" }),
        ),
      ),
    );

    for (const edge of group.edges) {
      const editable = edge.kind === "port" && Boolean(this.onDisconnect);
      const tooltip = edgeTooltip(edge, { editable });
      const geometry = edgeGeometry(edge.from, edge.to, group.nodes);
      const points = geometry.points;
      const d = geometry.path;
      const path = svg("path", {
        d,
        class: `graph-edge ${edge.kind}${edge.broken ? " broken" : ""}`,
        "marker-end": `url(#${edge.broken ? brokenMarkerId : markerId})`,
      });
      if (tooltip && !editable) {
        path.append(svg("title", {}, tooltip));
      }
      canvas.append(path);
      const view = { edge, points, paths: [path], label: null };
      edgeViews.push(view);
      if (editable) {
        // A wide invisible stroke makes the thin edge easy to hit.
        const hit = svg("path", { d, class: "graph-edge-hit" });
        if (tooltip) hit.append(svg("title", {}, tooltip));
        hit.addEventListener("click", (event) => {
          event.stopPropagation();
          this.onDisconnect(
            {
              fromSession: edge.from.id,
              toSession: edge.to.id,
              fromPort: edge.fromPort,
              toPort: edge.toPort,
              when: edge.when,
              broken: edge.broken,
              brokenReason: edge.brokenReason,
            },
            event,
          );
        });
        canvas.append(hit);
        view.paths.push(hit);
      }
      if (edge.label) {
        const point = pointOnPolyline(points, 0.5);
        view.label = svg(
          "text",
          {
            x: point.x,
            y: point.y,
            class: `graph-edge-label${edge.broken ? " broken" : ""}`,
            "text-anchor": "middle",
          },
          edge.label,
        );
        if (edge.broken && tooltip) {
          view.label.append(svg("title", {}, tooltip));
        }
        canvas.append(view.label);
      }
    }

    for (const node of group.nodes) {
      const topRightOffset =
        (node.pinned ? 14 : 0) + (node.portContents?.hasAny ? 14 : 0);
      const bgLabel =
        node.backgroundCount > 0 ? `⤵${node.backgroundCount}` : "";
      const element = svg(
        "g",
        {
          class: `graph-node status-${node.kind}${node.id === this.activeSessionId ? " active" : ""}`,
          transform: `translate(${node.x}, ${node.y})`,
          tabindex: "0",
          role: "button",
          "data-session-id": node.id,
          "aria-label": `${node.title} (${nodeStatusLabel(node.kind)})`,
        },
        svg("rect", { class: "graph-node-box", width: NODE_WIDTH, height: NODE_HEIGHT, rx: 7 }),
        svg("text", { class: "graph-node-symbol", x: 10, y: 18 }, node.symbol),
        svg(
          "text",
          { class: "graph-node-title", x: 24, y: 18 },
          codePointLength(node.title) > 22
            ? `${sliceCodePoints(node.title, 0, 21)}…`
            : node.title,
        ),
        svg(
          "text",
          { class: "graph-node-meta", x: 10, y: 33 },
          `${nodeStatusLabel(node.kind)}${
            node.kind !== "attention" && node.attention
              ? t("graph.meta.attention", " · attention")
              : node.kind !== "unread" && node.unread
                ? t("graph.meta.unread", " · unread")
                : ""
          }`,
        ),
        svg(
          "text",
          { class: "graph-node-version", x: NODE_WIDTH - 10, y: 33, "text-anchor": "end" },
          t("graph.node.output", "out v{version}").replace(
            "{version}",
            String(node.output.version),
          ),
        ),
        bgLabel
          ? svg(
              "text",
              {
                class: "graph-node-bg",
                x: NODE_WIDTH - 12 - topRightOffset,
                y: 15,
                "text-anchor": "end",
                "data-background-count": String(node.backgroundCount),
              },
              bgLabel,
              svg(
                "title",
                {},
                t(
                  "sessions.session.backgroundCount.title",
                  "{count} background task(s) running",
                ).replace("{count}", String(node.backgroundCount)),
              ),
            )
          : null,
        node.portContents?.hasAny
          ? svg(
              "text",
              {
                class: "graph-node-port-icon",
                x: NODE_WIDTH - (node.pinned ? 26 : 12),
                y: 15,
                "text-anchor": "end",
                "data-port-contents": `${node.portContents.in}/${node.portContents.out}`,
              },
              "◈",
              svg(
                "title",
                {},
                t("graph.node.portData", "port data: {in} in / {out} out")
                  .replace("{in}", String(node.portContents.in))
                  .replace("{out}", String(node.portContents.out)),
              ),
            )
          : null,
        node.pinned
          ? svg("text", { class: "graph-node-pin", x: NODE_WIDTH - 12, y: 15, "text-anchor": "end" }, "★")
          : null,
      );
      element.addEventListener("click", () => {
        if (this.suppressClick) {
          this.suppressClick = false;
          return;
        }
        if (this.onSelectSession) this.onSelectSession(node.id);
      });
      element.addEventListener("pointerdown", (event) =>
        this.startNodeDrag(event, canvas, element, node, edgeViews, group.nodes),
      );
      if (this.onConnect) {
        const handle = svg("circle", {
          class: "graph-node-handle",
          cx: NODE_WIDTH,
          cy: NODE_HEIGHT / 2,
          r: 6,
        });
        handle.append(svg("title", {}, "Drag onto another session to connect"));
        handle.addEventListener("pointerdown", (event) => this.startConnectDrag(event, canvas, node));
        element.append(handle);
      }
      element.addEventListener("contextmenu", (event) => {
        if (!this.onSessionMenu) return;
        event.preventDefault();
        event.stopPropagation();
        this.closeConnectPicker();
        this.onSessionMenu(node, element, event);
      });
      element.addEventListener("keydown", (event) => {
        if (event.key === "Enter" || event.key === " ") {
          event.preventDefault();
          if (this.onSelectSession) this.onSelectSession(node.id);
        } else if (
          this.onSessionMenu &&
          (event.key === "ContextMenu" || (event.key === "F10" && event.shiftKey))
        ) {
          event.preventDefault();
          this.closeConnectPicker();
          this.onSessionMenu(node, element, event);
        }
      });
      const titleLines = [
        node.title,
        node.id,
        t("graph.node.ports", "ports: {in} in / {out} out")
          .replace("{in}", String((node.ports.in || []).length))
          .replace("{out}", String((node.ports.out || []).length)),
      ];
      if (node.portContents?.hasAny) {
        titleLines.push(
          t("graph.node.portData", "port data: {in} in / {out} out")
            .replace("{in}", String(node.portContents.in))
            .replace("{out}", String(node.portContents.out)),
        );
      }
      const title = svg("title", {}, titleLines.join("\n"));
      element.append(title);
      canvas.append(element);
    }

    return h(
      "section",
      { class: `graph-group${group.unclassified ? " unclassified" : ""}` },
      h(
        "header",
        {
          class: "graph-group-head",
          "data-project-id": group.unclassified ? "" : group.projectId,
        },
        h("span", { class: "graph-group-title", text: group.title }),
        h("span", {
          class: "chip muted",
          text: t("graph.group.sessions", "{count} sessions").replace("{count}", String(group.nodes.length)),
        }),
      ),
      canvas,
    );
  }

  // Moves a node with the pointer; every edge touching it is re-routed live.
  // A press that does not move past a few pixels stays a click (select).
  // Dropping onto a project group header moves the session to that project;
  // Alt-dropping onto another node makes it a child of that node. Plain drag
  // elsewhere keeps move-position.
  startNodeDrag(event, canvas, element, node, edgeViews, obstacles = []) {
    if (event.button !== 0) return;
    const startX = event.clientX;
    const startY = event.clientY;
    const originX = node.x;
    const originY = node.y;
    const originCanvasWidth = Number(canvas.getAttribute("width")) || 0;
    const originCanvasHeight = Number(canvas.getAttribute("height")) || 0;
    const matrix = canvas.getScreenCTM();
    const scale = matrix && matrix.a ? matrix.a : 1;
    let dragging = false;
    let lastClientX = startX;
    let lastClientY = startY;
    let dropTargetEl = null;

    const syncGeometry = () => {
      element.setAttribute("transform", `translate(${node.x}, ${node.y})`);
      // Re-route every edge because the dragged box can block or unblock any of
      // the group's orthogonal paths.
      for (const view of edgeViews) {
        const geometry = edgeGeometry(view.edge.from, view.edge.to, obstacles);
        const points = geometry.points;
        view.points = points;
        const d = geometry.path;
        for (const path of view.paths) path.setAttribute("d", d);
        if (view.label) {
          const point = pointOnPolyline(points, 0.5);
          view.label.setAttribute("x", point.x);
          view.label.setAttribute("y", point.y);
        }
      }
    };

    const hitDropTarget = (clientX, clientY) => {
      if (!this.onMoveSession) return null;
      const hits =
        typeof document.elementsFromPoint === "function"
          ? document.elementsFromPoint(clientX, clientY)
          : typeof document.elementFromPoint === "function"
            ? [document.elementFromPoint(clientX, clientY)].filter(Boolean)
            : [];
      for (const hit of hits) {
        if (!hit || element.contains(hit)) continue;
        const head = hit.closest ? hit.closest(".graph-group-head[data-project-id]") : null;
        if (head && this.container.contains(head)) {
          return {
            kind: "project",
            projectId: head.getAttribute("data-project-id") ?? "",
            element: head,
          };
        }
        const groupEl = hit.closest ? hit.closest(".graph-node[data-session-id]") : null;
        if (groupEl && groupEl !== element && this.container.contains(groupEl)) {
          return {
            kind: "node",
            sessionId: groupEl.getAttribute("data-session-id") || "",
            element: groupEl,
          };
        }
      }
      return null;
    };

    const setDropHighlight = (nextEl) => {
      if (nextEl === dropTargetEl) return;
      if (dropTargetEl) dropTargetEl.classList.remove("drop-target");
      dropTargetEl = nextEl;
      if (dropTargetEl) dropTargetEl.classList.add("drop-target");
    };

    const updateDropTarget = (clientX, clientY, altKey) => {
      const rawTarget = hitDropTarget(clientX, clientY);
      const action = resolveNodeDropAction(node, rawTarget, {
        altKey: Boolean(altKey),
        nodeById: this.nodeById,
      });
      setDropHighlight(action ? rawTarget.element : null);
    };

    const move = (moveEvent) => {
      lastClientX = moveEvent.clientX;
      lastClientY = moveEvent.clientY;
      const dx = (moveEvent.clientX - startX) / scale;
      const dy = (moveEvent.clientY - startY) / scale;
      if (!dragging && Math.hypot(dx, dy) < 4) return;
      if (!dragging) {
        dragging = true;
        element.classList.add("dragging");
      }
      node.x = Math.max(0, originX + dx);
      node.y = Math.max(0, originY + dy);
      syncGeometry();
      // Grow the canvas so a node dragged right or down stays visible.
      const width = Math.max(Number(canvas.getAttribute("width")) || 0, node.x + NODE_WIDTH + 40);
      const height = Math.max(Number(canvas.getAttribute("height")) || 0, node.y + NODE_HEIGHT + 20);
      canvas.setAttribute("width", width);
      canvas.setAttribute("height", height);
      canvas.setAttribute("viewBox", `0 0 ${width} ${height}`);
      updateDropTarget(moveEvent.clientX, moveEvent.clientY, moveEvent.altKey);
    };

    const onModifierKey = (keyEvent) => {
      if (!dragging || keyEvent.key !== "Alt") return;
      keyEvent.preventDefault();
      updateDropTarget(lastClientX, lastClientY, keyEvent.altKey);
    };

    const finish = (upEvent) => {
      window.removeEventListener("pointermove", move);
      window.removeEventListener("pointerup", finish);
      window.removeEventListener("pointercancel", finish);
      window.removeEventListener("keydown", onModifierKey);
      window.removeEventListener("keyup", onModifierKey);
      if (!dragging) return;
      element.classList.remove("dragging");
      setDropHighlight(null);
      this.suppressClick = true;
      setTimeout(() => (this.suppressClick = false), 0);

      if (upEvent && upEvent.type === "pointerup" && this.onMoveSession) {
        const rawTarget = hitDropTarget(upEvent.clientX, upEvent.clientY);
        const action = resolveNodeDropAction(node, rawTarget, {
          altKey: Boolean(upEvent.altKey),
          nodeById: this.nodeById,
        });
        if (action) {
          node.x = originX;
          node.y = originY;
          syncGeometry();
          if (originCanvasWidth && originCanvasHeight) {
            canvas.setAttribute("width", originCanvasWidth);
            canvas.setAttribute("height", originCanvasHeight);
            canvas.setAttribute("viewBox", `0 0 ${originCanvasWidth} ${originCanvasHeight}`);
          }
          if (Object.prototype.hasOwnProperty.call(this.positions, node.id)) {
            delete this.positions[node.id];
          }
          this.syncRawNodeLayout(node.id, null);
          this.onMoveSession(action.sessionId, action.params);
          return;
        }
      }

      const x = Math.round(node.x);
      const y = Math.round(node.y);
      this.positions[node.id] = { x, y };
      this.syncRawNodeLayout(node.id, { layoutX: x, layoutY: y });
      if (this.onSetLayout) {
        this.onSetLayout(node.id, { layoutX: x, layoutY: y });
      }
    };
    window.addEventListener("pointermove", move);
    window.addEventListener("pointerup", finish);
    window.addEventListener("pointercancel", finish);
    window.addEventListener("keydown", onModifierKey);
    window.addEventListener("keyup", onModifierKey);
  }

  resetButton() {
    const button = h("button", {
      type: "button",
      class: "chip",
      title: t("graph.reset.title", "Forget dragged positions"),
      text: t("graph.reset", "reset layout"),
    });
    button.addEventListener("click", () => this.resetLayout());
    return button;
  }

  resetLayout() {
    this.positions = {};
    for (const raw of this.data.nodes || []) {
      if (raw && typeof raw === "object") {
        delete raw.layoutX;
        delete raw.layoutY;
      }
    }
    this.paint();
    if (this.onResetLayout) {
      this.onResetLayout();
    }
  }

  // Rubber-band line from a node's output handle; dropping it on another
  // node (in any project group) asks the host to connect the two.
  startConnectDrag(event, canvas, node) {
    if (event.button !== 0) return;
    event.preventDefault();
    event.stopPropagation();
    const toLocal = (clientX, clientY) => {
      const point = canvas.createSVGPoint();
      point.x = clientX;
      point.y = clientY;
      const matrix = canvas.getScreenCTM();
      return matrix ? point.matrixTransform(matrix.inverse()) : { x: clientX, y: clientY };
    };
    const x1 = node.x + NODE_WIDTH;
    const y1 = node.y + NODE_HEIGHT / 2;
    const line = svg("line", { class: "graph-drag-line", x1, y1, x2: x1, y2: y1 });
    canvas.append(line);
    canvas.classList.add("connecting");
    let target = null;
    const targetAt = (clientX, clientY) => {
      const hit = document.elementFromPoint(clientX, clientY);
      const group = hit && hit.closest ? hit.closest("[data-session-id]") : null;
      const id = group ? group.getAttribute("data-session-id") : "";
      return id && id !== node.id ? group : null;
    };
    const move = (moveEvent) => {
      const point = toLocal(moveEvent.clientX, moveEvent.clientY);
      line.setAttribute("x2", point.x);
      line.setAttribute("y2", point.y);
      const next = targetAt(moveEvent.clientX, moveEvent.clientY);
      if (next !== target) {
        if (target) target.classList.remove("drop-target");
        target = next;
        if (target) target.classList.add("drop-target");
      }
    };
    const finish = (upEvent) => {
      window.removeEventListener("pointermove", move);
      window.removeEventListener("pointerup", finish);
      window.removeEventListener("pointercancel", finish);
      line.remove();
      canvas.classList.remove("connecting");
      if (target) target.classList.remove("drop-target");
      const dropped = upEvent.type === "pointerup" ? targetAt(upEvent.clientX, upEvent.clientY) : null;
      if (dropped) {
        this.suppressClick = true;
        setTimeout(() => (this.suppressClick = false), 0);
        const toId = dropped.getAttribute("data-session-id");
        const toNode = this.nodeById.get(toId) || {
          id: toId,
          title: toId,
          ports: { in: [], out: [] },
        };
        this.openConnectPicker(node, toNode, {
          clientX: upEvent.clientX,
          clientY: upEvent.clientY,
          anchor: dropped,
        });
      }
    };
    window.addEventListener("pointermove", move);
    window.addEventListener("pointerup", finish);
    window.addEventListener("pointercancel", finish);
  }

  closeConnectPicker() {
    if (this.closePicker) {
      const cleanup = this.closePicker;
      this.closePicker = null;
      cleanup();
    }
  }

  // Small floating popover shown on drag-connection drop so the user can pick
  // the source output port and target input port before calling onConnect.
  openConnectPicker(fromNode, toNode, { clientX, clientY, anchor = null } = {}) {
    this.closeConnectPicker();
    if (!this.onConnect || !fromNode || !toNode) return;
    const { fromPorts, toPorts, defaultFromPort, defaultToPort } = connectionPortOptions(
      fromNode,
      toNode,
    );
    const fromSelect = h(
      "select",
      { class: "select", name: "fromPort", "aria-label": "Source output port" },
      fromPorts.map((port) =>
        h("option", {
          value: port.value,
          text: port.label,
          selected: port.value === defaultFromPort,
          title: port.description || null,
        }),
      ),
    );
    const toSelect = h(
      "select",
      { class: "select", name: "toPort", "aria-label": "Target input port" },
      toPorts.map((port) =>
        h("option", {
          value: port.value,
          text: port.label,
          selected: port.value === defaultToPort,
          title: port.description || null,
        }),
      ),
    );
    const cancelBtn = h("button", {
      type: "button",
      class: "ghost small",
      text: t("common.cancel", "Cancel"),
    });
    const connectBtn = h("button", {
      type: "submit",
      class: "primary small",
      text: t("graph.connect", "Connect"),
    });
    const picker = h(
      "form",
      {
        class: "graph-port-picker",
        role: "dialog",
        "aria-label": t("graph.picker.aria", "Connect {from} to {to}")
          .replace("{from}", fromNode.title)
          .replace("{to}", toNode.title),
      },
      h(
        "div",
        {
          class: "graph-port-picker-head",
          title: `${fromNode.title} → ${toNode.title}`,
          text: `${fromNode.title} → ${toNode.title}`,
        },
      ),
      h(
        "label",
        { class: "field" },
        h("span", { class: "field-label", text: t("graph.picker.from", "From (out)") }),
        fromSelect,
      ),
      h(
        "label",
        { class: "field" },
        h("span", { class: "field-label", text: t("graph.picker.to", "To (in)") }),
        toSelect,
      ),
      h("div", { class: "graph-port-picker-actions" }, cancelBtn, connectBtn),
    );

    const host = document.body || this.container;
    host.append(picker);

    const rect = anchor?.getBoundingClientRect ? anchor.getBoundingClientRect() : null;
    const rawLeft = Number.isFinite(clientX) ? clientX + 8 : (rect ? rect.left : 16);
    const rawTop = Number.isFinite(clientY) ? clientY + 8 : (rect ? rect.bottom + 4 : 16);
    const width = picker.offsetWidth || 248;
    const height = picker.offsetHeight || 170;
    const maxLeft = Math.max(8, (window.innerWidth || 800) - width - 8);
    const maxTop = Math.max(8, (window.innerHeight || 600) - height - 8);
    picker.style.left = `${Math.round(Math.min(Math.max(8, rawLeft), maxLeft))}px`;
    picker.style.top = `${Math.round(Math.min(Math.max(8, rawTop), maxTop))}px`;

    const onPointerDown = (event) => {
      if (!picker.contains(event.target)) this.closeConnectPicker();
    };
    const onKeyDown = (event) => {
      if (event.key === "Escape") {
        event.preventDefault();
        event.stopPropagation();
        this.closeConnectPicker();
      }
    };
    this.closePicker = () => {
      window.removeEventListener("pointerdown", onPointerDown, true);
      window.removeEventListener("keydown", onKeyDown, true);
      picker.remove();
    };
    cancelBtn.addEventListener("click", () => this.closeConnectPicker());
    picker.addEventListener("submit", (event) => {
      event.preventDefault();
      const fromPort = fromSelect.value;
      const toPort = toSelect.value;
      this.closeConnectPicker();
      this.onConnect(fromNode.id, toNode.id, { fromPort, toPort });
    });
    window.addEventListener("pointerdown", onPointerDown, true);
    window.addEventListener("keydown", onKeyDown, true);
    fromSelect.focus();
  }
}
