// Node tests for the pure GUI helpers (run: node --test tests/test_web_gui.mjs).

import test from "node:test";
import assert from "node:assert/strict";

import {
  latestOutput,
  layoutSessionGraph,
  parseGraphEndpoint,
} from "../web/js/graph-view.js";
import {
  planBulkAction,
  taskActionPlan,
  toggleTaskPlan,
} from "../web/js/task-actions.js";
import { eventMatches, parseCombo } from "../web/js/shortcuts.js";
import { reorderIds } from "../web/js/order.js";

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
