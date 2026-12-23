// Pure helpers for carrying session preferences into a forked session.

export const FORK_INHERITED_PREF_KEYS = [
  "provider",
  "model",
  "harness",
  "apiKeySpec",
  "writableDir",
  "readDirs",
  "writeDirs",
  "denyDirs",
];

function normalizeFolders(value) {
  if (!Array.isArray(value)) return [];
  return [
    ...new Set(
      value
        .map((item) => String(item || "").trim())
        .filter(Boolean),
    ),
  ];
}

// Builds the sessionPrefs entry for a newly forked session.
//
// `provider`, `model`, `harness` and permission settings are copied from the
// source session. Folder/cwd follow the fork's actual filesystem:
// - a fork with its own worktree uses that worktree path;
// - a fork of a normal folder keeps the source folders;
// - a fork of a worktree session never shares the source worktree, and falls
//   back to the repository root returned by the backend (or the workspace).
function activeWorktreePath(worktree) {
  if (!worktree) return "";
  const path =
    typeof worktree === "string"
      ? worktree.trim()
      : String(worktree.worktree_path || worktree.path || worktree.worktreePath || "").trim();
  if (!path) return "";
  if (worktree.status === "closed") return "";
  if (worktree.mode && worktree.mode !== "worktree") return "";
  return path;
}

// Builds the New Child Session dialog defaults from the parent session.
//
// Provider/model/harness/writableDir and folders are inherited so the child
// starts with the same context. When the parent runs in a Git worktree, the
// child must not share that worktree path; it defaults to the workspace root
// instead so the backend can allocate its own worktree when requested.
export function inheritParentSessionDefaults(
  parentId,
  {
    sessionPrefs = {},
    sessions = [],
    graphNodes = [],
    workspace = "",
    fallback = {},
  } = {},
) {
  const id = String(parentId || "");
  const prefs = sessionPrefs && typeof sessionPrefs === "object" ? sessionPrefs : {};
  const pref =
    id && prefs[id] && typeof prefs[id] === "object" ? prefs[id] : {};
  const fb = fallback && typeof fallback === "object" ? fallback : {};
  const workspaceRoot = String(
    typeof workspace === "string" ? workspace : workspace?.workspace || "",
  ).trim();
  const session = Array.isArray(sessions)
    ? sessions.find((item) => item && item.sessionId === id)
    : null;
  const graphNode = Array.isArray(graphNodes)
    ? graphNodes.find((item) => item && item.sessionId === id)
    : null;
  const worktreePath =
    activeWorktreePath(session?.worktree) ||
    activeWorktreePath(graphNode?.worktree) ||
    activeWorktreePath(pref.worktree);
  const pick = (key) => {
    const fromPref = typeof pref[key] === "string" ? pref[key].trim() : "";
    if (fromPref) return fromPref;
    return typeof fb[key] === "string" ? fb[key].trim() : "";
  };
  const provider = pick("provider");
  const model = pick("model");
  const harness = pick("harness");
  const writableDir = pick("writableDir");

  let folders;
  if (worktreePath) {
    const root =
      workspaceRoot ||
      normalizeFolders(fb.folders)[0] ||
      String(fb.cwd || "").trim();
    folders = root ? [root] : [];
  } else {
    folders = normalizeFolders(pref.folders);
    if (folders.length === 0) {
      const cwd = String(pref.cwd || "").trim();
      if (cwd) folders = [cwd];
    }
    if (folders.length === 0) folders = normalizeFolders(fb.folders);
    if (folders.length === 0) {
      const cwd = String(fb.cwd || "").trim() || workspaceRoot;
      if (cwd) folders = [cwd];
    }
  }

  return {
    provider,
    model,
    harness,
    writableDir,
    folders,
    cwd: folders[0] || "",
    worktree: worktreePath,
  };
}

export function buildForkSessionPref({
  sourcePref = {},
  sourceIsWorktree = false,
  resultWorktree = null,
  resultCwd = "",
  workspace = "",
} = {}) {
  const source =
    sourcePref && typeof sourcePref === "object" ? sourcePref : {};
  const pref = {};
  for (const key of FORK_INHERITED_PREF_KEYS) {
    if (Object.prototype.hasOwnProperty.call(source, key)) {
      pref[key] = source[key];
    }
  }

  const worktreePath =
    typeof resultWorktree === "string"
      ? resultWorktree.trim()
      : String(resultWorktree?.worktree_path || "").trim();
  const fallback = String(resultCwd || workspace || "").trim();

  let folders;
  if (worktreePath) {
    folders = [worktreePath];
  } else if (!sourceIsWorktree) {
    folders = normalizeFolders(source.folders);
    if (folders.length === 0) {
      const cwd = String(source.cwd || "").trim();
      if (cwd) folders = [cwd];
    }
    if (folders.length === 0 && fallback) folders = [fallback];
  } else {
    folders = fallback ? [fallback] : [];
  }

  const cwd = worktreePath
    ? worktreePath
    : sourceIsWorktree
      ? folders[0] || ""
      : String(source.cwd || "").trim() || folders[0] || "";

  pref.cwd = cwd;
  pref.folders = folders;
  return pref;
}
