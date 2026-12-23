// Pure builders for the left-pane navigation tree (design 7.2.1):
// Workspace -> Project sections -> parent/child Session tree, with attention
// and unread aggregated from children onto their ancestors.

const TERMINAL_TASK_STATUSES = new Set(["done", "cancelled"]);

function toSet(value) {
  if (value instanceof Set) return value;
  if (Array.isArray(value)) return new Set(value);
  return new Set();
}

export function sessionStatusKind(session) {
  // A pending approval outranks the in-flight run that is blocked on it.
  if (session.approval) return "approval";
  if (session.attention) return "attention";
  if (session.running) return "running";
  if (session.unread) return "unread";
  const status = String(session.status || "idle");
  if (status === "archived") return "archived";
  if (status === "dormant") return "dormant";
  // "active" is the default persisted session status, not an LLM run; runs
  // are reported explicitly through agent.status / activeRuns.
  return "idle";
}

export function statusSymbolFor(kind) {
  switch (kind) {
    case "approval":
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

function compareSessions(a, b) {
  if (a.pinned !== b.pinned) return a.pinned ? -1 : 1;
  if (a.pinned && a.pinOrder !== b.pinOrder) return a.pinOrder - b.pinOrder;
  const updated = String(b.updatedAt).localeCompare(String(a.updatedAt));
  if (updated !== 0) return updated;
  return a.title.localeCompare(b.title);
}

function decorate(node, depth, collapsedSessions) {
  node.depth = depth;
  node.children.sort(compareSessions);
  let attention = Boolean(node.attention);
  let approval = Boolean(node.approval);
  let running = Boolean(node.running);
  let unread = Boolean(node.unread);
  let subtreeBackgroundCount = Number(node.backgroundCount) || 0;
  let descendantCount = 0;
  for (const child of node.children) {
    decorate(child, depth + 1, collapsedSessions);
    attention = attention || child.subtreeAttention;
    approval = approval || child.subtreeApproval;
    running = running || child.subtreeRunning;
    unread = unread || child.subtreeUnread;
    subtreeBackgroundCount += Number(child.subtreeBackgroundCount) || 0;
    descendantCount += 1 + (Number(child.descendantCount) || 0);
  }
  node.subtreeAttention = attention;
  node.subtreeApproval = approval;
  node.subtreeRunning = running;
  node.subtreeUnread = unread;
  node.subtreeBackgroundCount = subtreeBackgroundCount;
  node.descendantCount = descendantCount;
  node.collapsed = collapsedSessions.has(node.id);
  const base = sessionStatusKind({
    ...node,
    attention,
    approval,
    running,
    unread,
  });
  node.kind = base;
  node.symbol = statusSymbolFor(base);
  node.childCount = node.children.length;
  return node;
}

function projectGoalState(project, tasksById) {
  if (!project.goal) return { hasGoal: false, achieved: false };
  const linked = (project.tasks || [])
    .map((id) => tasksById.get(id))
    .filter(Boolean);
  const achieved =
    project.status === "completed" ||
    (linked.length > 0 &&
      linked.every((task) => TERMINAL_TASK_STATUSES.has(task.status)));
  return { hasGoal: true, achieved };
}

export function buildSessionTree({
  projects = [],
  sessions = [],
  graphNodes = [],
  tasks = [],
  collapsedProjects = [],
  collapsedSessions = [],
  activeSessionId = "",
  runningSessionIds = [],
  approvalSessionIds = [],
  unreadSessionIds = [],
  backgroundRunCounts = null,
} = {}) {
  const collapsedProjectSet = toSet(collapsedProjects);
  const collapsedSessionSet = toSet(collapsedSessions);
  const runningSet = toSet(runningSessionIds);
  const approvalSet = toSet(approvalSessionIds);
  const unreadSet = toSet(unreadSessionIds);
  const backgroundCounts = new Map();
  const addBackgroundCount = (sessionId, count) => {
    const id = String(sessionId || "");
    const amount = Number(count) || 0;
    if (!id || amount <= 0) return;
    backgroundCounts.set(id, (backgroundCounts.get(id) || 0) + amount);
  };
  if (backgroundRunCounts instanceof Map) {
    for (const [sessionId, count] of backgroundRunCounts.entries()) {
      if (Number(count) > 1) addBackgroundCount(sessionId, count);
      else if (Number(count) === 1) addBackgroundCount(sessionId, 1);
      else if (count && typeof count === "object") {
        addBackgroundCount(sessionId, count.count ?? 1);
      }
    }
  } else if (Array.isArray(backgroundRunCounts)) {
    for (const item of backgroundRunCounts) {
      if (typeof item === "string") {
        addBackgroundCount(item, 1);
      } else if (item && typeof item === "object") {
        addBackgroundCount(item.sessionId, item.count ?? 1);
      }
    }
  } else if (backgroundRunCounts && typeof backgroundRunCounts === "object") {
    for (const [sessionId, count] of Object.entries(backgroundRunCounts)) {
      addBackgroundCount(sessionId, count);
    }
  }
  const tasksById = new Map(tasks.map((task) => [task.id, task]));
  const graphById = new Map(graphNodes.map((node) => [node.sessionId, node]));

  const merged = sessions.map((item) => {
    const node = graphById.get(item.sessionId) || {};
    const outputVersion = Number(node.outputVersion) || 0;
    const lastSeen = Number(node.lastSeenOutputVersion) || 0;
    return {
      id: item.sessionId,
      parentId: item.parentSessionId || node.parentSessionId || "",
      projectId: node.projectId || item.projectId || "",
      title: item.purpose || node.purpose || item.sessionId,
      purpose: item.purpose || node.purpose || "",
      status: node.status || item.status || "idle",
      pinned: Boolean(node.pinned),
      pinOrder: Number(node.pinOrder) || 0,
      attention: Boolean(item.attention ?? node.attention),
      approval: approvalSet.has(item.sessionId),
      running: runningSet.has(item.sessionId),
      backgroundCount: backgroundCounts.get(String(item.sessionId || "")) || 0,
      unread:
        item.sessionId !== activeSessionId &&
        (Boolean(item.unread ?? outputVersion > lastSeen) ||
          unreadSet.has(item.sessionId)),
      updatedAt: node.updatedAt || "",
      taskIds: item.taskIds || [],
      path: item.path || node.path || "",
      children: [],
    };
  });

  const byId = new Map(merged.map((session) => [session.id, session]));
  const rootsByProject = new Map();
  for (const session of merged) {
    const parent = session.parentId ? byId.get(session.parentId) : null;
    if (parent && parent.projectId === session.projectId) {
      parent.children.push(session);
    } else {
      if (!rootsByProject.has(session.projectId)) {
        rootsByProject.set(session.projectId, []);
      }
      rootsByProject.get(session.projectId).push(session);
    }
  }

  const projectById = new Map(projects.map((project) => [project.id, project]));
  const groups = [];
  const seen = new Set();

  const pushGroup = (project, sessionsForGroup) => {
    const roots = sessionsForGroup.sort(compareSessions);
    let attention = 0;
    let unread = 0;
    let count = 0;
    const walk = (node) => {
      count += 1;
      // Counts report real sessions in each state; the aggregated subtree
      // flags are only used for the status dot shown on ancestors.
      if (node.attention || node.approval) attention += 1;
      if (node.unread) unread += 1;
      node.children.forEach(walk);
    };
    roots.forEach((root) => {
      decorate(root, 0, collapsedSessionSet);
      walk(root);
    });
    const goal = project
      ? projectGoalState(project, tasksById)
      : { hasGoal: false, achieved: false };
    groups.push({
      id: project ? project.id : "",
      title: project ? project.title : "Unclassified",
      unclassified: !project,
      pinned: project ? Boolean(project.pinned) : false,
      pinOrder: project ? Number(project.pinOrder) || 0 : 0,
      status: project ? project.status || "active" : "active",
      goal: project ? project.goal || "" : "",
      hasGoal: goal.hasGoal,
      goalAchieved: goal.achieved,
      collapsed: collapsedProjectSet.has(project ? project.id : ""),
      sessions: roots,
      sessionCount: count,
      attentionCount: attention,
      unreadCount: unread,
      updatedAt: project ? project.updatedAt || "" : "",
    });
  };

  const orderedProjects = [...projects].sort((a, b) => {
    if (Boolean(a.pinned) !== Boolean(b.pinned)) return a.pinned ? -1 : 1;
    if (a.pinned && a.pinOrder !== b.pinOrder) return a.pinOrder - b.pinOrder;
    return String(b.updatedAt).localeCompare(String(a.updatedAt));
  });

  for (const project of orderedProjects) {
    seen.add(project.id);
    pushGroup(project, rootsByProject.get(project.id) || []);
  }
  for (const [projectId, roots] of rootsByProject) {
    if (projectId === "" || seen.has(projectId) || roots.length === 0) continue;
    // Defensive: a session references a project the store no longer knows.
    pushGroup(
      { id: projectId, title: projectId, status: "active", pinned: false, pinOrder: 0 },
      roots,
    );
  }
  if ((rootsByProject.get("") || []).length > 0) {
    pushGroup(null, rootsByProject.get(""));
  }

  const totals = groups.reduce(
    (accumulator, group) => {
      accumulator.sessions += group.sessionCount;
      accumulator.attention += group.attentionCount;
      accumulator.unread += group.unreadCount;
      return accumulator;
    },
    { sessions: 0, attention: 0, unread: 0 },
  );

  return { groups, totals, byId };
}

// Flat, depth-first list of the visible rows, used for keyboard navigation.
export function flattenVisibleSessionTree(groups) {
  const rows = [];
  for (const group of groups) {
    rows.push({ type: "project", group });
    if (group.collapsed) continue;
    const walk = (node) => {
      rows.push({ type: "session", session: node, group });
      if (!node.collapsed) node.children.forEach(walk);
    };
    group.sessions.forEach(walk);
  }
  return rows;
}

// Returns true when moving `sourceId` under `targetParentId` is structurally
// valid (not self and does not create a cycle).
export function canReparentSessionInTree(byId, sourceId, targetParentId) {
  const src = String(sourceId || "");
  const dst = String(targetParentId || "");
  if (!src || !dst || src === dst) return false;
  if (!byId) return true;
  const get = (id) => (byId instanceof Map ? byId.get(id) : byId[id]);
  const visited = new Set();
  let current = dst;
  while (current && !visited.has(current)) {
    visited.add(current);
    const entry = get(current);
    const parentId = String(entry?.parentId ?? entry?.parentSessionId ?? "");
    if (!parentId) return true;
    if (parentId === src) return false;
    current = parentId;
  }
  return true;
}
