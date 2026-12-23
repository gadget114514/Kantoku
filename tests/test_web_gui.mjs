// Node tests for the pure GUI helpers (run: node --test tests/test_web_gui.mjs).

import test from "node:test";
import assert from "node:assert/strict";

import {
  GraphView,
  applyPositionOverrides,
  buildConnectParams,
  connectionPortOptions,
  edgeGeometry,
  edgeTooltip,
  isDescendantSession,
  latestOutput,
  layoutSessionGraph,
  nodePortOptions,
  nodePortContents,
  normalizePortName,
  parseGraphEndpoint,
  resolveNodeDropAction,
  routeEdgePoints,
} from "../web/js/graph-view.js";
import {
  planBulkAction,
  taskActionPlan,
  toggleTaskPlan,
} from "../web/js/task-actions.js";
import { eventMatches, parseCombo } from "../web/js/shortcuts.js";
import { codePointLength, shortenPath, sliceCodePoints, truncate } from "../web/js/format.js";
import { markdownToText } from "../web/js/markdown.js";
import { reorderIds } from "../web/js/order.js";
import {
  entryToModel,
  splitAssistantReasoning,
  streamDisplayText,
  stripThinkTags,
  summarizeToolInput,
} from "../web/js/chat-model.js";
import {
  BackgroundBarView,
  describeBackgroundRun,
  formatBackgroundPreview,
} from "../web/js/background-bar.js";
import {
  branchPointNavigation,
  buildBranchBarModel,
  formatBranchList,
  resolveBranchPointTarget,
  shouldShowBranchBar,
} from "../web/js/branch-ui.js";
import {
  cycleHarnessId,
  formatHarnessChange,
  harnessLabel,
  harnessOptions,
  migrateSessionPref,
  migrateSessionPrefs,
} from "../web/js/harness.js";
import {
  buildForkSessionPref,
  inheritParentSessionDefaults,
} from "../web/js/session-prefs.js";
import {
  capabilityBadges,
  filterProviders,
  freeLimitsSummary,
  probeChecks,
  providerEndpointType,
  providerFreeLevel,
  providerIsFullyFree,
  providerKeyStatus,
  providerModelIds,
  providerUnusableReason,
  groupProviderEntries,
  visibleProviderEntries,
} from "../web/js/catalog.js";
import { setLocale } from "../web/js/i18n.js";
import {
  buildSessionTree,
  canReparentSessionInTree,
  sessionStatusKind,
} from "../web/js/session-tree.js";
import {
  buildSessionLineage,
  collectDescendants,
  pickNextActiveSessionAfterArchive,
} from "../web/js/session-lineage.js";
import { ResourcesView } from "../web/js/resources.js";
import {
  loadPtyShell,
  loadPtyShellCommand,
  savePtyShell,
  savePtyShellCommand,
} from "../web/js/pty.js";
import {
  cancelAllFollowUps,
  cancelFollowUp,
  dismissFollowUp,
  enqueueFollowUp,
  getFollowUpQueue,
  markFollowUpSent,
  syncFollowUpQueueFromStatus,
} from "../web/js/followup-queue.js";

// Keep assertions stable regardless of the host OS language.
setLocale("en", { persist: false });

const NODES = [
  {
    sessionId: "a",
    purpose: "Root",
    projectId: "P-1",
    status: "active",
    pinned: true,
    pinOrder: 1,
    outputVersion: 2,
    outValues: { summary: { version: 3, value: "done" } },
    ports: { in: [], out: [{ name: "summary" }] },
  },
  {
    sessionId: "b",
    parentSessionId: "a",
    purpose: "Child",
    projectId: "P-1",
    status: "idle",
    unread: true,
    ports: { in: [{ name: "instructions" }], out: [] },
  },
  { sessionId: "c", purpose: "Other project", projectId: "P-2", status: "dormant" },
];

const EDGES = [
  { from: "a.out.summary", to: "b.in.instructions", when: "first_publish" },
];

test("parseGraphEndpoint splits session, direction and port", () => {
  assert.deepEqual(parseGraphEndpoint("sess_1.out.summary"), {
    session: "sess_1",
    direction: "out",
    port: "summary",
    select: [],
  });
  assert.equal(parseGraphEndpoint("sess_2.in.review").port, "review");
  assert.equal(parseGraphEndpoint("sess_3").session, "sess_3");
});

test("latestOutput prefers the highest recorded version", () => {
  assert.equal(latestOutput(NODES[0]).version, 3);
  assert.equal(latestOutput(NODES[1]).version, 0);
});

test("nodePortContents detects data in input and output ports", () => {
  assert.deepEqual(nodePortContents({}), { in: 0, out: 0, total: 0, hasAny: false });
  assert.deepEqual(
    nodePortContents({
      outValues: {
        summary: { version: 2, value: "done" },
        empty: { version: 0, value: null },
        blank: { version: 0, value: "  " },
      },
      inValues: {
        instructions: [],
        review: [{ fromSession: "a", port: "spec", version: 1, value: "x" }],
      },
    }),
    { in: 1, out: 1, total: 2, hasAny: true },
  );
  // A published version counts even when its value is an empty string.
  assert.equal(nodePortContents({ outValues: { summary: { version: 1, value: "" } } }).hasAny, true);
});

test("layoutSessionGraph marks nodes whose ports hold data", () => {
  const nodes = [
    {
      sessionId: "with-data",
      purpose: "Has data",
      projectId: "P-1",
      status: "active",
      outValues: { summary: { version: 1, value: "hello" } },
      inValues: {},
    },
    {
      sessionId: "with-input",
      purpose: "Has input",
      projectId: "P-1",
      status: "idle",
      outValues: {},
      inValues: { instructions: [{ fromSession: "with-data", port: "summary", version: 1 }] },
    },
    {
      sessionId: "empty",
      purpose: "Empty",
      projectId: "P-1",
      status: "idle",
      outValues: { summary: { version: 0, value: "" } },
      inValues: { instructions: [] },
    },
  ];
  const { groups } = layoutSessionGraph({ nodes });
  const byId = new Map(groups[0].nodes.map((node) => [node.id, node]));
  assert.equal(byId.get("with-data").portContents.hasAny, true);
  assert.equal(byId.get("with-data").portContents.out, 1);
  assert.equal(byId.get("with-input").portContents.hasAny, true);
  assert.equal(byId.get("with-input").portContents.in, 1);
  assert.equal(byId.get("empty").portContents.hasAny, false);
});

test("layoutSessionGraph groups by project and layers children", () => {
  const { groups } = layoutSessionGraph({
    nodes: NODES,
    edges: EDGES,
    projects: [
      { id: "P-1", title: "One", pinned: true },
      { id: "P-2", title: "Two" },
    ],
  });
  assert.equal(groups.length, 2);
  const first = groups.find((group) => group.projectId === "P-1");
  assert.equal(first.nodes.length, 2);
  const root = first.nodes.find((node) => node.id === "a");
  const child = first.nodes.find((node) => node.id === "b");
  assert.ok(child.x > root.x, "child is in a later column");
  assert.equal(first.edges.filter((edge) => edge.kind === "parent").length, 1);
  assert.equal(first.edges.filter((edge) => edge.kind === "port").length, 1);
  assert.equal(first.edges.find((edge) => edge.kind === "port").label, "summary→instructions");
});

test("layoutSessionGraph honours the project filter", () => {
  const { groups } = layoutSessionGraph({ nodes: NODES, edges: EDGES, projectFilter: "P-2" });
  assert.equal(groups.length, 1);
  assert.equal(groups[0].projectId, "P-2");
});

test("layoutSessionGraph builds parent and port edge models including broken flags", () => {
  const edges = [
    { from: "a.out.summary", to: "b.in.instructions", when: "first_publish" },
    {
      from: "a.out.spec",
      to: "b.in.review",
      when: "every_publish",
      broken: true,
      brokenReason: "target port missing",
    },
    {
      from: "a.out.decisions",
      to: "b.in.instructions",
      broken: true,
    },
    {
      from: "a.out.artifacts",
      to: "b.in.instructions",
      broken: false,
      brokenReason: "stale reason",
    },
    // Cross-project edge should not appear in either single-project group.
    { from: "a.out.summary", to: "c.in.instructions", broken: true, brokenReason: "cross project" },
  ];
  const { groups } = layoutSessionGraph({ nodes: NODES, edges });
  const group = groups.find((item) => item.projectId === "P-1");
  const parentEdge = group.edges.find((edge) => edge.kind === "parent");
  assert.equal(parentEdge.from.id, "a");
  assert.equal(parentEdge.to.id, "b");
  assert.equal(parentEdge.label, "");
  assert.equal(parentEdge.broken, false);
  assert.equal(parentEdge.brokenReason, "");

  const portEdges = group.edges.filter((edge) => edge.kind === "port");
  assert.equal(portEdges.length, 4);

  const healthy = portEdges.find((edge) => edge.fromPort === "summary");
  assert.equal(healthy.toPort, "instructions");
  assert.equal(healthy.label, "summary→instructions");
  assert.equal(healthy.when, "first_publish");
  assert.equal(healthy.broken, false);
  assert.equal(healthy.brokenReason, "");

  const brokenWithReason = portEdges.find((edge) => edge.fromPort === "spec");
  assert.equal(brokenWithReason.toPort, "review");
  assert.equal(brokenWithReason.label, "spec→review");
  assert.equal(brokenWithReason.broken, true);
  assert.equal(brokenWithReason.brokenReason, "target port missing");

  const brokenWithoutReason = portEdges.find((edge) => edge.fromPort === "decisions");
  assert.equal(brokenWithoutReason.broken, true);
  assert.equal(brokenWithoutReason.brokenReason, "");

  const notBroken = portEdges.find((edge) => edge.fromPort === "artifacts");
  assert.equal(notBroken.broken, false);
  assert.equal(notBroken.brokenReason, "");

  assert.equal(
    edgeTooltip(brokenWithReason, { editable: false }),
    "Root → Child\nBroken: target port missing",
  );
  assert.equal(
    edgeTooltip(brokenWithReason, { editable: true }),
    "Root → Child\nBroken: target port missing\nclick to edit / disconnect",
  );
  assert.equal(
    edgeTooltip(brokenWithoutReason, { editable: false }),
    "Root → Child\nBroken edge",
  );
  assert.equal(
    edgeTooltip(healthy, { editable: true }),
    "Root → Child\nclick to edit / disconnect",
  );
  assert.equal(edgeTooltip(healthy, { editable: false }), "");
});

test("drag position overrides reposition nodes, clamp negatives and expand bounds", () => {
  const baseline = layoutSessionGraph({ nodes: NODES, edges: EDGES });
  const baseGroup = baseline.groups.find((item) => item.projectId === "P-1");
  const baseRoot = baseGroup.nodes.find((node) => node.id === "a");
  const baseChild = baseGroup.nodes.find((node) => node.id === "b");

  const { groups } = layoutSessionGraph({
    nodes: NODES,
    edges: EDGES,
    positions: {
      a: { x: -25, y: 120 },
      b: { x: 640, y: 310 },
      unknown: { x: 999, y: 999 },
    },
  });
  const group = groups.find((item) => item.projectId === "P-1");
  const root = group.nodes.find((node) => node.id === "a");
  const child = group.nodes.find((node) => node.id === "b");
  assert.equal(root.x, 0, "negative x clamps to 0");
  assert.equal(root.y, 120);
  assert.equal(child.x, 640);
  assert.equal(child.y, 310);
  assert.ok(group.width > baseGroup.width, "group width grows to fit dragged node");
  assert.ok(group.height > baseGroup.height, "group height grows to fit dragged node");

  const portEdge = group.edges.find((edge) => edge.kind === "port");
  assert.equal(portEdge.from.x, 0);
  assert.equal(portEdge.from.y, 120);
  assert.equal(portEdge.to.x, 640);
  assert.equal(portEdge.to.y, 310);

  // Invalid / non-finite position entries leave computed positions untouched.
  applyPositionOverrides(baseGroup, {
    a: { x: Number.NaN, y: 50 },
    b: { x: 200, y: Number.POSITIVE_INFINITY },
  });
  assert.equal(baseGroup.nodes.find((node) => node.id === "a").x, baseRoot.x);
  assert.equal(baseGroup.nodes.find((node) => node.id === "a").y, baseRoot.y);
  assert.equal(baseGroup.nodes.find((node) => node.id === "b").x, baseChild.x);
  assert.equal(baseGroup.nodes.find((node) => node.id === "b").y, baseChild.y);
});

test("layoutSessionGraph applies layoutX/layoutY directly from graph.json nodes", () => {
  const nodesWithLayout = NODES.map((node) =>
    node.sessionId === "a"
      ? { ...node, layoutX: -12, layoutY: 145 }
      : node.sessionId === "b"
        ? { ...node, layoutX: 520, layoutY: 275 }
        : node,
  );
  const { groups } = layoutSessionGraph({ nodes: nodesWithLayout, edges: EDGES });
  const group = groups.find((item) => item.projectId === "P-1");
  const root = group.nodes.find((node) => node.id === "a");
  const child = group.nodes.find((node) => node.id === "b");
  assert.equal(root.x, 0, "negative layoutX clamps to 0");
  assert.equal(root.y, 145);
  assert.equal(child.x, 520);
  assert.equal(child.y, 275);
});

test("nodePortOptions and connectionPortOptions list node.ports with builtin fallbacks", () => {
  assert.equal(normalizePortName("out.summary"), "summary");
  assert.equal(normalizePortName("in.review"), "review");
  assert.equal(normalizePortName("  custom  "), "custom");

  const fromNode = {
    id: "sess_a",
    ports: {
      in: [],
      out: [
        { name: "out.spec", kind: "artifact", description: "Design spec" },
        { name: "summary", kind: "text" },
      ],
    },
  };
  const toNode = {
    id: "sess_b",
    ports: {
      in: [{ name: "review", kind: "text" }],
      out: [],
    },
  };

  const outPorts = nodePortOptions(fromNode, "out");
  assert.deepEqual(
    outPorts.map((port) => port.value),
    ["spec", "summary", "decisions", "artifacts", "openIssues"],
  );
  assert.equal(outPorts[0].label, "spec (artifact)");
  assert.equal(outPorts[0].builtin, false);
  assert.equal(outPorts[1].builtin, false);
  assert.equal(outPorts[2].builtin, true);

  const options = connectionPortOptions(fromNode, toNode);
  assert.equal(options.defaultFromPort, "spec");
  assert.equal(options.defaultToPort, "review");
  assert.deepEqual(
    options.toPorts.map((port) => port.value),
    ["review", "instructions", "children"],
  );

  // Nodes without declared ports still expose standard builtins.
  const empty = connectionPortOptions({ id: "x" }, { id: "y" });
  assert.equal(empty.defaultFromPort, "summary");
  assert.equal(empty.defaultToPort, "instructions");
});

test("buildConnectParams passes normalized fromPort and toPort", () => {
  assert.deepEqual(
    buildConnectParams("a", "b", { fromPort: "out.spec", toPort: "in.review" }),
    {
      fromSession: "a",
      toSession: "b",
      fromPort: "spec",
      toPort: "review",
      approved: true,
    },
  );
  assert.deepEqual(buildConnectParams("a", "b"), {
    fromSession: "a",
    toSession: "b",
    approved: true,
  });
});

function segmentsCrossNodeInterior(points, node, width = 172, height = 48) {
  const inset = 0.5;
  const left = node.x + inset;
  const right = node.x + width - inset;
  const top = node.y + inset;
  const bottom = node.y + height - inset;
  for (let index = 1; index < points.length; index += 1) {
    const a = points[index - 1];
    const b = points[index];
    const minX = Math.min(a.x, b.x);
    const maxX = Math.max(a.x, b.x);
    const minY = Math.min(a.y, b.y);
    const maxY = Math.max(a.y, b.y);
    if (maxX > left && minX < right && maxY > top && minY < bottom) {
      return true;
    }
  }
  return false;
}

test("graph edges route around node boxes instead of crossing them", () => {
  const source = { id: "a", x: 14, y: 34 };
  const middle = { id: "m1", x: 220, y: 34 };
  const middle2 = { id: "m2", x: 220, y: 98 };
  const target = { id: "b", x: 426, y: 162 };
  const nodes = [source, middle, middle2, target];
  const points = routeEdgePoints(source, target, nodes);
  assert.ok(points.length >= 4, "route should have waypoints");
  assert.deepEqual(points[0], {
    x: source.x + 172,
    y: source.y + 48 / 2,
  });
  assert.deepEqual(points[points.length - 1], {
    x: target.x,
    y: target.y + 48 / 2,
  });
  for (const node of nodes) {
    assert.equal(
      segmentsCrossNodeInterior(points, node),
      false,
      `edge must not cross node ${node.id}`,
    );
  }

  // Same-column / backward edge also detours around boxes.
  const lower = { id: "c", x: 14, y: 300 };
  const sameColumn = routeEdgePoints(source, lower, [source, lower]);
  for (const node of [source, lower]) {
    assert.equal(segmentsCrossNodeInterior(sameColumn, node), false);
  }

  // Normal forward connections render as cubic Bezier curves.
  const directTarget = { id: "d", x: 220, y: 150 };
  const direct = edgeGeometry(source, directTarget, [source, directTarget]);
  assert.match(direct.path, /\bC\b/);
  assert.equal(direct.path.startsWith("M "), true);

  // Routed detours under 3x the straight port-to-port distance keep the
  // obstacle-avoiding route.
  const nearTarget = { id: "c", x: 14, y: 150 };
  const nearDetour = edgeGeometry(source, nearTarget, [source, nearTarget]);
  assert.match(nearDetour.path, /\bC\b/);
  assert.equal(nearDetour.path.includes(" L "), true);
  for (const node of [source, nearTarget]) {
    assert.equal(segmentsCrossNodeInterior(nearDetour.points, node), false);
  }

  // When the routed detour exceeds 3x the straight distance, fall back to the
  // original direct cubic Bezier algorithm.
  const veryClose = { id: "e", x: 190, y: 34 };
  const longDetour = edgeGeometry(source, veryClose, [source, veryClose]);
  assert.equal(longDetour.path, "M 186 58 C 216 58, 216 58, 190 58");
  assert.equal((longDetour.path.match(/\bC\b/g) || []).length, 1);
  assert.equal(longDetour.path.includes(" L "), false);

  // A two-column gap has a low detour ratio and stays on the obstacle-avoiding
  // route.
  const routed = edgeGeometry(source, target, nodes);
  assert.equal(routed.path.includes(" L "), true);
  for (const node of nodes) {
    assert.equal(segmentsCrossNodeInterior(routed.points, node), false);
  }
});

test("GraphView right-click on a node invokes onSessionMenu with sessionMenu-compatible node and anchor", () => {
  class FakeNode {
    constructor(tag) {
      this.tagName = tag;
      this.attributes = new Map();
      this.children = [];
      this.listeners = new Map();
      this.className = "";
      this.textContent = "";
      this.dataset = {};
    }
    setAttribute(key, value) {
      this.attributes.set(key, String(value));
    }
    getAttribute(key) {
      return this.attributes.get(key) ?? null;
    }
    append(...items) {
      this.children.push(...items);
    }
    replaceChildren(...items) {
      this.children = [...items];
    }
    addEventListener(type, fn) {
      if (!this.listeners.has(type)) this.listeners.set(type, []);
      this.listeners.get(type).push(fn);
    }
    dispatch(type, event) {
      for (const fn of this.listeners.get(type) || []) fn(event);
    }
  }

  const findAll = (root, predicate, out = []) => {
    if (predicate(root)) out.push(root);
    for (const child of root.children || []) {
      if (child instanceof FakeNode) findAll(child, predicate, out);
    }
    return out;
  };

  const prevDocument = globalThis.document;
  const prevNode = globalThis.Node;
  globalThis.Node = FakeNode;
  globalThis.document = {
    createElement: (tag) => new FakeNode(tag),
    createElementNS: (_ns, tag) => new FakeNode(tag),
    createTextNode: (text) => ({ text: String(text) }),
  };

  try {
    const container = new FakeNode("div");
    const calls = [];
    const view = new GraphView({
      container,
      onSessionMenu: (session, anchor, event) => calls.push({ session, anchor, event }),
    });
    view.render({
      nodes: NODES,
      edges: EDGES,
      projects: [{ id: "P-1", title: "One" }, { id: "P-2", title: "Two" }],
      activeSessionId: "a",
    });

    const graphNodes = findAll(container, (el) => el.getAttribute("data-session-id") !== null);
    assert.equal(graphNodes.length, 3);
    const childEl = graphNodes.find((el) => el.getAttribute("data-session-id") === "b");
    assert.ok(childEl);

    let prevented = false;
    let stopped = false;
    const contextEvent = {
      preventDefault: () => { prevented = true; },
      stopPropagation: () => { stopped = true; },
    };
    childEl.dispatch("contextmenu", contextEvent);

    assert.equal(prevented, true);
    assert.equal(stopped, true);
    assert.equal(calls.length, 1);
    assert.equal(calls[0].anchor, childEl);
    assert.equal(calls[0].session.id, "b");
    assert.equal(calls[0].session.title, "Child");
    assert.equal(calls[0].session.parentId, "a");
    assert.equal(calls[0].session.projectId, "P-1");
    assert.equal(calls[0].session.pinned, false);

    let keyPrevented = false;
    childEl.dispatch("keydown", {
      key: "ContextMenu",
      shiftKey: false,
      preventDefault: () => { keyPrevented = true; },
    });
    assert.equal(keyPrevented, true);
    assert.equal(calls.length, 2);
  } finally {
    globalThis.document = prevDocument;
    globalThis.Node = prevNode;
  }
});

test("resolveNodeDropAction handles Alt+node reparent, project header move, cycles and plain drag", () => {
  const nodes = new Map([
    ["a", { id: "a", projectId: "P-1", parentId: "" }],
    ["b", { id: "b", projectId: "P-1", parentId: "a" }],
    ["b2", { id: "b2", projectId: "P-1", parentId: "b" }],
    ["c", { id: "c", projectId: "P-2", parentId: "" }],
  ]);

  assert.equal(isDescendantSession(nodes, "b2", "a"), true);
  assert.equal(isDescendantSession(nodes, "b", "a"), true);
  assert.equal(isDescendantSession(nodes, "a", "b2"), false);
  assert.equal(isDescendantSession(nodes, "c", "a"), false);

  // Plain drop onto another node stays move-position (returns null).
  assert.equal(
    resolveNodeDropAction(nodes.get("c"), { kind: "node", sessionId: "a" }, { altKey: false, nodeById: nodes }),
    null,
  );

  // Alt+drop onto another node makes it a child via parentSessionId.
  assert.deepEqual(
    resolveNodeDropAction(nodes.get("c"), { kind: "node", sessionId: "a" }, { altKey: true, nodeById: nodes }),
    { kind: "parent", sessionId: "c", params: { parentSessionId: "a" } },
  );

  // Self-drop, already-child drop, and cycle-creating drop are ignored.
  assert.equal(
    resolveNodeDropAction(nodes.get("a"), { kind: "node", sessionId: "a" }, { altKey: true, nodeById: nodes }),
    null,
  );
  assert.equal(
    resolveNodeDropAction(nodes.get("b"), { kind: "node", sessionId: "a" }, { altKey: true, nodeById: nodes }),
    null,
  );
  assert.equal(
    resolveNodeDropAction(nodes.get("a"), { kind: "node", sessionId: "b2" }, { altKey: true, nodeById: nodes }),
    null,
  );

  // Dropping onto another project group header moves it there (no Alt needed).
  assert.deepEqual(
    resolveNodeDropAction(nodes.get("c"), { kind: "project", projectId: "P-1" }, { altKey: false, nodeById: nodes }),
    { kind: "project", sessionId: "c", params: { projectId: "P-1" } },
  );
  // Dropping onto Unclassified header passes empty projectId.
  assert.deepEqual(
    resolveNodeDropAction(nodes.get("c"), { kind: "project", projectId: "" }, { altKey: false, nodeById: nodes }),
    { kind: "project", sessionId: "c", params: { projectId: "" } },
  );
  // Dropping a child onto its own project header detaches it to project root.
  assert.deepEqual(
    resolveNodeDropAction(nodes.get("b"), { kind: "project", projectId: "P-1" }, { altKey: false, nodeById: nodes }),
    { kind: "project", sessionId: "b", params: { projectId: "P-1" } },
  );
  // Dropping an already-root node onto its own project header is a no-op.
  assert.equal(
    resolveNodeDropAction(nodes.get("a"), { kind: "project", projectId: "P-1" }, { altKey: false, nodeById: nodes }),
    null,
  );
});

test("GraphView drag-and-drop reparents with Alt, moves on project header, and keeps plain drag as position", () => {
  class FakeClassList {
    constructor(owner) {
      this.owner = owner;
      this.set = new Set();
    }
    add(...names) {
      for (const n of names) this.set.add(n);
    }
    remove(...names) {
      for (const n of names) this.set.delete(n);
    }
    contains(name) {
      return this.set.has(name);
    }
  }
  class FakeNode {
    constructor(tag) {
      this.tagName = tag;
      this.attributes = new Map();
      this.children = [];
      this.parent = null;
      this.listeners = new Map();
      this._className = "";
      this.classList = new FakeClassList(this);
      this.textContent = "";
      this.dataset = {};
    }
    get className() {
      return this._className;
    }
    set className(value) {
      this._className = String(value || "");
      this.classList.set = new Set(this._className.split(/\s+/).filter(Boolean));
    }
    setAttribute(key, value) {
      this.attributes.set(key, String(value));
      if (key === "class") {
        this.className = String(value);
      }
    }
    getAttribute(key) {
      return this.attributes.get(key) ?? null;
    }
    append(...items) {
      for (const item of items) {
        if (item instanceof FakeNode) item.parent = this;
        this.children.push(item);
      }
    }
    replaceChildren(...items) {
      this.children = [];
      this.append(...items);
    }
    contains(other) {
      let cur = other;
      while (cur) {
        if (cur === this) return true;
        cur = cur.parent;
      }
      return false;
    }
    matches(selector) {
      if (selector === ".graph-group-head[data-project-id]") {
        return this.classList.contains("graph-group-head") && this.getAttribute("data-project-id") !== null;
      }
      if (selector === ".graph-node[data-session-id]") {
        return this.classList.contains("graph-node") && this.getAttribute("data-session-id") !== null;
      }
      return false;
    }
    closest(selector) {
      let cur = this;
      while (cur) {
        if (cur.matches && cur.matches(selector)) return cur;
        cur = cur.parent;
      }
      return null;
    }
    getScreenCTM() {
      return { a: 1 };
    }
    addEventListener(type, fn) {
      if (!this.listeners.has(type)) this.listeners.set(type, []);
      this.listeners.get(type).push(fn);
    }
    removeEventListener(type, fn) {
      const list = this.listeners.get(type);
      if (!list) return;
      this.listeners.set(type, list.filter((item) => item !== fn));
    }
    dispatch(type, event) {
      for (const fn of [...(this.listeners.get(type) || [])]) fn(event);
    }
  }

  const findAll = (root, predicate, out = []) => {
    if (predicate(root)) out.push(root);
    for (const child of root.children || []) {
      if (child instanceof FakeNode) findAll(child, predicate, out);
    }
    return out;
  };

  const windowListeners = new Map();
  const fakeWindow = {
    addEventListener(type, fn) {
      if (!windowListeners.has(type)) windowListeners.set(type, []);
      windowListeners.get(type).push(fn);
    },
    removeEventListener(type, fn) {
      const list = windowListeners.get(type);
      if (!list) return;
      windowListeners.set(type, list.filter((item) => item !== fn));
    },
    dispatch(type, event) {
      for (const fn of [...(windowListeners.get(type) || [])]) fn(event);
    },
  };

  let hitList = [];
  const prevDocument = globalThis.document;
  const prevNode = globalThis.Node;
  const prevWindow = globalThis.window;
  globalThis.Node = FakeNode;
  globalThis.window = fakeWindow;
  globalThis.document = {
    createElement: (tag) => {
      const el = new FakeNode(tag);
      return el;
    },
    createElementNS: (_ns, tag) => new FakeNode(tag),
    createTextNode: (text) => ({ text: String(text) }),
    elementsFromPoint: () => hitList,
  };

  try {
    const container = new FakeNode("div");
    const moves = [];
    const layoutCalls = [];
    let resetCount = 0;
    const view = new GraphView({
      container,
      onMoveSession: (sessionId, target) => moves.push({ sessionId, target }),
      onSetLayout: (sessionId, layout) => layoutCalls.push({ sessionId, layout }),
      onResetLayout: () => {
        resetCount += 1;
      },
    });
    view.render({
      nodes: NODES.map((item) => ({ ...item })),
      edges: EDGES,
      projects: [{ id: "P-1", title: "One" }, { id: "P-2", title: "Two" }],
      activeSessionId: "a",
    });

    const nodeEl = (id) =>
      findAll(container, (el) => el.getAttribute("data-session-id") === id)[0];
    const headEl = (projectId) =>
      findAll(
        container,
        (el) =>
          el.classList.contains("graph-group-head") &&
          el.getAttribute("data-project-id") === projectId,
      )[0];

    const nodeA = nodeEl("a");
    const nodeB = nodeEl("b");
    const nodeC = nodeEl("c");
    const headP1 = headEl("P-1");
    assert.ok(nodeA && nodeB && nodeC && headP1);

    // 1. Plain drag of node C over node A (without Alt) stays move-position.
    hitList = [nodeC, nodeA];
    nodeC.dispatch("pointerdown", { button: 0, clientX: 10, clientY: 10 });
    fakeWindow.dispatch("pointermove", { clientX: 60, clientY: 50, altKey: false });
    assert.equal(nodeA.classList.contains("drop-target"), false);
    fakeWindow.dispatch("pointerup", { type: "pointerup", clientX: 60, clientY: 50, altKey: false });
    assert.equal(moves.length, 0);
    assert.ok(view.positions.c, "plain drag persists moved position");
    assert.equal(layoutCalls.length, 1, "plain drag emits onSetLayout for RPC persistence");
    assert.equal(layoutCalls[0].sessionId, "c");
    assert.equal(layoutCalls[0].layout.layoutX, view.positions.c.x);
    assert.equal(layoutCalls[0].layout.layoutY, view.positions.c.y);

    // 2. Alt+drag of node C onto node A reparents C under A and clears saved position.
    hitList = [nodeC, nodeA];
    nodeC.dispatch("pointerdown", { button: 0, clientX: 10, clientY: 10 });
    fakeWindow.dispatch("pointermove", { clientX: 80, clientY: 40, altKey: true });
    assert.equal(nodeA.classList.contains("drop-target"), true);
    fakeWindow.dispatch("pointerup", { type: "pointerup", clientX: 80, clientY: 40, altKey: true });
    assert.equal(nodeA.classList.contains("drop-target"), false);
    assert.deepEqual(moves, [{ sessionId: "c", target: { parentSessionId: "a" } }]);
    assert.equal(view.positions.c, undefined, "reparent clears stale position override");

    // 3. Dragging node C onto P-1 project header moves it to P-1.
    hitList = [nodeC, headP1];
    nodeC.dispatch("pointerdown", { button: 0, clientX: 10, clientY: 10 });
    fakeWindow.dispatch("pointermove", { clientX: 20, clientY: -20, altKey: false });
    assert.equal(headP1.classList.contains("drop-target"), true);
    fakeWindow.dispatch("pointerup", { type: "pointerup", clientX: 20, clientY: -20, altKey: false });
    assert.equal(headP1.classList.contains("drop-target"), false);
    assert.deepEqual(moves[1], { sessionId: "c", target: { projectId: "P-1" } });

    // 4. Dragging child node B onto its own project header P-1 detaches it to P-1 root.
    hitList = [nodeB, headP1];
    nodeB.dispatch("pointerdown", { button: 0, clientX: 10, clientY: 10 });
    fakeWindow.dispatch("pointermove", { clientX: 20, clientY: -20, altKey: false });
    assert.equal(headP1.classList.contains("drop-target"), true);
    fakeWindow.dispatch("pointerup", { type: "pointerup", clientX: 20, clientY: -20, altKey: false });
    assert.deepEqual(moves[2], { sessionId: "b", target: { projectId: "P-1" } });

    // 5. Rendering nodes with layoutX/layoutY hydrates positions without localStorage,
    //    and resetLayout clears them and notifies onResetLayout.
    view.render({
      nodes: NODES.map((item) =>
        item.sessionId === "a" ? { ...item, layoutX: 310, layoutY: 190 } : { ...item },
      ),
      edges: EDGES,
      projects: [{ id: "P-1", title: "One" }, { id: "P-2", title: "Two" }],
      activeSessionId: "a",
    });
    assert.deepEqual(view.positions.a, { x: 310, y: 190 });
    view.resetLayout();
    assert.deepEqual(view.positions, {});
    assert.equal(resetCount, 1);
  } finally {
    globalThis.document = prevDocument;
    globalThis.Node = prevNode;
    globalThis.window = prevWindow;
  }
});

test("tool input summaries show bash commands and MCP targets", () => {
  assert.equal(summarizeToolInput({ command: "ls -la" }, "bash"), "ls -la");
  assert.equal(
    summarizeToolInput({ action: "enable", name: "fastsh" }, "mcp"),
    "enable fastsh",
  );
  assert.equal(
    summarizeToolInput(
      { action: "register", name: "fs", command: "fastsh.exe" },
      "mcp",
    ),
    "register fs (fastsh.exe)",
  );
  assert.equal(
    summarizeToolInput({ cmd: "Get-ChildItem" }, "mcp__fastsh__run"),
    "run: Get-ChildItem",
  );
  assert.equal(
    summarizeToolInput(
      { action: "set_plan", intent: "Fix authentication" },
      "progress",
    ),
    "set_plan Fix authentication",
  );
});

test("task actions map onto valid lifecycle transitions", () => {
  assert.equal(taskActionPlan("dispatch", { status: "draft" }).status, "queued");
  assert.equal(taskActionPlan("dispatch", { status: "running" }), null);
  assert.equal(taskActionPlan("pause", { status: "running" }).status, "paused");
  assert.equal(taskActionPlan("resume", { status: "paused" }).status, "queued");
  assert.equal(taskActionPlan("resume", { status: "ready" }), null);
  assert.equal(taskActionPlan("retry", { status: "failed" }).status, "queued");
  assert.equal(taskActionPlan("retry", { status: "done" }), null);
  assert.equal(taskActionPlan("takeover", { status: "waiting_decision" }).complete, true);
  assert.equal(taskActionPlan("cancel", { status: "done" }), null);
  assert.equal(taskActionPlan("cancel", { status: "blocked" }).status, "cancelled");
});

test("planBulkAction splits applicable and skipped tasks", () => {
  const tasks = [
    { id: "T-1", status: "running" },
    { id: "T-2", status: "ready" },
    { id: "T-3", status: "done" },
  ];
  const { applicable, skipped } = planBulkAction("pause", tasks);
  assert.deepEqual(applicable.map((item) => item.task.id), ["T-1", "T-2"]);
  assert.deepEqual(skipped.map((task) => task.id), ["T-3"]);
});

test("toggleTaskPlan completes and reopens tasks", () => {
  assert.equal(toggleTaskPlan({ status: "running" }, true).complete, true);
  assert.equal(toggleTaskPlan({ status: "done" }, false).status, "ready");
  assert.equal(toggleTaskPlan({ status: "ready" }, false), null);
});

test("shortcut matching handles modifiers and punctuation", () => {
  const base = { ctrlKey: false, altKey: false, shiftKey: false, metaKey: false };
  assert.equal(parseCombo("Ctrl+Shift+P").shift, true);
  assert.equal(eventMatches({ ...base, key: "f", ctrlKey: true }, "Ctrl+F"), true);
  assert.equal(eventMatches({ ...base, key: "f" }, "Ctrl+F"), false);
  assert.equal(eventMatches({ ...base, key: "?", shiftKey: true }, "?"), true);
  assert.equal(eventMatches({ ...base, key: "Enter", shiftKey: true }, "Enter"), false);
});

test("reorderIds moves an entry onto another position", () => {
  assert.deepEqual(reorderIds(["a", "b", "c"], "c", "a"), ["c", "a", "b"]);
  assert.deepEqual(reorderIds(["a", "b", "c"], "b", "c"), ["a", "c", "b"]);
  assert.deepEqual(reorderIds(["a", "b"], "x", "a"), ["a", "b"]);
});

const HARNESSES = [
  { id: "supervisor", label: "Supervisor", ui: { order: 10, color: "amber" } },
  { id: "design", label: "Design", ui: { order: 20, color: "violet" } },
  { id: "coding", label: "Coding", ui: { order: 30, color: "teal" } },
];

test("harness helpers order, label and cycle definitions", () => {
  assert.equal(harnessLabel(HARNESSES, "design"), "Design");
  assert.equal(harnessLabel(HARNESSES, "custom"), "Custom");
  assert.deepEqual(
    harnessOptions(HARNESSES).map((item) => item.value),
    ["supervisor", "design", "coding"],
  );
  assert.equal(cycleHarnessId(HARNESSES, "coding"), "supervisor");
  assert.equal(cycleHarnessId(HARNESSES, "design"), "coding");
  assert.equal(cycleHarnessId([], "design"), "coding");
});

test("session prefs keep mode independent from harness", () => {
  const plan = migrateSessionPref({ mode: "plan", writableDir: "D:/doc" });
  assert.equal(plan.changed, true);
  assert.equal(plan.pref.mode, "plan");
  assert.equal(plan.pref.harness, "coding");
  assert.equal(plan.pref.writableDir, "D:/doc");
  const build = migrateSessionPref({ mode: "build" });
  assert.equal(build.pref.mode, "build");
  assert.equal(build.pref.harness, "coding");
  const untouched = migrateSessionPref({ harness: "design" });
  assert.equal(untouched.changed, false);
  const all = migrateSessionPrefs({
    a: { mode: "plan" },
    b: { harness: "coding" },
  });
  assert.equal(all.changed, true);
  assert.equal(all.prefs.a.mode, "plan");
  assert.equal(all.prefs.a.harness, "coding");
  assert.equal(all.prefs.b.harness, "coding");
});

test("fork prefs inherit provider, model, harness and permissions", () => {
  const sourcePref = {
    provider: "anthropic",
    model: "claude-sonnet",
    harness: "design",
    apiKeySpec: "env:ANTHROPIC_API_KEY",
    writableDir: "D:/design",
    readDirs: ["D:/docs"],
    writeDirs: ["D:/out"],
    denyDirs: ["D:/secret"],
    cwd: "D:/repo",
    folders: ["D:/repo", "D:/shared"],
    mode: "plan",
  };
  const pref = buildForkSessionPref({
    sourcePref,
    sourceIsWorktree: false,
    resultCwd: "D:/repo",
    workspace: "D:/workspace",
  });
  assert.equal(pref.provider, "anthropic");
  assert.equal(pref.model, "claude-sonnet");
  assert.equal(pref.harness, "design");
  assert.equal(pref.apiKeySpec, "env:ANTHROPIC_API_KEY");
  assert.equal(pref.writableDir, "D:/design");
  assert.deepEqual(pref.readDirs, ["D:/docs"]);
  assert.deepEqual(pref.writeDirs, ["D:/out"]);
  assert.deepEqual(pref.denyDirs, ["D:/secret"]);
  assert.deepEqual(pref.folders, ["D:/repo", "D:/shared"]);
  assert.equal(pref.cwd, "D:/repo");
  // Only the documented inheritance keys are copied.
  assert.equal("mode" in pref, false);
});

test("fork prefs use the fork worktree and never share the source worktree", () => {
  const sourcePref = {
    provider: "opencode",
    harness: "coding",
    cwd: "D:/repo/.worktrees/sess_src",
    folders: ["D:/repo/.worktrees/sess_src"],
  };
  const ownWorktree = buildForkSessionPref({
    sourcePref,
    sourceIsWorktree: true,
    resultWorktree: { worktree_path: "D:/repo/.worktrees/sess_fork" },
    resultCwd: "D:/repo",
    workspace: "D:/workspace",
  });
  assert.deepEqual(ownWorktree.folders, ["D:/repo/.worktrees/sess_fork"]);
  assert.equal(ownWorktree.cwd, "D:/repo/.worktrees/sess_fork");

  const sharedSource = buildForkSessionPref({
    sourcePref,
    sourceIsWorktree: true,
    resultWorktree: null,
    resultCwd: "D:/repo",
    workspace: "D:/workspace",
  });
  assert.deepEqual(sharedSource.folders, ["D:/repo"]);
  assert.equal(sharedSource.cwd, "D:/repo");
  assert.notDeepEqual(sharedSource.folders, sourcePref.folders);

  const workspaceFallback = buildForkSessionPref({
    sourcePref,
    sourceIsWorktree: true,
    resultWorktree: null,
    resultCwd: "",
    workspace: "D:/workspace",
  });
  assert.deepEqual(workspaceFallback.folders, ["D:/workspace"]);
});

test("child session defaults inherit provider, model, harness and folders", () => {
  const defaults = inheritParentSessionDefaults("parent-1", {
    sessionPrefs: {
      "parent-1": {
        provider: "anthropic",
        model: "claude-sonnet",
        harness: "design",
        writableDir: "D:/design",
        cwd: "D:/repo",
        folders: ["D:/repo", "D:/shared"],
      },
    },
    sessions: [{ sessionId: "parent-1", purpose: "Parent" }],
    graphNodes: [],
    workspace: "D:/workspace",
    fallback: {
      provider: "opencode",
      model: "fallback-model",
      harness: "coding",
      writableDir: "D:/workspace",
      folders: ["D:/workspace"],
    },
  });
  assert.equal(defaults.provider, "anthropic");
  assert.equal(defaults.model, "claude-sonnet");
  assert.equal(defaults.harness, "design");
  assert.equal(defaults.writableDir, "D:/design");
  assert.deepEqual(defaults.folders, ["D:/repo", "D:/shared"]);
  assert.equal(defaults.cwd, "D:/repo");
});

test("child session defaults avoid sharing the parent worktree path", () => {
  const defaults = inheritParentSessionDefaults("parent-wt", {
    sessionPrefs: {
      "parent-wt": {
        provider: "opencode",
        model: "model-x",
        harness: "coding",
        cwd: "D:/repo/.worktrees/sess_parent",
        folders: ["D:/repo/.worktrees/sess_parent"],
      },
    },
    sessions: [
      {
        sessionId: "parent-wt",
        worktree: {
          worktree_path: "D:/repo/.worktrees/sess_parent",
          status: "active",
          mode: "worktree",
        },
      },
    ],
    graphNodes: [],
    workspace: "D:/workspace",
    fallback: { folders: ["D:/workspace"] },
  });
  assert.deepEqual(defaults.folders, ["D:/workspace"]);
  assert.equal(defaults.cwd, "D:/workspace");
  assert.equal(defaults.folders.includes("D:/repo/.worktrees/sess_parent"), false);
  assert.equal(defaults.provider, "opencode");
  assert.equal(defaults.model, "model-x");
});

test("formatHarnessChange renders the separator line", () => {
  assert.equal(
    formatHarnessChange("design", "coding", (id) => harnessLabel(HARNESSES, id)),
    "— Design → Coding —",
  );
  assert.equal(formatHarnessChange("supervisor", "design"), "— Supervisor → Design —");
});

const CATALOG_PROVIDERS = [
  {
    id: "alpha",
    name: "Alpha",
    source: "list-a",
    hasKey: true,
    envDetected: false,
    endpoints: { openai: "https://a.example", anthropic: null },
    auth: { anonymous: false },
    limits: { rpm: 30, rpd: 1000, raw: "30 RPM" },
    models: [{ id: "a-1", tools: true }],
  },
  {
    id: "beta",
    name: "Beta",
    source: "list-b",
    hasKey: false,
    envDetected: true,
    endpoints: { openai: null, anthropic: "https://b.example" },
    auth: { anonymous: false },
    limits: { raw: "unlimited-ish" },
    models: [{ id: "b-1", tools: false }],
  },
  {
    id: "gamma",
    name: "Gamma",
    hasKey: false,
    envDetected: false,
    endpoints: { openai: "https://g.example", anthropic: "https://g.example" },
    auth: { anonymous: true },
    limits: {},
    models: [],
  },
];

test("catalog key status follows credential, env and anonymity", () => {
  assert.equal(providerKeyStatus(CATALOG_PROVIDERS[0]), "saved");
  assert.equal(providerKeyStatus(CATALOG_PROVIDERS[1]), "env");
  assert.equal(providerKeyStatus(CATALOG_PROVIDERS[2]), "not-needed");
  assert.equal(providerKeyStatus({ auth: {} }), "missing");
  assert.equal(providerKeyStatus(null), "missing");
});

test("catalog endpoint type and limits summary", () => {
  assert.equal(providerEndpointType(CATALOG_PROVIDERS[0]), "openai");
  assert.equal(providerEndpointType(CATALOG_PROVIDERS[1]), "anthropic");
  assert.equal(providerEndpointType(CATALOG_PROVIDERS[2]), "openai+anthropic");
  assert.equal(providerEndpointType({}), "none");
  assert.equal(freeLimitsSummary({ rpm: 30, rpd: 1000 }), "30 RPM · 1000 RPD");
  assert.equal(freeLimitsSummary({ raw: "unlimited-ish" }), "unlimited-ish");
  assert.equal(freeLimitsSummary(null), "");
});

test("catalog filters mirror the RPC filter object", () => {
  assert.equal(filterProviders(CATALOG_PROVIDERS, {}).length, 3);
  assert.deepEqual(
    filterProviders(CATALOG_PROVIDERS, { openaiOnly: true }).map((p) => p.id),
    ["alpha", "gamma"],
  );
  assert.deepEqual(
    filterProviders(CATALOG_PROVIDERS, { noKeyNeeded: true }).map((p) => p.id),
    ["gamma"],
  );
  assert.deepEqual(
    filterProviders(CATALOG_PROVIDERS, { hasKey: true }).map((p) => p.id),
    ["alpha", "beta"],
  );
  assert.deepEqual(
    filterProviders(CATALOG_PROVIDERS, { tools: true }).map((p) => p.id),
    ["alpha"],
  );
  assert.deepEqual(
    filterProviders(CATALOG_PROVIDERS, { text: "a-1" }).map((p) => p.id),
    ["alpha"],
  );
  assert.deepEqual(
    filterProviders(
      [{ id: "full", free: "full" }, { id: "trial", free: "trial" }],
      { freeOnly: true },
    ).map((p) => p.id),
    ["full"],
  );
});

test("catalog capability badges and probe checks aggregate cache results", () => {
  const provider = {
    capability: {
      models: {
        "m-1": {
          checks: {
            models: { ok: true },
            chat: { ok: true },
            tools: { ok: false, error: "no tool call" },
          },
        },
        "m-2": { checks: { tools: { ok: true } } },
      },
    },
  };
  assert.deepEqual(capabilityBadges(provider), [
    { name: "models", ok: true },
    { name: "chat", ok: true },
    { name: "tools", ok: true },
  ]);
  assert.deepEqual(capabilityBadges({}), []);
  assert.deepEqual(
    probeChecks({
      checks: {
        models: { ok: true, error: "" },
        chat: { ok: false, error: "HTTP 401" },
      },
    }),
    [
      { name: "models", ok: true, error: "" },
      { name: "chat", ok: false, error: "HTTP 401" },
    ],
  );
  assert.deepEqual(probeChecks({ error: "nope" }), []);
});

test("provider.list helpers filter, group and badge entries", () => {
  const entries = [
    { id: "opencode", origin: "builtin", usable: true, free: "unknown",
      models: [{ id: "m-2" }, { id: "m-1" }],
      capability: { models: { "m-1": { ok: true } } } },
    { id: "openai", origin: "builtin", usable: false,
      unusableReason: "API key needed", models: [] },
    { id: "free-one", origin: "catalog:list-a", usable: true, free: "full",
      models: [{ id: "f-1" }] },
    { id: "keyed-one", origin: "catalog:list-a", usable: false,
      unusableReason: "API key needed", models: [{ id: "k-1" }] },
  ];

  assert.deepEqual(
    visibleProviderEntries(entries).map((entry) => entry.id),
    ["opencode", "free-one"],
  );
  assert.equal(visibleProviderEntries(entries, { showAll: true }).length, 4);

  const groups = groupProviderEntries(entries);
  assert.deepEqual(groups.map((group) => group.key), ["builtin", "catalog"]);
  assert.deepEqual(
    groups[1].entries.map((entry) => entry.id),
    ["free-one", "keyed-one"],
  );

  assert.equal(providerFreeLevel(entries[2]), "full");
  assert.equal(providerIsFullyFree(entries[2]), true);
  assert.equal(providerFreeLevel({ free: "weird" }), "");
  assert.equal(providerUnusableReason(entries[3]), "API key needed");
  assert.equal(providerUnusableReason(entries[2]), "");

  // Probe-verified models sort first.
  assert.deepEqual(providerModelIds(entries[0]), ["m-1", "m-2"]);
  assert.deepEqual(providerModelIds({}), []);
});

test("text truncation keeps surrogate pairs intact", () => {
  const emoji = "😀😀😀😀";
  assert.equal(codePointLength(emoji), 4);
  assert.equal(sliceCodePoints(emoji, 0, 2), "😀😀");
  assert.equal(truncate(emoji, 3), "😀😀…");
  assert.equal(shortenPath(`a/${emoji}`, 4), "…😀😀😀");
  assert.equal(markdownToText(emoji, 3), "😀😀…");
  for (const value of [truncate(emoji, 2), shortenPath(emoji, 3), markdownToText(emoji, 2)]) {
    assert.equal(value.isWellFormed ? value.isWellFormed() : true, true);
  }
});

test("assistant messages strip leaked think tags and fold reasoning", () => {
  assert.equal(
    stripThinkTags("answer</think:6124c78e>done"),
    "answerdone",
  );
  const split = splitAssistantReasoning(
    "private reasoning</think:6124c78e>\n\nPublic answer",
  );
  assert.equal(split.reasoning, "private reasoning");
  assert.equal(split.text, "Public answer");
  assert.equal(
    streamDisplayText("private reasoning</think:6124c78e>Public answer"),
    "Public answer",
  );
  assert.equal(streamDisplayText("plain answer"), "plain answer");
  assert.equal(streamDisplayText("<think>still reasoning"), "");

  const model = entryToModel({
    id: "e1",
    type: "message",
    role: "assistant",
    content: "thought</think:6124c78e>final answer",
  });
  assert.deepEqual(
    model.blocks.map((block) => block.type),
    ["thinking", "text"],
  );
  assert.equal(model.blocks[1].text, "final answer");
  assert.equal(model.text, "final answer");
});

test("command_suggestion entries become runnable chat cards", () => {
  const model = entryToModel({
    id: "e9",
    type: "command_suggestion",
    command: "rm -rf build",
    cwd: "/workspace",
    reason: "deletes files or directories",
    tool: "bash",
    requiresApproval: true,
    ts: "2026-12-18T10:00:00Z",
  });
  assert.equal(model.kind, "command_suggestion");
  assert.equal(model.id, "e9");
  assert.equal(model.command, "rm -rf build");
  assert.equal(model.cwd, "/workspace");
  assert.equal(model.reason, "deletes files or directories");
  assert.equal(model.tool, "bash");
  assert.equal(model.requiresApproval, true);

  const decision = entryToModel({
    id: "e10",
    type: "command_decision",
    suggestionId: "e9",
    decision: "always",
    ts: "2026-12-18T10:00:01Z",
  });
  assert.equal(decision.kind, "command_decision");
  assert.equal(decision.suggestionId, "e9");
  assert.equal(decision.decision, "always");
});

test("harness_change entries become separators in the chat timeline", () => {
  const model = entryToModel({
    id: "e1",
    type: "harness_change",
    previous: "design",
    harness: "coding",
    reason: "user",
    ts: "2026-12-12T10:00:00Z",
  });
  assert.equal(model.kind, "harness");
  assert.equal(model.previous, "design");
  assert.equal(model.harness, "coding");
  assert.equal(model.reason, "user");
});

test("PTY shell settings persist presets and custom command lines", () => {
  const previous = globalThis.localStorage;
  const store = new Map();
  globalThis.localStorage = {
    getItem: (key) => (store.has(key) ? store.get(key) : null),
    setItem: (key, value) => store.set(key, String(value)),
  };
  try {
    savePtyShell("bash");
    assert.equal(loadPtyShell(), "bash");
    savePtyShell("custom");
    assert.equal(loadPtyShell(), "custom");
    savePtyShellCommand("pwsh.exe -NoLogo");
    assert.equal(loadPtyShellCommand(), "pwsh.exe -NoLogo");
    savePtyShell("nonsense");
    assert.equal(loadPtyShell(), "powershell");
  } finally {
    if (previous === undefined) delete globalThis.localStorage;
    else globalThis.localStorage = previous;
  }
});

test("follow-up queue tracks individual cancel and keeps cancelled entries", () => {
  const queues = new Map();
  const first = enqueueFollowUp(queues, "s1", {
    id: 1,
    text: "full first",
    displayText: "first",
  });
  const second = enqueueFollowUp(queues, "s1", {
    id: 2,
    text: "full second",
    displayText: "second",
  });
  assert.equal(getFollowUpQueue(queues, "s1").length, 2);
  assert.equal(first.state, "queued");
  assert.equal(cancelFollowUp(queues, "s1", second).state, "cancelled");
  // The cancelled entry stays in the queue (not deleted).
  assert.equal(getFollowUpQueue(queues, "s1").length, 2);
  assert.equal(getFollowUpQueue(queues, "s1")[1].state, "cancelled");
  assert.equal(cancelFollowUp(queues, "s1", second), null);

  // Consuming the active entry removes only that entry.
  const sent = markFollowUpSent(queues, "s1", { id: 1, text: "full first" });
  assert.equal(sent, first);
  assert.deepEqual(
    getFollowUpQueue(queues, "s1").map((item) => item.id),
    [2],
  );
});

test("follow-up queue keeps cancelled entries on interrupt and allows dismiss", () => {
  const queues = new Map();
  enqueueFollowUp(queues, "s1", { id: 1, text: "a", displayText: "a" });
  enqueueFollowUp(queues, "s1", { id: 2, text: "b", displayText: "b" });
  assert.equal(cancelAllFollowUps(queues, "s1"), 2);
  const entries = getFollowUpQueue(queues, "s1");
  assert.equal(entries.length, 2);
  assert.ok(entries.every((entry) => entry.state === "cancelled"));
  assert.equal(cancelAllFollowUps(queues, "s1"), 0);
  // A new run reusing the same backend ids can still enqueue new items.
  enqueueFollowUp(queues, "s1", { id: 1, text: "new", displayText: "new" });
  assert.equal(getFollowUpQueue(queues, "s1").length, 3);
  assert.equal(dismissFollowUp(queues, "s1", entries[0]), true);
  assert.equal(getFollowUpQueue(queues, "s1").length, 2);
});

test("follow-up queue seeds pending entries from agent.status", () => {
  const queues = new Map();
  const status = {
    activeRuns: [
      {
        sessionId: "s2",
        followUps: [
          { id: 7, text: "queued from status" },
          { id: 8, text: "another" },
        ],
      },
    ],
  };
  assert.equal(syncFollowUpQueueFromStatus(queues, status), true);
  assert.equal(getFollowUpQueue(queues, "s2").length, 2);
  assert.equal(syncFollowUpQueueFromStatus(queues, status), false);
  assert.equal(getFollowUpQueue(queues, "s2")[0].id, 7);
  assert.equal(getFollowUpQueue(queues, "s2")[0].state, "queued");
});

test("session status dots follow Claude Code semantics", () => {
  assert.equal(sessionStatusKind({ status: "active", running: true }), "running");
  assert.equal(sessionStatusKind({ status: "active" }), "idle");
  assert.equal(sessionStatusKind({ status: "idle", unread: true }), "unread");
  assert.equal(
    sessionStatusKind({ status: "active", running: true, unread: true }),
    "running",
  );
  assert.equal(
    sessionStatusKind({
      status: "active",
      running: true,
      approval: true,
    }),
    "approval",
  );

  const tree = buildSessionTree({
    projects: [{ id: "P-1", title: "Group", updatedAt: "" }],
    sessions: [
      { sessionId: "run", projectId: "P-1", purpose: "Running", status: "active" },
      { sessionId: "wait", projectId: "P-1", purpose: "Approval", status: "active" },
      { sessionId: "unread", projectId: "P-1", purpose: "Unread", status: "idle" },
      { sessionId: "open", projectId: "P-1", purpose: "Open", status: "idle" },
    ],
    runningSessionIds: ["run"],
    approvalSessionIds: ["wait"],
    unreadSessionIds: ["unread", "open"],
    activeSessionId: "open",
  });
  const group = tree.groups[0];
  const kinds = Object.fromEntries(
    group.sessions.map((session) => [session.id, session.kind]),
  );
  assert.deepEqual(kinds, {
    run: "running",
    wait: "approval",
    unread: "unread",
    open: "idle",
  });
  assert.equal(group.attentionCount, 1);
  assert.equal(group.unreadCount, 1);
  // The Sessions tab badge shows the total number of sessions.
  assert.equal(tree.totals.sessions, 4);
  assert.equal(tree.totals.attention, 1);
  assert.equal(tree.totals.unread, 1);
});

test("session tree aggregates background run counts onto ancestors", () => {
  const tree = buildSessionTree({
    projects: [{ id: "P-1", title: "Group", updatedAt: "" }],
    sessions: [
      { sessionId: "parent", projectId: "P-1", purpose: "Parent", status: "idle" },
      { sessionId: "child", parentSessionId: "parent", projectId: "P-1", purpose: "Child", status: "idle" },
      { sessionId: "other", projectId: "P-1", purpose: "Other", status: "idle" },
    ],
    backgroundRunCounts: new Map([
      ["parent", 1],
      ["child", 2],
    ]),
  });
  const parent = tree.byId.get("parent");
  const child = tree.byId.get("child");
  const other = tree.byId.get("other");
  assert.equal(parent.backgroundCount, 1);
  assert.equal(parent.subtreeBackgroundCount, 3);
  assert.equal(child.backgroundCount, 2);
  assert.equal(child.subtreeBackgroundCount, 2);
  assert.equal(other.backgroundCount, 0);
  assert.equal(other.subtreeBackgroundCount, 0);

  const fromArray = buildSessionTree({
    projects: [{ id: "P-1", title: "Group", updatedAt: "" }],
    sessions: [
      { sessionId: "parent", projectId: "P-1", purpose: "Parent", status: "idle" },
      { sessionId: "child", parentSessionId: "parent", projectId: "P-1", purpose: "Child", status: "idle" },
    ],
    backgroundRunCounts: [
      { sessionId: "child" },
      { sessionId: "child" },
      { sessionId: "parent" },
    ],
  });
  assert.equal(fromArray.byId.get("child").backgroundCount, 2);
  assert.equal(fromArray.byId.get("parent").subtreeBackgroundCount, 3);
});

test("resources view renders both foreground and detached background runs and keeps details open state", async () => {
  class FakeNode {
    constructor(tag) {
      this.tagName = String(tag).toUpperCase();
      this.attributes = new Map();
      this.children = [];
      this.listeners = new Map();
      this.className = "";
      this.textContent = "";
      this.dataset = {};
      this.hidden = false;
      this.disabled = false;
      this._open = false;
      this.style = {
        setProperty: (key, value) => {
          this.style[key] = value;
        },
      };
      this.parent = null;
    }
    get open() {
      return this._open;
    }
    set open(value) {
      this._open = Boolean(value);
      if (this._open) this.attributes.set("open", "");
      else this.attributes.delete("open");
    }
    setAttribute(key, value) {
      this.attributes.set(key, String(value));
      if (key === "open") this._open = true;
    }
    getAttribute(key) {
      return this.attributes.get(key) ?? null;
    }
    hasAttribute(key) {
      return this.attributes.has(key);
    }
    append(...items) {
      for (const item of items) {
        const node = item && typeof item === "object" ? item : { textContent: String(item) };
        node.parent = this;
        this.children.push(node);
      }
    }
    replaceChildren(...items) {
      this.children = [];
      this.append(...items);
    }
    addEventListener(type, fn) {
      if (!this.listeners.has(type)) this.listeners.set(type, []);
      this.listeners.get(type).push(fn);
    }
    dispatch(type) {
      for (const fn of this.listeners.get(type) || []) fn({ type, target: this });
    }
    remove() {
      if (!this.parent) return;
      this.parent.children = this.parent.children.filter((item) => item !== this);
      this.parent = null;
    }
  }
  const collectNodes = (node, predicate, out = []) => {
    if (!node || typeof node !== "object") return out;
    if (predicate(node)) out.push(node);
    for (const child of node.children || []) collectNodes(child, predicate, out);
    return out;
  };
  const textOf = (node) =>
    collectNodes(node, (item) => typeof item.textContent === "string" && item.textContent.length > 0)
      .map((item) => item.textContent)
      .join(" | ");

  const prevDocument = globalThis.document;
  const prevNode = globalThis.Node;
  globalThis.Node = FakeNode;
  globalThis.document = {
    createElement: (tag) => new FakeNode(tag),
    createTextNode: (text) => {
      const node = new FakeNode("#text");
      node.textContent = String(text);
      return node;
    },
  };
  try {
    const container = new FakeNode("div");
    const cancelledBackground = [];
    const selected = [];
    const view = new ResourcesView({
      container,
      onSelectSession: (id) => selected.push(id),
      onCancelSession: async () => {},
      onCancelBackground: async (id) => {
        cancelledBackground.push(id);
      },
      cancellingBackgroundIds: new Set(["bg-2"]),
      cancellingSessionIds: new Set(),
    });
    const state = {
      sessions: [
        { sessionId: "s-active", purpose: "Active session", status: "active" },
        { sessionId: "s-other", purpose: "Other session", status: "active" },
      ],
      activeSessionId: "s-active",
      agentStatus: {
        activeRuns: [
          { sessionId: "s-other", runId: "run-other", phase: "thinking" },
        ],
        backgroundRuns: [
          {
            backgroundId: "bg-1",
            sessionId: "s-active",
            runId: "run-1",
            phase: "tool",
            lastTool: "bash",
            lastArguments: '{"command":"echo hi"}',
          },
          {
            backgroundId: "bg-2",
            sessionId: "s-other",
            runId: "run-2",
            phase: "thinking",
            approvalPending: true,
          },
        ],
      },
      graphNodes: [],
    };
    view.render(state);
    let bgSection = container.children.find((node) =>
      String(node.className).includes("background-sessions"),
    );
    assert.ok(bgSection);
    assert.equal(bgSection.open, true);
    const countNode = collectNodes(bgSection, (node) =>
      String(node.className).includes("res-count"),
    )[0];
    assert.equal(countNode.textContent, "3");
    const text = textOf(bgSection);
    assert.match(text, /bg-1/);
    assert.match(text, /bg-2/);
    assert.match(text, /Other session/);
    assert.match(text, /Active session/);
    assert.match(text, /echo hi/);
    assert.match(text, /Approval pending/);

    const bg1Row = collectNodes(bgSection, (node) => node.dataset?.backgroundId === "bg-1")[0];
    const bg2Row = collectNodes(bgSection, (node) => node.dataset?.backgroundId === "bg-2")[0];
    assert.ok(bg1Row);
    assert.ok(bg2Row);
    const buttonTexts = (row) =>
      collectNodes(row, (node) => node.tagName === "BUTTON" && node.textContent).map(
        (node) => node.textContent,
      );
    assert.ok(!buttonTexts(bg1Row).includes("Open"));
    assert.ok(buttonTexts(bg1Row).includes("Stop"));
    assert.ok(buttonTexts(bg2Row).includes("Open"));
    assert.ok(buttonTexts(bg2Row).includes("Stopping…"));
    const bg2Stop = collectNodes(bg2Row, (node) => node.tagName === "BUTTON" && node.textContent === "Stopping…")[0];
    assert.equal(bg2Stop.disabled, true);

    const bg1Stop = collectNodes(bg1Row, (node) => node.tagName === "BUTTON" && node.textContent === "Stop")[0];
    await Promise.all((bg1Stop.listeners.get("click") || []).map((fn) => fn({})));
    assert.deepEqual(cancelledBackground, ["bg-1"]);

    // Manual collapse is remembered across re-renders.
    bgSection.open = false;
    bgSection.dispatch("toggle");
    view.render(state);
    bgSection = container.children.find((node) =>
      String(node.className).includes("background-sessions"),
    );
    assert.equal(bgSection.open, false);
  } finally {
    globalThis.document = prevDocument;
    globalThis.Node = prevNode;
  }
});

test("background bar helpers summarize tools, prefer progress and strip think blocks", () => {
  assert.equal(
    describeBackgroundRun({
      phase: "tool",
      lastTool: "bash",
      lastArguments: '{"command":"ls -la","description":"list files"}',
    }),
    "Running bash: ls -la",
  );
  assert.equal(
    describeBackgroundRun({
      phase: "tool",
      lastTool: "bash",
      lastArguments: '{"command":"ls"}',
      progress: {
        intent: "Build UI",
        plan: [{ title: "Create view", status: "in_progress", reason: "wiring" }],
      },
    }),
    "Intent: Build UI · Create view (wiring)",
  );
  assert.equal(
    formatBackgroundPreview({
      partialText: "<think>secret reasoning</think>Visible answer",
      lastTool: "bash",
    }),
    "Visible answer",
  );
  assert.equal(
    formatBackgroundPreview({
      partialText: "<think>still thinking</think>",
      lastTool: "bash",
      lastArguments: '{"command":"pwd"}',
    }),
    "bash: pwd",
  );
});

test("background bar keeps cancelling stop buttons disabled across updates", () => {
  class FakeNode {
    constructor(tag) {
      this.tagName = tag;
      this.attributes = new Map();
      this.children = [];
      this.listeners = new Map();
      this.className = "";
      this.textContent = "";
      this.dataset = {};
      this.hidden = false;
      this.disabled = false;
      this.scrollTop = 0;
      this.scrollHeight = 0;
      this.clientHeight = 0;
      this.parent = null;
    }
    setAttribute(key, value) {
      this.attributes.set(key, String(value));
    }
    getAttribute(key) {
      return this.attributes.get(key) ?? null;
    }
    append(...items) {
      for (const item of items) {
        if (item && typeof item === "object") item.parent = this;
        this.children.push(item);
      }
    }
    insertBefore(node, ref) {
      if (node.parent) {
        node.parent.children = node.parent.children.filter((item) => item !== node);
      }
      node.parent = this;
      const index = ref ? this.children.indexOf(ref) : -1;
      if (index >= 0) this.children.splice(index, 0, node);
      else this.children.push(node);
    }
    remove() {
      if (this.parent) {
        this.parent.children = this.parent.children.filter((item) => item !== this);
        this.parent = null;
      }
    }
    addEventListener(type, fn) {
      if (!this.listeners.has(type)) this.listeners.set(type, []);
      this.listeners.get(type).push(fn);
    }
  }

  const prevDocument = globalThis.document;
  const prevNode = globalThis.Node;
  const prevRaf = globalThis.requestAnimationFrame;
  let rafQueue = [];
  globalThis.Node = FakeNode;
  globalThis.document = {
    createElement: (tag) => new FakeNode(tag),
    createTextNode: (text) => ({ text: String(text) }),
  };
  globalThis.requestAnimationFrame = (cb) => {
    rafQueue.push(cb);
    return rafQueue.length;
  };
  const flush = () => {
    const callbacks = rafQueue;
    rafQueue = [];
    for (const callback of callbacks) callback();
  };

  try {
    const bar = new FakeNode("div");
    const cancellingIds = new Set(["bg1"]);
    const openIds = new Set(["bg1"]);
    const view = new BackgroundBarView({ bar });
    view.render(
      [
        {
          backgroundId: "bg1",
          sessionId: "s1",
          phase: "streaming",
          partialText: "hello",
        },
      ],
      { openIds, cancellingIds },
    );
    flush();
    const firstItem = view.items.get("bg1");
    assert.ok(firstItem);
    assert.equal(firstItem.stopBtn.disabled, true);
    assert.equal(firstItem.stopBtn.textContent, "Stopping…");
    assert.equal(firstItem.previewEl.textContent, "hello");

    // A subsequent streaming update reuses the same DOM nodes and keeps the
    // stop button locked while cancellation is in flight.
    view.render(
      [
        {
          backgroundId: "bg1",
          sessionId: "s1",
          phase: "streaming",
          partialText: "hello world",
        },
      ],
      { openIds, cancellingIds },
    );
    flush();
    assert.equal(view.items.get("bg1"), firstItem);
    assert.equal(bar.children[0], firstItem.root);
    assert.equal(firstItem.stopBtn.disabled, true);
    assert.equal(firstItem.stopBtn.textContent, "Stopping…");
    assert.equal(firstItem.previewEl.textContent, "hello world");

    // Scroll position sticks to the bottom only when already near it.
    firstItem.previewEl.scrollHeight = 200;
    firstItem.previewEl.clientHeight = 100;
    firstItem.previewEl.scrollTop = 90;
    view.render(
      [
        {
          backgroundId: "bg1",
          sessionId: "s1",
          phase: "streaming",
          partialText: "hello again",
        },
      ],
      { openIds, cancellingIds },
    );
    flush();
    assert.equal(firstItem.previewEl.scrollTop, 200);

    firstItem.previewEl.scrollHeight = 600;
    firstItem.previewEl.scrollTop = 20;
    view.render(
      [
        {
          backgroundId: "bg1",
          sessionId: "s1",
          phase: "streaming",
          partialText: "reading older output",
        },
      ],
      { openIds, cancellingIds },
    );
    flush();
    assert.equal(firstItem.previewEl.scrollTop, 20);

    cancellingIds.delete("bg1");
    view.render(
      [
        {
          backgroundId: "bg1",
          sessionId: "s1",
          phase: "streaming",
          partialText: "reading older output",
        },
      ],
      { openIds, cancellingIds },
    );
    flush();
    assert.equal(firstItem.stopBtn.disabled, false);
    assert.equal(firstItem.stopBtn.textContent, "Stop");
  } finally {
    globalThis.document = prevDocument;
    globalThis.Node = prevNode;
    if (prevRaf === undefined) delete globalThis.requestAnimationFrame;
    else globalThis.requestAnimationFrame = prevRaf;
  }
});

test("background session_input entries become background_result cards", () => {
  const model = entryToModel({
    id: "e-bg",
    type: "session_input",
    ts: "2026-12-23T10:00:00Z",
    fromSession: "background:bg-7",
    port: "background",
    version: 1,
    content: "[BACKGROUND TASK COMPLETED]\nid: bg-7\nstatus: completed\n\nresult:\nfallback",
    backgroundId: "bg-7",
    status: "completed",
    error: "",
    text: "# Result\n\nAll good",
  });
  assert.equal(model.kind, "background_result");
  assert.equal(model.id, "e-bg");
  assert.equal(model.ts, "2026-12-23T10:00:00Z");
  assert.equal(model.backgroundId, "bg-7");
  assert.equal(model.status, "completed");
  assert.equal(model.error, "");
  assert.equal(model.text, "# Result\n\nAll good");

  const failed = entryToModel({
    id: "e-bg-fail",
    type: "session_input",
    fromSession: "background:bg-8",
    port: "background",
    content: "[BACKGROUND TASK COMPLETED]\nid: bg-8\nstatus: failed\nerror: boom\n\nresult: (no text)",
    backgroundId: "bg-8",
    status: "failed",
    error: "boom",
  });
  assert.equal(failed.kind, "background_result");
  assert.equal(failed.backgroundId, "bg-8");
  assert.equal(failed.status, "failed");
  assert.equal(failed.error, "boom");
  assert.equal(failed.text, "");
});

test("legacy background session_input logs fall back to the body text", () => {
  const model = entryToModel({
    id: "e-legacy",
    type: "session_input",
    ts: "2026-12-23T10:01:00Z",
    fromSession: "background:bg-9",
    port: "background",
    content:
      "[BACKGROUND TASK COMPLETED]\nid: bg-9\nstatus: failed\nerror: tests failed\n\nresult:\nline 1\nline 2",
  });
  assert.equal(model.kind, "background_result");
  assert.equal(model.id, "e-legacy");
  assert.equal(model.backgroundId, "bg-9");
  assert.equal(model.status, "failed");
  assert.equal(model.error, "tests failed");
  assert.equal(model.text, "line 1\nline 2");

  const noText = entryToModel({
    type: "session_input",
    fromSession: "background:bg-10",
    port: "background",
    content: "[BACKGROUND TASK COMPLETED]\nid: bg-10\nstatus: completed\n\nresult: (no text)",
  });
  assert.equal(noText.backgroundId, "bg-10");
  assert.equal(noText.status, "completed");
  assert.equal(noText.error, "");
  assert.equal(noText.text, "");
});

test("child and parent relay session_input entries become session_relay models", () => {
  const child = entryToModel({
    id: "e-child",
    type: "session_input",
    ts: "2026-12-23T10:02:00Z",
    fromSession: "sess_child",
    port: "in.children",
    version: 2,
    content: "[session_input from=sess_child port=summary kind=summary version=2]\nDone",
  });
  assert.equal(child.kind, "session_relay");
  assert.equal(child.direction, "from_child");
  assert.equal(child.fromSession, "sess_child");
  assert.equal(child.port, "in.children");
  assert.equal(child.version, 2);
  assert.match(child.text, /Done/);
  assert.equal(child.id, "e-child");
  assert.equal(child.ts, "2026-12-23T10:02:00Z");

  const plainChildren = entryToModel({
    type: "session_input",
    fromSession: "sess_child2",
    port: "children",
    content: "[CHILD LEFT] sess_child2 was moved out of your subtree.",
  });
  assert.equal(plainChildren.kind, "session_relay");
  assert.equal(plainChildren.direction, "from_child");

  const parent = entryToModel({
    id: "e-parent",
    type: "session_input",
    ts: "2026-12-23T10:03:00Z",
    fromSession: "sess_parent",
    port: "parent_summary",
    version: 0,
    content: "Recent parent summary",
  });
  assert.equal(parent.kind, "session_relay");
  assert.equal(parent.direction, "from_parent");
  assert.equal(parent.fromSession, "sess_parent");
  assert.equal(parent.port, "parent_summary");
  assert.equal(parent.text, "Recent parent summary");
});

test("ordinary session_input entries keep the input kind", () => {
  const model = entryToModel({
    id: "e-input",
    type: "session_input",
    ts: "2026-12-23T10:04:00Z",
    fromSession: "sess_sender",
    port: "in.instructions",
    version: 1,
    content: "Please review",
  });
  assert.equal(model.kind, "input");
  assert.equal(model.id, "e-input");
  assert.equal(model.fromSession, "sess_sender");
  assert.equal(model.port, "in.instructions");
  assert.equal(model.version, 1);
  assert.equal(model.text, "Please review");
});

test("branch-ui orders leaves newest first and calculates the active branch index", () => {
  const info = {
    activeLeaf: "e2",
    leaves: [
      {
        entryId: "e2",
        isActive: true,
        ts: "2026-12-23T09:00:00Z",
        role: "assistant",
        preview: "older branch",
        label: "keep",
        messageCount: 2,
      },
      {
        entryId: "e4",
        isActive: false,
        ts: "2026-12-23T11:00:00Z",
        role: "user",
        preview: "newer branch",
        label: "",
        messageCount: 4,
      },
    ],
    branchPoints: {},
  };
  const leaves = formatBranchList(info);
  assert.deepEqual(leaves.map((leaf) => leaf.entryId), ["e4", "e2"]);
  assert.equal(leaves[0].isActive, false);
  assert.equal(leaves[1].isActive, true);
  const bar = buildBranchBarModel(info);
  assert.equal(bar.visible, true);
  assert.equal(bar.total, 2);
  assert.equal(bar.activeIndex, 2);
  assert.equal(bar.activeLeafId, "e2");
  assert.equal(bar.activeLabel, "keep");
  assert.equal(bar.messageCount, 2);
  assert.equal(shouldShowBranchBar(info), true);
});

test("branch-ui resolves branch-point prev/next to the newest leaf under the chosen child", () => {
  const info = {
    activeLeaf: "m4",
    leaves: [
      {
        entryId: "m3",
        isActive: false,
        ts: "2026-12-23T09:00:00Z",
        parentId: "m2",
        path: ["m1", "m2", "m3"],
        messageCount: 2,
      },
      {
        entryId: "m4",
        isActive: true,
        ts: "2026-12-23T11:00:00Z",
        parentId: "m1",
        path: ["m1", "m4"],
        messageCount: 1,
      },
    ],
    branchPoints: {
      m1: { children: ["m2", "m4"], activeChildIndex: 1 },
    },
  };
  const prev = branchPointNavigation(info, "m1", -1);
  assert.equal(prev.targetChildId, "m2");
  assert.equal(prev.targetLeafId, "m3");
  assert.equal(prev.nextPosition, 1);
  assert.equal(resolveBranchPointTarget(info, "m1", "prev"), "m3");
  assert.equal(resolveBranchPointTarget(info, "m1", "next"), "m3");

  const onOldBranch = {
    ...info,
    activeLeaf: "m3",
    leaves: info.leaves.map((leaf) => ({
      ...leaf,
      isActive: leaf.entryId === "m3",
    })),
    branchPoints: {
      m1: { children: ["m2", "m4"], activeChildIndex: 0 },
    },
  };
  const next = branchPointNavigation(onOldBranch, "m1", 1);
  assert.equal(next.targetChildId, "m4");
  assert.equal(next.targetLeafId, "m4");
  assert.equal(resolveBranchPointTarget(onOldBranch, "m1", "next"), "m4");

  // Leaves without a path array fall back to parentId matching.
  const parentOnly = {
    ...info,
    leaves: info.leaves.map((leaf) => {
      const copy = { ...leaf };
      delete copy.path;
      return copy;
    }),
  };
  assert.equal(resolveBranchPointTarget(parentOnly, "m1", -1), "m3");
});

test("branch-ui hides the branch bar for a single linear branch", () => {
  const linear = {
    activeLeaf: "e2",
    leaves: [
      {
        entryId: "e2",
        isActive: true,
        ts: "2026-12-23T09:00:00Z",
        messageCount: 2,
      },
    ],
    branchPoints: {},
  };
  assert.equal(shouldShowBranchBar(linear), false);
  assert.equal(buildBranchBarModel(linear).visible, false);

  const movedOffLatest = {
    activeLeaf: "e1",
    latestEntryId: "e2",
    leaves: [
      {
        entryId: "e2",
        isActive: false,
        ts: "2026-12-23T09:00:00Z",
        messageCount: 3,
      },
    ],
    branchPoints: {},
  };
  assert.equal(shouldShowBranchBar(movedOffLatest), true);
});

test("session-lineage hides the bar for a standalone session", () => {
  const tree = new Map([
    ["solo", { id: "solo", title: "Solo", kind: "idle", children: [] }],
  ]);
  const lineage = buildSessionLineage("solo", tree);
  assert.equal(lineage.visible, false);
  assert.deepEqual(lineage.ancestors, []);
  assert.equal(lineage.parent, null);
  assert.deepEqual(lineage.children, []);
  assert.deepEqual(lineage.current, { id: "solo", title: "Solo", kind: "idle" });
  assert.equal(lineage.runningChildCount, 0);
  assert.equal(lineage.attentionChildCount, 0);
});

test("session-lineage returns ancestors root-first and aggregates direct children", () => {
  const tree = new Map([
    ["root", { id: "root", title: "Root", kind: "running", parentId: "", children: ["mid"] }],
    ["mid", { id: "mid", title: "Middle", kind: "idle", parentId: "root", children: ["leaf"] }],
    [
      "leaf",
      {
        id: "leaf",
        title: "Leaf",
        kind: "idle",
        parentId: "mid",
        children: ["c1", "c2"],
      },
    ],
    [
      "c1",
      {
        id: "c1",
        title: "Running child",
        parentId: "leaf",
        running: true,
        approval: false,
        attention: false,
        unread: false,
        backgroundCount: 2,
        children: [],
      },
    ],
    [
      "c2",
      {
        id: "c2",
        title: "Waiting approval",
        parentId: "leaf",
        running: false,
        approval: true,
        attention: false,
        unread: true,
        backgroundCount: 0,
        children: [],
      },
    ],
  ]);
  const lineage = buildSessionLineage("leaf", tree);
  assert.equal(lineage.visible, true);
  assert.deepEqual(
    lineage.ancestors.map((item) => item.id),
    ["root", "mid"],
  );
  assert.deepEqual(lineage.parent, { id: "mid", title: "Middle", kind: "idle" });
  assert.equal(lineage.current.id, "leaf");
  assert.equal(lineage.children.length, 2);
  assert.deepEqual(lineage.children[0], {
    id: "c1",
    title: "Running child",
    kind: "running",
    running: true,
    attention: false,
    approval: false,
    unread: false,
    backgroundCount: 2,
  });
  assert.equal(lineage.children[1].kind, "approval");
  assert.equal(lineage.runningChildCount, 1);
  assert.equal(lineage.attentionChildCount, 1);

  // Plain-object maps and parentId-derived children work as well.
  const objectTree = Object.fromEntries(tree);
  const fromObject = buildSessionLineage("mid", objectTree);
  assert.deepEqual(
    fromObject.children.map((item) => item.id),
    ["leaf"],
  );
  assert.equal(fromObject.visible, true);
});

test("session-lineage does not loop on cyclic parent/child data", () => {
  const tree = new Map([
    [
      "a",
      {
        id: "a",
        title: "A",
        kind: "idle",
        parentId: "b",
        children: ["a", "b", "b"],
      },
    ],
    ["b", { id: "b", title: "B", kind: "idle", parentId: "a", children: ["a"] }],
  ]);
  const lineage = buildSessionLineage("a", tree);
  assert.equal(lineage.visible, true);
  assert.deepEqual(
    lineage.ancestors.map((item) => item.id),
    ["b"],
  );
  assert.equal(lineage.parent.id, "b");
  assert.deepEqual(
    lineage.children.map((item) => item.id),
    ["b"],
  );
  assert.equal(lineage.runningChildCount, 0);
});

test("collectDescendants walks full subtree with cycle safety and tracks active runs", () => {
  const tree = new Map([
    ["p", { id: "p", title: "Parent", parentId: "", children: ["c1", "c2"] }],
    ["c1", { id: "c1", title: "Child 1", parentId: "p", running: true, backgroundCount: 0, children: ["g1"] }],
    ["g1", { id: "g1", title: "Grandchild 1", parentId: "c1", running: false, backgroundCount: 2, children: [] }],
    ["c2", { id: "c2", title: "Child 2", parentId: "p", running: false, backgroundCount: 0, children: [] }],
  ]);
  const info = collectDescendants("p", tree);
  assert.deepEqual(
    info.descendants.map((item) => item.id),
    ["c1", "g1", "c2"],
  );
  assert.deepEqual(
    info.runningDescendants.map((item) => item.id),
    ["c1"],
  );
  assert.deepEqual(
    info.backgroundDescendants.map((item) => item.id),
    ["g1"],
  );
  assert.deepEqual(
    info.activeDescendants.map((item) => item.id),
    ["c1", "g1"],
  );

  // Cycle protection
  const cyclic = new Map([
    ["a", { id: "a", title: "A", parentId: "b", children: ["b"] }],
    ["b", { id: "b", title: "B", parentId: "a", children: ["a"] }],
  ]);
  assert.deepEqual(
    collectDescendants("a", cyclic).descendants.map((item) => item.id),
    ["b"],
  );
});

test("pickNextActiveSessionAfterArchive evacuates only when active is removed", () => {
  const tree = buildSessionTree({
    projects: [{ id: "P-1", title: "One" }],
    sessions: [
      { sessionId: "root", projectId: "P-1", purpose: "Root" },
      { sessionId: "parent", projectId: "P-1", parentSessionId: "root", purpose: "Parent" },
      { sessionId: "child", projectId: "P-1", parentSessionId: "parent", purpose: "Child" },
      { sessionId: "sibling", projectId: "P-1", parentSessionId: "root", purpose: "Sibling" },
    ],
  });

  // Reparent mode: archiving parent leaves active child untouched.
  assert.equal(
    pickNextActiveSessionAfterArchive({
      activeSessionId: "child",
      targetSessionId: "parent",
      removedIds: new Set(["parent"]),
      treeById: tree.byId,
      groups: tree.groups,
    }),
    "child",
  );

  // Subtree mode: archiving parent + child evacuates active child to surviving ancestor root.
  assert.equal(
    pickNextActiveSessionAfterArchive({
      activeSessionId: "child",
      targetSessionId: "parent",
      removedIds: new Set(["parent", "child"]),
      treeById: tree.byId,
      groups: tree.groups,
    }),
    "root",
  );

  // Archiving the entire project falls back to empty string when nothing survives.
  assert.equal(
    pickNextActiveSessionAfterArchive({
      activeSessionId: "root",
      targetSessionId: "root",
      removedIds: new Set(["root", "parent", "child", "sibling"]),
      treeById: tree.byId,
      groups: tree.groups,
    }),
    "",
  );
});

test("layoutSessionGraph aligns statusKind with session-tree (active is idle unless running)", () => {
  const { groups } = layoutSessionGraph({
    nodes: [
      { sessionId: "idle-active", purpose: "Persisted Active", projectId: "P-1", status: "active" },
      { sessionId: "live-run", purpose: "Running", projectId: "P-1", status: "active" },
      { sessionId: "wait-approval", purpose: "Needs Approval", projectId: "P-1", status: "active" },
    ],
    runningSessionIds: ["live-run", "wait-approval"],
    approvalSessionIds: ["wait-approval"],
    backgroundRunCounts: [{ sessionId: "idle-active" }, { sessionId: "idle-active" }],
  });
  const byId = new Map(groups[0].nodes.map((node) => [node.id, node]));
  assert.equal(byId.get("idle-active").kind, "idle");
  assert.equal(byId.get("idle-active").symbol, "○");
  assert.equal(byId.get("idle-active").backgroundCount, 2);
  assert.equal(byId.get("live-run").kind, "running");
  assert.equal(byId.get("live-run").symbol, "●");
  assert.equal(byId.get("wait-approval").kind, "approval");
  assert.equal(byId.get("wait-approval").symbol, "!");
});

test("canReparentSessionInTree rejects self and descendant cycles and buildSessionTree counts descendants", () => {
  const tree = buildSessionTree({
    projects: [{ id: "P-1", title: "One" }],
    sessions: [
      { sessionId: "root", projectId: "P-1", purpose: "Root" },
      { sessionId: "child", projectId: "P-1", parentSessionId: "root", purpose: "Child" },
      { sessionId: "grand", projectId: "P-1", parentSessionId: "child", purpose: "Grandchild" },
      { sessionId: "other", projectId: "P-1", purpose: "Other" },
    ],
  });
  assert.equal(tree.byId.get("root").descendantCount, 2);
  assert.equal(tree.byId.get("child").descendantCount, 1);
  assert.equal(tree.byId.get("grand").descendantCount, 0);

  assert.equal(canReparentSessionInTree(tree.byId, "root", "root"), false);
  assert.equal(canReparentSessionInTree(tree.byId, "root", "child"), false);
  assert.equal(canReparentSessionInTree(tree.byId, "root", "grand"), false);
  assert.equal(canReparentSessionInTree(tree.byId, "root", "other"), true);
  assert.equal(canReparentSessionInTree(tree.byId, "grand", "other"), true);
});
