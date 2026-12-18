// Development preview transport.  Only active with `?demo=1` and only when the
// real WebView2 bridge is absent, so production behavior is untouched.  It
// implements the small subset of the JSON-RPC surface the GUI calls.

const NOW = Date.now();
const iso = (minutesAgo) => new Date(NOW - minutesAgo * 60000).toISOString();

const PROJECTS = [
  {
    id: "P-1",
    title: "GUI Phase 2",
    goal: "Ship the three-pane WebView interface",
    status: "active",
    pinned: true,
    pinOrder: 1,
    tasks: ["T-1", "T-2", "T-3"],
    createdAt: iso(600),
    updatedAt: iso(12),
  },
  {
    id: "P-2",
    title: "Supervisor loop",
    goal: "Retry policy and worker wake-up",
    status: "running",
    pinned: false,
    pinOrder: 0,
    tasks: ["T-4"],
    createdAt: iso(900),
    updatedAt: iso(90),
  },
];

const SESSIONS = [
  {
    sessionId: "sess_gui_root",
    parentSessionId: "",
    projectId: "P-1",
    purpose: "Three-pane shell",
    status: "active",
    unread: false,
    attention: false,
    taskIds: ["T-1"],
    path: "D:\\wsgit\\Kantoku\\.kantoku\\sessions\\20261210_sess_gui_root.jsonl",
  },
  {
    sessionId: "sess_gui_child",
    parentSessionId: "sess_gui_root",
    projectId: "P-1",
    purpose: "Streaming renderer",
    status: "idle",
    unread: true,
    attention: false,
    taskIds: ["T-2"],
    path: "D:\\wsgit\\Kantoku\\.kantoku\\sessions\\20261210_sess_gui_child.jsonl",
  },
  {
    sessionId: "sess_gui_esc",
    parentSessionId: "sess_gui_root",
    projectId: "P-1",
    purpose: "Escalation cards",
    status: "idle",
    unread: false,
    attention: true,
    taskIds: ["T-3"],
    path: "D:\\wsgit\\Kantoku\\.kantoku\\sessions\\20261210_sess_gui_esc.jsonl",
  },
  {
    sessionId: "sess_sup",
    parentSessionId: "",
    projectId: "P-2",
    purpose: "Retry policy review",
    status: "idle",
    unread: false,
    attention: false,
    taskIds: ["T-4"],
    path: "D:\\wsgit\\Kantoku\\.kantoku\\sessions\\20261210_sess_sup.jsonl",
  },
  {
    sessionId: "sess_loose",
    parentSessionId: "",
    projectId: "",
    purpose: "Quick investigation",
    status: "idle",
    unread: true,
    attention: false,
    taskIds: [],
    path: "D:\\wsgit\\Kantoku\\.kantoku\\sessions\\20261210_sess_loose.jsonl",
  },
];

const GRAPH_NODES = SESSIONS.map((session, index) => ({
  sessionId: session.sessionId,
  parentSessionId: session.parentSessionId,
  projectId: session.projectId,
  purpose: session.purpose,
  scope: [],
  addedBy: index % 2 === 0 ? "user" : "spawn",
  pinned: index === 0,
  pinOrder: index === 0 ? 1 : 0,
  status: session.status,
  lastSeenOutputVersion: 3,
  outputVersion: session.unread ? 4 : 3,
  attention: session.attention,
  ports: {
    in: [{ name: "instructions", kind: "text", required: true }],
    out: index % 3 === 0 ? [{ name: "summary", kind: "text" }] : [],
  },
  outValues:
    index % 3 === 0
      ? { summary: { version: index + 2, value: `${session.purpose} ready`, updatedAt: iso(3) } }
      : {},
  inValues: {},
  updatedAt: iso(index * 17 + 3),
}));

const GRAPH_EDGES = [
  {
    from: "sess_gui_root.out.summary",
    to: "sess_gui_child.in.instructions",
    when: "first_publish",
  },
  {
    from: "sess_gui_root.out.summary",
    to: "sess_gui_esc.in.instructions",
    when: "first_publish",
  },
  {
    from: "sess_sup.out.summary",
    to: "sess_gui_root.in.review",
    when: "first_publish",
  },
];

const TASKS = [
  {
    id: "T-1",
    projectId: "P-1",
    parentId: null,
    title: "Implement the three-pane layout",
    status: "done",
    priority: 3,
    dependsOn: [],
    labels: ["frontend"],
    linkedSessions: ["sess_gui_root"],
    spec: { panes: ["sessions", "chat", "resources"] },
    success: { output_regex: "3 panes" },
    execution: {},
    artifacts: { files: ["web/index.html", "web/styles.css"] },
    notes: ["Splitter widths persist through localStorage."],
    createdAt: iso(600),
    updatedAt: iso(120),
  },
  {
    id: "T-1.1",
    projectId: "P-1",
    parentId: "T-1",
    title: "Header status bar",
    status: "done",
    priority: 1,
    dependsOn: [],
    labels: ["frontend"],
    linkedSessions: [],
    spec: {},
    success: {},
    execution: {},
    artifacts: {},
    notes: [],
    createdAt: iso(590),
    updatedAt: iso(300),
  },
  {
    id: "T-1.2",
    projectId: "P-1",
    parentId: "T-1",
    title: "Session tree navigation",
    status: "running",
    priority: 1,
    dependsOn: [],
    labels: ["frontend"],
    linkedSessions: ["sess_gui_root"],
    spec: {},
    success: {},
    execution: { model: "claude-sonnet-4-5" },
    artifacts: {},
    notes: [],
    createdAt: iso(580),
    updatedAt: iso(8),
  },
  {
    id: "T-2",
    projectId: "P-1",
    parentId: null,
    title: "Streaming chat rendering",
    status: "running",
    priority: 2,
    dependsOn: ["T-1"],
    labels: ["frontend", "streaming"],
    linkedSessions: ["sess_gui_child"],
    spec: { tail_only: true },
    success: { output_regex: "stream" },
    execution: {},
    artifacts: {},
    notes: ["Only the tail DOM node is repainted per frame."],
    createdAt: iso(520),
    updatedAt: iso(6),
  },
  {
    id: "T-3",
    projectId: "P-1",
    parentId: null,
    title: "Escalation and approval cards",
    status: "blocked",
    priority: 1,
    dependsOn: ["T-2"],
    labels: ["frontend", "ux"],
    linkedSessions: ["sess_gui_esc"],
    spec: {},
    success: {},
    execution: {},
    artifacts: {},
    notes: [],
    createdAt: iso(510),
    updatedAt: iso(40),
  },
  {
    id: "T-4",
    projectId: "P-2",
    parentId: null,
    title: "Retry policy review",
    status: "ready",
    priority: 1,
    dependsOn: [],
    labels: ["supervisor"],
    linkedSessions: ["sess_sup"],
    spec: {},
    success: {},
    execution: {},
    artifacts: {},
    notes: [],
    createdAt: iso(880),
    updatedAt: iso(95),
  },
  {
    id: "T-5",
    projectId: "P-2",
    parentId: null,
    title: "Docs pass",
    status: "done",
    priority: 0,
    dependsOn: [],
    labels: ["docs"],
    linkedSessions: [],
    spec: {},
    success: {},
    execution: {},
    artifacts: { files: ["doc/rpc-protocol.md"] },
    notes: [],
    createdAt: iso(870),
    updatedAt: iso(500),
  },
];

const ESCALATIONS = [
  {
    id: "E-03",
    taskId: "T-3",
    question:
      "The GUI link failed twice with LNK2019 (unresolved external symbol make_webview_host). How should we proceed?",
    guidance:
      "This is the WebView host adapter. A Windows implementation is expected, but a concurrent card owns the cross-platform shell.",
    expect: ["pin-dep", "revert", "stop"],
    context: { symbol: "make_webview_host", project: "kantoku.vcxproj" },
    answer: "",
    rationale: "",
    status: "open",
    answered: false,
    createdAt: iso(9),
    answeredAt: "",
  },
];

const TRIAGE = [
  {
    id: "TR-08",
    taskId: "T-3",
    failureClass: "build_error",
    detail: "LNK2019: unresolved external symbol make_webview_host referenced in main",
    recommendations: ["retry", "retry_raise_timeout", "switch_model", "takeover"],
    createdAt: iso(9),
  },
];

const MCP_SERVERS = [
  {
    name: "semble",
    description: "Instant code search",
    transport: "stdio",
    enabled: true,
    connected: true,
    toolCount: 2,
    processId: 4242,
    error: "",
  },
  {
    name: "fastsh",
    description: "Cached Windows shell",
    transport: "stdio",
    enabled: true,
    connected: true,
    toolCount: 3,
    processId: 4243,
    error: "",
  },
  {
    name: "hancho",
    description: "Task queue foreman",
    transport: "http",
    enabled: false,
    connected: false,
    toolCount: 0,
    processId: 0,
    error: "not started",
  },
];

const APPROVALS = [
  {
    id: "A-1",
    tool: "session.archive",
    arguments: { sessionId: "sess_loose", approved: true },
    reason: "Archiving a finished investigation session",
    sessionId: "sess_loose",
  },
];

const USAGE = {
  sessionId: "",
  sessions: 5,
  totals: {
    inputTokens: 42000,
    outputTokens: 12500,
    cacheReadTokens: 168000,
    cacheWriteTokens: 9000,
    totalTokens: 231500,
    cost: 0.23,
  },
  byRole: {
    supervisor: {
      inputTokens: 12000,
      outputTokens: 3400,
      cacheReadTokens: 56800,
      cacheWriteTokens: 2000,
      totalTokens: 74200,
      cost: 0.08,
    },
    worker: {
      inputTokens: 26000,
      outputTokens: 7800,
      cacheReadTokens: 96000,
      cacheWriteTokens: 6000,
      totalTokens: 135800,
      cost: 0.13,
    },
    design: {
      inputTokens: 3200,
      outputTokens: 900,
      cacheReadTokens: 12400,
      cacheWriteTokens: 700,
      totalTokens: 17200,
      cost: 0.015,
    },
    compaction: {
      inputTokens: 800,
      outputTokens: 400,
      cacheReadTokens: 2800,
      cacheWriteTokens: 300,
      totalTokens: 4300,
      cost: 0.005,
    },
  },
};

const TRANSCRIPT = [
  {
    id: "e001",
    type: "message",
    role: "user",
    ts: iso(42),
    content: "Please split the GUI work into cards and start with the three-pane shell.",
  },
  {
    id: "e002",
    type: "message",
    role: "assistant",
    model: "claude-sonnet-4-5",
    ts: iso(41),
    usage: { inputTokens: 900, outputTokens: 120, totalTokens: 1020 },
    content: [
      {
        type: "text",
        text:
          "I split this into **4 cards** and queued them:\n\n" +
          "- `T-1` three-pane layout\n- `T-2` streaming renderer\n- `T-3` escalation cards\n- `T-4` PTY placeholder\n\n" +
          "The layout card has no dependencies; the others chain off it.",
      },
      { type: "tool_use", name: "dispatch", input: { jobs: 4, tasks: ["T-1", "T-2", "T-3", "T-4"] } },
    ],
  },
  {
    id: "e003",
    type: "message",
    role: "tool",
    ts: iso(40),
    content: [{ type: "tool_result", name: "dispatch", content: "queued 4 jobs (T-1..T-4)", is_error: false }],
  },
  {
    id: "e004",
    type: "message",
    role: "assistant",
    model: "claude-sonnet-4-5",
    ts: iso(30),
    content:
      "The session tree now aggregates child state:\n\n" +
      "| indicator | meaning |\n|---|---|\n| ● | running |\n| ! | needs attention |\n| * | unread output |\n| ○ | idle |\n\n" +
      "```js\nfunction aggregate(node) {\n  return node.children.some(aggregate) || node.attention;\n}\n```\n\n" +
      "> Opening a session clears its unread flag via `session.use`.",
  },
  {
    id: "e005",
    type: "compaction",
    ts: iso(24),
    summary: "Earlier design discussion about the three-pane layout and the RPC bridge was compacted.",
    firstKeptEntryId: "e004",
    tokensBefore: 48200,
    tokensAfter: 12400,
  },
  {
    id: "e006",
    type: "session_input",
    ts: iso(18),
    fromSession: "sess_sup",
    port: "review",
    version: 2,
    content: "Retry policy: raise the timeout once before switching models.",
  },
  {
    id: "e007",
    type: "session_output",
    ts: iso(12),
    version: 3,
    output: { summary: "Three-pane shell rendered", files: ["web/index.html", "web/app.js"] },
  },
  {
    id: "e008",
    type: "usage",
    role: "supervisor",
    ts: iso(10),
    usage: { inputTokens: 1200, outputTokens: 340, cacheReadTokens: 4800, totalTokens: 6340 },
  },
  { id: "e009", type: "project_move", ts: iso(10), fromProject: "", toProject: "P-1", actor: "user" },
  { id: "e010", type: "label", ts: iso(9), targetId: "e004", note: "keep for the final summary" },
];

function summarizeTasks(tasks) {
  const byStatus = {};
  let open = 0;
  for (const task of tasks) {
    byStatus[task.status] = (byStatus[task.status] || 0) + 1;
    if (!["done", "cancelled"].includes(task.status)) open += 1;
  }
  return { count: tasks.length, open, byStatus };
}

function sessionDetail(id) {
  const session = SESSIONS.find((item) => item.sessionId === id) || SESSIONS[0];
  const node = GRAPH_NODES.find((item) => item.sessionId === session.sessionId);
  return {
    session: {
      version: 1,
      type: "session",
      id: session.sessionId,
      title: session.purpose,
      cwd: "D:\\wsgit\\Kantoku",
      createdAt: iso(400),
      projectId: session.projectId,
      parentSessionId: session.parentSessionId,
      tags: [],
    },
    path: session.path,
    entryCount: TRANSCRIPT.length,
    activeLeaf: "e010",
    leafCount: 1,
    usage: USAGE.totals,
    node: { ...node, statusSymbol: "●", statusLabel: "active", unread: session.unread },
    info: session,
  };
}

export function installDemoBridge() {
  if (new URLSearchParams(window.location.search).get("demo") !== "1") return false;
  if (window.chrome && window.chrome.webview) return false;

  const tasks = structuredClone(TASKS);
  const escalations = structuredClone(ESCALATIONS);
  const triage = structuredClone(TRIAGE);
  const servers = structuredClone(MCP_SERVERS);
  const sessions = structuredClone(SESSIONS);
  const projects = structuredClone(PROJECTS);
  const approvals = structuredClone(APPROVALS);
  const transcript = structuredClone(TRANSCRIPT);
  let nextDemoEntry = 100;
  let demoFollowUpId = 0;
  let demoHarness = "coding";
  const demoHarnesses = [
    {
      id: "supervisor",
      label: "Supervisor",
      driver: "supervisor",
      modelRole: "supervisor",
      tools: { allow: ["read", "memory", "skill_load", "dispatch", "wait", "status", "resolve"], deny: [] },
      permissions: { write: "none", writeScope: [], exec: "read_only" },
      context: { brief: true, foreignToolBlocks: "keep", topicShift: "off" },
      ui: { color: "amber", icon: "crown", order: 10 },
    },
    {
      id: "design",
      label: "Design",
      driver: "agent",
      modelRole: "design",
      tools: { allow: ["read", "memory", "skill_load", "mcp:*", "write", "edit"], deny: ["bash"] },
      permissions: { write: "scoped", writeScope: ["doc/"], exec: "none" },
      context: { brief: false, foreignToolBlocks: "keep", topicShift: "suggest" },
      ui: { color: "violet", icon: "compass", order: 20 },
    },
    {
      id: "coding",
      label: "Coding",
      driver: "agent",
      modelRole: "default",
      tools: { allow: ["*"], deny: [] },
      permissions: { write: "session", writeScope: [], exec: "full" },
      context: { brief: false, foreignToolBlocks: "keep", topicShift: "suggest" },
      ui: { color: "teal", icon: "terminal", order: 30 },
    },
  ];

  const emit = (payload) => {
    for (const listener of listeners) listener({ data: payload });
  };
  const emitEvent = (type, params) =>
    emit({ jsonrpc: "2.0", method: "event", params: { type, seq: 1, ...params } });

  // Catalog providers for the settings "Catalog" tab and provider pickers.
  const demoCatalog = [
    {
      id: "demo-free",
      name: "Demo Free",
      source: "demo",
      free: "full",
      endpoints: { openai: "https://free.example/v1", anthropic: null },
      auth: { anonymous: true },
      hasKey: false,
      envDetected: false,
      models: [{ id: "free-model", tools: true }],
    },
    {
      id: "demo-broken",
      name: "Demo Broken",
      source: "demo",
      free: "full",
      endpoints: { openai: "https://broken.example/v1", anthropic: null },
      auth: { anonymous: true },
      hasKey: false,
      envDetected: false,
      models: [{ id: "broken-model", tools: false }],
    },
  ];
  const hiddenProviders = new Set();
  const providerListEntries = () =>
    demoCatalog.map((provider) => ({
      id: provider.id,
      label: provider.name,
      group: "catalog",
      origin: `catalog:${provider.source}`,
      free: provider.free,
      usable: true,
      models: provider.models,
      hidden: hiddenProviders.has(provider.id),
    }));

  const handle = async (message) => {
    const { method, params = {} } = message;
    switch (method) {
      case "catalog.providers":
        return { ok: true, providers: demoCatalog, count: demoCatalog.length };
      case "provider.list": {
        const providers = providerListEntries().filter(
          (entry) => params.includeHidden !== false || !entry.hidden,
        );
        return { ok: true, providers, count: providers.length };
      }
      case "provider.hide": {
        if (!params.providerId) return { ok: false, error: "provider.hide needs providerId" };
        if (params.hidden === false) hiddenProviders.delete(params.providerId);
        else hiddenProviders.add(params.providerId);
        return {
          ok: true,
          providerId: params.providerId,
          hidden: params.hidden !== false,
          hiddenProviders: [...hiddenProviders],
        };
      }
      case "proxy.status":
        return {
          ok: true,
          running: false,
          bindHost: "127.0.0.1",
          port: 18080,
          config: {
            enabled: false,
            port: 18080,
            apiMode: "both",
            primaryProvider: "",
            primaryModel: "",
            fallbackFree: true,
          },
          stats: {
            requestsTotal: 0,
            requestsSucceeded: 0,
            requestsFailed: 0,
            fallbacksTriggered: 0,
            lastProvider: "",
            lastModel: "",
            lastError: "",
          },
        };
      case "proxy.config.get":
      case "proxy.config.set":
      case "proxy.start":
      case "proxy.stop":
        return { ok: true, running: method === "proxy.start", bindHost: "127.0.0.1", port: Number(params.port) || 18080, config: params, stats: {} };
      case "rpc.ping":
        return { pong: true, protocolVersion: "1.0", serverTime: new Date().toISOString() };
      case "rpc.version":
        return {
          name: "kantoku-demo",
          version: "0.0.4",
          protocolVersion: "1.0",
          jsonrpc: "2.0",
          methods: ["workspace.status", "session.list", "task.list"],
        };
      case "workspace.status":
        return {
          workspace: "D:\\wsgit\\Kantoku",
          dataDir: "D:\\wsgit\\Kantoku\\.kantoku",
          protocolVersion: "1.0",
          model: "claude-sonnet-4-5",
          sessionId: "sess_gui_root",
          sessions: sessions.length,
          sessionRoots: sessions.filter((item) => !item.parentSessionId).map((item) => item.sessionId),
          projects: projects.length,
          tasks: tasks.length,
          taskSummary: summarizeTasks(tasks),
          escalations: escalations.filter((item) => !item.answered).length,
          triage: triage.length,
          pendingApprovals: approvals.length,
          mcpServers: servers.length,
          agentConfigured: true,
        };
      case "project.list":
        return { projects };
      case "session.list":
        return { sessions, count: sessions.length };
      case "workspace.graph":
        return { nodes: GRAPH_NODES, edges: GRAPH_EDGES, count: GRAPH_NODES.length };
      case "task.list":
        return { tasks, summary: summarizeTasks(tasks) };
      case "escalate.list":
        return {
          escalations: escalations.filter((item) => !(params.openOnly && item.answered)),
        };
      case "triage.list":
        return { triage };
      case "mcp.list":
        return { servers };
      case "usage.get":
        return USAGE;
      case "approval.list":
        return { pending: approvals, decided: [] };
      case "agent.status":
        return { configured: true, running: false, runs: 3 };
      case "session.get":
        return sessionDetail(params.sessionId);
      case "harness.list":
        return { harnesses: demoHarnesses, errors: [] };
      case "session.harness.get":
        return {
          sessionId: params.sessionId,
          harness: demoHarness,
          source: "default",
          entryId: "",
          leaf: "",
        };
      case "session.harness.set": {
        const previous = demoHarness;
        demoHarness = params.harness || demoHarness;
        const entry = {
          id: `e${nextDemoEntry++}`,
          type: "harness_change",
          ts: new Date().toISOString(),
          harness: demoHarness,
          previous,
          reason: params.reason || "user",
        };
        transcript.push(entry);
        emitEvent("session.harness_changed", {
          sessionId: params.sessionId,
          harness: demoHarness,
          previous,
          reason: entry.reason,
          pending: false,
        });
        return {
          sessionId: params.sessionId,
          harness: demoHarness,
          previous,
          pending: false,
          entryId: entry.id,
        };
      }
      case "session.read":
        return {
          sessionId: params.sessionId,
          entries: structuredClone(transcript),
          matched: transcript.length,
          total: transcript.length,
          activeLeaf: transcript[transcript.length - 1]?.id || "e010",
        };
      case "session.use": {
        const session = sessions.find((item) => item.sessionId === params.sessionId);
        if (session) session.unread = false;
        return { sessionId: params.sessionId, path: session?.path || "", default: true };
      }
      case "session.send":
        return { ok: true, sessionId: params.sessionId, action: "send" };
      case "session.fork":
        return { ok: true, sessionId: "sess_fork_demo", data: {} };
      case "session.branch":
        return { ok: true, sessionId: params.sessionId, data: { entryId: params.entryId } };
      case "gui.session.label":
        transcript.push({
          id: `e${nextDemoEntry++}`,
          type: "label",
          ts: new Date().toISOString(),
          targetId: params.targetId,
          note: params.note || "",
        });
        return { ok: true, sessionId: params.sessionId, targetId: params.targetId };
      case "gui.context.prune":
        transcript.push({
          id: `e${nextDemoEntry++}`,
          type: "context_edit",
          ts: new Date().toISOString(),
          targetId: params.targetId,
          exclude: params.exclude !== false,
          ...(params.replacement !== undefined ? { replacement: params.replacement } : {}),
        });
        return { ok: true, sessionId: params.sessionId, targetId: params.targetId, exclude: true };
      case "session.pin": {
        const session = sessions.find((item) => item.sessionId === params.sessionId);
        if (session) session.pinned = Boolean(params.pinned);
        const node = GRAPH_NODES.find((item) => item.sessionId === params.sessionId);
        if (node) {
          node.pinned = Boolean(params.pinned);
          if (node.pinned) {
            if (params.order !== undefined) {
              node.pinOrder = Number(params.order);
            } else {
              const maximum = GRAPH_NODES.filter((item) => item.pinned).reduce(
                (max, item) => Math.max(max, Number(item.pinOrder) || 0),
                0,
              );
              node.pinOrder = maximum + 1;
            }
          } else {
            node.pinOrder = 0;
          }
        }
        return { ok: true };
      }
      case "session.generate_title": {
        const title = "Demo session title";
        for (const item of [SESSIONS, sessions]) {
          const session = item.find((entry) => entry.sessionId === params.sessionId);
          if (session) session.purpose = title;
        }
        const node = GRAPH_NODES.find((item) => item.sessionId === params.sessionId);
        if (node) node.purpose = title;
        return {
          ok: true,
          sessionId: params.sessionId,
          title,
          data: { sessionId: params.sessionId, title },
        };
      }
      case "session.summarize_context":
        return {
          ok: true,
          sessionId: params.sessionId,
          summary: "Demo context summary",
          tokensBefore: 48200,
          tokensAfter: 12400,
          usedLlm: false,
        };
      case "session.rename": {
        const title = String(params.title || "").trim();
        if (!title) {
          throw Object.assign(new Error("rename requires a title"), { code: -32602 });
        }
        for (const item of [SESSIONS, sessions]) {
          const session = item.find((entry) => entry.sessionId === params.sessionId);
          if (session) session.purpose = title;
        }
        const node = GRAPH_NODES.find((item) => item.sessionId === params.sessionId);
        if (node) node.purpose = title;
        return { ok: true, sessionId: params.sessionId, data: { title } };
      }
      case "session.move": {
        const session = sessions.find((item) => item.sessionId === params.sessionId);
        if (session) {
          if (params.projectId !== undefined) {
            session.projectId = params.projectId;
            session.parentSessionId = "";
          }
          if (params.parentSessionId !== undefined) {
            session.parentSessionId = params.parentSessionId;
            const parent = sessions.find((item) => item.sessionId === params.parentSessionId);
            if (parent) session.projectId = parent.projectId;
          }
        }
        return { ok: true, sessionId: params.sessionId, data: {} };
      }
      case "session.connect": {
        const from = params.fromSession || params.sessionId;
        const to = params.toSession;
        if (from && to) {
          GRAPH_EDGES.push({
            from: `${from}.out.${params.fromPort || "summary"}`,
            to: `${to}.in.${params.toPort || "instructions"}`,
            when: params.when || "first_publish",
          });
        }
        return { ok: true };
      }
      case "worktree.detect":
        return {
          ok: true,
          isRepository: false,
          repoRoot: "",
          baseBranch: "",
          error: "",
        };
      case "worktree.status":
        return {
          ok: true,
          sessionId: params.sessionId,
          mode: "standard",
          active: false,
          dirty: false,
          changedFiles: 0,
          changes: [],
          exists: false,
          worktree: null,
        };
      case "worktree.orphans":
        return { ok: true, orphans: [], count: 0 };
      case "worktree.prune":
        return { ok: true, pruned: 0 };
      case "worktree.attach":
      case "worktree.detach":
      case "worktree.close":
        throw new Error("worktree operations are unavailable in demo mode");
      case "session.create":
        return { ok: true, sessionId: "sess_demo_new", data: {} };
      case "session.archive":
        return { ok: true };
      case "project.pin": {
        const project = projects.find((item) => item.id === params.projectId);
        if (project) {
          project.pinned = Boolean(params.pinned);
          if (params.order !== undefined) project.pinOrder = Number(params.order);
        }
        return project || {};
      }
      case "project.update": {
        const project = projects.find((item) => item.id === params.projectId);
        if (project && params.title) project.title = params.title;
        return project || {};
      }
      case "project.create": {
        const project = {
          id: `P-${projects.length + 1}`,
          title: params.title || "New group",
          goal: "",
          status: "active",
          pinned: false,
          pinOrder: 0,
          tasks: [],
          createdAt: new Date().toISOString(),
          updatedAt: new Date().toISOString(),
        };
        projects.push(project);
        return project;
      }
      case "project.merge":
      case "project.archive":
        return { ok: true };
      case "task.create": {
        const task = {
          id: params.taskId || `T-${tasks.length + 1}`,
          projectId: params.projectId || "",
          parentId: params.parentId || null,
          title: params.title || "Untitled task",
          status: params.status || "draft",
          priority: Number(params.priority) || 0,
          dependsOn: params.dependsOn || [],
          labels: params.labels || [],
          linkedSessions: [],
          spec: params.spec || {},
          success: {},
          execution: {},
          artifacts: {},
          notes: [],
          createdAt: new Date().toISOString(),
          updatedAt: new Date().toISOString(),
        };
        tasks.push(task);
        return task;
      }
      case "task.update": {
        const task = tasks.find((item) => item.id === params.taskId);
        if (task) {
          for (const [key, value] of Object.entries(params)) {
            if (key !== "taskId") task[key] = value;
          }
          task.updatedAt = new Date().toISOString();
        }
        return task || {};
      }
      case "task.delete": {
        const index = tasks.findIndex((item) => item.id === params.taskId);
        if (index >= 0) tasks.splice(index, 1);
        return { taskId: params.taskId, deleted: index >= 0 };
      }
      case "task.import": {
        const importedIds = [];
        const errors = [];
        const lines = String(params.markdown || "").split(/\r?\n/);
        let current = null;
        for (const line of lines) {
          const match = line.match(/^##\s+(\S+)\s+(.*)$/);
          if (match) {
            current = {
              id: match[1],
              projectId: "",
              parentId: null,
              title: match[2] || match[1],
              status: "draft",
              priority: 0,
              dependsOn: [],
              labels: [],
              linkedSessions: [],
              spec: {},
              success: {},
              execution: {},
              artifacts: {},
              notes: [],
              createdAt: new Date().toISOString(),
              updatedAt: new Date().toISOString(),
            };
            const existing = tasks.findIndex((item) => item.id === current.id);
            if (existing >= 0) {
              if (params.overwrite) tasks.splice(existing, 1);
              else {
                errors.push(`duplicate id ${current.id}`);
                current = null;
                continue;
              }
            }
            tasks.push(current);
            importedIds.push(current.id);
          } else if (current && /^Depends on:/i.test(line)) {
            current.dependsOn = line
              .replace(/^Depends on:/i, "")
              .split(/[,\s]+/)
              .filter(Boolean);
          }
        }
        return { ok: errors.length === 0, importedIds, errors };
      }
      case "task.status": {
        const task = tasks.find((item) => item.id === params.taskId);
        if (task) task.status = params.status;
        return { taskId: params.taskId, status: params.status };
      }
      case "escalate.answer": {
        const escalation = escalations.find((item) => item.id === params.escalationId);
        if (escalation) {
          escalation.answered = true;
          escalation.answer = params.answer;
          escalation.rationale = params.rationale;
          escalation.status = "answered";
        }
        return escalation || {};
      }
      case "triage.resolve": {
        const index = triage.findIndex((item) => item.id === params.triageId);
        if (index >= 0) triage.splice(index, 1);
        return { triageId: params.triageId, action: params.action, ok: true };
      }
      case "approval.decide": {
        const index = approvals.findIndex((item) => item.id === params.approvalId);
        if (index >= 0) approvals.splice(index, 1);
        return { approvalId: params.approvalId, decision: params.decision };
      }
      case "mcp.enable":
      case "mcp.disable": {
        const server = servers.find((item) => item.name === params.server);
        if (server) {
          server.enabled = method === "mcp.enable";
          server.connected = server.enabled;
        }
        return { server: params.server, enabled: server?.enabled || false };
      }
      case "agent.prompt": {
        window.setTimeout(() => {
          emitEvent("agent.text_delta", {
            sessionId: params.sessionId,
            runId: "run-demo",
            text: "\n\nAcknowledged. ",
          });
          emitEvent("agent.text_delta", {
            sessionId: params.sessionId,
            runId: "run-demo",
            text: "I queued the **retry policy** review and updated `T-4`.",
          });
          emitEvent("agent.done", {
            sessionId: params.sessionId,
            runId: "run-demo",
            status: "completed",
            text: "Acknowledged. I queued the **retry policy** review and updated `T-4`.",
          });
        }, 50);
        return { runId: "run-demo", sessionId: params.sessionId, status: "started" };
      }
      case "agent.steer":
        return { ok: true, sessionId: params.sessionId, action: "steer" };
      case "agent.follow_up":
        demoFollowUpId += 1;
        return {
          ok: true,
          sessionId: params.sessionId,
          action: "follow_up",
          followUpId: demoFollowUpId,
        };
      case "agent.follow_up_cancel":
        return {
          ok: true,
          sessionId: params.sessionId,
          action: "follow_up_cancel",
          followUpId: Number(params.followUpId) || 0,
        };
      case "agent.cancel":
        return { ok: true, sessionId: params.sessionId, action: "cancel" };
      default:
        throw Object.assign(new Error(`demo: unknown method ${method}`), { code: -32601 });
    }
  };

  const listeners = new Set();
  const webview = {
    addEventListener(type, listener) {
      if (type === "message") listeners.add(listener);
    },
    removeEventListener(type, listener) {
      if (type === "message") listeners.delete(listener);
    },
    postMessage(message) {
      Promise.resolve()
        .then(() => handle(message))
        .then(
          (result) =>
            window.setTimeout(
              () => emit({ jsonrpc: "2.0", id: message.id, result }),
              15,
            ),
          (error) =>
            window.setTimeout(
              () =>
                emit({
                  jsonrpc: "2.0",
                  id: message.id,
                  error: { code: error.code || -32000, message: error.message },
                }),
              15,
            ),
        );
    },
  };

  const chromeObject = window.chrome || {};
  chromeObject.webview = webview;
  try {
    window.chrome = chromeObject;
  } catch {
    // window.chrome may be read-only; the webview property was still added.
  }

  // Exercise the streaming tail update shortly after the first paint.
  window.setTimeout(() => {
    emitEvent("agent.tool_call", {
      sessionId: "sess_gui_root",
      runId: "run-demo",
      tool: "task.list",
      arguments: { status: "running" },
    });
    emitEvent("agent.tool_result", {
      sessionId: "sess_gui_root",
      runId: "run-demo",
      tool: "task.list",
      text: "2 running tasks",
    });
    emitEvent("agent.text_delta", {
      sessionId: "sess_gui_root",
      runId: "run-demo",
      text: "Watching **2 running tasks**; the stream updates only the tail node.",
    });
    emitEvent("agent.done", {
      sessionId: "sess_gui_root",
      runId: "run-demo",
      status: "completed",
      text: "Watching **2 running tasks**; the stream updates only the tail node.",
    });
  }, 800);

  return true;
}
