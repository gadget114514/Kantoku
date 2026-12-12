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
import { entryToModel } from "../web/js/chat-model.js";
import {
  cycleHarnessId,
  formatHarnessChange,
  harnessLabel,
  harnessOptions,
  migrateSessionPref,
  migrateSessionPrefs,
} from "../web/js/harness.js";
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

test("session prefs migrate from mode to harness", () => {
  const plan = migrateSessionPref({ mode: "plan", writableDir: "D:/doc" });
  assert.equal(plan.changed, true);
  assert.equal(plan.pref.harness, "design");
  assert.equal(plan.pref.writableDir, "D:/doc");
  assert.equal("mode" in plan.pref, false);
  const build = migrateSessionPref({ mode: "build" });
  assert.equal(build.pref.harness, "coding");
  const untouched = migrateSessionPref({ harness: "design" });
  assert.equal(untouched.changed, false);
  const all = migrateSessionPrefs({
    a: { mode: "plan" },
    b: { harness: "coding" },
  });
  assert.equal(all.changed, true);
  assert.equal(all.prefs.a.harness, "design");
  assert.equal(all.prefs.b.harness, "coding");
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
