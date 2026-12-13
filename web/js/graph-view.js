// Session graph for the right pane (design 7.2 / 6.0.6).
//
// Nodes are Sessions, edges are port connections (plus the implicit
// parent -> child link).  Each node shows its status and the latest output
// version, so the supervisor can see who produced what without opening every
// session.  The layout is a pure function and can be unit tested in Node.

import { h } from "./dom.js";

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

function statusKind(node) {
  if (node.attention) return "attention";
  if (node.unread) return "unread";
  const status = String(node.status || "idle");
  if (status === "active") return "running";
  if (status === "archived") return "archived";
  if (status === "dormant") return "dormant";
  return "idle";
}

function statusSymbol(kind) {
  switch (kind) {
    case "attention":
      return "!";
    case "unread":
      return "*";
    case "running":
      return "●";
    case "idle":
      return "○";
    default:
      return "";
  }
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

// Pure layout: returns one group per Project with positioned nodes and edges.
export function layoutSessionGraph({
  nodes = [],
  edges = [],
  projects = [],
  projectFilter = "",
} = {}) {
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
      unread: Boolean(raw.unread),
      pinned: Boolean(raw.pinned),
      pinOrder: Number(raw.pinOrder) || 0,
      outputVersion: Number(raw.outputVersion) || 0,
      lastSeenOutputVersion: Number(raw.lastSeenOutputVersion) || 0,
      ports: raw.ports || { in: [], out: [] },
      outValues: raw.outValues || {},
      updatedAt: raw.updatedAt || "",
      raw,
    };
    node.kind = statusKind(node);
    node.symbol = statusSymbol(node.kind);
    node.output = latestOutput(node);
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
    return {
      fromSession: from.session,
      fromPort: from.port,
      toSession: to.session,
      toPort: to.port,
      when: String(edge.when || ""),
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
        broken: false,
      });
    }

    const project = projectById.get(projectId) || null;
    groups.push({
      projectId,
      title: project ? project.title : projectId ? projectId : "Unclassified",
      unclassified: !project,
      pinned: Boolean(project?.pinned),
      nodes: positioned,
      edges: edgeModels,
      width: maxX + MARGIN_X,
      height: maxY + 20,
    });
  }

  groups.sort((a, b) => {
    if (a.unclassified !== b.unclassified) return a.unclassified ? 1 : -1;
    if (a.pinned !== b.pinned) return a.pinned ? -1 : 1;
    return a.title.localeCompare(b.title);
  });
  return { groups, nodeCount: normalized.length };
}

function edgePath(from, to) {
  const x1 = from.x + NODE_WIDTH;
  const y1 = from.y + NODE_HEIGHT / 2;
  const x2 = to.x;
  const y2 = to.y + NODE_HEIGHT / 2;
  if (x2 >= x1 + 8) {
    const mid = (x1 + x2) / 2;
    return `M ${x1} ${y1} C ${mid} ${y1}, ${mid} ${y2}, ${x2} ${y2}`;
  }
  // Same column (or backwards): route around the right side.
  const bend = Math.max(x1, x2) + 26;
  return `M ${x1} ${y1} C ${bend} ${y1}, ${bend} ${y2}, ${x2} ${y2}`;
}

let markerCounter = 0;

export class GraphView {
  // onConnect(fromSessionId, toSessionId) is called when the user drags from
  // a node's output handle onto another node; onDisconnect(edge) when a port
  // edge is clicked.  Both are optional: without them the graph is view-only.
  constructor({ container, onSelectSession = null, onConnect = null, onDisconnect = null } = {}) {
    this.container = container;
    this.onSelectSession = onSelectSession;
    this.onConnect = onConnect;
    this.onDisconnect = onDisconnect;
    this.data = { nodes: [], edges: [], projects: [] };
    this.projectFilter = "";
  }

  render({ nodes = [], edges = [], projects = [], activeSessionId = "" } = {}) {
    this.data = { nodes, edges, projects };
    this.activeSessionId = activeSessionId;
    this.paint();
  }

  setProjectFilter(projectId = "") {
    this.projectFilter = projectId;
    this.paint();
  }

  paint() {
    this.container.replaceChildren();
    const { groups } = layoutSessionGraph({ ...this.data, projectFilter: this.projectFilter });
    if (this.projectFilter) {
      const project = (this.data.projects || []).find((item) => item.id === this.projectFilter);
      const clear = h("button", {
        type: "button",
        class: "chip",
        title: "Show every project",
        text: "× show all",
      });
      clear.addEventListener("click", () => this.setProjectFilter(""));
      this.container.append(
        h(
          "div",
          { class: "graph-filter" },
          h("span", { class: "chip warn", text: `project: ${project?.title || this.projectFilter}` }),
          clear,
        ),
      );
    }
    if (groups.length === 0) {
      this.container.append(
        h(
          "div",
          { class: "empty-state" },
          h("div", { class: "empty-title", text: "No sessions in the graph" }),
          h("div", { class: "empty-hint", text: "Create a session to see it here." }),
        ),
      );
      return;
    }
    const legend = h(
      "div",
      { class: "graph-legend" },
      h("span", { class: "chip", text: "node = session" }),
      h("span", { class: "chip", text: "solid = port edge" }),
      h("span", { class: "chip", text: "dashed = parent" }),
      this.onConnect ? h("span", { class: "chip", text: "drag ● → node = connect" }) : null,
      this.onDisconnect ? h("span", { class: "chip", text: "click edge = edit" }) : null,
    );
    this.container.append(legend);
    for (const group of groups) this.container.append(this.renderGroup(group));
  }

  renderGroup(group) {
    const markerId = `graph-arrow-${++markerCounter}`;
    const canvas = svg(
      "svg",
      {
        class: "graph-svg",
        viewBox: `0 0 ${Math.max(group.width, 260)} ${Math.max(group.height, 90)}`,
        width: Math.max(group.width, 260),
        height: Math.max(group.height, 90),
        role: "img",
        "aria-label": `${group.title} session graph`,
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
      ),
    );

    for (const edge of group.edges) {
      const path = svg("path", {
        d: edgePath(edge.from, edge.to),
        class: `graph-edge ${edge.kind}`,
        "marker-end": `url(#${markerId})`,
      });
      canvas.append(path);
      if (edge.kind === "port" && this.onDisconnect) {
        // A wide invisible stroke makes the thin edge easy to hit.
        const hit = svg("path", { d: edgePath(edge.from, edge.to), class: "graph-edge-hit" });
        hit.append(svg("title", {}, `${edge.from.title} → ${edge.to.title}\nclick to edit / disconnect`));
        hit.addEventListener("click", (event) => {
          event.stopPropagation();
          this.onDisconnect(
            {
              fromSession: edge.from.id,
              toSession: edge.to.id,
              fromPort: edge.fromPort,
              toPort: edge.toPort,
              when: edge.when,
            },
            event,
          );
        });
        canvas.append(hit);
      }
      if (edge.label) {
        const midX = (edge.from.x + NODE_WIDTH + edge.to.x) / 2;
        const midY = (edge.from.y + edge.to.y) / 2 + NODE_HEIGHT / 2 - 4;
        canvas.append(
          svg(
            "text",
            { x: midX, y: midY, class: "graph-edge-label", "text-anchor": "middle" },
            edge.label,
          ),
        );
      }
    }

    for (const node of group.nodes) {
      const element = svg(
        "g",
        {
          class: `graph-node status-${node.kind}${node.id === this.activeSessionId ? " active" : ""}`,
          transform: `translate(${node.x}, ${node.y})`,
          tabindex: "0",
          role: "button",
          "data-session-id": node.id,
          "aria-label": `${node.title} (${node.status})`,
        },
        svg("rect", { class: "graph-node-box", width: NODE_WIDTH, height: NODE_HEIGHT, rx: 7 }),
        svg("text", { class: "graph-node-symbol", x: 10, y: 18 }, node.symbol),
        svg(
          "text",
          { class: "graph-node-title", x: 24, y: 18 },
          node.title.length > 22 ? `${node.title.slice(0, 21)}…` : node.title,
        ),
        svg(
          "text",
          { class: "graph-node-meta", x: 10, y: 33 },
          `${node.status}${node.attention ? " · attention" : node.unread ? " · unread" : ""}`,
        ),
        svg(
          "text",
          { class: "graph-node-version", x: NODE_WIDTH - 10, y: 33, "text-anchor": "end" },
          `out v${node.output.version}`,
        ),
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
      element.addEventListener("keydown", (event) => {
        if (event.key === "Enter" || event.key === " ") {
          event.preventDefault();
          if (this.onSelectSession) this.onSelectSession(node.id);
        }
      });
      const title = svg("title", {}, `${node.title}\n${node.id}\nports: ${(node.ports.in || []).length} in / ${(node.ports.out || []).length} out`);
      element.append(title);
      canvas.append(element);
    }

    return h(
      "section",
      { class: `graph-group${group.unclassified ? " unclassified" : ""}` },
      h(
        "header",
        { class: "graph-group-head" },
        h("span", { class: "graph-group-title", text: group.title }),
        h("span", { class: "chip muted", text: `${group.nodes.length} session${group.nodes.length === 1 ? "" : "s"}` }),
      ),
      canvas,
    );
  }

  // Rubber-band line from a node's output handle; dropping it on another
  // node (in any project group) asks the host to connect the two.
  startConnectDrag(event, canvas, node) {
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
        this.onConnect(node.id, dropped.getAttribute("data-session-id"));
      }
    };
    window.addEventListener("pointermove", move);
    window.addEventListener("pointerup", finish);
    window.addEventListener("pointercancel", finish);
  }
}
