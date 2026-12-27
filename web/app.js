// Kantoku GUI entry point: wires the JSON-RPC bridge to the three-pane shell
// (design 7.2).  Vanilla ES modules, no framework and no network access.

import { RpcClient, RPC_ERROR_CODES } from "./js/bridge.js";
import { h, copyText, showToast } from "./js/dom.js";
import {
  basename,
  cacheRate,
  codePointLength,
  contextUsed,
  formatClock,
  formatCost,
  formatFileSize,
  formatTimestamp,
  formatTokens,
  percent,
  relativeTime,
  sliceCodePoints,
  truncate,
} from "./js/format.js";
import { buildSessionTree, flattenVisibleSessionTree } from "./js/session-tree.js";
import {
  buildSessionLineage,
  collectDescendants,
  pickNextActiveSessionAfterArchive,
} from "./js/session-lineage.js";
import {
  buildForkSessionPref,
  inheritParentSessionDefaults,
} from "./js/session-prefs.js";
import { buildTaskForest } from "./js/task-tree.js";
import { TASK_ACTIONS, planBulkAction, taskActionPlan, toggleTaskPlan } from "./js/task-actions.js";
import { ChatView } from "./js/chat.js";
import {
  cancelAllFollowUps,
  cancelFollowUp,
  dismissFollowUp,
  enqueueFollowUp,
  getFollowUpQueue,
  markFollowUpSent,
  syncFollowUpQueueFromStatus,
} from "./js/followup-queue.js";
import { SessionsView } from "./js/sessions.js";
import { TasksView } from "./js/tasks.js";
import { ResourcesView } from "./js/resources.js";
import { BackgroundBarView } from "./js/background-bar.js";
import {
  buildBranchBarModel,
  formatBranchList,
  shortBranchId,
} from "./js/branch-ui.js";
import { GraphView, buildConnectParams } from "./js/graph-view.js";
import {
  createPtyPanel,
  loadPtyShell,
  loadPtyShellCommand,
  savePtyShell,
  savePtyShellCommand,
} from "./js/pty.js";
import { createFilesPanel } from "./js/files.js";
import { createViewerPanel } from "./js/viewer.js";
import { createPaneController } from "./js/splitters.js";
import { openMenu } from "./js/menu.js";
import { confirmDialog, formModal, openModal } from "./js/modal.js";
import { ShortcutRegistry } from "./js/shortcuts.js";
import { reorderIds } from "./js/order.js";
import { installDemoBridge } from "./js/demo.js";
import { t, getLocale, setLocale, applyTranslations, hasSavedLocale } from "./js/i18n.js";
import { renderMarkdown } from "./js/markdown.js";
import {
  cycleHarnessId,
  harnessColor,
  harnessLabel,
  harnessOptions,
  migrateSessionPrefs,
} from "./js/harness.js";
import {
  capabilityBadges,
  filterProviders,
  freeLimitsSummary,
  groupProviderEntries,
  probeChecks,
  providerEndpointType,
  providerFreeLevel,
  providerIsFullyFree,
  providerKeyStatus,
  providerModelIds,
  providerUnusableReason,
  visibleProviderEntries,
} from "./js/catalog.js";

const DEFAULT_CONTEXT_WINDOW_TOKENS = 200000;
const CONTEXT_WINDOW_MIN_TOKENS = 1024;
const CONTEXT_WINDOW_MAX_TOKENS = 10000000;
const CONTEXT_WINDOW_STORAGE_KEY = "kantoku.context.windowTokens.v1";
const WORKSPACE_STORAGE_KEY = "kantoku.workspaces.v1";
const COLLAPSE_STORAGE_KEY = "kantoku.collapse.v1";
const THEME_STORAGE_KEY = "kantoku.theme.v1";
const POLL_INTERVAL_MS = 30000;
const CHAT_FONT_SIZE_KEY = "kantoku.chat.fontSize.v1";
const CHAT_LINE_HEIGHT_KEY = "kantoku.chat.lineHeight.v1";
const CHAT_USER_INDENT_KEY = "kantoku.chat.userIndent.v1";
const CHAT_SUPERVISOR_INDENT_KEY = "kantoku.chat.supervisorIndent.v1";
const CHAT_TOOL_INDENT_KEY = "kantoku.chat.toolIndent.v1";
const CHAT_HIDE_REPEATED_HEADERS_KEY = "kantoku.chat.hideRepeatedHeaders.v1";
const CHAT_TRANSLATION_LANGUAGE_KEY = "kantoku.chat.translationLanguage.v1";
const CHAT_APPROVAL_DISPLAY_KEY = "kantoku.chat.approvalDisplay.v1";
const DEFAULT_CHAT_FONT_SIZE = 13;
const DEFAULT_CHAT_LINE_HEIGHT = 1.3;
const DEFAULT_CHAT_USER_INDENT = 0;
const DEFAULT_CHAT_SUPERVISOR_INDENT = 10;
const DEFAULT_CHAT_TOOL_INDENT = 10;
const DEFAULT_CHAT_HIDE_REPEATED_HEADERS = true;
const DEFAULT_CHAT_TRANSLATION_LANGUAGE = "ja";
const DEFAULT_CHAT_APPROVAL_DISPLAY = "inline";
const TRANSLATION_LANGUAGE_OPTIONS = [
  { value: "ja", label: "日本語" },
  { value: "en", label: "English" },
  { value: "es", label: "Español" },
  { value: "zh", label: "中文" },
  { value: "ko", label: "한국어" },
  { value: "fr", label: "Français" },
  { value: "de", label: "Deutsch" },
];
const MAX_TURNS_KEY = "kantoku.agent.maxTurns.v1";

const $ = (id) => document.getElementById(id);

function clampNumber(value, min, max, fallback) {
  const number = Number(value);
  if (!Number.isFinite(number)) return fallback;
  return Math.min(max, Math.max(min, number));
}

function loadChatDisplaySettings() {
  let fontSize = DEFAULT_CHAT_FONT_SIZE;
  let lineHeight = DEFAULT_CHAT_LINE_HEIGHT;
  let userIndent = DEFAULT_CHAT_USER_INDENT;
  let supervisorIndent = DEFAULT_CHAT_SUPERVISOR_INDENT;
  let toolIndent = DEFAULT_CHAT_TOOL_INDENT;
  let hideRepeatedHeaders = DEFAULT_CHAT_HIDE_REPEATED_HEADERS;
  let translationLanguage = DEFAULT_CHAT_TRANSLATION_LANGUAGE;
  let approvalDisplay = DEFAULT_CHAT_APPROVAL_DISPLAY;
  const loadIndent = (key, fallback) => {
    const raw = localStorage.getItem(key);
    if (raw === null || raw.trim() === "") return fallback;
    const value = Number(raw);
    return Number.isFinite(value)
      ? clampNumber(value, 0, 100, fallback)
      : fallback;
  };
  try {
    const storedSize = Number(localStorage.getItem(CHAT_FONT_SIZE_KEY));
    if (Number.isFinite(storedSize) && storedSize > 0) {
      fontSize = clampNumber(storedSize, 10, 24, DEFAULT_CHAT_FONT_SIZE);
    }
    const storedLine = Number(localStorage.getItem(CHAT_LINE_HEIGHT_KEY));
    if (Number.isFinite(storedLine) && storedLine > 0) {
      lineHeight = clampNumber(storedLine, 1, 2.5, DEFAULT_CHAT_LINE_HEIGHT);
    }
    userIndent = loadIndent(CHAT_USER_INDENT_KEY, DEFAULT_CHAT_USER_INDENT);
    supervisorIndent = loadIndent(
      CHAT_SUPERVISOR_INDENT_KEY,
      DEFAULT_CHAT_SUPERVISOR_INDENT,
    );
    toolIndent = loadIndent(CHAT_TOOL_INDENT_KEY, DEFAULT_CHAT_TOOL_INDENT);
    const storedHideRepeated = localStorage.getItem(CHAT_HIDE_REPEATED_HEADERS_KEY);
    if (storedHideRepeated === "false" || storedHideRepeated === "0") {
      hideRepeatedHeaders = false;
    } else if (storedHideRepeated === "true" || storedHideRepeated === "1") {
      hideRepeatedHeaders = true;
    }
    const storedTranslationLanguage = localStorage.getItem(
      CHAT_TRANSLATION_LANGUAGE_KEY,
    );
    if (
      TRANSLATION_LANGUAGE_OPTIONS.some(
        (option) => option.value === storedTranslationLanguage,
      )
    ) {
      translationLanguage = storedTranslationLanguage;
    }
    const storedApprovalDisplay = localStorage.getItem(
      CHAT_APPROVAL_DISPLAY_KEY,
    );
    if (storedApprovalDisplay === "dialog" || storedApprovalDisplay === "inline") {
      approvalDisplay = storedApprovalDisplay;
    }
  } catch {
    // Storage unavailable; keep defaults.
  }
  return {
    fontSize,
    lineHeight,
    userIndent,
    supervisorIndent,
    toolIndent,
    hideRepeatedHeaders,
    translationLanguage,
    approvalDisplay,
  };
}

function applyChatDisplaySettings(settings) {
  const root = document.documentElement;
  root.style.setProperty("--chat-font-size", `${settings.fontSize}px`);
  root.style.setProperty("--chat-line-height", String(settings.lineHeight));
  root.style.setProperty("--chat-user-indent", `${settings.userIndent}px`);
  root.style.setProperty(
    "--chat-supervisor-indent",
    `${settings.supervisorIndent}px`,
  );
  root.style.setProperty("--chat-tool-indent", `${settings.toolIndent}px`);
}

function saveChatDisplaySettings(settings) {
  try {
    localStorage.setItem(CHAT_FONT_SIZE_KEY, String(settings.fontSize));
    localStorage.setItem(CHAT_LINE_HEIGHT_KEY, String(settings.lineHeight));
    localStorage.setItem(CHAT_USER_INDENT_KEY, String(settings.userIndent));
    localStorage.setItem(
      CHAT_SUPERVISOR_INDENT_KEY,
      String(settings.supervisorIndent),
    );
    localStorage.setItem(CHAT_TOOL_INDENT_KEY, String(settings.toolIndent));
    localStorage.setItem(
      CHAT_HIDE_REPEATED_HEADERS_KEY,
      settings.hideRepeatedHeaders ? "true" : "false",
    );
    localStorage.setItem(
      CHAT_TRANSLATION_LANGUAGE_KEY,
      String(settings.translationLanguage || DEFAULT_CHAT_TRANSLATION_LANGUAGE),
    );
    localStorage.setItem(
      CHAT_APPROVAL_DISPLAY_KEY,
      String(settings.approvalDisplay || DEFAULT_CHAT_APPROVAL_DISPLAY),
    );
  } catch {
    // Storage unavailable; the setting still applies for this session.
  }
}

applyChatDisplaySettings(loadChatDisplaySettings());

function loadMaxTurns() {
  try {
    const value = Math.floor(Number(localStorage.getItem(MAX_TURNS_KEY)));
    return Number.isFinite(value) && value > 0 ? value : 0;
  } catch {
    return 0;
  }
}

function saveMaxTurns(value) {
  try {
    localStorage.setItem(MAX_TURNS_KEY, String(Math.max(0, value)));
  } catch {
    // Storage unavailable; the value still applies for this session.
  }
}

// Development preview: `?demo=1` installs an in-memory transport only when the
// real WebView2 bridge is absent.
installDemoBridge();

const rpc = new RpcClient();

const state = {
  connection: "pending",
  workspace: null,
  projects: [],
  sessions: [],
  graphNodes: [],
  graphEdges: [],
  tasks: [],
  taskSummary: null,
  escalations: [],
  approvals: [],
  triage: [],
  mcp: { available: false, servers: [], error: "" },
  usage: null,
  serverInfo: null,
  agentStatus: null,
  activeSessionId: "",
  activeSession: null,
  activeBranchInfo: null,
  activeContextTokens: null,
  activeSessionLastTs: "",
  activeWorktreeStatus: null,
  harnesses: [],
  harnessErrors: [],
  activeHarness: null,
  providerEntries: [],
  collapsedProjects: new Set(),
  collapsedSessions: new Set(),
  leftTree: null,
  taskForest: null,
};

let jumpCursor = 0;
let filePreviewToken = 0;
// Agent runs are tracked per session so independent sessions can be prompted
// and streamed at the same time.
const sendingSessions = new Set();
const foregroundRunTokens = new Map();
const backgroundingSessions = new Set();
const backgroundedRunIds = new Set();
const backgroundPreviewOpenIds = new Set();
const cancellingBackgroundIds = new Set();
const cancellingSessionIds = new Set();
let backgroundBarView = null;
let lineagePopoverOpen = false;
const pendingTransforms = new Map();
const earlyTransformResults = new Map();
const sessionProgressBySession = new Map();
let resourcesRenderTimer = 0;
let resourcesRenderLastAt = 0;
const interruptPendingSessions = new Set();
const interruptRequestedSessions = new Set();
// Queued follow-up messages per session. Entries marked "cancelled" stay in
// the list until the user dismisses them, so interrupting/cancelling never
// silently discards the queue contents.
const followUpQueues = new Map();
let queueing = false;
let proofreadingComposer = false;
let autoCreatingSession = false;
let lastRunningSessionKey = "";
let docsFiles = [];
let docsLoaded = false;
let docsActiveContent = "";
let selectionToken = 0;
let leftTabs = null;
let rightTabs = null;
let panes = null;
const shortcuts = new ShortcutRegistry();
const seenApprovalIds = new Set();
// Sessions whose background run/reply finished while they were not open.
// Cleared when the user opens the session, like Claude Code's unread dot.
const completionNoticeSessions = new Set();
let autoOpenNextApproval = false;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

function debounce(fn, wait = 150) {
  let timer = 0;
  return (...args) => {
    window.clearTimeout(timer);
    timer = window.setTimeout(() => fn(...args), wait);
  };
}

async function call(method, params = {}, options = {}) {
  return rpc.request(method, params, options);
}

async function attempt(method, params = {}, options = {}) {
  try {
    return { ok: true, value: await call(method, params, options) };
  } catch (error) {
    return { ok: false, error };
  }
}

function describeError(error) {
  if (!error) return "Unknown error";
  return error.message || String(error);
}

function loadCollapsed() {
  try {
    const stored = JSON.parse(localStorage.getItem(COLLAPSE_STORAGE_KEY) || "null");
    if (stored && typeof stored === "object") {
      state.collapsedProjects = new Set(stored.projects || []);
      state.collapsedSessions = new Set(stored.sessions || []);
    }
  } catch {
    // Ignore corrupt storage.
  }
}

function saveCollapsed() {
  try {
    localStorage.setItem(
      COLLAPSE_STORAGE_KEY,
      JSON.stringify({
        projects: [...state.collapsedProjects],
        sessions: [...state.collapsedSessions],
      }),
    );
  } catch {
    // Storage unavailable; collapse state stays in memory.
  }
}

// ---------------------------------------------------------------------------
// Workspace registry (recent + pinned Workspaces, kept in the WebView profile)
// ---------------------------------------------------------------------------

function loadWorkspaceRegistry() {
  try {
    const stored = JSON.parse(localStorage.getItem(WORKSPACE_STORAGE_KEY) || "null");
    if (stored && Array.isArray(stored.entries)) return stored;
  } catch {
    // Ignore corrupt storage.
  }
  return { entries: [] };
}

function saveWorkspaceRegistry(registry) {
  try {
    localStorage.setItem(WORKSPACE_STORAGE_KEY, JSON.stringify(registry));
  } catch {
    // Storage unavailable.
  }
}

const LAST_SESSION_STORAGE_KEY = "kantoku.lastActiveSession.v1";
const SESSION_UI_STORAGE_KEY = "kantoku.sessionUiState.v1";

function workspaceStorageKey() {
  return state.workspace?.workspace || "default";
}

function loadLastActiveSessionMap() {
  try {
    const map = JSON.parse(localStorage.getItem(LAST_SESSION_STORAGE_KEY) || "null");
    return map && typeof map === "object" ? map : {};
  } catch {
    return {};
  }
}

function loadLastActiveSession() {
  return loadLastActiveSessionMap()[workspaceStorageKey()] || "";
}

function loadSessionUiMap() {
  const base =
    state.diskGuiState?.sessions && typeof state.diskGuiState.sessions === "object"
      ? state.diskGuiState.sessions
      : {};
  try {
    const map = JSON.parse(localStorage.getItem(SESSION_UI_STORAGE_KEY) || "null");
    return map && typeof map === "object" ? { ...base, ...map } : { ...base };
  } catch {
    return { ...base };
  }
}

const INPUT_HISTORY_STORAGE_KEY = "kantoku.inputHistory.v1";
const SESSION_INPUT_HISTORY_STORAGE_KEY = "kantoku.sessionInputHistory.v1";
const AUTO_CONTEXT_STORAGE_KEY = "kantoku.autoContext.v1";
const GLOBAL_PERMISSIONS_STORAGE_KEY = "kantoku.globalPermissions.v1";
const PROJECT_SETTINGS_STORAGE_KEY = "kantoku.projectSettings.v1";

function loadGlobalPermissions() {
  const disk =
    state.diskGuiState?.globalPermissions && typeof state.diskGuiState.globalPermissions === "object"
      ? state.diskGuiState.globalPermissions
      : {};
  try {
    const stored = JSON.parse(localStorage.getItem(GLOBAL_PERMISSIONS_STORAGE_KEY) || "null");
    if (stored && typeof stored === "object") {
      return {
        readDirs: Array.isArray(stored.readDirs) ? stored.readDirs : (disk.readDirs || []),
        writeDirs: Array.isArray(stored.writeDirs) ? stored.writeDirs : (disk.writeDirs || []),
        denyDirs: Array.isArray(stored.denyDirs) ? stored.denyDirs : (disk.denyDirs || []),
      };
    }
  } catch {
    // Ignore.
  }
  return {
    readDirs: Array.isArray(disk.readDirs) ? disk.readDirs : [],
    writeDirs: Array.isArray(disk.writeDirs) ? disk.writeDirs : [],
    denyDirs: Array.isArray(disk.denyDirs) ? disk.denyDirs : [],
  };
}

function saveGlobalPermissions(next) {
  const clean = {
    readDirs: [...new Set((next?.readDirs || []).filter(Boolean))],
    writeDirs: [...new Set((next?.writeDirs || []).filter(Boolean))],
    denyDirs: [...new Set((next?.denyDirs || []).filter(Boolean))],
  };
  if (state.diskGuiState) state.diskGuiState.globalPermissions = clean;
  try {
    localStorage.setItem(GLOBAL_PERMISSIONS_STORAGE_KEY, JSON.stringify(clean));
  } catch {
    // Ignore.
  }
  persistGuiStateToDisk();
}

function loadProjectSettingsMap() {
  const disk =
    state.diskGuiState?.projectSettings && typeof state.diskGuiState.projectSettings === "object"
      ? state.diskGuiState.projectSettings
      : {};
  try {
    const stored = JSON.parse(localStorage.getItem(PROJECT_SETTINGS_STORAGE_KEY) || "null");
    return stored && typeof stored === "object" ? { ...disk, ...stored } : { ...disk };
  } catch {
    return { ...disk };
  }
}

function loadProjectSettings(projectId) {
  if (!projectId) return { readDirs: [], writeDirs: [], denyDirs: [] };
  const entry = loadProjectSettingsMap()[projectId] || {};
  return {
    readDirs: Array.isArray(entry.readDirs) ? entry.readDirs : [],
    writeDirs: Array.isArray(entry.writeDirs) ? entry.writeDirs : [],
    denyDirs: Array.isArray(entry.denyDirs) ? entry.denyDirs : [],
  };
}

function saveProjectSettings(projectId, next) {
  if (!projectId) return;
  const map = loadProjectSettingsMap();
  map[projectId] = {
    readDirs: [...new Set((next?.readDirs || []).filter(Boolean))],
    writeDirs: [...new Set((next?.writeDirs || []).filter(Boolean))],
    denyDirs: [...new Set((next?.denyDirs || []).filter(Boolean))],
  };
  if (state.diskGuiState) state.diskGuiState.projectSettings = map;
  try {
    localStorage.setItem(PROJECT_SETTINGS_STORAGE_KEY, JSON.stringify(map));
  } catch {
    // Ignore.
  }
  persistGuiStateToDisk();
}

const DEFAULT_AUTO_CONTEXT = {
  includeWorkspaceFolders: true,
  includeMode: false,
  includeAttachments: true,
  includeSessionInfo: false,
  includeTimestamp: false,
  includeClaudeMd: true,
  customText: "",
};

function loadAutoContext() {
  const diskObj =
    state.diskGuiState?.autoContext && typeof state.diskGuiState.autoContext === "object"
      ? state.diskGuiState.autoContext
      : {};
  try {
    const stored = JSON.parse(localStorage.getItem(AUTO_CONTEXT_STORAGE_KEY) || "null");
    if (stored && typeof stored === "object") {
      return { ...DEFAULT_AUTO_CONTEXT, ...diskObj, ...stored };
    }
  } catch {
    // Ignore corrupt storage.
  }
  return { ...DEFAULT_AUTO_CONTEXT, ...diskObj };
}

function saveAutoContext(next) {
  const clean = {
    includeWorkspaceFolders: Boolean(next?.includeWorkspaceFolders),
    includeMode: Boolean(next?.includeMode),
    includeAttachments: Boolean(next?.includeAttachments),
    includeSessionInfo: Boolean(next?.includeSessionInfo),
    includeTimestamp: Boolean(next?.includeTimestamp),
    includeClaudeMd: Boolean(next?.includeClaudeMd),
    customText: String(next?.customText || ""),
  };
  if (state.diskGuiState) state.diskGuiState.autoContext = clean;
  try {
    localStorage.setItem(AUTO_CONTEXT_STORAGE_KEY, JSON.stringify(clean));
  } catch {
    // Storage unavailable.
  }
  persistGuiStateToDisk();
}

function loadInputHistory() {
  const diskList = Array.isArray(state.diskGuiState?.inputHistory)
    ? state.diskGuiState.inputHistory
    : [];
  try {
    const stored = JSON.parse(localStorage.getItem(INPUT_HISTORY_STORAGE_KEY) || "null");
    if (Array.isArray(stored) && stored.length > 0) return stored;
  } catch {
    // Ignore corrupt storage.
  }
  return diskList;
}

function cleanHistoryList(list) {
  return [...new Set((Array.isArray(list) ? list : [])
    .map((s) => String(s || "").trim())
    .filter(Boolean))].slice(0, 50);
}

function mergeHistoryLists(...lists) {
  return cleanHistoryList(lists.flatMap((list) => (Array.isArray(list) ? list : [])));
}

function saveInputHistory(list) {
  const clean = cleanHistoryList(list);
  if (state.diskGuiState) state.diskGuiState.inputHistory = clean;
  try {
    localStorage.setItem(INPUT_HISTORY_STORAGE_KEY, JSON.stringify(clean));
  } catch {
    // Storage unavailable.
  }
  persistGuiStateToDisk();
}

function loadSessionInputHistoryMap() {
  const diskMap =
    state.diskGuiState?.sessionInputHistory &&
    typeof state.diskGuiState.sessionInputHistory === "object" &&
    !Array.isArray(state.diskGuiState.sessionInputHistory)
      ? state.diskGuiState.sessionInputHistory
      : {};
  try {
    const stored = JSON.parse(localStorage.getItem(SESSION_INPUT_HISTORY_STORAGE_KEY) || "null");
    if (stored && typeof stored === "object" && !Array.isArray(stored)) {
      return { ...diskMap, ...stored };
    }
  } catch {
    // Ignore corrupt storage.
  }
  return { ...diskMap };
}

function loadSessionInputHistory(sessionId = state.activeSessionId) {
  if (!sessionId) return [];
  const map = loadSessionInputHistoryMap();
  return cleanHistoryList(map[sessionId]);
}

function saveSessionInputHistory(sessionId, list) {
  if (!sessionId) return;
  const map = loadSessionInputHistoryMap();
  const clean = cleanHistoryList(list);
  if (clean.length > 0) {
    map[sessionId] = clean;
  } else {
    delete map[sessionId];
  }
  if (state.diskGuiState) state.diskGuiState.sessionInputHistory = map;
  try {
    localStorage.setItem(SESSION_INPUT_HISTORY_STORAGE_KEY, JSON.stringify(map));
  } catch {
    // Storage unavailable.
  }
  persistGuiStateToDisk();
}

function recordGlobalInputHistory(text) {
  const value = String(text || "").trim();
  if (!value) return;
  const current = loadInputHistory().filter((item) => item !== value);
  current.unshift(value);
  saveInputHistory(current);
}

function recordSessionInputHistory(sessionId, text) {
  const value = String(text || "").trim();
  if (!sessionId || !value) return;
  const current = loadSessionInputHistory(sessionId).filter((item) => item !== value);
  current.unshift(value);
  saveSessionInputHistory(sessionId, current);
}

function recordInputHistory(text, sessionId = state.activeSessionId) {
  recordGlobalInputHistory(text);
  recordSessionInputHistory(sessionId, text);
}

const LIVE_MODELS_STORAGE_KEY = "kantoku.liveModels.v1";

function loadLiveModelsCache() {
  if (state.liveModelsByProvider) return state.liveModelsByProvider;
  try {
    const raw = JSON.parse(localStorage.getItem(LIVE_MODELS_STORAGE_KEY) || "null");
    if (raw && typeof raw === "object" && !Array.isArray(raw)) {
      state.liveModelsByProvider = raw;
      return state.liveModelsByProvider;
    }
  } catch {
    // Ignore corrupt storage.
  }
  state.liveModelsByProvider = {};
  return state.liveModelsByProvider;
}

function getLiveModelsForProvider(providerId) {
  if (!providerId) return [];
  const cache = loadLiveModelsCache();
  const list = cache[providerId];
  return Array.isArray(list) ? list : [];
}

function saveLiveModelsCache(providerId, models) {
  if (!providerId || !Array.isArray(models)) return;
  const clean = [...new Set(models.map((m) => String(m || "").trim()).filter(Boolean))];
  const cache = loadLiveModelsCache();
  cache[providerId] = clean;
  try {
    localStorage.setItem(LIVE_MODELS_STORAGE_KEY, JSON.stringify(cache));
  } catch {
    // Ignore storage failures.
  }
}

const persistGuiStateToDisk = debounce(() => {
  if (!rpc.available) return;
  attempt("gui.state.save", {
    lastActiveSessions: loadLastActiveSessionMap(),
    sessions: loadSessionUiMap(),
    inputHistory: loadInputHistory(),
    sessionInputHistory: loadSessionInputHistoryMap(),
    autoContext: loadAutoContext(),
    globalPermissions: loadGlobalPermissions(),
    projectSettings: loadProjectSettingsMap(),
  }).catch(() => {});
}, 150);

async function loadGuiStateFromDisk() {
  if (!rpc.available) return;
  const res = await attempt("gui.state.get");
  if (!res.ok || !res.value?.state) return;
  const disk = res.value.state;
  try {
    if (disk.lastActiveSessions && typeof disk.lastActiveSessions === "object") {
      const mergedLast = {
        ...disk.lastActiveSessions,
        ...loadLastActiveSessionMap(),
      };
      localStorage.setItem(LAST_SESSION_STORAGE_KEY, JSON.stringify(mergedLast));
    }
    if (disk.sessions && typeof disk.sessions === "object") {
      const mergedUi = {
        ...disk.sessions,
        ...loadSessionUiMap(),
      };
      localStorage.setItem(SESSION_UI_STORAGE_KEY, JSON.stringify(mergedUi));
    }
    if (Array.isArray(disk.inputHistory) && disk.inputHistory.length > 0) {
      const mergedHistory = mergeHistoryLists(loadInputHistory(), disk.inputHistory);
      localStorage.setItem(INPUT_HISTORY_STORAGE_KEY, JSON.stringify(mergedHistory));
    }
    if (disk.sessionInputHistory && typeof disk.sessionInputHistory === "object" &&
        !Array.isArray(disk.sessionInputHistory)) {
      const localMap = loadSessionInputHistoryMap();
      const mergedMap = {};
      for (const [sessionId, list] of Object.entries(disk.sessionInputHistory)) {
        mergedMap[sessionId] = cleanHistoryList(list);
      }
      for (const [sessionId, list] of Object.entries(localMap)) {
        mergedMap[sessionId] = mergeHistoryLists(list, mergedMap[sessionId]);
      }
      localStorage.setItem(SESSION_INPUT_HISTORY_STORAGE_KEY, JSON.stringify(mergedMap));
    }
    if (disk.autoContext && typeof disk.autoContext === "object" && Object.keys(disk.autoContext).length > 0) {
      const mergedAuto = { ...DEFAULT_AUTO_CONTEXT, ...disk.autoContext };
      localStorage.setItem(AUTO_CONTEXT_STORAGE_KEY, JSON.stringify(mergedAuto));
    }
    if (disk.globalPermissions && typeof disk.globalPermissions === "object") {
      localStorage.setItem(GLOBAL_PERMISSIONS_STORAGE_KEY, JSON.stringify(disk.globalPermissions));
    }
    if (disk.projectSettings && typeof disk.projectSettings === "object") {
      localStorage.setItem(PROJECT_SETTINGS_STORAGE_KEY, JSON.stringify(disk.projectSettings));
    }
  } catch {
    // Ignore localStorage failures; disk state still guides startup if needed.
  }
  state.diskGuiState = disk;
}

function saveLastActiveSession(sessionId) {
  if (!sessionId) return;
  try {
    const next = loadLastActiveSessionMap();
    next[workspaceStorageKey()] = sessionId;
    localStorage.setItem(LAST_SESSION_STORAGE_KEY, JSON.stringify(next));
  } catch {
    // Storage unavailable.
  }
  persistGuiStateToDisk();
}

function saveCurrentSessionUiState(sessionId = state.activeSessionId) {
  if (!sessionId) return;
  try {
    const map = loadSessionUiMap();
    const input = $("composer-input");
    const timeline = chat?.timeline;
    const maxScroll = timeline ? Math.max(0, timeline.scrollHeight - timeline.clientHeight) : 0;
    const scrollTop = timeline ? timeline.scrollTop : 0;
    const atBottom = timeline ? maxScroll - scrollTop < 24 : true;
    map[sessionId] = {
      draft: input ? input.value : "",
      attachments: currentAttachments(sessionId),
      leftTab: leftTabs?.activeTab ? leftTabs.activeTab() : "sessions",
      rightTab: rightTabs?.activeTab ? rightTabs.activeTab() : "resources",
      scrollTop,
      atBottom,
    };
    localStorage.setItem(SESSION_UI_STORAGE_KEY, JSON.stringify(map));
  } catch {
    // Storage unavailable.
  }
  persistGuiStateToDisk();
}

function restoreSessionUiState(sessionId, { applyTabs = true } = {}) {
  if (!sessionId) return;
  const saved = loadSessionUiMap()[sessionId];
  const input = $("composer-input");
  if (input) {
    input.value = saved?.draft || "";
    autosizeComposer();
  }
  if (!state.sessionAttachments) state.sessionAttachments = {};
  state.sessionAttachments[sessionId] = Array.isArray(saved?.attachments)
    ? [...saved.attachments]
    : [];
  renderAttachments();
  if (applyTabs && saved) {
    if (saved.leftTab && leftTabs?.activate) leftTabs.activate(saved.leftTab);
    if (saved.rightTab && rightTabs?.activate) rightTabs.activate(saved.rightTab);
  }
}

function restoreSessionScroll(sessionId) {
  const timeline = chat?.timeline;
  if (!sessionId || !timeline) return;
  const saved = loadSessionUiMap()[sessionId];
  if (!saved) return;
  window.requestAnimationFrame(() => {
    if (saved.atBottom) {
      timeline.scrollTop = timeline.scrollHeight;
    } else if (typeof saved.scrollTop === "number") {
      timeline.scrollTop = saved.scrollTop;
    }
  });
}

// Drag & drop reordering of the pinned Workspace group (the menu is the
// Workspace list; pinned entries are draggable).
function reorderWorkspacePin(fromKey, toKey) {
  const fromPath = String(fromKey || "").replace(/^ws:/, "");
  const toPath = String(toKey || "").replace(/^ws:/, "");
  if (!fromPath || !toPath || fromPath === toPath) return;
  const registry = loadWorkspaceRegistry();
  const pinned = registry.entries
    .filter((entry) => entry.pinned)
    .sort((a, b) => (Number(a.pinOrder) || 0) - (Number(b.pinOrder) || 0));
  const fromIndex = pinned.findIndex((entry) => entry.path === fromPath);
  const toIndex = pinned.findIndex((entry) => entry.path === toPath);
  if (fromIndex < 0 || toIndex < 0 || fromIndex === toIndex) return;
  const [moved] = pinned.splice(fromIndex, 1);
  pinned.splice(toIndex, 0, moved);
  pinned.forEach((entry, index) => {
    entry.pinOrder = index + 1;
  });
  saveWorkspaceRegistry(registry);
}

// ---------------------------------------------------------------------------
// Theme (dark by default, honours the OS preference on first launch)
// ---------------------------------------------------------------------------

function applyTheme(theme) {
  state.theme = theme === "light" ? "light" : "dark";
  document.documentElement.dataset.theme = state.theme;
}

function loadTheme() {
  let stored = "";
  try {
    stored = localStorage.getItem(THEME_STORAGE_KEY) || "";
  } catch {
    // Storage unavailable.
  }
  if (!stored) {
    stored = window.matchMedia?.("(prefers-color-scheme: light)").matches ? "light" : "dark";
  }
  applyTheme(stored);
}

function saveThemeSetting(theme) {
  applyTheme(theme);
  try {
    localStorage.setItem(THEME_STORAGE_KEY, state.theme);
  } catch {
    // Theme stays for this run only.
  }
}

function toggleTheme() {
  saveThemeSetting(state.theme === "dark" ? "light" : "dark");
}

function recordWorkspace(path) {
  if (!path) return;
  const registry = loadWorkspaceRegistry();
  const now = new Date().toISOString();
  const existing = registry.entries.find((entry) => entry.path === path);
  if (existing) {
    existing.lastOpenedAt = now;
  } else {
    registry.entries.push({ path, pinned: false, pinOrder: 0, lastOpenedAt: now });
  }
  registry.entries.sort((a, b) =>
    String(b.lastOpenedAt || "").localeCompare(String(a.lastOpenedAt || "")),
  );
  registry.entries = registry.entries.slice(0, 20);
  saveWorkspaceRegistry(registry);
}

function orderedWorkspaces() {
  const current = state.workspace?.workspace || "";
  const registry = loadWorkspaceRegistry();
  const entries = registry.entries.map((entry) => ({ ...entry }));
  if (current && !entries.some((entry) => entry.path === current)) {
    entries.push({ path: current, pinned: true, pinOrder: -1, lastOpenedAt: new Date().toISOString() });
  }
  entries.sort((a, b) => {
    if (Boolean(a.pinned) !== Boolean(b.pinned)) return a.pinned ? -1 : 1;
    if (a.pinned && a.pinOrder !== b.pinOrder) return a.pinOrder - b.pinOrder;
    return String(b.lastOpenedAt || "").localeCompare(String(a.lastOpenedAt || ""));
  });
  return { current, entries };
}

function setWorkspacePinned(path, pinned) {
  const registry = loadWorkspaceRegistry();
  let entry = registry.entries.find((item) => item.path === path);
  if (!entry) {
    entry = { path, pinned: false, pinOrder: 0, lastOpenedAt: new Date().toISOString() };
    registry.entries.push(entry);
  }
  entry.pinned = pinned;
  if (pinned) {
    entry.pinOrder =
      registry.entries.reduce((max, item) => Math.max(max, Number(item.pinOrder) || 0), 0) + 1;
  }
  saveWorkspaceRegistry(registry);
  syncWorkspacePin();
  if (rpc.available) {
    attempt("workspace.pin", { path, pinned }).catch(() => {});
  }
}

async function syncWorkspaceRegistryFromDisk() {
  if (!rpc.available) return;
  const res = await attempt("workspace.list");
  if (!res.ok || !Array.isArray(res.value?.workspaces)) return;
  saveWorkspaceRegistry({ entries: res.value.workspaces });
  syncWorkspacePin();
}

function syncWorkspacePin() {
  const button = $("workspace-pin");
  if (!button) return;
  const path = state.workspace?.workspace || "";
  const entry = loadWorkspaceRegistry().entries.find((item) => item.path === path);
  const pinned = Boolean(entry?.pinned);
  button.textContent = pinned ? "★" : "☆";
  button.classList.toggle("pinned", pinned);
  button.title = pinned
    ? t("workspace.unpinPin", "Unpin workspace")
    : t("workspace.pinPin", "Pin workspace");
  button.setAttribute(
    "aria-label",
    pinned ? t("workspace.unpinPin", "Unpin workspace") : t("workspace.pinPin", "Pin workspace"),
  );
  button.disabled = !path;
}

let workspaceTrustedPaths = new Set();
let workspaceTrustLoaded = false;

function workspacePathKey(path) {
  return String(path || "")
    .replace(/\\/g, "/")
    .replace(/\/+$/, "")
    .toLowerCase();
}

function isWorkspaceTrusted(path) {
  return workspaceTrustedPaths.has(workspacePathKey(path));
}

function applyWorkspaceTrustList(paths) {
  workspaceTrustedPaths = new Set(
    (paths || []).map((item) => workspacePathKey(item)),
  );
  workspaceTrustLoaded = true;
  syncWorkspaceTrustIndicator();
}

function syncWorkspaceTrustIndicator() {
  const badge = $("workspace-trust");
  if (!badge) return;
  const path = state.workspace?.workspace || "";
  const icon = $("workspace-trust-icon");
  const label = $("workspace-trust-label");
  const trusted = Boolean(path) && isWorkspaceTrusted(path);
  badge.classList.toggle("loading", !workspaceTrustLoaded);
  badge.classList.toggle("trusted", workspaceTrustLoaded && trusted);
  badge.classList.toggle("untrusted", workspaceTrustLoaded && !trusted);
  if (icon) icon.textContent = trusted ? "🔓" : "🔒";
  if (label) {
    label.textContent = !workspaceTrustLoaded
      ? "…"
      : trusted
        ? t("workspace.trusted.badge", "Trusted")
        : t("workspace.untrusted.badge", "Untrusted");
  }
  const stateLabel = trusted
    ? t("workspace.trusted.badge", "Trusted")
    : t("workspace.untrusted.badge", "Untrusted");
  badge.title = path
    ? t(
        trusted
          ? "workspace.trust.badge.title.trusted"
          : "workspace.trust.badge.title.untrusted",
        trusted
          ? "Trusted workspace ({path}). Right-click to change trust."
          : "Untrusted workspace ({path}). Right-click to trust.",
      ).replace("{path}", path)
    : t("workspace.trust.badge.title.none", "No workspace selected");
  badge.setAttribute(
    "aria-label",
    `${t("workspace.trust.heading", "Workspace trust")}: ${stateLabel}`,
  );
}

async function refreshWorkspaceTrust() {
  if (!rpc.available) return;
  const res = await attempt("workspace.trust.list");
  if (res.ok && Array.isArray(res.value?.trustedWorkspaces)) {
    applyWorkspaceTrustList(res.value.trustedWorkspaces);
  }
}

async function setWorkspaceTrust(path, trusted) {
  try {
    const res = await call("workspace.trust.set", { path, trusted });
    if (!res?.ok) {
      showToast(res?.error || "Failed to update workspace trust", { kind: "error" });
      return;
    }
    await refreshWorkspaceTrust();
    renderHeader();
    if (path === (state.workspace?.workspace || "")) {
      await refreshMcpNow();
    }
    showToast(
      t(
        "workspace.trust.updated",
        "Workspace trust updated. MCP settings reload immediately; restart or switch workspaces for harnesses.",
      ),
      { kind: "info", timeout: 6500 },
    );
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

async function openPathInExplorer(path) {
  const target = String(path || "");
  if (!target) return;
  const reveal = await attempt("gui.fs.reveal", { path: target });
  if (!reveal.ok || reveal.value?.ok === false) {
    showToast(
      describeError(
        reveal.error ||
          reveal.value?.error ||
          t("files.revealFailed", "Failed to open file manager"),
      ),
      { kind: "error" },
    );
  }
}

async function openWorkspaceTrustMenu(anchor) {
  await refreshWorkspaceTrust();
  const path = state.workspace?.workspace || "";
  const trusted = Boolean(path) && isWorkspaceTrusted(path);
  const stateLabel = !workspaceTrustLoaded
    ? "…"
    : trusted
      ? t("workspace.trusted.badge", "Trusted")
      : t("workspace.untrusted.badge", "Untrusted");
  const items = [
    { heading: t("workspace.trust.heading", "Workspace trust") },
    {
      icon: trusted ? "🔓" : "🔒",
      label: path ? basename(path) || path : "No workspace",
      detail: path,
      hint: stateLabel,
      disabled: true,
    },
    "separator",
    ...(path
      ? [
          {
            icon: trusted ? "🔒" : "🔓",
            label: trusted
              ? t("workspace.untrust", "Stop trusting this workspace")
              : t("workspace.trust", "Trust this workspace"),
            detail: path,
            danger: trusted,
            onSelect: async () => {
              await setWorkspaceTrust(path, !trusted);
            },
          },
          {
            icon: "📂",
            label: t("workspace.openInExplorer", "Open in Explorer"),
            detail: path,
            onSelect: () => openPathInExplorer(path),
          },
        ]
      : []),
    {
      icon: "☰",
      label: t("workspace.openMenu", "Workspace menu…"),
      onSelect: () => openWorkspaceMenu(anchor),
    },
  ];
  openMenu(anchor, items);
}

async function openWorkspaceMenu(anchor) {
  await refreshWorkspaceTrust();
  const { current, entries } = orderedWorkspaces();
  const currentTrusted = Boolean(current) && isWorkspaceTrusted(current);
  const items = [
    { heading: t("workspace.heading", "Workspace") },
    ...(current
      ? [
          {
            icon: currentTrusted ? "🔓" : "🔒",
            label: currentTrusted
              ? t("workspace.untrust", "Stop trusting this workspace")
              : t("workspace.trust", "Trust this workspace"),
            detail: `${basename(current) || current} · ${
              currentTrusted
                ? t("workspace.trusted.badge", "Trusted")
                : t("workspace.untrusted.badge", "Untrusted")
            }`,
            hint: t("workspace.trust.menuHint", "right-click to change"),
            onSelect: async () => {
              await setWorkspaceTrust(current, !currentTrusted);
              openWorkspaceMenu(anchor);
            },
          },
          "separator",
        ]
      : []),
    ...entries.map((entry) => {
      const trusted = isWorkspaceTrusted(entry.path);
      const hintParts = [
        entry.path === current
          ? t("workspace.current", "current")
          : relativeTime(entry.lastOpenedAt),
        trusted ? t("workspace.trusted", "trusted") : "",
      ].filter(Boolean);
      return {
        icon: entry.pinned ? "★" : "•",
        label: basename(entry.path) || entry.path,
        detail: entry.path,
        hint: hintParts.join(" · "),
        title: entry.pinned
          ? t("workspace.reorder.title", "{path}\nDrag onto another pinned workspace to reorder").replace("{path}", entry.path)
          : entry.path,
        draggable: Boolean(entry.pinned),
        dragKey: `ws:${entry.path}`,
        onReorder: (from, to) => {
          reorderWorkspacePin(from, to);
          openWorkspaceMenu(anchor);
        },
        // Choosing another workspace switches to it directly; the submenu
        // (arrow) keeps the per-workspace actions.
        onSelect:
          entry.path === current
            ? undefined
            : () => requestWorkspaceSwitch(entry.path),
        submenu: [
          {
            icon: "📂",
            label: t("workspace.openInExplorer", "Open in Explorer"),
            detail: entry.path,
            onSelect: () => openPathInExplorer(entry.path),
          },
          {
            label: entry.pinned ? t("workspace.unpin", "Unpin") : t("workspace.pin", "Pin to top"),
            onSelect: () => {
              setWorkspacePinned(entry.path, !entry.pinned);
              openWorkspaceMenu(anchor);
            },
          },
          {
            icon: trusted ? "🔓" : "🔒",
            label: trusted
              ? t("workspace.untrust", "Stop trusting this workspace")
              : t("workspace.trust", "Trust this workspace"),
            onSelect: async () => {
              await setWorkspaceTrust(entry.path, !trusted);
              openWorkspaceMenu(anchor);
            },
          },
          ...(entry.path === current
            ? []
            : [
                {
                  label: t("workspace.removeRecent", "Remove from recents"),
                  danger: true,
                  onSelect: () => {
                    const registry = loadWorkspaceRegistry();
                    registry.entries = registry.entries.filter((item) => item.path !== entry.path);
                    saveWorkspaceRegistry(registry);
                  },
                },
              ]),
        ],
      };
    }),
    "separator",
    {
      icon: "＋",
      label: t("workspace.openFolder", "Open folder…"),
      hint: "webview",
      onSelect: () => requestWorkspaceSwitch(""),
    },
    {
      icon: "＋",
      label: t("workspace.newFolder", "New workspace…"),
      hint: "webview",
      onSelect: () => requestWorkspaceSwitch("", { create: true }),
    },
  ];
  openMenu(anchor, items);
}

// The native side reloads this page after a switch, and the new page is busy
// for a second or two while it loads its session data. The flag lives in
// sessionStorage so the reloaded page can keep the busy cursor until it is ready.
const WORKSPACE_SWITCH_FLAG = "kantoku.workspaceSwitching";

function beginWorkspaceSwitchCursor() {
  try {
    sessionStorage.setItem(WORKSPACE_SWITCH_FLAG, "1");
  } catch {
    // Storage can be unavailable; the cursor then only shows until reload.
  }
  document.documentElement.classList.add("is-switching");
}

// The native side sends gui.workspace_changed once the new runtime is in place.
// A switch that fails natively sends nothing, so the cursor is also dropped
// after this delay instead of staying on for good.
const WORKSPACE_SWITCH_FALLBACK_MS = 60000;
let workspaceSwitchFallbackTimer = 0;
// Error message for requests cancelled because the workspace changed.
const WORKSPACE_CHANGED_REASON = "Workspace changed";

function endWorkspaceSwitchCursor() {
  window.clearTimeout(workspaceSwitchFallbackTimer);
  workspaceSwitchFallbackTimer = 0;
  try {
    sessionStorage.removeItem(WORKSPACE_SWITCH_FLAG);
  } catch {
    // Nothing to clear when storage is unavailable.
  }
  document.documentElement.classList.remove("is-switching");
}

function requestWorkspaceSwitch(path = "", { create = false } = {}) {
  const target = typeof path === "string" ? path.trim() : "";
  if (target && !create && target === (state.workspace?.workspace || "")) {
    return Promise.resolve();
  }
  if (rpc.available) {
    beginWorkspaceSwitchCursor();
    return rpc
      .request("gui.workspace.open", {
        create,
        path: target,
        initialDir: target || state.workspace?.workspace || "",
      })
      .then((result) => {
        if (result && result.opened) {
          showToast(
            t("workspace.opening", "Opening workspace {path}…").replace(
              "{path}",
              result.path || target,
            ),
            { kind: "info" },
          );
          window.clearTimeout(workspaceSwitchFallbackTimer);
          workspaceSwitchFallbackTimer = window.setTimeout(
            endWorkspaceSwitchCursor,
            WORKSPACE_SWITCH_FALLBACK_MS,
          );
          return;
        }
        endWorkspaceSwitchCursor();
        if (result && result.opened === false) return; // cancelled
        fallbackWorkspaceNotice(path);
      })
      .catch((error) => {
        endWorkspaceSwitchCursor();
        if (
          error.code === RPC_ERROR_CODES.METHOD_NOT_FOUND ||
          error.code === RPC_ERROR_CODES.UNSUPPORTED
        ) {
          fallbackWorkspaceNotice(path);
        } else {
          showToast(describeError(error), { kind: "error" });
        }
    });
  }
  fallbackWorkspaceNotice(path);
  return Promise.resolve();
}

function fallbackWorkspaceNotice(path) {
  showToast(
    path
      ? t(
          "workspace.restart.path",
          'Switching workspace needs a restart: kantoku.exe --dir "{path}"',
        ).replace("{path}", path)
      : t(
          "workspace.restart",
          "Opening another folder needs a restart: kantoku.exe --dir <path>",
        ),
    { kind: "info", timeout: 6500 },
  );
}

// ---------------------------------------------------------------------------
// Data loading
// ---------------------------------------------------------------------------

function applyWorkspaceStatus(value) {
  if (value) state.workspace = value;
}

async function refreshWorkspaceData({ reloadActive = false } = {}) {
  // memory.query is not part of this batch: it is the slowest read on large
  // workspaces and would hold back the session load (see refreshMemoryHits).
  // The session list and workspace status are what the chat needs first, so
  // they are awaited on their own and the session load starts right away. The
  // rest of the batch runs alongside it and is applied afterwards.
  const statusReady = attempt("workspace.status");
  const sessionsReady = attempt("session.list");
  const restReady = Promise.all([
    attempt("project.list"),
    attempt("workspace.graph"),
    attempt("task.list"),
    attempt("escalate.list", { openOnly: true }),
    attempt("triage.list"),
    attempt("mcp.list"),
    attempt("usage.get"),
    attempt("approval.list"),
    attempt("agent.status"),
    attempt("skill.list"),
    attempt("harness.list"),
    attempt("workspace.trust.list"),
  ]);

  const [status, sessions] = await Promise.all([statusReady, sessionsReady]);
  if (status.ok) applyWorkspaceStatus(status.value);
  if (sessions.ok) state.sessions = sessions.value.sessions || [];
  await selectInitialSession(reloadActive);

  const [projects, graph, tasks, escalations, triage, mcp, usage, approvals, agent, skills, harnesses, trust] =
    await restReady;
  if (projects.ok) state.projects = projects.value.projects || [];
  if (graph.ok) {
    state.graphNodes = graph.value.nodes || [];
    state.graphEdges = graph.value.edges || [];
  }
  if (tasks.ok) {
    state.tasks = tasks.value.tasks || [];
    state.taskSummary = tasks.value.summary || null;
  }
  if (escalations.ok) state.escalations = escalations.value.escalations || [];
  if (triage.ok) state.triage = triage.value.triage || [];
  if (mcp.ok) {
    state.mcp = {
      available: true,
      servers: mcp.value.servers || [],
      warnings: mcp.value.warnings || [],
      errors: mcp.value.errors || [],
      error: "",
    };
  } else {
    state.mcp = { available: false, servers: [], warnings: [], errors: [], error: describeError(mcp.error) };
  }
  if (usage.ok) state.usage = usage.value;
  if (approvals.ok) state.approvals = approvals.value.pending || [];
  if (agent.ok) applyAgentStatus(agent.value);
  if (skills.ok) state.skills = skills.value.skills || [];
  if (harnesses.ok) {
    state.harnesses = harnesses.value.harnesses || [];
    state.harnessErrors = harnesses.value.errors || [];
  }
  if (trust.ok && Array.isArray(trust.value?.trustedWorkspaces)) {
    applyWorkspaceTrustList(trust.value.trustedWorkspaces);
  }
  renderAll();
}

// Picks the session to show and loads its transcript. Needs only the workspace
// status and the session list, so it runs before the rest of the batch.
async function selectInitialSession(reloadActive) {
  if (!state.activeSessionId || !state.sessions.some((item) => item.sessionId === state.activeSessionId)) {
    const preferred = pickInitialSession();
    if (preferred) {
      state.activeSessionId = preferred;
      saveLastActiveSession(preferred);
      restoreSessionUiState(preferred, {
        applyTabs: !new URLSearchParams(window.location.search).get("tab"),
      });
      await loadActiveSession({ seen: true });
    }
  } else if (reloadActive) {
    await loadActiveSession({ seen: false });
  }
}

function pickInitialSession() {
  if (state.sessions.length === 0) return "";
  const byId = new Map(state.sessions.map((item) => [item.sessionId, item]));
  const lastActive =
    loadLastActiveSession() ||
    state.diskGuiState?.lastActiveSessions?.[workspaceStorageKey()] ||
    "";
  if (lastActive && byId.has(lastActive)) return lastActive;
  const workspaceDefault = state.workspace?.sessionId;
  if (workspaceDefault && byId.has(workspaceDefault)) return workspaceDefault;
  const attention = state.sessions.find((item) => item.attention);
  if (attention) return attention.sessionId;
  const unread = state.sessions.find((item) => item.unread);
  if (unread) return unread.sessionId;
  return state.sessions[0].sessionId;
}

// Transcript paging: the chat shows the newest SESSION_PAGE_SIZE entries and
// fetches older ones (by seq cursor) when the user scrolls to the top.
const SESSION_PAGE_SIZE = 50;

async function loadOlderEntries() {
  const id = state.activeSessionId;
  const cursor = Number(state.activeFirstSeq) || 0;
  if (!id || cursor <= 0) return null;
  const read = await attempt("session.read", {
    sessionId: id,
    limit: SESSION_PAGE_SIZE,
    before: cursor,
    branchOnly: true,
  });
  // A reload during the request moves the window and its cursor; this page
  // was cut for the old window, so it must not touch the new cursor.
  if (!read.ok || state.activeSessionId !== id) return null;
  if (Number(state.activeFirstSeq) !== cursor) return null;
  state.activeFirstSeq = Number(read.value.firstSeq) || 0;
  return {
    entries: read.value.entries || [],
    hasOlder: Boolean(read.value.hasMore),
  };
}

async function loadActiveSession({ seen = false } = {}) {
  const id = state.activeSessionId;
  if (!id) {
    state.activeSession = null;
    state.activeBranchInfo = null;
    renderBranchBar();
    return;
  }
  const token = ++selectionToken;
  if (seen) {
    attempt("session.use", { sessionId: id }).then((result) => {
      if (result.ok) refreshSessionsDebounced();
    });
  }
  const [detail, read] = await Promise.all([
    attempt("session.get", { sessionId: id }),
    attempt("session.read", {
      sessionId: id,
      limit: SESSION_PAGE_SIZE,
      branchOnly: true,
    }),
  ]);
  if (token !== selectionToken) return;
  if (!detail.ok) {
    state.activeSession = null;
    state.activeBranchInfo = null;
    state.activeHarness = null;
    state.activeContextTokens = null;
    state.activeSessionLastTs = "";
    chat.setTitle("Session unavailable");
    chat.clear();
    chat.showError(describeError(detail.error), detail.error?.data || null);
    renderHarnessPill();
    renderBranchBar();
    return;
  }
  state.activeSession = detail.value;
  await refreshActiveHarness(id);
  if (read.ok) {
    const entries = read.value.entries || [];
    const lastEntry = entries.length > 0 ? entries[entries.length - 1] : null;
    state.activeSessionLastTs =
      String(lastEntry?.ts || detail.value.session?.createdAt || "");
    state.activeContextTokens = contextTokensFromEntries(entries);
    state.activeBranchInfo = {
      activeLeaf: String(read.value.activeLeaf || ""),
      leaves: Array.isArray(read.value.leaves) ? read.value.leaves : [],
      branchPoints:
        read.value.branchPoints && typeof read.value.branchPoints === "object"
          ? read.value.branchPoints
          : {},
      branchMessageCount: entries.filter(
        (entry) => entry && entry.type === "message",
      ).length,
      activeLeafTs: String(lastEntry?.ts || ""),
    };
    state.activeFirstSeq = Number(read.value.firstSeq) || 0;
    chat.loadSession({
      sessionId: id,
      header: detail.value.session,
      entries,
      escalations: state.escalations.filter((item) => !item.answered),
      approvals: state.approvals,
      activeLeaf: state.activeBranchInfo.activeLeaf,
      leaves: state.activeBranchInfo.leaves,
      branchPoints: state.activeBranchInfo.branchPoints,
      branchInfo: state.activeBranchInfo,
      hasOlder: Boolean(read.value.hasMore),
    });
    chat.setProgress(sessionProgressBySession.get(id) || null);
    chat.setTitle(
      detail.value.info?.purpose || detail.value.session?.title || id,
      sessionMetaSummary(),
    );
    renderHeader();
    restoreSessionScroll(id);
  } else {
    state.activeSessionLastTs =
      String(detail.value.session?.createdAt || "");
    state.activeContextTokens = null;
    state.activeBranchInfo = null;
    chat.loadSession({
      sessionId: id,
      header: detail.value.session,
      entries: [],
      activeLeaf: "",
      leaves: [],
      branchPoints: {},
    });
    chat.setProgress(sessionProgressBySession.get(id) || null);
    chat.showError(describeError(read.error), read.error?.data || null);
    renderHeader();
  }
  void refreshActiveWorktreeStatus();
}

async function selectSession(id, { seen = true } = {}) {
  if (!id) return;
  const changed = state.activeSessionId !== id;
  if (changed && state.activeSessionId) {
    saveCurrentSessionUiState(state.activeSessionId);
  }
  state.activeSessionId = id;
  saveLastActiveSession(id);
  if (seen) {
    completionNoticeSessions.delete(id);
    const entry = state.sessions.find((item) => item.sessionId === id);
    if (entry) entry.unread = false;
  }
  if (changed) {
    lineagePopoverOpen = false;
    state.activeSession = null;
    state.activeBranchInfo = null;
    state.activeHarness = null;
    state.activeContextTokens = null;
    state.activeSessionLastTs = "";
    state.activeWorktreeStatus = null;
    chat.setTitle(t("common.loading", "Loading…"));
    chat.clear();
    restoreSessionUiState(id);
  }
  renderHeader();
  renderSessions();
  await loadActiveSession({ seen });
  await resumeLiveStream();
  renderAll();
}

async function reloadActiveSessionEntries(
  sessionId = state.activeSessionId,
) {
  const id = sessionId;
  if (!id) return;
  const [read, detail] = await Promise.all([
    attempt("session.read", {
      sessionId: id,
      limit: SESSION_PAGE_SIZE,
      branchOnly: true,
    }),
    attempt("session.get", { sessionId: id }),
  ]);
  if (state.activeSessionId !== id) return;
  if (detail.ok) {
    state.activeSession = detail.value;
  }
  if (!read.ok) {
    renderHeader();
    return;
  }
  const entries = read.value.entries || [];
  const lastEntry = entries.length > 0 ? entries[entries.length - 1] : null;
  state.activeSessionLastTs = String(
    lastEntry?.ts || state.activeSession?.session?.createdAt || "",
  );
  state.activeContextTokens = contextTokensFromEntries(entries);
  state.activeBranchInfo = {
    activeLeaf: String(read.value.activeLeaf || ""),
    leaves: Array.isArray(read.value.leaves) ? read.value.leaves : [],
    branchPoints:
      read.value.branchPoints && typeof read.value.branchPoints === "object"
        ? read.value.branchPoints
        : {},
    branchMessageCount: entries.filter(
      (entry) => entry && entry.type === "message",
    ).length,
    activeLeafTs: String(lastEntry?.ts || ""),
  };
  state.activeFirstSeq = Number(read.value.firstSeq) || 0;
  chat.loadSession({
    sessionId: id,
    header: state.activeSession?.session || null,
    entries,
    escalations: state.escalations.filter((item) => !item.answered),
    approvals: state.approvals,
    activeLeaf: state.activeBranchInfo.activeLeaf,
    leaves: state.activeBranchInfo.leaves,
    branchPoints: state.activeBranchInfo.branchPoints,
    branchInfo: state.activeBranchInfo,
    hasOlder: Boolean(read.value.hasMore),
  });
  chat.setProgress(sessionProgressBySession.get(id) || null);
  chat.setTitle(
    state.activeSession?.info?.purpose ||
      state.activeSession?.session?.title ||
      id,
    sessionMetaSummary(),
  );
  renderHeader();
  void refreshActiveWorktreeStatus();
}

async function refreshActiveSessionUsage() {
  if (!state.activeSessionId) return;
  const detail = await attempt("session.get", {
    sessionId: state.activeSessionId,
  });
  if (!detail.ok) return;
  state.activeSession = detail.value;
  renderHeader();
}

const refreshSessionsNow = async () => {
  const [projects, sessions, graph, status] = await Promise.all([
    attempt("project.list"),
    attempt("session.list"),
    attempt("workspace.graph"),
    attempt("workspace.status"),
  ]);
  if (projects.ok) state.projects = projects.value.projects || [];
  if (sessions.ok) state.sessions = sessions.value.sessions || [];
  if (graph.ok) {
    state.graphNodes = graph.value.nodes || [];
    state.graphEdges = graph.value.edges || [];
  }
  if (status.ok) applyWorkspaceStatus(status.value);
  renderAll();
};
const refreshSessionsDebounced = debounce(refreshSessionsNow, 150);

const refreshTasksNow = async () => {
  const [tasks, triage] = await Promise.all([attempt("task.list"), attempt("triage.list")]);
  if (tasks.ok) {
    state.tasks = tasks.value.tasks || [];
    state.taskSummary = tasks.value.summary || null;
  }
  if (triage.ok) state.triage = triage.value.triage || [];
  renderAll();
};
const refreshTasksDebounced = debounce(refreshTasksNow, 150);

const refreshEscalationsNow = async () => {
  const [escalations, approvals] = await Promise.all([
    attempt("escalate.list", { openOnly: true }),
    attempt("approval.list"),
  ]);
  if (escalations.ok) state.escalations = escalations.value.escalations || [];
  if (approvals.ok) state.approvals = approvals.value.pending || [];
  renderAll();
  if (autoOpenNextApproval) {
    autoOpenNextApproval = false;
    if (getApprovalDisplayMode() === "inline") {
      maybeShowInlineApproval();
    } else {
      maybeOpenApproval();
    }
  }
};
const refreshEscalationsDebounced = debounce(refreshEscalationsNow, 150);

const refreshTriageNow = async () => {
  const triage = await attempt("triage.list");
  if (triage.ok) state.triage = triage.value.triage || [];
  renderAll();
};
const refreshTriageDebounced = debounce(refreshTriageNow, 150);

const refreshMcpNow = async () => {
  const mcp = await attempt("mcp.list");
  if (mcp.ok) {
    state.mcp = {
      available: true,
      servers: mcp.value.servers || [],
      warnings: mcp.value.warnings || [],
      errors: mcp.value.errors || [],
      error: "",
    };
  }
  renderAll();
};
const refreshMcpDebounced = debounce(refreshMcpNow, 150);

const refreshUsageDebounced = debounce(async () => {
  const usage = await attempt("usage.get");
  if (usage.ok) state.usage = usage.value;
  renderHeader();
  renderResources();
}, 400);

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

function rebuildSessionTree() {
  const approvalSessionIds = new Set(
    (state.approvals || [])
      .map((request) => request?.sessionId)
      .filter(Boolean),
  );
  state.leftTree = buildSessionTree({
    projects: state.projects,
    sessions: state.sessions,
    graphNodes: state.graphNodes,
    tasks: state.tasks,
    collapsedProjects: state.collapsedProjects,
    collapsedSessions: state.collapsedSessions,
    activeSessionId: state.activeSessionId,
    runningSessionIds: activeRunningSessionIds(),
    approvalSessionIds,
    unreadSessionIds: completionNoticeSessions,
    backgroundRunCounts: state.agentStatus?.backgroundRuns || [],
  });
}

function renderAll() {
  rebuildSessionTree();
  state.taskForest = buildTaskForest(state.tasks);
  renderHeader();
  renderSessions();
  renderTasks();
  renderLineageBar();
  renderBackgroundBar();
  renderBranchBar();
  renderResources();
  renderGraph();
  renderBadges();
}

function loadSessionPrefs() {
  try {
    const raw = window.localStorage.getItem("kantoku.sessionPrefs.v1");
    const parsed = raw ? JSON.parse(raw) : {};
    // One-time (idempotent) migration of the old build/plan mode field.
    const migrated = migrateSessionPrefs(parsed);
    if (migrated.changed) {
      try {
        window.localStorage.setItem(
          "kantoku.sessionPrefs.v1",
          JSON.stringify(migrated.prefs),
        );
      } catch {
        // Storage unavailable; the migrated prefs stay in memory.
      }
    }
    return migrated.prefs;
  } catch {
    return {};
  }
}

function saveSessionPref(sessionId, pref) {
  if (!sessionId) return;
  state.sessionPrefs = {
    ...(state.sessionPrefs || loadSessionPrefs()),
    [sessionId]: pref,
  };
  try {
    window.localStorage.setItem(
      "kantoku.sessionPrefs.v1",
      JSON.stringify(state.sessionPrefs),
    );
  } catch {
    // Ignore storage failures in restricted WebView environments.
  }
}

function currentSessionPref() {
  const id = state.activeSessionId;
  if (!id) return null;
  if (!state.sessionPrefs) state.sessionPrefs = loadSessionPrefs();
  return state.sessionPrefs[id] || null;
}

function sessionFolderPath() {
  const folders = sessionFoldersList();
  return folders[0] || "";
}

function sessionWorktreeInfo(sessionId = state.activeSessionId) {
  if (!sessionId) return null;
  if (state.activeSessionId === sessionId) {
    const active =
      state.activeSession?.session?.worktree ||
      state.activeSession?.worktree ||
      state.activeSession?.info?.worktree;
    if (active) return active;
  }
  const item = state.sessions.find((entry) => entry.sessionId === sessionId);
  return item?.worktree || null;
}

function isWorktreeActive(worktree) {
  if (!worktree || !worktree.worktree_path) return false;
  if (worktree.status === "closed") return false;
  return !worktree.mode || worktree.mode === "worktree";
}

function sessionFoldersList() {
  const pref = currentSessionPref();
  const activeWorktree = sessionWorktreeInfo(state.activeSessionId);
  if (isWorktreeActive(activeWorktree)) {
    return [activeWorktree.worktree_path];
  }
  const base =
    state.activeSession?.session?.cwd ||
    state.activeSession?.info?.cwd ||
    state.workspace?.workspace ||
    "";
  const raw = Array.isArray(pref?.folders) && pref.folders.length > 0
    ? pref.folders
    : [pref?.cwd || base];
  return [...new Set(raw.map((item) => String(item || "").trim()).filter(Boolean))];
}

function setSessionCwdPref(sessionId, cwd) {
  if (!sessionId || !cwd) return;
  const all = state.sessionPrefs || loadSessionPrefs();
  const pref = all[sessionId] || {};
  saveSessionPref(sessionId, { ...pref, cwd, folders: [cwd] });
}

async function refreshActiveWorktreeStatus() {
  const sessionId = state.activeSessionId;
  const worktree = sessionWorktreeInfo(sessionId);
  if (!isWorktreeActive(worktree)) {
    state.activeWorktreeStatus = null;
    renderHeader();
    return;
  }
  const res = await attempt("worktree.status", { sessionId });
  if (state.activeSessionId !== sessionId) return;
  state.activeWorktreeStatus = res.ok ? res.value : null;
  renderHeader();
}

function sessionHarnessId() {
  const active = state.activeHarness;
  if (
    active &&
    active.sessionId === state.activeSessionId &&
    active.harness
  ) {
    return String(active.harness);
  }
  const pref = currentSessionPref();
  if (pref?.harness) return String(pref.harness);
  const header =
    state.activeSession?.session?.harness ||
    state.activeSession?.info?.harness ||
    state.activeSession?.execution?.harness;
  return header ? String(header) : "coding";
}

function sessionHarnessLabel() {
  return harnessDisplayLabel(sessionHarnessId());
}

function harnessDisplayLabel(harnessId) {
  const label = harnessLabel(state.harnesses, harnessId);
  return label.startsWith("@") ? t(label.slice(1), label) : label;
}

function localizedHarnessOptions() {
  return harnessOptions(state.harnesses).map((option) => ({
    ...option,
    label: option.label.startsWith("@")
      ? t(option.label.slice(1), option.label)
      : option.label,
  }));
}

function harnessWritePolicy(harnessId) {
  const definition = (state.harnesses || []).find(
    (item) => String(item.id) === String(harnessId),
  );
  return {
    write: String(definition?.permissions?.write || "session"),
    writeScope: Array.isArray(definition?.permissions?.writeScope)
      ? definition.permissions.writeScope
      : [],
    label: harnessDisplayLabel(harnessId),
  };
}

function loadSelectedProviderModel() {
  try {
    const raw = localStorage.getItem("kantoku.selectedProviderModel.v1");
    const parsed = raw ? JSON.parse(raw) : {};
    if (parsed && typeof parsed === "object") {
      state.selectedProvider = String(parsed.provider || "");
      state.selectedModel = String(parsed.model || "");
    }
  } catch {
    // Ignore storage failures.
  }
}

function saveSelectedProviderModel(provider, model) {
  state.selectedProvider = String(provider || "");
  state.selectedModel = String(model || "");
  try {
    localStorage.setItem(
      "kantoku.selectedProviderModel.v1",
      JSON.stringify({ provider: state.selectedProvider, model: state.selectedModel }),
    );
  } catch {
    // Ignore storage failures.
  }
  renderBadges();
}

function sessionProviderLabel() {
  return (
    currentSessionPref()?.provider ||
    state.selectedProvider ||
    state.providerConfig?.providerKind ||
    "opencode"
  );
}

function sessionModelLabel() {
  return (
    currentSessionPref()?.model ||
    state.selectedModel ||
    state.activeSession?.execution?.model ||
    state.activeSession?.model ||
    state.providerConfig?.model ||
    state.workspace?.model ||
    "default"
  );
}

function sessionTimeLabel() {
  return formatClock(
    state.activeSessionLastTs ||
      state.activeSession?.session?.createdAt ||
      "",
  );
}

function sessionMetaSummary() {
  const folders = sessionFoldersList();
  const primary = basename(folders[0] || "") || "–";
  const folder = folders.length > 1 ? `${primary} (+${folders.length - 1})` : primary;
  const harness = sessionHarnessLabel();
  const provider = sessionProviderLabel();
  const model = sessionModelLabel();
  const parts = [`${provider}/${model}`, folder, harness];
  const project = activeProjectTitle();
  if (project && project !== t("left.projects.all", "All groups")) {
    parts.push(project);
  }
  const time = sessionTimeLabel();
  if (time) parts.push(time);
  return parts.join(" · ");
}

// Prompt tokens of one usage record approximate the current context size.
// OpenAI-compatible providers report prompt_tokens including cached tokens,
// while Anthropic reports cached tokens separately.
function formatContextMax(value) {
  return formatTokens(value).replace(/\.0(?=[kMB]?$)/, "");
}

function currentContextWindowTokens() {
  const configured = Number(state.providerConfig?.contextWindow);
  if (Number.isFinite(configured) && configured > 0) {
    return Math.floor(
      Math.min(
        CONTEXT_WINDOW_MAX_TOKENS,
        Math.max(CONTEXT_WINDOW_MIN_TOKENS, configured),
      ),
    );
  }
  try {
    const stored = Number(localStorage.getItem(CONTEXT_WINDOW_STORAGE_KEY));
    if (Number.isFinite(stored) && stored > 0) {
      return Math.floor(
        Math.min(
          CONTEXT_WINDOW_MAX_TOKENS,
          Math.max(CONTEXT_WINDOW_MIN_TOKENS, stored),
        ),
      );
    }
  } catch {
    // Storage unavailable; use the default window.
  }
  return DEFAULT_CONTEXT_WINDOW_TOKENS;
}

function costDisplay(usage) {
  if (!usage || typeof usage !== "object") return "–";
  // Sensitive: if any contributing record did not report cost, show unknown.
  // costKnown===true means all contributing usage records explicitly reported cost.
  if (usage.costKnown !== true) return "–";
  const value = Number(usage.cost);
  if (!Number.isFinite(value)) return "–";
  return formatCost(value);
}

function currentContextUsage() {
  const activeUsage = state.activeSession?.usage || null;
  const trackedContext =
    state.activeContextTokens != null && state.activeContextTokens !== ""
      ? Number(state.activeContextTokens) || 0
      : null;
  const totals = state.usage?.totals || null;
  const used =
    trackedContext != null
      ? trackedContext
      : activeUsage
        ? Number(activeUsage.totalTokens) || 0
        : contextUsed(totals);
  const max = currentContextWindowTokens();
  return {
    used,
    max,
    ratio: percent(used, max),
    remaining: Math.max(0, max - used),
    over: used > max,
  };
}

function usageContextTokens(usage = {}) {
  if (!usage || typeof usage !== "object") return 0;
  const input = Number(usage.input ?? usage.inputTokens ?? 0) || 0;
  const cacheRead = Number(usage.cacheRead ?? usage.cacheReadTokens ?? 0) || 0;
  const cacheWrite = Number(usage.cacheWrite ?? usage.cacheWriteTokens ?? 0) || 0;
  if (cacheRead > 0 && input >= cacheRead && cacheWrite === 0) return input;
  return input + cacheRead + cacheWrite;
}

function contextTokensFromEntries(entries = []) {
  let tokens = null;
  for (const entry of entries || []) {
    if (!entry || typeof entry !== "object") continue;
    if (entry.type === "compaction") {
      const after = Number(entry.tokensAfter);
      if (Number.isFinite(after) && after > 0) tokens = after;
      continue;
    }
    if (entry.type === "usage") {
      // Compaction summariser usage is not the main conversation context.
      if (String(entry.role || "") === "compaction") continue;
      const value = usageContextTokens(entry.usage || {});
      if (value > 0) tokens = value;
      continue;
    }
    if (entry.type === "message" && entry.usage) {
      const value = usageContextTokens(entry.usage);
      if (value > 0) tokens = value;
    }
  }
  return tokens;
}

function renderHeader() {
  const workspacePath = state.workspace?.workspace || "";
  const workspaceShort = workspacePath ? basename(workspacePath) || workspacePath : "";
  const workspaceLabel = workspacePath
    ? `${workspaceShort} · ${workspacePath}`
    : t("topbar.workspace.prefix", "Workspace");
  $("workspace-name").textContent = workspaceLabel;
  $("workspace-name").title = workspacePath;
  const workspaceTitle = t("topbar.workspace.prefix", "Workspace");
  $("workspace-button").title = workspacePath || workspaceTitle;
  $("workspace-button").setAttribute(
    "aria-label",
    workspacePath ? `${workspaceTitle}: ${workspacePath}` : workspaceTitle,
  );
  syncWorkspaceTrustIndicator();
  const copyIdButton = $("chat-copy-id");
  if (copyIdButton) {
    copyIdButton.hidden = !state.activeSessionId;
    copyIdButton.title = state.activeSessionId
      ? `${t("session.copyId.title", "Copy session ID")}: ${state.activeSessionId}`
      : t("session.copyId.title", "Copy session ID");
  }
  syncWorkspacePin();
  $("header-project").textContent = activeProjectTitle();
  $("header-project").title = activeProjectId() || "No group";
  const metaEl = $("chat-meta");
  if (metaEl) {
    const folders = sessionFoldersList();
    const providerModel = `${sessionProviderLabel()}/${sessionModelLabel()}`;
    const time = sessionTimeLabel();
    const primaryFolder = basename(folders[0] || "") || "–";
    const folder =
      folders.length > 1 ? `${primaryFolder} (+${folders.length - 1})` : primaryFolder;
    const project = activeProjectTitle();
    const detailParts = [folder, sessionHarnessLabel()];
    if (project && project !== t("left.projects.all", "All groups")) detailParts.push(project);
    const worktree = sessionWorktreeInfo(state.activeSessionId);
    const worktreeActive = isWorktreeActive(worktree);
    const worktreeStatus = worktreeActive ? state.activeWorktreeStatus : null;
    const worktreeDirty = Boolean(worktreeStatus?.dirty);
    const worktreeBranch = worktreeActive ? worktree.branch_name || "" : "";
    metaEl.replaceChildren(
      h("span", {
        class: "chat-meta-model",
        text: providerModel,
        title: providerModel,
      }),
      time
        ? h("span", {
            class: "chat-meta-time",
            text: time,
            title: t("chat.sessionTime", "Session time"),
          })
        : null,
      worktreeActive && worktreeBranch
        ? h("span", {
            class: `chat-meta-worktree${worktreeDirty ? " dirty" : ""}`,
            text: `⎇ ${worktreeBranch}${worktreeDirty ? ` ●${worktreeStatus?.changedFiles || ""}` : ""}`,
            title: worktreeDirty
              ? t(
                  "worktree.header.dirty",
                  "Branch {branch} · {count} uncommitted change(s)\n{path}",
                )
                  .replace("{branch}", worktreeBranch)
                  .replace("{count}", String(worktreeStatus?.changedFiles || 0))
                  .replace("{path}", worktree.worktree_path || "")
              : t("worktree.header.clean", "Branch {branch} · clean\n{path}")
                  .replace("{branch}", worktreeBranch)
                  .replace("{path}", worktree.worktree_path || ""),
          })
        : null,
      h("span", {
        class: "chat-meta-detail",
        text: detailParts.join(" · "),
      }),
    );
    metaEl.classList.toggle("clickable", Boolean(state.activeSessionId));
    metaEl.title = `Folders (click to manage):\n${
      folders.length ? folders.map((f) => `- ${f}`).join("\n") : "- –"
    }\nHarness: ${sessionHarnessLabel()}\nProvider: ${sessionProviderLabel()}\nModel: ${sessionModelLabel()}${worktreeActive ? `\nWorktree: ${worktree.worktree_path} (${worktree.branch_name})${worktreeDirty ? " · dirty" : " · clean"}` : ""}${time ? `\nTime: ${time}` : ""}`;
  }
  const chatUsageEl = $("chat-usage");
  if (chatUsageEl) {
    const sessionUsage = state.activeSession?.usage;
    const total = sessionUsage ? Number(sessionUsage.totalTokens) || 0 : 0;
    chatUsageEl.hidden = !state.activeSessionId || total <= 0;
    if (!chatUsageEl.hidden) {
      const costText = costDisplay(sessionUsage);
      chatUsageEl.textContent = `${formatTokens(total)} tokens`;
      chatUsageEl.title =
        `${t("chat.usage.sessionTitle", "Session usage (cumulative, recorded)")}: ${t("topbar.context.total", "Total")} ${formatTokens(total)}` +
        ` · ${t("topbar.context.input", "In")} ${formatTokens(sessionUsage.inputTokens || 0)}` +
        ` · ${t("topbar.context.output", "Out")} ${formatTokens(sessionUsage.outputTokens || 0)}` +
        ` · ${t("topbar.context.cacheRead", "C.Read")} ${formatTokens(sessionUsage.cacheReadTokens || 0)}` +
        ` · ${t("topbar.context.cacheWrite", "C.Write")} ${formatTokens(sessionUsage.cacheWriteTokens || 0)}` +
        ` · ${t("topbar.context.cost", "Cost")} ${costText}`;
    } else {
      chatUsageEl.title = "";
    }
  }

  const totals = state.usage?.totals || null;
  $("header-usage").textContent = totals ? formatTokens(totals.totalTokens) : "–";
  $("header-cache").textContent = totals ? `${cacheRate(totals)}%` : "–";
  $("header-cost").textContent = costDisplay(totals);
  const roles = state.usage?.byRole || {};
  const breakdown = Object.entries(roles)
    .map(([role, value]) => `${role} ${formatTokens(value.totalTokens)}`)
    .join(" · ");
  $("header-usage").parentElement.title = totals
    ? `Supervisor + Workers: ${formatTokens(totals.totalTokens)} tokens · cache ${cacheRate(totals)}% · ${t("topbar.total.label", "Cost")} ${costDisplay(totals)}${breakdown ? `\n${breakdown}` : ""}`
    : "Token usage";

  // Context usage is about the open session, not the whole Workspace.
  const context = currentContextUsage();
  $("context-fill").style.setProperty("--ratio", `${context.ratio}%`);
  $("context-fill").classList.toggle("hot", context.ratio >= 90);
  $("context-value").textContent = `${formatTokens(context.used)} / ${formatContextMax(context.max)}`;
  $("context-value").classList.toggle("over", context.over);

  // Session cumulative token/cost breakdown (sensitive: show actual recorded values only).
  // Context occupancy (prompt-side estimate) = Input + CacheRead + CacheWrite.
  // Output is generated tokens (not prompt occupancy). Cost is shown only as recorded.
  const sessionUsage = state.activeSession?.usage || {};
  const uInput = Number(sessionUsage.inputTokens ?? sessionUsage.input ?? 0) || 0;
  const uOutput = Number(sessionUsage.outputTokens ?? sessionUsage.output ?? 0) || 0;
  const uCacheRead = Number(sessionUsage.cacheReadTokens ?? sessionUsage.cacheRead ?? 0) || 0;
  const uCacheWrite = Number(sessionUsage.cacheWriteTokens ?? sessionUsage.cacheWrite ?? 0) || 0;
  const uTotal = Number(sessionUsage.totalTokens ?? (uInput + uOutput + uCacheRead + uCacheWrite)) || 0;
  const costText = costDisplay(sessionUsage);
  const detailEl = $("context-detail");
  if (detailEl) {
    if (state.activeSessionId) {
      detailEl.hidden = false;
      detailEl.textContent = [
        `${t("topbar.context.input", "In")} ${formatTokens(uInput)}`,
        `${t("topbar.context.output", "Out")} ${formatTokens(uOutput)}`,
        `${t("topbar.context.cacheRead", "C.Read")} ${formatTokens(uCacheRead)}`,
        `${t("topbar.context.cacheWrite", "C.Write")} ${formatTokens(uCacheWrite)}`,
        `${t("topbar.context.total", "Total")} ${formatTokens(uTotal)}`,
        `${t("topbar.context.cost", "Cost")} ${costText}`,
      ].join(" · ");
      detailEl.title = t("topbar.context.breakdownTitle", "Session tokens/cost (cumulative, recorded):");
    } else {
      detailEl.hidden = true;
      detailEl.textContent = "";
      detailEl.title = "";
    }
  }

  const contextTitle = [
    t("topbar.context.valueTitle", "Context occupancy (estimate): {used} / {max} ({ratio}%)")
      .replace("{used}", formatTokens(context.used))
      .replace("{max}", formatContextMax(context.max))
      .replace("{ratio}", String(context.ratio)),
    "",
    t("topbar.context.breakdownTitle", "Session tokens/cost (cumulative, recorded):"),
    `${t("topbar.context.input", "In")}: ${uInput.toLocaleString()}`,
    `${t("topbar.context.output", "Out")}: ${uOutput.toLocaleString()}`,
    `${t("topbar.context.cacheRead", "C.Read")}: ${uCacheRead.toLocaleString()}`,
    `${t("topbar.context.cacheWrite", "C.Write")}: ${uCacheWrite.toLocaleString()}`,
    `${t("topbar.context.total", "Total")}: ${uTotal.toLocaleString()}`,
    `${t("topbar.context.cost", "Cost")}: ${costText}`,
    "",
    t(
      "topbar.context.note",
      "Context occupancy (prompt) ≈ Input + CacheRead + CacheWrite. Output is generated tokens. Values are session cumulative as recorded (not a price quote).",
    ),
  ].join("\n");
  $("context-bar").title = contextTitle;

  const totalsTree = state.leftTree?.totals || { attention: 0, unread: 0 };
  const attentionChip = $("attention-chip");
  const unreadChip = $("unread-chip");
  attentionChip.textContent = `! ${totalsTree.attention}`;
  unreadChip.textContent = `● ${totalsTree.unread}`;
  attentionChip.classList.toggle("empty", totalsTree.attention === 0);
  unreadChip.classList.toggle("empty", totalsTree.unread === 0);

  const dot = $("connection-dot");
  dot.className = `conn ${state.connection}`;
  const serverName = state.serverInfo?.name || "kantoku";
  const protocol = state.serverInfo?.protocolVersion || state.workspace?.protocolVersion || "";
  dot.title =
    state.connection === "ok"
      ? `${serverName} connected${protocol ? ` · protocol ${protocol}` : ""}`
      : state.connection === "offline"
        ? "Native bridge unavailable (open in kantoku.exe)"
        : state.connection === "bad"
          ? "Native bridge error"
          : "Connecting…";
  renderHarnessPill();
  renderSessionProviderModelControls();
  renderActivity();
  renderLineageBar();
  renderBranchBar();
}

function renderLineageBar() {
  const bar = $("chat-lineage-bar");
  if (!bar) return;
  const lineage = buildSessionLineage(
    state.activeSessionId,
    state.leftTree?.byId || new Map(),
  );
  if (!state.activeSessionId || !lineage.visible) {
    lineagePopoverOpen = false;
    bar.hidden = true;
    bar.replaceChildren();
    return;
  }
  if (lineage.children.length === 0) lineagePopoverOpen = false;
  bar.hidden = false;

  const left = h("div", { class: "lineage-left" });
  if (lineage.parent) {
    const parentTitle = lineage.parent.title || lineage.parent.id;
    left.append(
      h("button", {
        type: "button",
        class: "small ghost lineage-parent-btn",
        text: t("lineage.parent", "↑ Parent"),
        title: t(
          "lineage.parent.title",
          "Go to parent session: {title}",
        ).replace("{title}", parentTitle),
        onClick: () => selectSession(lineage.parent.id),
      }),
    );
  }
  const crumbs = h("span", { class: "lineage-crumbs" });
  for (const ancestor of lineage.ancestors) {
    if (crumbs.childNodes.length > 0) {
      crumbs.append(h("span", { class: "lineage-sep", text: "›" }));
    }
    crumbs.append(
      h("button", {
        type: "button",
        class: "lineage-crumb lineage-ancestor",
        text: truncate(ancestor.title || ancestor.id, 24),
        title: ancestor.title || ancestor.id,
        onClick: () => selectSession(ancestor.id),
      }),
    );
  }
  if (lineage.current) {
    if (crumbs.childNodes.length > 0) {
      crumbs.append(h("span", { class: "lineage-sep", text: "›" }));
    }
    const currentTitle = lineage.current.title || lineage.current.id;
    crumbs.append(
      h("span", {
        class: "lineage-crumb lineage-current",
        text: truncate(currentTitle, 24),
        title: currentTitle,
        "aria-current": "page",
      }),
    );
  }
  left.append(crumbs);

  const right = h("div", { class: "lineage-actions" });
  let popoverEl = null;
  if (lineage.children.length > 0) {
    const buttonChildren = [
      h("span", {
        class: "lineage-children-label",
        text: t("lineage.children", "Children ({count})").replace(
          "{count}",
          String(lineage.children.length),
        ),
      }),
    ];
    if (lineage.runningChildCount > 0) {
      buttonChildren.push(
        h(
          "span",
          {
            class: "lineage-running-count",
            title: t(
              "lineage.running.title",
              "{count} child session(s) running",
            ).replace("{count}", String(lineage.runningChildCount)),
          },
          h("span", { class: "lineage-running-dot", "aria-hidden": "true" }),
          String(lineage.runningChildCount),
        ),
      );
    }
    if (lineage.attentionChildCount > 0) {
      buttonChildren.push(
        h("span", {
          class: "lineage-attention-badge",
          text: `! ${lineage.attentionChildCount}`,
          title: t(
            "lineage.attention.title",
            "{count} child session(s) need attention",
          ).replace("{count}", String(lineage.attentionChildCount)),
        }),
      );
    }
    right.append(
      h(
        "button",
        {
          type: "button",
          class: "small ghost lineage-children-btn",
          title: t(
            "lineage.children.title",
            "Show child sessions of the current session",
          ),
          "aria-haspopup": "menu",
          "aria-expanded": lineagePopoverOpen ? "true" : "false",
          onClick: (event) => {
            event.stopPropagation();
            lineagePopoverOpen = !lineagePopoverOpen;
            renderLineageBar();
          },
        },
        buttonChildren,
      ),
    );
    if (lineagePopoverOpen) {
      const popover = h("div", {
        class: "lineage-popover",
        role: "menu",
      });
      for (const child of lineage.children) {
        const node = state.leftTree?.byId?.get?.(child.id);
        const updated = String(node?.updatedAt || "");
        const updatedText = relativeTime(updated);
        popover.append(
          h(
            "button",
            {
              type: "button",
              class: "lineage-popover-item",
              role: "menuitem",
              title: t("lineage.child.open", "Open child session: {title}")
                .replace("{title}", child.title || child.id),
              onClick: () => {
                lineagePopoverOpen = false;
                renderLineageBar();
                selectSession(child.id);
              },
            },
            h("span", {
              class: `lineage-dot lineage-dot-${child.kind}`,
              "aria-hidden": "true",
            }),
            h(
              "span",
              { class: "lineage-popover-body" },
              h("span", {
                class: "lineage-popover-title",
                text: truncate(child.title || child.id, 48),
                title: child.title || child.id,
              }),
              updatedText
                ? h("span", {
                    class: "lineage-popover-updated",
                    text: updatedText,
                    title: updated,
                  })
                : null,
            ),
            child.backgroundCount > 0
              ? h("span", {
                  class: "lineage-popover-bg",
                  text: `↻ ${child.backgroundCount}`,
                  title: t(
                    "lineage.child.background",
                    "{count} background task(s)",
                  ).replace("{count}", String(child.backgroundCount)),
                })
              : null,
          ),
        );
      }
      popoverEl = popover;
    }
  }
  right.append(
    h("button", {
      type: "button",
      class: "small ghost lineage-new-child-btn",
      text: "+ Child",
      title: t(
        "lineage.newChild.title",
        "Create a new child session of the current session",
      ),
      onClick: () => {
        lineagePopoverOpen = false;
        openNewSessionDialog({ parentSessionId: state.activeSessionId });
      },
    }),
  );

  const main = h("div", { class: "lineage-bar-main" }, left, right);
  bar.replaceChildren(main, popoverEl);
}

function normalizeProgressStep(step, index) {
  if (!step || typeof step !== "object") return null;
  const title = String(step.title || "").trim();
  if (!title) return null;
  const rawStatus = String(step.status || "pending");
  const status = ["pending", "in_progress", "done", "blocked"].includes(
    rawStatus,
  )
    ? rawStatus
    : "pending";
  return {
    id: String(step.id || index + 1),
    title,
    status,
    reason: String(step.reason || "").trim(),
  };
}

function updateSessionProgress(sessionId, payload = {}) {
  if (!sessionId || !payload || typeof payload !== "object") return;
  const previous = sessionProgressBySession.get(sessionId) || {
    intent: "",
    plan: [],
    reason: "",
  };
  const next = {
    intent: String(previous.intent || ""),
    plan: Array.isArray(previous.plan)
      ? previous.plan.map((step) => ({ ...step }))
      : [],
    reason: String(previous.reason || ""),
  };
  const action = String(payload.action || "");
  if (action === "set_plan") {
    if (typeof payload.intent === "string" && payload.intent.trim()) {
      next.intent = payload.intent.trim();
    }
    if (Array.isArray(payload.plan)) {
      next.plan = payload.plan
        .map((step, index) => normalizeProgressStep(step, index))
        .filter(Boolean);
    }
    next.reason =
      typeof payload.reason === "string"
        ? payload.reason.trim()
        : previous.reason || "";
  } else if (action === "update_step") {
    const stepId = String(payload.stepId || "");
    const rawStatus = String(payload.status || "");
    const status = ["pending", "in_progress", "done", "blocked"].includes(
      rawStatus,
    )
      ? rawStatus
      : "";
    const reason = String(payload.reason || "").trim();
    if (stepId) {
      let matched = false;
      next.plan = next.plan.map((step) => {
        if (step.id !== stepId) return step;
        matched = true;
        return {
          ...step,
          status: status || step.status,
          reason: reason || step.reason || "",
        };
      });
      if (!matched) {
        next.plan.push({
          id: stepId,
          title: stepId,
          status: status || "pending",
          reason,
        });
      }
    }
    if (reason) next.reason = reason;
  }
  sessionProgressBySession.set(sessionId, next);
}

function renderSessionProviderModelControls() {
  const pill = $("composer-provider-pill");
  if (!pill) return;
  pill.textContent = `${sessionProviderLabel()} / ${sessionModelLabel()}`;
}

function renderHarnessPill() {
  const pill = $("harness-pill");
  if (!pill) return;
  const id = sessionHarnessId();
  const label = harnessDisplayLabel(id);
  const color = harnessColor(state.harnesses, id);
  pill.textContent = label;
  pill.dataset.harness = id;
  pill.dataset.color = color || "teal";
  pill.disabled = !state.activeSessionId;
  pill.title = `${t("harness.pill.title", "Switch harness")} (Ctrl+Shift+H)`;
  const pending = $("harness-pending-hint");
  if (pending) {
    const isPending = Boolean(state.activeHarness?.pending);
    pending.hidden = !isPending;
    pending.textContent = t("harness.pending", "Next turn");
    pending.title = t(
      "harness.pending.title",
      "The harness switch applies from the next turn",
    );
  }
  const modePill = $("mode-pill");
  if (modePill) {
    const mode = sessionMode();
    modePill.textContent = t(`mode.${mode}`, mode);
    modePill.dataset.mode = mode;
    modePill.disabled = !state.activeSessionId;
    modePill.title = t("mode.toggle", "Cycle Build/Plan/Readonly (Tab)");
  }
}

async function refreshActiveHarness(sessionId = state.activeSessionId) {
  if (!sessionId) {
    state.activeHarness = null;
    renderHarnessPill();
    return;
  }
  const res = await attempt("session.harness.get", { sessionId });
  if (state.activeSessionId !== sessionId) return;
  if (res.ok && res.value) {
    state.activeHarness = { sessionId, ...res.value };
    const prefs = state.sessionPrefs || loadSessionPrefs();
    state.sessionPrefs = prefs;
    const pref = prefs[sessionId];
    if (pref && res.value.harness && pref.harness !== res.value.harness) {
      saveSessionPref(sessionId, { ...pref, harness: res.value.harness });
    }
  } else {
    state.activeHarness = null;
  }
  renderHarnessPill();
  renderSessionProviderModelControls();
}

async function setHarness(harnessId, { reason = "user" } = {}) {
  if (!state.activeSessionId) {
    showToast(t("harness.selectSession", "Select a session first"), {
      kind: "info",
    });
    return;
  }
  const target = String(harnessId || "").trim().toLowerCase();
  if (!target || target === sessionHarnessId()) return;
  const res = await attempt("session.harness.set", {
    sessionId: state.activeSessionId,
    harness: target,
    reason,
  });
  if (!res.ok) {
    showToast(describeError(res.error), { kind: "error" });
    return;
  }
  const value = res.value || {};
  const previous = value.previous || sessionHarnessId();
  const nextHarness = value.harness || target;
  state.activeHarness = {
    sessionId: state.activeSessionId,
    harness: nextHarness,
    previous,
    pending: Boolean(value.pending),
    source: "change",
  };
  saveSessionPref(state.activeSessionId, {
    ...(currentSessionPref() || {}),
    harness: nextHarness,
  });
  renderHeader();
  chat.appendHarnessChange({
    previous,
    harness: nextHarness,
    pending: Boolean(value.pending),
  });
  const label = harnessDisplayLabel(nextHarness);
  showToast(
    value.pending
      ? `${label}: ${t("harness.pending", "Next turn")}`
      : `${t("harness.selected", "Harness")}: ${label}`,
  );
}

function sessionMode() {
  const pref = currentSessionPref() || {};
  const mode = String(pref.mode || "build").toLowerCase();
  return ["build", "plan", "readonly"].includes(mode) ? mode : "build";
}

function cycleSessionMode() {
  if (!state.activeSessionId) {
    showToast(t("harness.selectSession", "Select a session first"), {
      kind: "info",
    });
    return;
  }
  const order = ["build", "plan", "readonly"];
  const next = order[(order.indexOf(sessionMode()) + 1) % order.length];
  saveSessionPref(state.activeSessionId, {
    ...(currentSessionPref() || {}),
    mode: next,
  });
  renderHarnessPill();
  showToast(`${t("mode.label", "Mode")}: ${t(`mode.${next}`, next)}`);
}

function cycleHarness() {
  if (!state.activeSessionId) {
    showToast(t("harness.selectSession", "Select a session first"), {
      kind: "info",
    });
    return;
  }
  setHarness(cycleHarnessId(state.harnesses, sessionHarnessId()));
}

// Build / Plan / Readonly are independent from the harness.
function toggleBuildPlanMode() {
  cycleSessionMode();
}

function openHarnessMenu() {
  const anchor = $("harness-pill");
  if (!anchor) return;
  if (!state.activeSessionId) {
    showToast(t("harness.selectSession", "Select a session first"), {
      kind: "info",
    });
    return;
  }
  const current = sessionHarnessId();
  const items = localizedHarnessOptions().map((option) => ({
    label: option.label,
    icon: option.value === current ? "●" : "○",
    active: option.value === current,
    hint: option.value === current ? t("harness.current", "current") : "",
    onSelect: () => setHarness(option.value),
  }));
  if (items.length === 0) {
    items.push({
      label: t("harness.menu.empty", "No harnesses available"),
      disabled: true,
    });
  }
  openMenu(anchor, items);
}

function activeProjectId() {
  return (
    state.activeSession?.info?.projectId ||
    state.activeSession?.node?.projectId ||
    ""
  );
}

function activeProjectTitle() {
  if (!state.activeSessionId) return t("left.projects.all", "All groups");
  const id = activeProjectId();
  if (!id) return t("session.menu.unclassified", "Unclassified");
  return state.projects.find((project) => project.id === id)?.title || id;
}

function renderSessions() {
  sessionsView.render(state.leftTree, {
    activeSessionId: state.activeSessionId,
    runningSessionIds: activeRunningSessionIds(),
  });
  renderLineageBar();
}

function renderTasks() {
  if (!state.taskForest) return;
  tasksView.render(state.taskForest);
}

function renderResources() {
  resourcesView.render({
    mcp: state.mcp,
    sessions: state.sessions,
    activeSession: state.activeSession,
    activeSessionId: state.activeSessionId,
    usage: state.usage,
    tasks: state.tasks,
    agentStatus: state.agentStatus,
    workspace: state.workspace,
    graphNodes: state.graphNodes,
    memoryHits: state.memoryHits || [],
    skills: state.skills || [],
    sessionProgress: sessionProgressBySession,
    context: currentContextUsage(),
  });
}

// Refreshes the Workers list without rebuilding it on every streamed token.
function scheduleResourcesRender() {
  if (resourcesRenderTimer) return;
  const elapsed = Date.now() - resourcesRenderLastAt;
  const delay = Math.max(0, 120 - elapsed);
  resourcesRenderTimer = window.setTimeout(() => {
    resourcesRenderTimer = 0;
    resourcesRenderLastAt = Date.now();
    renderResources();
  }, delay);
}

function renderGraph() {
  const approvalSessionIds = new Set(
    (state.approvals || [])
      .map((request) => request?.sessionId)
      .filter(Boolean),
  );
  graphView.render({
    nodes: state.graphNodes,
    edges: state.graphEdges,
    projects: state.projects,
    activeSessionId: state.activeSessionId,
    runningSessionIds: activeRunningSessionIds(),
    approvalSessionIds,
    backgroundRunCounts: state.agentStatus?.backgroundRuns || [],
  });
}

async function refreshDocs() {
  const list = $("docs-list");
  if (!list) return;
  list.replaceChildren(
    h("div", { class: "docs-empty", text: t("docs.loading", "Loading…") }),
  );
  const res = await attempt("gui.md.list", {});
  if (!res.ok || !res.value?.ok) {
    docsFiles = [];
    list.replaceChildren(
      h("div", {
        class: "docs-empty",
        text: describeError(res.error || res.value?.error),
      }),
    );
    return;
  }
  docsFiles = Array.isArray(res.value.files) ? res.value.files : [];
  docsLoaded = true;
  renderDocsList();
}

function renderDocsList() {
  const list = $("docs-list");
  if (!list) return;
  const query = String($("docs-filter")?.value || "").trim().toLowerCase();
  const files = docsFiles.filter(
    (file) => !query || String(file.path || "").toLowerCase().includes(query),
  );
  list.replaceChildren();
  if (files.length === 0) {
    list.append(
      h("div", {
        class: "docs-empty",
        text: docsLoaded
          ? t("docs.empty", "No Markdown files found")
          : t("docs.loading", "Loading…"),
      }),
    );
    return;
  }
  for (const file of files) {
    const fullPath = String(file.fullPath || file.path || "");
    list.append(
      h(
        "button",
        {
          type: "button",
          class: "docs-row docs-row-compact",
          title: fullPath,
          onclick: () => openDoc(file.path),
        },
        h("span", { class: "docs-name", text: file.name || file.path }),
        h("span", {
          class: "docs-time",
          text: formatTimestamp(file.modifiedAt),
        }),
        h("span", {
          class: "docs-size",
          text: formatFileSize(file.size),
        }),
        h("span", {
          class: "docs-path",
          text: fullPath,
          title: fullPath,
        }),
      ),
    );
  }
}

async function openDoc(path) {
  const res = await attempt("gui.md.read", { path });
  if (!res.ok || !res.value?.ok) {
    showToast(describeError(res.error || res.value?.error), { kind: "error" });
    return;
  }
  const value = res.value;
  docsActiveContent = String(value.content || "");
  $("docs-path").textContent = value.path || path;
  $("docs-path").title = value.path || path;
  const content = $("docs-content");
  content.replaceChildren();
  if (value.truncated) {
    content.append(
      h("div", {
        class: "docs-truncated",
        text: "This file is truncated to 512 KB.",
      }),
    );
  }
  content.append(h("div", { class: "md", html: renderMarkdown(docsActiveContent) }));
  content.scrollTop = 0;
  $("docs-preview").classList.remove("hidden");
  $("docs-list").classList.add("hidden");
}

function closeDocPreview() {
  $("docs-preview").classList.add("hidden");
  $("docs-list").classList.remove("hidden");
  docsActiveContent = "";
}

async function openFilePreview(path) {
  if (!path) return;
  if (rightTabs) rightTabs.activate("viewer");
  const token = ++filePreviewToken;
  viewerPanel.showLoading(path);
  const res = await attempt("gui.fs.read", { path });
  if (token !== filePreviewToken) return;
  if (!res.ok || !res.value?.ok) {
    const message = describeError(res.error || res.value?.error);
    viewerPanel.showError(path, message);
    showToast(message, { kind: "error" });
    return;
  }
  viewerPanel.showFile(res.value);
}

function renderBadges() {
  const totals = state.leftTree?.totals || {
    sessions: 0,
    attention: 0,
    unread: 0,
  };
  const sessionBadge = $("sessions-badge");
  const count = Number(totals.sessions) || 0;
  sessionBadge.textContent = count ? String(count) : "";
  sessionBadge.hidden = count === 0;
  sessionBadge.title = t(
    "sessions.badge.title",
    "{sessions} sessions · {attention} attention · {unread} unread",
  )
    .replace("{sessions}", String(count))
    .replace("{attention}", String(Number(totals.attention) || 0))
    .replace("{unread}", String(Number(totals.unread) || 0));
  sessionBadge.classList.toggle("attention", totals.attention > 0);

  const open = state.taskSummary?.open ?? state.taskForest?.summary?.open ?? 0;
  const taskBadge = $("tasks-badge");
  taskBadge.textContent = open ? String(open) : "";
  taskBadge.hidden = open === 0;

  $("new-session-button").disabled = !rpc.available;
  $("send-button").disabled =
    (!state.activeSessionId && (!canAutoCreateSession() || autoCreatingSession)) ||
    isActiveRunInProgress();
  $("send-button").textContent = isActiveRunInProgress() ? "Sending…" : "Send";
  $("steer-button").disabled = !state.activeSessionId;
  updateProofreadButtonState();
  const queueButton = $("queue-button");
  if (queueButton) {
    queueButton.disabled =
      !state.activeSessionId || !isActiveRunInProgress() || queueing;
  }
  renderComposerQueue();
  updateComposerHint();
  renderActivity();
}

function renderComposerQueue() {
  const host = $("composer-queue");
  if (!host) return;
  const sessionId = state.activeSessionId;
  const entries = getFollowUpQueue(followUpQueues, sessionId);
  if (!sessionId || entries.length === 0) {
    host.hidden = true;
    host.replaceChildren();
    return;
  }
  const pendingCount = entries.filter((entry) => entry.state === "queued").length;
  const head = h(
    "div",
    { class: "queue-head" },
    h("span", {
      class: "queue-title",
      text: t("composer.queue.list.title", "Queue"),
    }),
    h("span", {
      class: "queue-count",
      text: t("composer.queue.count", "{pending} queued")
        .replace("{pending}", String(pendingCount)),
    }),
  );
  const rows = entries.map((entry) => {
    const cancelled = entry.state === "cancelled";
    const label = entry.displayText || entry.text || "";
    const row = h(
      "div",
      { class: `queue-item${cancelled ? " cancelled" : ""}` },
      h("span", {
        class: `queue-state${cancelled ? " cancelled" : ""}`,
        text: cancelled
          ? t("composer.queue.cancelled", "Cancelled")
          : t("composer.queue.pending", "Queued"),
      }),
      h("span", { class: "queue-text", text: label, title: label }),
    );
    if (cancelled) {
      row.append(
        h("button", {
          type: "button",
          class: "ghost small queue-dismiss",
          text: "×",
          title: t("composer.queue.dismiss.title", "Remove from queue list"),
          "aria-label": t("composer.queue.dismiss.title", "Remove from queue list"),
          onclick: () => {
            if (dismissFollowUp(followUpQueues, sessionId, entry)) {
              renderComposerQueue();
            }
          },
        }),
      );
    } else {
      const cancelButton = h("button", {
        type: "button",
        class: "ghost small queue-cancel",
        text: entry.cancelling
          ? t("composer.queue.cancelling", "Cancelling…")
          : t("composer.queue.cancel", "Cancel"),
        title: t(
          "composer.queue.cancel.title",
          "Cancel this queued message without interrupting the current turn",
        ),
      });
      cancelButton.disabled = Boolean(entry.cancelling);
      cancelButton.addEventListener("click", () => {
        void cancelQueuedFollowUp(sessionId, entry);
      });
      row.append(cancelButton);
    }
    return row;
  });
  host.replaceChildren(head, h("div", { class: "queue-list" }, ...rows));
  host.hidden = false;
}

async function cancelQueuedFollowUp(sessionId, entry) {
  if (!sessionId || !entry || entry.state !== "queued" || entry.cancelling) {
    return;
  }
  entry.cancelling = true;
  renderComposerQueue();
  try {
    const result = await attempt("agent.follow_up_cancel", {
      sessionId,
      followUpId: entry.id,
    });
    if (!result.ok) {
      showToast(describeError(result.error), { kind: "error" });
      return;
    }
    cancelFollowUp(followUpQueues, sessionId, entry);
    showToast(
      t("composer.queue.cancel.toast", "Queued message cancelled"),
    );
  } finally {
    if (entry.state === "queued") entry.cancelling = false;
    renderComposerQueue();
  }
}

// Normalizes the server's agent.status payload. `activeRuns` lists every
// concurrent session run; top-level sessionId/runId/partialText mirror the
// most recent one for older callers.
function normalizeAgentStatus(status) {
  const value = status && typeof status === "object" ? { ...status } : {};
  const runs = [];
  const seen = new Set();
  const addRun = (run) => {
    const sessionId = String(run?.sessionId || "");
    if (!sessionId || seen.has(sessionId)) return;
    seen.add(sessionId);
    runs.push({
      sessionId,
      runId: String(run?.runId || ""),
      partialText: String(run?.partialText || ""),
      phase: String(run?.phase || ""),
      lastTool: String(run?.lastTool || ""),
      lastArguments: String(run?.lastArguments ?? ""),
      progress:
        run?.progress && typeof run.progress === "object"
          ? run.progress
          : null,
      followUps: Array.isArray(run?.followUps)
        ? run.followUps.map((item) => ({
            id: Number(item?.id) || 0,
            text: String(item?.text ?? ""),
          }))
        : [],
    });
  };
  if (Array.isArray(value.activeRuns)) {
    for (const run of value.activeRuns) addRun(run);
  }
  if (value.running && value.sessionId) {
    addRun({
      sessionId: value.sessionId,
      runId: value.runId || "",
      partialText: value.partialText || "",
    });
  }
  const primary = runs[runs.length - 1] || null;
  const bgRuns = [];
  const seenBg = new Set();
  if (Array.isArray(value.backgroundRuns)) {
    for (const run of value.backgroundRuns) {
      const backgroundId = String(run?.backgroundId || "");
      const sessionId = String(run?.sessionId || "");
      if (!backgroundId || seenBg.has(backgroundId)) continue;
      seenBg.add(backgroundId);
      bgRuns.push({
        backgroundId,
        sessionId,
        runId: String(run?.runId || ""),
        partialText: String(run?.partialText || ""),
        phase: String(run?.phase || "running"),
        lastTool: String(run?.lastTool || ""),
        lastArguments: String(run?.lastArguments ?? ""),
        progress:
          run?.progress && typeof run.progress === "object"
            ? run.progress
            : null,
        approvalPending: Boolean(run?.approvalPending),
        approvalSuggestionId: String(run?.approvalSuggestionId || ""),
      });
    }
  }
  value.activeRuns = runs;
  value.backgroundRuns = bgRuns;
  value.running = runs.length > 0;
  value.sessionId = primary?.sessionId || "";
  value.runId = primary?.runId || "";
  value.partialText = primary?.partialText || "";
  return value;
}

function applyAgentStatus(status) {
  state.agentStatus = normalizeAgentStatus(status);
  for (const run of state.agentStatus.backgroundRuns || []) {
    if (run.runId) backgroundedRunIds.add(run.runId);
  }
  if (syncFollowUpQueueFromStatus(followUpQueues, state.agentStatus)) {
    renderComposerQueue();
  }
  renderBackgroundBar();
  rebuildSessionTree();
  renderSessions();
  scheduleResourcesRender();
}

function clearForegroundAgentRun(sessionId) {
  if (!sessionId) return;
  const base = normalizeAgentStatus(state.agentStatus || {});
  const runs = base.activeRuns.filter((run) => run.sessionId !== sessionId);
  const primary = runs[runs.length - 1] || null;
  state.agentStatus = {
    ...base,
    activeRuns: runs,
    running: runs.length > 0,
    sessionId: primary?.sessionId || "",
    runId: primary?.runId || "",
    partialText: primary?.partialText || "",
  };
}

function updateBackgroundRunFromEvent(type, params = {}) {
  const backgroundId = String(params.backgroundId || "");
  const runId = String(params.runId || "");
  const sessionId = String(params.sessionId || "");
  const base = normalizeAgentStatus(state.agentStatus || {});
  const bgRuns = (base.backgroundRuns || []).map((item) => ({ ...item }));
  let run = bgRuns.find(
    (item) =>
      (backgroundId && item.backgroundId === backgroundId) ||
      (runId && item.runId === runId),
  );
  if (!run && backgroundId) {
    run = {
      backgroundId,
      sessionId,
      runId,
      partialText: "",
      phase: "running",
      lastTool: "",
      lastArguments: "",
      progress: null,
      approvalPending: false,
      approvalSuggestionId: "",
    };
    bgRuns.push(run);
  }
  if (!run) return;
  if (type === "agent.command_suggestion") {
    if (params.requiresApproval) {
      run.approvalPending = true;
      run.approvalSuggestionId = String(params.suggestionId || "");
    }
  } else if (type === "agent.text_delta") {
    run.partialText += String(params.text ?? "");
    run.phase = "streaming";
  } else if (type === "agent.step_committed") {
    run.partialText = "";
    run.phase = "thinking";
  } else if (type === "agent.tool_call") {
    run.phase = "tool";
    run.lastTool = String(params.tool || "");
    run.lastArguments = String(params.arguments ?? "");
  } else if (type === "agent.tool_result") {
    run.phase = "thinking";
    run.lastTool = String(params.tool || run.lastTool || "");
    run.lastArguments = "";
  } else if (type === "agent.progress") {
    const progress = params.progress || params;
    if (progress && typeof progress === "object") {
      run.progress = progress;
    }
  } else if (type === "agent.compaction") {
    run.phase = "compacting";
  }
  state.agentStatus = { ...base, backgroundRuns: bgRuns };
  renderBackgroundBar();
  rebuildSessionTree();
  renderSessions();
  scheduleResourcesRender();
}

function removeBackgroundRun({ backgroundId = "", runId = "" } = {}) {
  const base = normalizeAgentStatus(state.agentStatus || {});
  const bgRuns = (base.backgroundRuns || []).filter((item) => {
    if (backgroundId && item.backgroundId === backgroundId) return false;
    if (runId && item.runId === runId) return false;
    return true;
  });
  if (backgroundId) {
    backgroundPreviewOpenIds.delete(backgroundId);
    cancellingBackgroundIds.delete(backgroundId);
  }
  if (runId) {
    for (const item of bgRuns) {
      if (item.runId === runId && item.backgroundId) {
        cancellingBackgroundIds.delete(item.backgroundId);
      }
    }
  }
  state.agentStatus = { ...base, backgroundRuns: bgRuns };
  renderBackgroundBar();
}

function renderBackgroundBar() {
  const bar = $("chat-background-bar");
  if (!bar) return;
  if (!backgroundBarView) {
    backgroundBarView = new BackgroundBarView({
      bar,
      onTogglePreview: (bgId) => {
        if (backgroundPreviewOpenIds.has(bgId)) {
          backgroundPreviewOpenIds.delete(bgId);
        } else {
          backgroundPreviewOpenIds.add(bgId);
        }
        renderBackgroundBar();
      },
      onStop: async (bgId) => {
        cancellingBackgroundIds.add(bgId);
        renderBackgroundBar();
        try {
          await call("agent.cancel", { backgroundId: bgId });
          showToast(t("composer.interrupt.toast", "Interrupt requested"));
        } catch (error) {
          cancellingBackgroundIds.delete(bgId);
          renderBackgroundBar();
          showToast(describeError(error), { kind: "error" });
        }
      },
    });
  }
  const activeSessionId = String(state.activeSessionId || "");
  const runs = (state.agentStatus?.backgroundRuns || []).filter(
    (item) => !activeSessionId || item.sessionId === activeSessionId,
  );
  backgroundBarView.render(activeSessionId ? runs : [], {
    openIds: backgroundPreviewOpenIds,
    cancellingIds: cancellingBackgroundIds,
  });
}

function renderBranchBar() {
  const bar = $("chat-branch-bar");
  if (!bar) return;
  const model = buildBranchBarModel(state.activeBranchInfo || {});
  if (!state.activeSessionId || !model.visible) {
    bar.hidden = true;
    bar.replaceChildren();
    return;
  }
  bar.hidden = false;
  const running = isActiveRunInProgress();
  const runningReason = t(
    "branch.switcher.running",
    "Cannot switch branches while the agent is running",
  );
  const summary = t("branch.bar.summary", "Branch {index}/{total}")
    .replace("{index}", String(model.activeIndex || 0))
    .replace("{total}", String(model.total));
  const messageCount = t("branch.bar.messages", "{count} messages").replace(
    "{count}",
    String(model.messageCount),
  );
  const switchButton = h("button", {
    type: "button",
    class: "small ghost branch-bar-switch",
    text: t("branch.bar.switch", "Switch branch… (`/tree`)"),
    title: running
      ? runningReason
      : t(
          "branch.bar.switch.title",
          "Open the branch switcher (/tree)",
        ),
    onClick: () => openBranchSwitcherModal(),
  });
  bar.replaceChildren(
    h(
      "div",
      { class: "branch-bar-main" },
      h("span", {
        class: "branch-bar-summary",
        text: `⑂ ${summary}`,
      }),
      h("span", {
        class: "branch-bar-leaf",
        text: model.activeLabel,
        title: model.activeLeafId || model.activeLabel,
      }),
      h("span", {
        class: "branch-bar-messages",
        text: messageCount,
      }),
      h("span", { class: "branch-bar-actions" }, switchButton),
    ),
  );
}

function openBranchSwitcherModal() {
  if (!state.activeSessionId) {
    showToast(t("composer.attach.selectSession", "Select a session first"), {
      kind: "info",
    });
    return null;
  }
  const leaves = formatBranchList(state.activeBranchInfo || {});
  const running = isActiveRunInProgress();
  const runningReason = t(
    "branch.switcher.running",
    "Cannot switch branches while the agent is running",
  );
  const list = h("div", { class: "branch-switcher-list" });
  if (leaves.length === 0) {
    list.append(
      h("div", {
        class: "branch-switcher-empty",
        text: t("branch.switcher.empty", "No branches found."),
      }),
    );
  }
  let modal = null;
  for (const leaf of leaves) {
    const active = Boolean(leaf.isActive);
    const roleText =
      String(leaf.role || "").trim() ||
      t("branch.switcher.roleUnknown", "message");
    const timeText = formatClock(leaf.ts);
    const countText = t(
      "branch.switcher.messages",
      "{count} messages",
    ).replace("{count}", String(leaf.messageCount || 0));
    const metaText = [roleText, timeText, countText].filter(Boolean).join(" · ");
    const title = running
      ? runningReason
      : active
        ? t("branch.switcher.active", "Active")
        : t("branch.switcher.switchTitle", "Switch to this branch");
    const item = h(
      "button",
      {
        type: "button",
        class: `branch-switcher-item${active ? " active" : ""}`,
        title,
        "aria-current": active ? "true" : null,
      },
      h(
        "div",
        { class: "branch-switcher-item-head" },
        active
          ? h("span", {
              class: "branch-switcher-badge",
              text: t("branch.switcher.active", "Active"),
            })
          : null,
        h("span", {
          class: "branch-switcher-label",
          text: leaf.label || shortBranchId(leaf.entryId),
        }),
        leaf.label
          ? h("span", {
              class: "branch-switcher-id",
              text: shortBranchId(leaf.entryId),
            })
          : null,
      ),
      h("div", { class: "branch-switcher-meta", text: metaText }),
      h("div", {
        class: "branch-switcher-preview",
        text:
          leaf.previewText ||
          t("branch.switcher.noPreview", "(no preview)"),
      }),
    );
    item.disabled = running;
    item.addEventListener("click", async () => {
      if (item.disabled) return;
      if (modal) modal.close("branch");
      await branchSession(leaf.entryId);
    });
    list.append(item);
  }
  const body = running
    ? h(
        "div",
        { class: "branch-switcher-body" },
        h("div", {
          class: "branch-switcher-hint",
          text: runningReason,
        }),
        list,
      )
    : list;
  modal = openModal({
    title: t("branch.switcher.title", "Branches"),
    subtitle: t("branch.switcher.subtitle", "{count} branch(es)").replace(
      "{count}",
      String(leaves.length),
    ),
    body,
    className: "branch-switcher-modal",
    width: "560px",
  });
  return modal;
}

function updateAgentRunFromEvent(type, sessionId, params = {}) {
  if (!sessionId || !type.startsWith("agent.")) return;
  const base = normalizeAgentStatus(state.agentStatus || {});
  let runs = base.activeRuns.map((run) => ({ ...run }));
  if (type === "agent.done") {
    runs = runs.filter((run) => run.sessionId !== sessionId);
  } else {
    let run = runs.find((item) => item.sessionId === sessionId);
    if (!run) {
      run = {
        sessionId,
        runId: String(params.runId || ""),
        partialText: "",
        phase: "starting",
        lastTool: "",
        lastArguments: "",
        progress: null,
        followUps: [],
      };
      runs.push(run);
    } else if (params.runId) {
      run.runId = String(params.runId);
    }
    if (type === "agent.text_delta") {
      run.partialText += String(params.text ?? "");
      run.phase = "streaming";
    } else if (type === "agent.step_committed") {
      run.partialText = "";
      run.phase = "thinking";
    } else if (type === "agent.tool_call") {
      run.phase = "tool";
      run.lastTool = String(params.tool || "");
      run.lastArguments = String(params.arguments ?? "");
    } else if (type === "agent.tool_result") {
      run.phase = "thinking";
      run.lastTool = String(params.tool || run.lastTool || "");
      run.lastArguments = "";
    } else if (type === "agent.progress") {
      const progress = params.progress || params;
      if (progress && typeof progress === "object") {
        run.progress = progress;
      }
    } else if (type === "agent.compaction") {
      run.phase = "compacting";
    }
  }
  const primary = runs[runs.length - 1] || null;
  state.agentStatus = {
    ...base,
    activeRuns: runs,
    running: runs.length > 0,
    sessionId: primary?.sessionId || "",
    runId: primary?.runId || "",
    partialText: primary?.partialText || "",
  };
}

function activeRunForSession(sessionId) {
  if (!sessionId) return null;
  const runs = state.agentStatus?.activeRuns || [];
  return runs.find((run) => run.sessionId === sessionId) || null;
}

// A run belongs to the session it was started from; while it is in flight the
// active session shows a live activity spinner and the Interrupt button, while
// other sessions stay independently sendable.
function isSessionRunInProgress(sessionId) {
  if (!sessionId) return false;
  if (sendingSessions.has(sessionId)) return true;
  return Boolean(activeRunForSession(sessionId));
}

function activeRunningSessionIds() {
  const ids = new Set(sendingSessions);
  for (const run of state.agentStatus?.activeRuns || []) {
    ids.add(run.sessionId);
  }
  return ids;
}

function isActiveRunInProgress() {
  return isSessionRunInProgress(state.activeSessionId);
}

function renderActivity() {
  const running = isActiveRunInProgress();
  const indicator = $("chat-activity");
  if (indicator) {
    indicator.hidden = !state.activeSessionId;
    indicator.classList.toggle("running", running);
    indicator.classList.toggle("idle", !running);
    let labelKey = "chat.activity.idle";
    let labelFallback = "Idle";
    if (running) {
      if (chat.stream) {
        labelKey = "chat.activity.streaming";
        labelFallback = "Streaming…";
      } else if (chat.pendingNode) {
        labelKey = "chat.activity.thinking";
        labelFallback = "Thinking…";
      } else {
        labelKey = "chat.activity.running";
        labelFallback = "Running…";
      }
    }
    const label = t(labelKey, labelFallback);
    const labelNode = $("chat-activity-label");
    if (labelNode) labelNode.textContent = label;
    indicator.setAttribute("aria-label", label);
    indicator.title = running
      ? t("chat.activity.title.running", "The agent is still working on this session")
      : t("chat.activity.title.idle", "The agent is idle in this session");

    const liveStatus = $("chat-live-status");
    if (liveStatus) {
      liveStatus.hidden = !(running && state.activeSessionId);
      const liveLabel = $("chat-live-status-label");
      if (liveLabel) liveLabel.textContent = label;
      liveStatus.setAttribute("aria-label", label);
    }
  }

  const progress = $("chat-progress");
  if (progress) {
    progress.hidden = !running;
  }

  const backgroundButton = $("background-button");
  if (backgroundButton) {
    const activeId = state.activeSessionId;
    backgroundButton.hidden = !running;
    backgroundButton.disabled =
      !running || !activeId || backgroundingSessions.has(activeId);
    backgroundButton.title = t(
      "composer.background.title",
      "Move the running work to the background and make this session usable immediately (agent.background)",
    );
  }

  const interrupt = $("interrupt-button");
  if (interrupt) {
    const activeId = state.activeSessionId;
    const requested = interruptRequestedSessions.has(activeId);
    interrupt.hidden = !running;
    interrupt.disabled = !running || interruptPendingSessions.has(activeId);
    interrupt.classList.toggle("armed", requested);
    interrupt.title = requested
      ? t("composer.interrupt.pending", "Interrupt already requested — waiting for the agent to stop")
      : t("composer.interrupt.title", "Stop the current LLM turn (agent.cancel)");
  }

  const queueButton = $("queue-button");
  if (queueButton) {
    queueButton.disabled = !running || queueing;
    queueButton.title = t(
      "composer.queue.title",
      "Queue this message to run after the current turn finishes (agent.follow_up, Ctrl+Enter)",
    );
  }

  const runningKey = [...activeRunningSessionIds()].sort().join(",");
  if (runningKey !== lastRunningSessionKey) {
    lastRunningSessionKey = runningKey;
    renderSessions();
  }
}

async function backgroundActiveRun() {
  const sessionId = state.activeSessionId;
  if (!sessionId) return;
  if (!isSessionRunInProgress(sessionId)) {
    showToast(
      t(
        "composer.background.idle",
        "Nothing is running in this session that can be backgrounded",
      ),
      { kind: "info" },
    );
    return;
  }
  if (backgroundingSessions.has(sessionId)) return;
  backgroundingSessions.add(sessionId);
  renderActivity();
  try {
    const result = await call("agent.background", { sessionId });
    const backgroundId = String(result?.backgroundId || "");
    const runId = String(result?.runId || "");
    if (runId) backgroundedRunIds.add(runId);
    foregroundRunTokens.delete(sessionId);
    sendingSessions.delete(sessionId);
    interruptRequestedSessions.delete(sessionId);
    clearForegroundAgentRun(sessionId);
    if (backgroundId) {
      const base = normalizeAgentStatus(state.agentStatus || {});
      const bgRuns = (base.backgroundRuns || []).filter(
        (item) => item.backgroundId !== backgroundId,
      );
      bgRuns.push({
        backgroundId,
        sessionId,
        runId,
        partialText: "",
        phase: "running",
        lastTool: "",
        lastArguments: "",
        progress: null,
        approvalPending: false,
        approvalSuggestionId: "",
      });
      state.agentStatus = { ...base, backgroundRuns: bgRuns };
    }
    if (cancelAllFollowUps(followUpQueues, sessionId) > 0) {
      renderComposerQueue();
    }
    chat.detachBackgroundRun();
    renderBackgroundBar();
    rebuildSessionTree();
    renderSessions();
    if (state.activeSessionId === sessionId) {
      await reloadActiveSessionEntries(sessionId);
      chat.appendNoticeEvent({
        name: "background",
        text: t(
          "composer.background.notice",
          "Continuing in the background ({id}). The result will be returned to this session when it finishes.",
        ).replace("{id}", backgroundId),
      });
    }
    showToast(
      t("composer.background.toast", "Continuing in the background"),
    );
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  } finally {
    backgroundingSessions.delete(sessionId);
    renderBadges();
  }
}

async function interruptActiveRun() {
  const sessionId = state.activeSessionId;
  if (!sessionId || interruptPendingSessions.has(sessionId)) return;
  if (!isSessionRunInProgress(sessionId)) {
    showToast(t("composer.interrupt.idle", "Nothing is running in this session"), {
      kind: "info",
    });
    return;
  }
  interruptPendingSessions.add(sessionId);
  renderActivity();
  try {
    await call("agent.cancel", { sessionId });
    interruptRequestedSessions.add(sessionId);
    // Keep queued entries visible, marked as cancelled instead of deleting the
    // queue. The interrupt stops the run so none of them will execute.
    if (cancelAllFollowUps(followUpQueues, sessionId) > 0) {
      renderComposerQueue();
    }
    if (state.activeSessionId === sessionId) {
      chat.appendNoticeEvent({
        name: "interrupt",
        text: t(
          "composer.interrupt.notice",
          "Interrupt requested: the in-flight stream was stopped and the agent will report.",
        ),
      });
    }
    showToast(t("composer.interrupt.toast", "Interrupt requested"));
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  } finally {
    interruptPendingSessions.delete(sessionId);
    renderActivity();
  }
}

function updateComposerHint() {
  const hint = $("composer-hint");
  const input = $("composer-input");
  if (input) {
    input.placeholder = state.activeSessionId
      ? t(
          "composer.placeholder",
          "Message the supervisor or type / for commands…  Enter to send, Ctrl+Enter to queue, Shift+Enter for a newline",
        )
      : canAutoCreateSession()
        ? t(
            "composer.placeholder.autoCreate",
            "Type a message to start a new session…",
          )
        : t("composer.placeholder.noSession", "No session");
  }
  if (!rpc.available) hint.textContent = "Native bridge unavailable";
  else if (!state.activeSessionId)
    hint.textContent = canAutoCreateSession()
      ? t("composer.hint.autoCreate", "Send a message to start a new session")
      : "Select a session";
  else if (isActiveRunInProgress())
    hint.textContent = t(
      "composer.hint.running",
      "Running… Interrupt to stop · Add queue / Steer to inject",
    );
  else hint.textContent = t(
    "composer.hint.idle",
    "Enter to send · Ctrl+Enter to queue · Shift+Enter for a newline",
  );
}

function jumpTo(kind) {
  const flat = flattenVisibleSessionTree(state.leftTree?.groups || []).filter(
    (row) => row.type === "session",
  );
  const candidates = flat.filter((row) =>
    kind === "attention" ? row.session.subtreeAttention : row.session.subtreeUnread,
  );
  if (candidates.length === 0) {
    showToast(kind === "attention" ? "Nothing needs attention" : "No unread sessions");
    return;
  }
  jumpCursor = (jumpCursor + 1) % candidates.length;
  const target = candidates[jumpCursor].session;
  expandAncestors(target);
  selectSession(target.id);
}

function expandAncestors(session) {
  let changed = false;
  let cursor = session;
  while (cursor) {
    if (cursor.parentId) {
      if (state.collapsedSessions.delete(cursor.parentId)) changed = true;
      cursor = state.leftTree?.byId.get(cursor.parentId) || null;
    } else {
      if (state.collapsedProjects.delete(cursor.projectId)) changed = true;
      cursor = null;
    }
  }
  if (changed) {
    saveCollapsed();
    renderAll();
  }
}

// ---------------------------------------------------------------------------
// Menus for Projects and Sessions
// ---------------------------------------------------------------------------

function projectMenu(group, anchor, action = "") {
  const project = state.projects.find((item) => item.id === group.id);
  if (!project) {
    openMenu(anchor, [
      { heading: group.title },
      {
        label: t("project.menu.new", "New group…"),
        onSelect: () => createProjectInline(),
      },
    ]);
    return;
  }
  if (action === "pin") {
    call("project.pin", { projectId: project.id, pinned: !project.pinned })
      .then(() => refreshSessionsDebounced())
      .catch((error) => showToast(describeError(error), { kind: "error" }));
    return;
  }
  const otherProjects = state.projects.filter((item) => item.id !== project.id);
  openMenu(anchor, [
    { heading: `${project.title} · ${project.id}` },
    {
      label: t("project.menu.viewGraph", "View session graph"),
      icon: "◉",
      onSelect: () => {
        rightTabs.activate("graph");
        graphView.setProjectFilter(project.id);
      },
    },
    {
      label: project.pinned
        ? t("project.menu.unpin", "Unpin group")
        : t("project.menu.pin", "Pin group"),
      icon: "★",
      onSelect: () =>
        call("project.pin", { projectId: project.id, pinned: !project.pinned })
          .then(() => refreshSessionsDebounced())
          .catch((error) => showToast(describeError(error), { kind: "error" })),
    },
    {
      label: t("project.menu.settings", "Group Settings…"),
      icon: "⚙",
      onSelect: () => openProjectSettingsDialog(project),
    },
    {
      label: t("project.menu.rename", "Rename…"),
      icon: "✎",
      onSelect: () => renameProjectInline(group),
    },
    ...(otherProjects.length
      ? [
          {
            label: t("project.menu.merge", "Merge into…"),
            icon: "⇄",
            submenu: otherProjects.map((other) => ({
              label: other.title,
              hint: other.id,
              onSelect: () =>
                call("project.merge", { sourceId: project.id, targetId: other.id })
                  .then(() => refreshSessionsDebounced())
                  .catch((error) => showToast(describeError(error), { kind: "error" })),
            })),
          },
        ]
      : []),
    {
      label: t("project.menu.archive", "Archive group"),
      icon: "⌫",
      danger: true,
      onSelect: () =>
        call("project.archive", { projectId: project.id })
          .then(() => refreshSessionsDebounced())
          .catch((error) => showToast(describeError(error), { kind: "error" })),
    },
    "separator",
    {
      label: t("project.menu.new", "New group…"),
      icon: "＋",
      onSelect: () => createProjectInline(),
    },
  ]);
}

function renameProjectInline(group) {
  const container = $("session-tree");
  const form = h(
    "form",
    { class: "inline-form" },
    h("input", {
      type: "text",
      class: "text-input",
      value: group.title,
      "aria-label": t("project.form.title", "Group title"),
    }),
    h("button", {
      type: "submit",
      class: "small primary",
      text: t("project.form.rename", "Rename"),
    }),
    h("button", {
      type: "button",
      class: "small ghost",
      text: t("common.cancel", "Cancel"),
    }),
  );
  const [input, , cancel] = [form.querySelector("input"), null, form.querySelectorAll("button")[1]];
  cancel.addEventListener("click", () => form.remove());
  form.addEventListener("submit", async (event) => {
    event.preventDefault();
    const title = input.value.trim();
    form.remove();
    if (!title || title === group.title) return;
    try {
      await call("project.update", { projectId: group.id, title });
      await refreshSessionsNow();
    } catch (error) {
      showToast(describeError(error), { kind: "error" });
    }
  });
  container.prepend(form);
  input.focus();
  input.select();
}

function createProjectInline() {
  const container = $("session-tree");
  const form = h(
    "form",
    { class: "inline-form" },
    h("input", {
      type: "text",
      class: "text-input",
      placeholder: t("project.form.newPlaceholder", "New group title"),
      "aria-label": t("project.form.newPlaceholder", "New group title"),
    }),
    h("button", {
      type: "submit",
      class: "small primary",
      text: t("project.form.create", "Create"),
    }),
    h("button", {
      type: "button",
      class: "small ghost",
      text: t("common.cancel", "Cancel"),
    }),
  );
  const input = form.querySelector("input");
  form.querySelectorAll("button")[1].addEventListener("click", () => form.remove());
  form.addEventListener("submit", async (event) => {
    event.preventDefault();
    const title = input.value.trim();
    if (!title) return;
    form.remove();
    try {
      await call("project.create", { title });
      await refreshSessionsNow();
    } catch (error) {
      showToast(describeError(error), { kind: "error" });
    }
  });
  container.prepend(form);
  input.focus();
}

function renameSessionDialog(session) {
  formModal({
    title: t("session.rename.title", "Rename session"),
    subtitle: session.id,
    submitLabel: t("session.rename.submit", "Rename"),
    fields: [
      {
        name: "title",
        label: t("session.rename.field", "Title"),
        type: "text",
        required: true,
        value: session.title || "",
      },
    ],
    onSubmit: async (values) => {
      const title = String(values.title || "").trim();
      if (!title || title === session.title) return;
      await call("session.rename", { sessionId: session.id, title });
      await refreshSessionsNow();
      if (state.activeSessionId === session.id) {
        const detail = await attempt("session.get", { sessionId: session.id });
        if (detail.ok) {
          state.activeSession = detail.value;
          chat.setTitle(
            detail.value.info?.purpose || detail.value.session?.title || title,
            sessionMetaSummary(),
          );
          renderHeader();
        }
      }
      showToast(
        t("session.rename.toast", "Renamed session to \"{title}\"").replace(
          "{title}",
          title,
        ),
      );
    },
  });
}

function settleTransformEvent(params = {}) {
  const eventType = String(params.type || "");
  const transformId = String(
    params.translationId ||
      params.translation_id ||
      params.paraphraseId ||
      params.paraphrase_id ||
      params.proofreadId ||
      params.proofread_id ||
      "",
  );
  if (!transformId) return;
  const failed = eventType.endsWith("_failed");
  const result = failed
    ? {
        ok: false,
        error: String(params.error || t("chat.translation.failed", "Translation failed")),
      }
    : {
        ok: true,
        text: String(
          params.text ||
            params.translation ||
            params.paraphrase ||
            params.proofread ||
            params.corrected ||
            "",
        ),
      };
  const pending = pendingTransforms.get(transformId);
  if (!pending) {
    earlyTransformResults.set(transformId, result);
    return;
  }
  pendingTransforms.delete(transformId);
  if (pending.timer) window.clearTimeout(pending.timer);
  if (!result.ok) {
    pending.reject(new Error(result.error));
    return;
  }
  pending.resolve(result.text);
}

function sessionTextLlmParams(extra = {}) {
  const allPrefs = state.sessionPrefs || loadSessionPrefs();
  const pref = allPrefs[state.activeSessionId] || {};
  const params = {
    sessionId: state.activeSessionId,
    ...extra,
  };
  const provider = pref.provider || state.selectedProvider || "";
  if (provider) params.provider = provider;
  const model =
    pref.model ||
    state.selectedModel ||
    state.activeSession?.execution?.model ||
    state.activeSession?.model ||
    state.providerConfig?.model ||
    state.workspace?.model ||
    "";
  if (model && model !== "default") params.model = model;
  if (pref.apiKeySpec) params.apiKeySpec = pref.apiKeySpec;
  return params;
}

async function requestTextTransform(
  method,
  idField,
  idSnakeField,
  params,
  { failureMessage, timeoutMessage },
) {
  // The RPC starts the text transform asynchronously and returns immediately;
  // the result arrives later as a session.*_done / *_failed event.
  const result = await call(method, params, { timeoutMs: 15000 });
  const transformId = String(result?.[idField] || result?.[idSnakeField] || "");
  if (!transformId) {
    return String(
      result?.text ||
        result?.translation ||
        result?.paraphrase ||
        result?.proofread ||
        result?.corrected ||
        "",
    );
  }
  const early = earlyTransformResults.get(transformId);
  if (early) {
    earlyTransformResults.delete(transformId);
    if (!early.ok) throw new Error(early.error);
    return early.text;
  }
  return await new Promise((resolve, reject) => {
    const timer = window.setTimeout(() => {
      pendingTransforms.delete(transformId);
      reject(new Error(timeoutMessage));
    }, 120000);
    pendingTransforms.set(transformId, { resolve, reject, timer });
  });
}

async function translateChatWithSessionLlm(text) {
  const value = String(text || "").trim();
  if (!value) return "";
  const params = sessionTextLlmParams({
    text: value,
    targetLanguage: loadChatDisplaySettings().translationLanguage,
  });
  return await requestTextTransform(
    "session.translate_text",
    "translationId",
    "translation_id",
    params,
    {
      failureMessage: t("chat.translation.failed", "Translation failed"),
      timeoutMessage: t("chat.translation.timeout", "Translation timed out"),
    },
  );
}

async function paraphraseChatWithSessionLlm(text) {
  const value = String(text || "").trim();
  if (!value) return "";
  const params = sessionTextLlmParams({
    text: value,
    // The paraphrase also translates the reply into the configured language.
    targetLanguage: loadChatDisplaySettings().translationLanguage,
  });
  return await requestTextTransform(
    "session.paraphrase_text",
    "paraphraseId",
    "paraphrase_id",
    params,
    {
      failureMessage: t("chat.paraphrase.failed", "Paraphrase failed"),
      timeoutMessage: t("chat.paraphrase.timeout", "Paraphrase timed out"),
    },
  );
}

async function proofreadPromptWithSessionLlm(text) {
  const value = String(text || "").trim();
  if (!value) return "";
  const params = sessionTextLlmParams({ text: value });
  return await requestTextTransform(
    "session.proofread_text",
    "proofreadId",
    "proofread_id",
    params,
    {
      failureMessage: t(
        "composer.proofread.failed",
        "Prompt proofreading failed",
      ),
      timeoutMessage: t(
        "composer.proofread.timeout",
        "Prompt proofreading timed out",
      ),
    },
  );
}

async function nameSessionWithLlm(session) {
  if (!session?.id) return;
  showToast(t("session.llmName.working", "LLM is naming the session…"), {
    kind: "info",
  });
  try {
    const allPrefs = state.sessionPrefs || loadSessionPrefs();
    const pref = allPrefs[session.id] || {};
    const params = { sessionId: session.id };
    const isActive = state.activeSessionId === session.id;
    const provider = pref.provider || state.selectedProvider || "";
    if (provider) params.provider = provider;
    const model =
      pref.model ||
      state.selectedModel ||
      (isActive
        ? state.activeSession?.execution?.model || state.activeSession?.model
        : "") ||
      state.providerConfig?.model ||
      state.workspace?.model ||
      "";
    if (model && model !== "default") params.model = model;
    if (pref.apiKeySpec) params.apiKeySpec = pref.apiKeySpec;
    const result = await call("session.generate_title", params);
    const title = String(result?.title || result?.data?.title || "").trim();
    await refreshSessionsNow();
    if (state.activeSessionId === session.id) {
      const detail = await attempt("session.get", { sessionId: session.id });
      if (detail.ok) {
        state.activeSession = detail.value;
        chat.setTitle(
          detail.value.info?.purpose ||
            detail.value.session?.title ||
            title ||
            session.title,
          sessionMetaSummary(),
        );
        renderHeader();
      }
    }
    if (title) {
      showToast(
        t("session.llmName.toast", "Named session \"{title}\"").replace(
          "{title}",
          title,
        ),
      );
    }
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

async function summarizeSessionContext(session) {
  if (!session?.id) return;
  showToast(
    t("session.summarize.working", "Summarizing the session context…"),
    { kind: "info" },
  );
  try {
    const result = await call("session.summarize_context", {
      sessionId: session.id,
    });
    await refreshSessionsNow();
    if (state.activeSessionId === session.id) {
      await reloadActiveSessionEntries(session.id);
    }
    const before = Number(result?.tokensBefore);
    const after = Number(result?.tokensAfter);
    const message =
      Number.isFinite(before) && Number.isFinite(after) && before > 0
        ? t(
            "session.summarize.toast",
            "Context summarized ({before} → {after} tokens)",
          )
            .replace("{before}", String(before))
            .replace("{after}", String(after))
        : t("session.summarize.toastSimple", "Context summarized");
    showToast(message);
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

async function copySessionId(id = state.activeSessionId) {
  const sessionId = String(id || "").trim();
  if (!sessionId) return;
  const copied = await copyText(sessionId);
  showToast(
    copied
      ? t("session.copyId.copied", "Session ID copied") + `: ${sessionId}`
      : t("session.copyId.failed", "Failed to copy session ID"),
    { kind: copied ? "info" : "error" },
  );
}

async function attachSessionWorktree(session) {
  if (!session?.id) return;
  try {
    const result = await call("worktree.attach", {
      sessionId: session.id,
      carryChanges: true,
    });
    const worktree = result?.worktree || null;
    const cwd = result?.cwd || worktree?.worktree_path || "";
    if (cwd) {
      setSessionCwdPref(session.id, cwd);
    }
    await refreshSessionsNow();
    if (state.activeSessionId === session.id) {
      await reloadActiveSessionEntries(session.id);
    }
    showToast(
      t("worktree.attach.done", "Switched to Git worktree ({branch})").replace(
        "{branch}",
        worktree?.branch_name || "",
      ),
    );
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

async function detachSessionWorktree(session) {
  if (!session?.id) return;
  const info = sessionWorktreeInfo(session.id);
  if (!isWorktreeActive(info)) {
    showToast(t("worktree.notActive", "This session is not using a worktree"), {
      kind: "info",
    });
    return;
  }
  const status = await attempt("worktree.status", { sessionId: session.id });
  if (!status.ok) {
    showToast(describeError(status.error), { kind: "error" });
    return;
  }
  const dirty = Boolean(status.value?.dirty);
  const dirtyLabel = dirty
    ? ` · ${t("worktree.dirtyChanges", "{count} uncommitted change(s)").replace(
        "{count}",
        String(status.value?.changedFiles || 0),
      )}`
    : "";
  formModal({
    title: t("worktree.detach.title", "Return to standard repository"),
    subtitle: `${info.branch_name || ""}${dirtyLabel}`,
    submitLabel: t("worktree.detach.submit", "Switch to standard"),
    fields: [
      {
        name: "strategy",
        label: t("worktree.detach.strategy", "How to handle changes"),
        type: "select",
        value: "keep",
        options: [
          {
            value: "merge",
            label: t(
              "worktree.detach.merge",
              "Commit and merge into the base branch",
            ),
          },
          {
            value: "transfer",
            label: t(
              "worktree.detach.transfer",
              "Carry all changes into the parent repository",
            ),
          },
          {
            value: "keep",
            label: t(
              "worktree.detach.keep",
              "Remove the worktree and keep the branch",
            ),
          },
          {
            value: "discard",
            label: t(
              "worktree.detach.discard",
              "Discard all changes and remove the branch",
            ),
          },
        ],
        hint: t(
          "worktree.detach.hint",
          "The session cwd is moved back to the parent repository before the worktree is removed.",
        ),
      },
    ],
    onSubmit: async (values) => {
      const result = await call("worktree.detach", {
        sessionId: session.id,
        strategy: values.strategy,
      });
      const cwd = result?.cwd || info.repo_root || "";
      if (cwd) {
        setSessionCwdPref(session.id, cwd);
      }
      await refreshSessionsNow();
      if (state.activeSessionId === session.id) {
        await reloadActiveSessionEntries(session.id);
      }
      showToast(t("worktree.detach.done", "Switched to standard repository"));
    },
  });
}

async function closeSessionWorktree(session) {
  if (!session?.id) return;
  const info = sessionWorktreeInfo(session.id);
  if (!isWorktreeActive(info)) {
    showToast(t("worktree.notActive", "This session is not using a worktree"), {
      kind: "info",
    });
    return;
  }
  const status = await attempt("worktree.status", { sessionId: session.id });
  if (!status.ok) {
    showToast(describeError(status.error), { kind: "error" });
    return;
  }
  const dirty = Boolean(status.value?.dirty);
  const finishClose = async (result) => {
    const cwd = result?.cwd || info.repo_root || "";
    if (cwd) {
      setSessionCwdPref(session.id, cwd);
    }
    await refreshSessionsNow();
    if (state.activeSessionId === session.id) {
      await reloadActiveSessionEntries(session.id);
    }
    showToast(t("worktree.close.done", "Worktree closed and cleaned up"));
  };
  if (dirty) {
    const dirtyLabel = t(
      "worktree.dirtyChanges",
      "{count} uncommitted change(s)",
    ).replace("{count}", String(status.value?.changedFiles || 0));
    formModal({
      title: t("worktree.close.title", "Close worktree"),
      subtitle: `${info.branch_name || ""} · ${dirtyLabel}`,
      submitLabel: t("worktree.close.submit", "Close worktree"),
      fields: [
        {
          name: "action",
          label: t("worktree.close.action", "Handle uncommitted changes"),
          type: "select",
          value: "commit",
          options: [
            {
              value: "commit",
              label: t("worktree.close.commit", "Commit changes to the branch"),
            },
            {
              value: "stash",
              label: t("worktree.close.stash", "Stash changes and close"),
            },
            {
              value: "discard",
              label: t("worktree.close.discard", "Discard changes and close"),
            },
          ],
        },
      ],
      onSubmit: async (values) => {
        let result;
        try {
          result = await call("worktree.close", {
            sessionId: session.id,
            action: values.action,
          });
        } catch (error) {
          throw new Error(describeError(error));
        }
        await finishClose(result);
      },
    });
    return;
  }
  const confirmed = await confirmDialog({
    title: t("worktree.close.title", "Close worktree"),
    message: t(
      "worktree.close.cleanMessage",
      "Remove the worktree directory and delete the branch if it is merged?",
    ),
    confirmLabel: t("worktree.close.submit", "Close worktree"),
    danger: true,
  });
  if (!confirmed) return;
  try {
    const result = await call("worktree.close", {
      sessionId: session.id,
      action: "",
    });
    await finishClose(result);
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

async function checkOrphanWorktrees() {
  const res = await attempt("worktree.orphans");
  if (!res.ok) return;
  const orphans = res.value?.orphans || [];
  if (orphans.length === 0) return;
  const details = orphans
    .map(
      (item) =>
        `- ${item.worktree_path}${item.branch_name ? ` (${item.branch_name})` : ""}`,
    )
    .join("\n");
  const confirmed = await confirmDialog({
    title: t("worktree.orphans.title", "Orphaned worktrees found"),
    message: t(
      "worktree.orphans.message",
      "{count} worktree(s) are not linked to any active session. Remove them?",
    ).replace("{count}", String(orphans.length)),
    details,
    confirmLabel: t("worktree.orphans.confirm", "Remove orphaned worktrees"),
    danger: true,
  });
  if (!confirmed) return;
  try {
    await call("worktree.prune", { orphans });
    showToast(
      t("worktree.orphans.done", "Removed {count} orphaned worktree(s)").replace(
        "{count}",
        String(orphans.length),
      ),
    );
    await refreshSessionsNow();
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

function sessionMenu(session, anchor) {
  const pinned = Boolean(session.pinned);
  const worktree = sessionWorktreeInfo(session.id);
  const worktreeActive = isWorktreeActive(worktree);
  const projectChoices = [
    {
      label: t("session.menu.unclassified", "Unclassified"),
      hint: t("session.menu.workspaceRoot", "workspace root"),
      onSelect: () => moveSession(session.id, { projectId: "" }),
    },
    ...state.projects.map((project) => ({
      label: project.title,
      hint: project.id,
      onSelect: () => moveSession(session.id, { projectId: project.id }),
    })),
  ];
  // A child carries no projectId of its own; the RPC list reports the
  // effective (inherited) one, so unparenting keeps the session in place.
  const effectiveProject =
    state.sessions.find((item) => item.sessionId === session.id)?.projectId ||
    session.projectId ||
    "";
  const parentChoices = [
    {
      label: t("session.menu.noParent", "No parent (group root)"),
      hint: effectiveProject || t("session.menu.workspaceRoot", "workspace root"),
      onSelect: () => moveSession(session.id, { projectId: effectiveProject }),
    },
    ...state.sessions
      .filter((item) => item.sessionId !== session.id)
      .slice(0, 40)
      .map((item) => ({
        label: truncate(item.purpose || item.sessionId, 30),
        hint: item.sessionId,
        onSelect: () => moveSession(session.id, { parentSessionId: item.sessionId }),
      })),
  ];
  const connectChoices = state.sessions
    .filter((item) => item.sessionId !== session.id)
    .slice(0, 40)
    .map((item) => ({
      label: truncate(item.purpose || item.sessionId, 30),
      hint: item.sessionId,
      onSelect: () => runAction("session.connect", {
        fromSession: session.id,
        toSession: item.sessionId,
      }),
    }));
  const activeBranchCount =
    session.id === state.activeSessionId && state.activeBranchInfo
      ? Math.max(1, formatBranchList(state.activeBranchInfo).length)
      : 1;

  openMenu(anchor, [
    { heading: truncate(session.title, 40) },
    {
      label: t("session.menu.open", "Open"),
      icon: "↗",
      onSelect: () => selectSession(session.id),
    },
    {
      label: t("session.copyId", "Copy session ID"),
      icon: "⧉",
      hint: session.id,
      onSelect: () => copySessionId(session.id),
    },
    {
      label: t("session.menu.rename", "Rename…"),
      icon: "✎",
      onSelect: () => renameSessionDialog(session),
    },
    {
      label: t("session.menu.llmName", "Name session with LLM"),
      icon: "✨",
      onSelect: () => nameSessionWithLlm(session),
    },
    {
      label: t("session.menu.summarize", "Summarize context"),
      icon: "⤓",
      onSelect: () => summarizeSessionContext(session),
    },
    ...(worktreeActive
      ? [
          {
            label: t("session.menu.worktree", "Git worktree"),
            icon: "⎇",
            hint: worktree?.branch_name || "",
            submenu: [
              {
                label: t(
                  "session.menu.worktree.copyPath",
                  "Copy worktree path",
                ),
                icon: "⧉",
                hint: worktree?.worktree_path || "",
                onSelect: async () => {
                  const copied = await copyText(worktree.worktree_path || "");
                  showToast(
                    copied
                      ? t("worktree.pathCopied", "Worktree path copied")
                      : t("worktree.copyFailed", "Copy failed"),
                    { kind: copied ? "info" : "error" },
                  );
                },
              },
              {
                label: t(
                  "session.menu.worktree.copyBranch",
                  "Copy branch name",
                ),
                icon: "⎇",
                hint: worktree?.branch_name || "",
                onSelect: async () => {
                  const copied = await copyText(worktree.branch_name || "");
                  showToast(
                    copied
                      ? t("worktree.branchCopied", "Branch name copied")
                      : t("worktree.copyFailed", "Copy failed"),
                    { kind: copied ? "info" : "error" },
                  );
                },
              },
              {
                label: t(
                  "session.menu.worktree.reveal",
                  "Show worktree in Explorer",
                ),
                icon: "📂",
                onSelect: async () => {
                  const reveal = await attempt("gui.fs.reveal", {
                    path: worktree.worktree_path || "",
                  });
                  if (!reveal.ok || reveal.value?.ok === false) {
                    showToast(
                      describeError(
                        reveal.error ||
                          reveal.value?.error ||
                          "Failed to open file manager",
                      ),
                      { kind: "error" },
                    );
                  }
                },
              },
              "separator",
              {
                label: t(
                  "session.menu.worktree.detach",
                  "Return to standard repository…",
                ),
                icon: "⇱",
                onSelect: () => detachSessionWorktree(session),
              },
              {
                label: t(
                  "session.menu.worktree.close",
                  "Close worktree and clean up…",
                ),
                icon: "⌫",
                danger: true,
                onSelect: () => closeSessionWorktree(session),
              },
            ],
          },
        ]
      : [
          {
            label: t(
              "session.menu.worktree.attach",
              "Switch to Git worktree…",
            ),
            icon: "⎇",
            onSelect: () => attachSessionWorktree(session),
          },
        ]),
    {
      label: pinned
        ? t("session.menu.unpin", "Unpin session")
        : t("session.menu.pin", "Pin session"),
      icon: "★",
      onSelect: () => runAction("session.pin", { sessionId: session.id, pinned: !pinned }),
    },
    {
      label: t("session.menu.newChild", "New child session"),
      icon: "＋",
      onSelect: () => openNewSessionDialog({ parentSessionId: session.id }),
    },
    {
      label: t("session.menu.fork", "Fork session"),
      icon: "⑃",
      onSelect: () => openForkSessionDialog({ sessionId: session.id }),
    },
    ...(session.id === state.activeSessionId && state.activeSession?.activeLeaf
      ? [
          {
            label: t("session.menu.labelLeaf", "Label active leaf…"),
            icon: "🏷",
            onSelect: () => labelEntry(state.activeSession.activeLeaf),
          },
          {
            label: t(
              "session.menu.branches",
              "Switch branch… (`{count}`)",
            ).replace("{count}", String(activeBranchCount)),
            icon: "⑂",
            onSelect: () => openBranchSwitcherModal(),
          },
          {
            label: t("session.menu.pruneLeaf", "Prune active leaf…"),
            icon: "✂",
            onSelect: () => pruneEntry(state.activeSession.activeLeaf),
          },
        ]
      : []),
    "separator",
    {
      label: t("session.menu.moveProject", "Move to group…"),
      icon: "▣",
      submenu: projectChoices,
    },
    ...(session.parentId || session.parentSessionId
      ? [
          {
            label: t("session.menu.removeParent", "Remove from parent"),
            icon: "⇱",
            onSelect: () => moveSession(session.id, { projectId: effectiveProject }),
          },
        ]
      : []),
    {
      label: t("session.menu.changeParent", "Change parent…"),
      icon: "⑂",
      submenu: parentChoices,
    },
    ...(connectChoices.length
      ? [
          {
            label: t("session.menu.connect", "Connect to session…"),
            icon: "⇢",
            submenu: connectChoices,
          },
        ]
      : []),
    "separator",
    {
      label: t("session.menu.archive", "Archive session"),
      icon: "⌫",
      danger: true,
      onSelect: () => archiveSessionWithConfirmation(session),
    },
  ]);
}

async function archiveSessionAndEvacuate(
  session,
  { mode = "subtree", removedIds = new Set([session.id]), parentId = "", projectId = "" } = {},
) {
  const prevActiveId = String(state.activeSessionId || "");
  const prevTreeById = state.leftTree?.byId || null;
  const params =
    mode === "reparent"
      ? { sessionId: session.id, approved: true, parentSessionId: parentId }
      : { sessionId: session.id, approved: true };
  await call("session.archive", params);
  await refreshSessionsNow();
  if (removedIds.has(prevActiveId)) {
    const nextId = pickNextActiveSessionAfterArchive({
      activeSessionId: prevActiveId,
      targetSessionId: session.id,
      removedIds,
      treeById: prevTreeById,
      groups: state.leftTree?.groups || [],
      sessions: state.sessions || [],
      fallbackParentId: parentId,
      fallbackProjectId: projectId,
    });
    if (nextId) {
      await selectSession(nextId);
    } else {
      state.activeSessionId = "";
      state.activeSession = null;
      state.activeHarness = null;
      state.activeContextTokens = null;
      state.activeSessionLastTs = "";
      state.activeWorktreeStatus = null;
      state.activeBranchInfo = null;
      chat.clear();
      chat.setTitle("");
      renderAll();
    }
  }
  showToast(
    t("session.menu.archive.done", "Session archived"),
  );
}

async function archiveSessionWithConfirmation(session) {
  if (!session?.id) return;
  const treeById = state.leftTree?.byId || null;
  const node = treeById?.get(session.id) || session;
  const parentId = String(node.parentId ?? session.parentId ?? session.parentSessionId ?? "");
  const projectId = String(node.projectId ?? session.projectId ?? "");
  const targetActive =
    isSessionRunInProgress(session.id) || (Number(node.backgroundCount) || 0) > 0;
  const { descendants, activeDescendants } = collectDescendants(session.id, treeById);

  if (descendants.length === 0) {
    const ok = await confirmDialog({
      title: t("session.menu.archive.title", "Archive {id}?").replace(
        "{id}",
        session.id,
      ),
      message: t(
        "session.menu.archive.message",
        "The session disappears from the tree; its log stays on disk.",
      ),
      details: targetActive
        ? t(
            "session.menu.archive.runningWarning",
            "Warning: an agent or background task is currently running in this session. Consider stopping it before archiving.",
          )
        : null,
      confirmLabel: t("session.menu.archive.confirm", "Archive"),
      danger: true,
    });
    if (!ok) return;
    try {
      await archiveSessionAndEvacuate(session, {
        mode: "subtree",
        removedIds: new Set([session.id]),
        parentId,
        projectId,
      });
    } catch (error) {
      showToast(describeError(error), { kind: "error" });
    }
    return;
  }

  const previewLimit = 5;
  const previewTitles = descendants
    .slice(0, previewLimit)
    .map((item) => `• ${item.title}`);
  if (descendants.length > previewLimit) {
    previewTitles.push(
      t("session.menu.archive.descendantsMore", "… and {count} more").replace(
        "{count}",
        String(descendants.length - previewLimit),
      ),
    );
  }
  const warningParts = [
    t(
      "session.menu.archive.descendantsSummary",
      "This session has {count} child/descendant session(s):\n{list}",
    )
      .replace("{count}", String(descendants.length))
      .replace("{list}", previewTitles.join("\n")),
  ];
  if (targetActive || activeDescendants.length > 0) {
    warningParts.push(
      t(
        "session.menu.archive.descendantsRunningWarning",
        "Warning: {count} running session(s) or background task(s) are active in this subtree.",
      ).replace(
        "{count}",
        String((targetActive ? 1 : 0) + activeDescendants.length),
      ),
    );
  }

  formModal({
    title: t("session.menu.archive.title", "Archive {id}?").replace(
      "{id}",
      session.id,
    ),
    subtitle: warningParts.join("\n\n"),
    submitLabel: t("session.menu.archive.confirm", "Archive"),
    fields: [
      {
        name: "mode",
        label: t("session.menu.archive.modeLabel", "Child sessions"),
        type: "select",
        value: "reparent",
        options: [
          {
            value: "reparent",
            label: t(
              "session.menu.archive.modeReparent",
              "Keep {count} child session(s) (promote to parent / group root)",
            ).replace("{count}", String(descendants.length)),
          },
          {
            value: "subtree",
            label: t(
              "session.menu.archive.modeSubtree",
              "Archive this session and all {count} descendant(s) together",
            ).replace("{count}", String(descendants.length)),
          },
        ],
      },
    ],
    onSubmit: async (values) => {
      const mode = values.mode === "subtree" ? "subtree" : "reparent";
      const removedIds = new Set([session.id]);
      if (mode === "subtree") {
        for (const item of descendants) removedIds.add(item.id);
      }
      await archiveSessionAndEvacuate(session, {
        mode,
        removedIds,
        parentId,
        projectId,
      });
    },
  });
}

async function moveSession(sessionId, target) {
  try {
    await call("session.move", { sessionId, approved: true, ...target });
    await refreshSessionsNow();
    if (state.activeSessionId === sessionId) await selectSession(sessionId, { seen: false });
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

async function saveGraphLayout(sessionId, layout) {
  if (!rpc.available || !sessionId) return;
  try {
    const params =
      layout && Number.isFinite(layout.layoutX) && Number.isFinite(layout.layoutY)
        ? { sessionId, layoutX: layout.layoutX, layoutY: layout.layoutY }
        : { sessionId, reset: true };
    await call("session.layout", params);
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

async function resetGraphLayout() {
  if (!rpc.available) return;
  try {
    await call("session.layout", { reset: true });
    await refreshSessionsNow();
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

// Edge semantics (design §6.0.3): an edge hands versioned output from the
// upstream port to the downstream port; `when` decides which versions go.
const EDGE_WHEN_OPTIONS = [
  { value: "every_publish", label: "Every publish (full value first, then diffs)" },
  { value: "manual", label: "Manual (only when sent explicitly)" },
  { value: "decision:", label: "When the output carries a decision key…" },
  { value: "artifact:", label: "When an output artifact matches a glob…" },
];

function edgeWhenParts(when) {
  const text = String(when || "every_publish");
  const normalized = text === "first_publish" ? "every_publish" : text;
  if (normalized.startsWith("decision:")) return { kind: "decision:", arg: normalized.slice(9) };
  if (normalized.startsWith("artifact:")) return { kind: "artifact:", arg: normalized.slice(9) };
  return { kind: normalized, arg: "" };
}

function edgeWhenLabel(when) {
  return when === "first_publish" ? "every_publish (legacy)" : when || "every_publish";
}

function historyPreview(value, max = 160) {
  let text = "";
  if (typeof value === "string") {
    text = value;
  } else {
    try {
      text = JSON.stringify(value);
    } catch {
      text = String(value);
    }
  }
  text = String(text || "").replace(/\s+/g, " ").trim();
  return codePointLength(text) > max
    ? `${sliceCodePoints(text, 0, max)}…`
    : text;
}

function historyPayload(value) {
  if (typeof value === "string") return value;
  try {
    return JSON.stringify(value, null, 2);
  } catch {
    return String(value);
  }
}

function historyTimestamp(ts) {
  if (!ts) return "–";
  const date = new Date(ts);
  return Number.isNaN(date.getTime()) ? String(ts) : date.toLocaleString();
}

function edgeOutputValue(entry, port) {
  const output = entry?.output;
  if (!output || typeof output !== "object") {
    return { present: false, value: null };
  }
  if (
    output.ports &&
    typeof output.ports === "object" &&
    Object.prototype.hasOwnProperty.call(output.ports, port)
  ) {
    return { present: true, value: output.ports[port] };
  }
  if (Object.prototype.hasOwnProperty.call(output, port)) {
    return { present: true, value: output[port] };
  }
  return { present: false, value: null };
}

// Shows the versioned output/input timeline for one graph edge.  The data is
// read from the two session transcripts, so it survives restarts and includes
// every publish/delivery, not just the latest graph values.
function showEdgeHistory(edge) {
  const fromPort = String(edge.fromPort || "summary").replace(/^out\./, "");
  const toPort = String(edge.toPort || "instructions").replace(/^in\./, "");
  const label = `${edge.fromSession}.out.${fromPort} → ${edge.toSession}.in.${toPort}`;
  const summary = h("div", { class: "io-history-summary", text: "Loading…" });
  const list = h("div", { class: "io-history-list" });
  const body = h(
    "div",
    { class: "io-history" },
    edge.broken
      ? h("div", {
          class: "io-history-warning",
          text: `This connection is broken: ${edge.brokenReason || "unknown reason"}`,
        })
      : null,
    summary,
    list,
  );

  openModal({
    title: "Session I/O history",
    subtitle: `${label} · ${edgeWhenLabel(edge.when)}`,
    body,
    width: "min(1100px, 94vw)",
    actions: [
      {
        label: "Refresh",
        className: "ghost small",
        onSelect: () => load(),
      },
      { label: "Close", className: "primary small", value: "close" },
    ],
  });

  async function load() {
    summary.textContent = "Loading…";
    list.replaceChildren();
    const [outResult, inResult] = await Promise.all([
      attempt("session.read", {
        sessionId: edge.fromSession,
        types: ["session_output"],
        limit: 200,
      }),
      attempt("session.read", {
        sessionId: edge.toSession,
        types: ["session_input"],
        limit: 200,
      }),
    ]);
    if (!outResult.ok || !inResult.ok) {
      summary.textContent = "Failed to load session history";
      showToast(
        describeError(outResult.error || inResult.error),
        { kind: "error" },
      );
      return;
    }

    const outputs = [];
    for (const entry of outResult.value?.entries || []) {
      const found = edgeOutputValue(entry, fromPort);
      if (!found.present) continue;
      outputs.push({
        direction: "out",
        version: Number(entry.version) || 0,
        ts: entry.ts || "",
        value: found.value,
        entry,
      });
    }
    const inputs = [];
    for (const entry of inResult.value?.entries || []) {
      if (entry.fromSession !== edge.fromSession) continue;
      const port = String(entry.port || "");
      if (
        port !== `in.${toPort}` &&
        port !== toPort &&
        port !== `in.in.${toPort}`
      ) {
        continue;
      }
      inputs.push({
        direction: "in",
        version: Number(entry.version) || 0,
        ts: entry.ts || "",
        content: entry.content || "",
        entry,
      });
    }

    const items = [...outputs, ...inputs].sort((a, b) =>
      String(b.ts).localeCompare(String(a.ts)),
    );
    const outTotal = Number(outResult.value?.matched) || outputs.length;
    const inTotal = Number(inResult.value?.matched) || inputs.length;
    summary.textContent =
      `${outputs.length} publishes / ${inputs.length} deliveries` +
      (outTotal > outputs.length || inTotal > inputs.length
        ? " (showing recent entries)"
        : "");
    if (items.length === 0) {
      list.append(
        h("div", {
          class: "io-history-empty",
          text: "No publishes or deliveries recorded for this connection yet.",
        }),
      );
      return;
    }

    for (const item of items) {
      const isOutput = item.direction === "out";
      const value = isOutput ? item.value : item.content;
      const attachments = isOutput
        ? Array.isArray(item.entry.output?.attachments)
          ? item.entry.output.attachments
          : []
        : Array.isArray(item.entry.attachments)
          ? item.entry.attachments
          : [];
      const meta = h(
        "div",
        { class: "io-history-meta" },
        h("span", {
          class: "io-history-port",
          text: isOutput ? `out.${fromPort}` : `in.${toPort}`,
        }),
        isOutput
          ? null
          : h("span", {
              class: "io-history-peer",
              text: `from ${item.entry.fromSession || "?"}`,
            }),
        isOutput
          ? null
          : h("span", {
              class: `chip ${item.entry.diff ? "warn" : "muted"}`,
              text: item.entry.diff ? "diff" : "full",
            }),
        !isOutput && item.entry.usedVersion != null
          ? h("span", {
              class: "io-history-used",
              text: `used v${item.entry.usedVersion}`,
            })
          : null,
        attachments.length > 0
          ? h("span", {
              class: "io-history-attachments",
              title: attachments.join("\n"),
              text: `📎 ${attachments.length}`,
            })
          : null,
      );
      list.append(
        h(
          "div",
          { class: `io-history-row ${item.direction}` },
          h("span", {
            class: "io-history-badge",
            text: isOutput ? "OUT" : "IN",
          }),
          h("span", {
            class: "io-history-version",
            text: `v${item.version || "?"}`,
          }),
          h("span", {
            class: "io-history-time",
            text: historyTimestamp(item.ts),
          }),
          h(
            "div",
            { class: "io-history-main" },
            meta,
            h(
              "details",
              { class: "io-history-details" },
              h("summary", { text: historyPreview(value) }),
              h(
                "pre",
                { class: "io-history-payload" },
                h("code", { text: historyPayload(value) }),
              ),
            ),
          ),
        ),
      );
    }
  }

  load();
}

function editGraphEdge(edge, anchor) {
  const label = `${edge.fromSession}.${edge.fromPort || "out"} → ${edge.toSession}.${edge.toPort || "in"}`;
  const ports = {
    fromSession: edge.fromSession,
    toSession: edge.toSession,
    ...(edge.fromPort ? { fromPort: edge.fromPort } : {}),
    ...(edge.toPort ? { toPort: edge.toPort } : {}),
  };
  const editWhen = () => {
    const current = edgeWhenParts(edge.when);
    formModal({
      title: "Edit connection",
      subtitle: label,
      submitLabel: "Save",
      fields: [
        { name: "kind", label: "Deliver", type: "select", value: current.kind, options: EDGE_WHEN_OPTIONS },
        {
          name: "arg",
          label: "Key / glob",
          value: current.arg,
          placeholder: "approved  or  docs/**/*.md",
          visibleWhen: (values) => values.kind.endsWith(":"),
          required: true,
        },
      ],
      onSubmit: async (values) => {
        const when = values.kind.endsWith(":") ? `${values.kind}${values.arg.trim()}` : values.kind;
        // connect() on an existing edge updates its `when` in place.
        await call("session.connect", { ...ports, when, approved: true });
        await refreshSessionsNow();
      },
    });
  };
  const disconnect = async () => {
    const ok = await confirmDialog({
      title: "Disconnect sessions?",
      message: label,
      confirmLabel: "Disconnect",
      danger: true,
    });
    if (ok) runAction("session.disconnect", { ...ports, approved: true });
  };
  if (!anchor) return editWhen();
  openMenu(anchor, [
    { heading: `${label} · ${edgeWhenLabel(edge.when)}` },
    {
      label: "I/O history…",
      icon: "🕘",
      onSelect: () => showEdgeHistory(edge),
    },
    { label: "Edit delivery condition…", icon: "✎", onSelect: editWhen },
    { label: "Disconnect", icon: "✂", danger: true, onSelect: disconnect },
  ]);
}

async function runAction(method, params) {
  try {
    await call(method, params);
    await refreshSessionsNow();
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

function autoSessionPurpose(text) {
  const line =
    String(text || "")
      .split(/\r?\n/)
      .map((item) => item.trim())
      .find((item) => item.length > 0) || "";
  if (!line) return t("newSession.defaultTitle", "New session");
  return codePointLength(line) > 60
    ? `${sliceCodePoints(line, 0, 57)}…`
    : line;
}

function canAutoCreateSession() {
  if (!rpc.available) return false;
  if (state.agentStatus && state.agentStatus.configured === false) return false;
  return Boolean(state.selectedProvider || state.providerConfig?.providerKind);
}

// Chat-first flow: with a provider selected, the first message creates a
// session instead of forcing the user through the New Session dialog.
async function autoCreateSessionForChat(text) {
  if (!canAutoCreateSession()) {
    showToast(
      t(
        "session.autoCreate.unavailable",
        "Select a provider or create a session first",
      ),
      { kind: "info" },
    );
    return false;
  }
  const workspace = state.workspace?.workspace || "";
  const provider =
    state.selectedProvider || state.providerConfig?.providerKind || "";
  const model = state.selectedModel || state.providerConfig?.model || "";
  const id = await createSession({
    purpose: autoSessionPurpose(text),
    cwd: workspace,
    folders: workspace ? [workspace] : [],
    harness: sessionHarnessId(),
    provider,
    model,
  });
  if (!id) return false;
  showToast(t("session.autoCreate.created", "Started a new session"));
  return true;
}

async function createSession({
  parentSessionId = "",
  projectId,
  purpose = t("newSession.defaultTitle", "New session"),
  cwd = "",
  folders = [],
  harness = "coding",
  writableDir = "",
  provider = "",
  model = "",
  apiKeySpec = "",
  message = "",
  useWorktree = false,
}) {
  const cleanFolders = [
    ...new Set(
      (Array.isArray(folders) && folders.length > 0 ? folders : [cwd])
        .map((item) => String(item || "").trim())
        .filter(Boolean),
    ),
  ];
  const primaryCwd = cleanFolders[0] || cwd || state.workspace?.workspace || "";
  const defaultProvider =
    state.selectedProvider || state.providerConfig?.providerKind || "";
  const harnessId = String(harness || "coding").toLowerCase();
  const params = { purpose, harness: harnessId };
  if (parentSessionId) params.parentSessionId = parentSessionId;
  else if (projectId !== undefined) params.projectId = projectId;
  if (primaryCwd) params.cwd = primaryCwd;
  if (cleanFolders.length > 0) params.folders = cleanFolders;
  if (provider) params.provider = provider;
  if (model) params.model = model;
  if (apiKeySpec) params.apiKeySpec = apiKeySpec;
  if (message) params.message = message;
  if (useWorktree) params.useWorktree = true;
  try {
    const result = await call("session.create", params);
    const worktree = result?.data?.worktree || null;
    const worktreePath = worktree?.worktree_path || "";
    const effectiveCwd = worktreePath || result?.data?.cwd || primaryCwd;
    const effectiveFolders = worktreePath
      ? [worktreePath]
      : cleanFolders.length > 0
        ? cleanFolders
        : primaryCwd
          ? [primaryCwd]
          : [];
    if (result?.sessionId) {
      saveSessionPref(result.sessionId, {
        cwd: effectiveCwd,
        folders: effectiveFolders,
        harness: harnessId,
        writableDir: writableDir,
        provider: provider || defaultProvider,
        model: model || sessionModelLabel(),
        apiKeySpec: apiKeySpec || "",
      });
      if (parentSessionId) {
        state.collapsedSessions.delete(parentSessionId);
        saveCollapsed();
      }
    }
    if (useWorktree && result?.data?.worktreeSkipped) {
      showToast(
        t(
          "worktree.skipped",
          "Git worktree was not created (not a Git repository); using the folder directly.",
        ),
        { kind: "info" },
      );
    }
    await refreshSessionsNow();
    if (result?.sessionId) await selectSession(result.sessionId);
    return result?.sessionId || "";
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
    return "";
  }
}

function openSessionFoldersDialog() {
  if (!state.activeSessionId) {
    showToast(t("composer.attach.selectSession", "Select a session first"), { kind: "info" });
    return;
  }
  const current = sessionFoldersList();
  formModal({
    title: t("session.folders.title", "Session Folders"),
    subtitle: t(
      "session.folders.subtitle",
      "Manage one or more workspace folders for the active session.",
    ),
    submitLabel: t("session.folders.save", "Save Folders"),
    fields: [
      {
        name: "folders",
        label: t("session.folders.field", "Folders"),
        type: "folders",
        browseLabel: t("common.browse", "Browse…"),
        value: current,
        placeholder: state.workspace?.workspace || "D:\\wsgit\\Kantoku",
        required: true,
        onBrowse: async (initialDir) => {
          const picked = await attempt("gui.folder.pick", {
            title: t("session.folders.add.title", "Add folder to session"),
            initialDir: initialDir || state.workspace?.workspace || "",
          });
          if (picked.ok && picked.value?.path) return picked.value.path;
          if (!picked.ok) showToast(describeError(picked.error), { kind: "error" });
          return "";
        },
      },
    ],
    onSubmit: async (values) => {
      const folders = (values.folders || []).map((f) => f.trim()).filter(Boolean);
      const pref = currentSessionPref() || {};
      saveSessionPref(state.activeSessionId, {
        ...pref,
        cwd: folders[0] || "",
        folders,
      });
      renderHeader();
      chat.setTitle(
        state.activeSession?.info?.purpose ||
          state.activeSession?.session?.title ||
          state.activeSessionId,
        sessionMetaSummary(),
      );
      showToast(
        t("session.folders.saved", "Saved {count} folder(s)").replace(
          "{count}",
          String(folders.length),
        ),
      );
    },
  });
}

async function openNewSessionDialog({ parentSessionId = "", projectId } = {}) {
  const defaultProvider =
    state.selectedProvider || state.providerConfig?.providerKind || "opencode";
  const defaultModel =
    state.selectedModel ||
    state.providerConfig?.model ||
    (state.workspace?.model && state.workspace.model !== "default"
      ? state.workspace.model
      : "subq-savant-1.4-free");
  const isChildSession = Boolean(parentSessionId);
  const workspaceRoot = state.workspace?.workspace || "";
  const parentSession = isChildSession
    ? state.sessions.find((item) => item.sessionId === parentSessionId)
    : null;
  const parentNode = isChildSession
    ? state.graphNodes.find((item) => item.sessionId === parentSessionId)
    : null;
  const parentTitle =
    parentSession?.purpose || parentNode?.purpose || parentSessionId;
  const inherited = isChildSession
    ? inheritParentSessionDefaults(parentSessionId, {
        sessionPrefs: state.sessionPrefs || loadSessionPrefs(),
        sessions: state.sessions,
        graphNodes: state.graphNodes,
        workspace: workspaceRoot,
        fallback: {
          provider: defaultProvider,
          model: defaultModel,
          harness: sessionHarnessId(),
          writableDir: workspaceRoot,
          folders: workspaceRoot ? [workspaceRoot] : [],
        },
      })
    : null;
  const initialProviderId = inherited?.provider || defaultProvider;
  const initialModelValue = inherited?.model || defaultModel;
  const initialHarness = inherited?.harness || "coding";
  const initialFolders =
    inherited?.folders?.length > 0
      ? inherited.folders
      : workspaceRoot
        ? [workspaceRoot]
        : [];
  const initialWritableDir = inherited?.writableDir || workspaceRoot;
  await loadProviderEntries();
  // The demo bridge and older hosts may not answer provider.list; keep the
  // classic four built-ins as a fallback.
  const entries =
    (state.providerEntries || []).length > 0
      ? state.providerEntries
      : [
          { id: "opencode", label: "opencode", origin: "builtin", usable: true, models: [] },
          { id: "opencode-go", label: "opencode-go", origin: "builtin", usable: true, models: [] },
          { id: "openai", label: "openai", origin: "builtin", usable: true, models: [] },
          { id: "anthropic", label: "anthropic", origin: "builtin", usable: true, models: [] },
        ];
  const usableEntries = visibleProviderEntries(entries);
  const initialId =
    usableEntries.find((entry) => entry.id === initialProviderId)?.id ||
    usableEntries[0]?.id ||
    initialProviderId;
  const initialEntry = entries.find((entry) => entry.id === initialId) || null;
  const initialModels = initialEntry ? providerModelIds(initialEntry) : [];
  const modelSuggestions = [
    ...new Set([
      ...initialModels,
      initialModelValue,
      defaultModel,
      "subq-savant-1.4-free",
      "deepseek-v4.1-flash",
      "iceman-contributor-free",
      "big-pickle",
      "mimo-v2.6-flash-free",
      "deepseek-v4.1-flash-free",
      "gpt-4o-mini",
      "claude-sonnet-4-5",
    ]),
  ];

  const providerOptions = [];
  for (const group of groupProviderEntries(usableEntries)) {
    for (const entry of group.entries) {
      providerOptions.push({
        value: entry.id,
        label: providerEntryLabel(entry),
        group: providerGroupLabel(group.key),
      });
    }
  }

  const modal = formModal({
    title: isChildSession
      ? t("newChildSession.title", "New Child Session")
      : t("newSession.title", "New Session"),
    subtitle: isChildSession
      ? t("newChildSession.subtitle", "Parent: {title}").replace(
          "{title}",
          parentTitle,
        )
      : t(
          "harness.newSession.subtitle",
          "Choose title, folders, harness, provider, and model.",
        ),
    submitLabel: isChildSession
      ? t("newChildSession.start", "Start Child Session")
      : t("newSession.start", "Start Session"),
    fields: [
      {
        name: "purpose",
        label: t("newSession.titleField", "Title"),
        value: isChildSession ? t("session.menu.childPurpose", "Child session") : "",
        placeholder: isChildSession
          ? t(
              "newChildSession.titlePlaceholder",
              "Child session title (blank = 'Child session')",
            )
          : t(
              "newSession.titlePlaceholder",
              "New session (blank = 'New session')",
            ),
      },
      ...(isChildSession
        ? [
            {
              name: "message",
              label: t(
                "newChildSession.message",
                "Initial instruction (optional)",
              ),
              type: "textarea",
              value: "",
              placeholder: t(
                "newChildSession.messagePlaceholder",
                "Optional instruction delivered to the child session",
              ),
            },
          ]
        : []),
      {
        name: "folders",
        label: t("session.folders.field", "Folders"),
        type: "folders",
        browseLabel: t("common.browse", "Browse…"),
        value: initialFolders,
        placeholder: "D:\\wsgit\\Kantoku",
        hint: t(
          "newSession.folders.hint",
          "Add one or more folders for this session.",
        ),
        required: true,
        onBrowse: async (initialDir) => {
          const picked = await attempt("gui.folder.pick", {
            title: t("newSession.folders.add", "Add session folder"),
            initialDir: initialDir || state.workspace?.workspace || "",
          });
          if (picked.ok && picked.value?.path) {
            return picked.value.path;
          } else if (!picked.ok) {
            showToast(describeError(picked.error), { kind: "error" });
          }
          return "";
        },
      },
      {
        name: "useWorktree",
        label: t("newSession.useWorktree", "Use a Git worktree"),
        type: "checkbox",
        value: false,
        hint: t(
          "newSession.useWorktree.hint",
          "Create a dedicated worktree and branch for this session and use it as the working directory (Git repositories only).",
        ),
      },
      {
        name: "harness",
        label: t("harness.field", "Harness"),
        type: "select",
        value: initialHarness,
        options: localizedHarnessOptions(),
      },
      {
        name: "writableDir",
        label: t("harness.writableDir", "Writable folder (Design)"),
        type: "folder",
        browseLabel: t("common.browse", "Browse…"),
        value: initialWritableDir,
        placeholder: "D:\\wsgit\\Kantoku\\doc",
        hint: t(
          "harness.writableDir.hint",
          "Folder where the Design harness is allowed to write plans/docs.",
        ),
        visibleWhen: (values) => values.harness === "design",
        onBrowse: async (input) => {
          const picked = await attempt("gui.folder.pick", {
            title: t(
              "harness.writableDir.browse",
              "Select writable folder for Design",
            ),
            initialDir: input.value.trim(),
          });
          if (picked.ok && picked.value?.path) {
            input.value = picked.value.path;
          } else if (!picked.ok) {
            showToast(describeError(picked.error), { kind: "error" });
          }
        },
      },
      {
        name: "provider",
        label: t("newSession.provider", "Provider"),
        type: "select",
        value: initialId,
        options: providerOptions,
      },
      {
        name: "showAll",
        label: t(
          "provider.showAll",
          "Show unusable providers (key needed)",
        ),
        type: "checkbox",
        value: false,
      },
      {
        name: "model",
        label: t("newSession.model", "Model"),
        value: initialModelValue || initialModels[0] || defaultModel,
        suggestions: modelSuggestions,
        placeholder: "subq-savant-1.4-free",
        required: true,
      },
    ],
    onSubmit: async (values) => {
      const folders = (values.folders || []).map((f) => f.trim()).filter(Boolean);
      const harnessId = values.harness || "coding";
      const fallbackPurpose = isChildSession
        ? t("session.menu.childPurpose", "Child session")
        : t("newSession.defaultTitle", "New session");
      await createSession({
        parentSessionId,
        projectId,
        purpose: values.purpose.trim() || fallbackPurpose,
        cwd: folders[0] || "",
        folders,
        harness: harnessId,
        writableDir: harnessId === "design" ? values.writableDir.trim() : "",
        provider: values.provider || initialId,
        model: values.model.trim(),
        message: isChildSession ? String(values.message || "").trim() : "",
        useWorktree: Boolean(values.useWorktree),
      });
    },
  });

  const providerControl = modal.controls?.get("provider");
  const showAllControl = modal.controls?.get("showAll");
  const modelControl = modal.controls?.get("model");
  if (!providerControl) return;

  const modelField = modelControl?.input?.closest(".field");
  const modelSelect = modelField
    ? h("select", {
        class: "select",
        "aria-label": t("newSession.model.select", "Select model"),
      })
    : null;
  if (modelField && modelSelect) {
    modelField.insertBefore(modelSelect, modelControl.input);
    modelSelect.addEventListener("change", () => {
      if (modelSelect.value) {
        modelControl.input.value = modelSelect.value;
      }
    });
    modelControl.input.addEventListener("input", () => {
      const val = modelControl.input.value;
      if ([...modelSelect.options].some((opt) => opt.value === val)) {
        modelSelect.value = val;
      }
    });
  }

  const syncModelSuggestions = () => {
    const providerId = String(providerControl.input.value || "");
    const entry = entries.find((item) => String(item.id) === providerId);
    const staticIds = entry ? providerModelIds(entry) : [];
    const cachedIds = providerId ? getLiveModelsForProvider(providerId) : [];
    const ids = [
      ...new Set([
        ...staticIds,
        ...cachedIds,
        ...(providerId === initialId && inherited?.model
          ? [inherited.model]
          : []),
      ]),
    ];
    const datalist = modelControl?.input?.list || null;
    if (datalist) {
      datalist.replaceChildren(...ids.map((id) => h("option", { value: id })));
    }
    if (modelSelect) {
      modelSelect.replaceChildren(
        ...(ids.length > 0
          ? ids.map((id) => h("option", { value: id, text: id }))
          : [h("option", { value: "", text: t("settings.catalog.noModels", "no models") })]),
      );
      modelSelect.disabled = ids.length === 0;
    }
    if (modelControl) {
      if (ids.length > 0) {
        if (!ids.includes(modelControl.input.value)) {
          modelControl.input.value = entry?.defaultModel || ids[0];
        }
        if (modelSelect) {
          modelSelect.value = modelControl.input.value;
        }
      } else {
        modelControl.input.value = entry?.defaultModel || "";
      }
      modelControl.input.placeholder = ids[0] || t("settings.catalog.modelPlaceholder", "Model ID (optional)");
    }
    if (entry && entry.group !== "builtin" && entry.usable && ids.length === 0) {
      attempt("catalog.models", { providerId: entry.id }).then((res) => {
        if (
          String(providerControl.input.value || "") !== providerId ||
          !res.ok ||
          !res.value?.ok ||
          !Array.isArray(res.value.models) ||
          res.value.models.length === 0
        ) {
          return;
        }
        entry.models = [...res.value.models];
        saveLiveModelsCache(entry.id, res.value.models);
        renderSessionProviderModelControls();
        syncModelSuggestions();
      });
    }
  };

  const fillProviderOptions = (showAll) => {
    const select = providerControl.input;
    const current = select.value;
    const visible = visibleProviderEntries(entries, { showAll });
    select.replaceChildren();
    for (const group of groupProviderEntries(visible)) {
      const optgroup = document.createElement("optgroup");
      optgroup.label = providerGroupLabel(group.key);
      for (const entry of group.entries) {
        const option = document.createElement("option");
        option.value = entry.id;
        option.textContent = providerEntryLabel(entry, { withReason: true });
        option.disabled = !entry.usable;
        option.title = entry.usable ? "" : providerUnusableReason(entry);
        optgroup.append(option);
      }
      select.append(optgroup);
    }
    const options = [...select.options];
    if (options.some((option) => option.value === current && !option.disabled)) {
      select.value = current;
    } else {
      const firstUsable = options.find((option) => !option.disabled);
      if (firstUsable) select.value = firstUsable.value;
    }
    syncModelSuggestions();
  };

  providerControl.input.addEventListener("change", syncModelSuggestions);
  showAllControl?.input.addEventListener("change", () =>
    fillProviderOptions(Boolean(showAllControl.input.checked)),
  );
  fillProviderOptions(false);

  const openCatalogForKey = () => {
    const entry = entries.find(
      (item) => String(item.id) === String(providerControl.input.value),
    );
    modal.close("catalog");
    openSettingsDialog({
      tab: "catalog",
      search: entry?.catalogId || entry?.id || "",
    });
  };
  const testButton = h("button", {
    type: "button",
    class: "ghost small",
    text: t("settings.catalog.test", "Test"),
    onClick: async () => {
      const entry = entries.find(
        (item) => String(item.id) === String(providerControl.input.value),
      );
      if (!entry || !entry.catalogId) {
        showToast(
          t(
            "provider.test.builtin",
            "Capability tests are available for imported catalog providers.",
          ),
        );
        return;
      }
      testButton.disabled = true;
      try {
        const result = await call("catalog.probe", {
          providerId: entry.catalogId,
          model: modelControl?.input?.value || "",
        });
        if (result?.ok) {
          showToast(t("provider.test.ok", "Capability test passed."));
        } else {
          showToast(
            result?.error || t("provider.test.failed", "Capability test failed."),
            { kind: "error" },
          );
        }
        await loadProviderEntries();
      } catch (error) {
        showToast(describeError(error), { kind: "error" });
      } finally {
        testButton.disabled = false;
      }
    },
  });
  const manageButton = h("button", {
    type: "button",
    class: "ghost small",
    text: t("provider.manageKeys", "Manage keys in Catalog"),
    onClick: openCatalogForKey,
  });
  const providerField = providerControl.input.closest(".field");
  if (providerField) {
    providerField.append(
      h("div", { class: "field-row provider-quick-actions" }, testButton, manageButton),
    );
  }
}

async function loadProviderConfig() {
  const res = await attempt("gui.config.get", {});
  if (res.ok && res.value) {
    state.providerConfig = res.value;
    const configured = Number(res.value.contextWindow);
    if (Number.isFinite(configured) && configured > 0) {
      try {
        localStorage.setItem(
          CONTEXT_WINDOW_STORAGE_KEY,
          String(Math.floor(configured)),
        );
      } catch {
        // Storage unavailable; state.providerConfig still applies.
      }
    }
    renderHeader();
    renderResources();
    renderBadges();
  }
  await loadProviderEntries();
}

// Merged provider entries (built-in + imported catalog) for the New Session
// dialog, provider slash commands and the Catalog tab.
async function loadProviderEntries() {
  try {
    const data = await call("provider.list");
    state.providerEntries = Array.isArray(data?.providers) ? data.providers : [];
  } catch {
    state.providerEntries = [];
  }
  renderSessionProviderModelControls();
  renderProviderPanel();
  return state.providerEntries;
}

const PROVIDER_EXPANDED_STORAGE_KEY = "kantoku.providerExpanded.v1";

function loadExpandedProviders() {
  try {
    const raw = localStorage.getItem(PROVIDER_EXPANDED_STORAGE_KEY);
    const parsed = raw ? JSON.parse(raw) : [];
    return new Set(Array.isArray(parsed) ? parsed.map(String) : []);
  } catch {
    return new Set();
  }
}

function saveExpandedProviders(set) {
  try {
    localStorage.setItem(PROVIDER_EXPANDED_STORAGE_KEY, JSON.stringify([...set]));
  } catch {
    // Ignore storage failures.
  }
}

function openProviderSettingsDialog(entry, { active = false } = {}) {
  if (!entry) return null;
  const providerId = String(entry.catalogId || entry.id || "");
  if (!providerId) return null;
  const kind = String(entry.kind || "").toLowerCase() === "anthropic" ? "anthropic" : "openai";
  const spec = String(entry.apiKeySpec || "");
  const keyStatus = providerKeyStatus(entry);
  const statusLabel = {
    "not-needed": t("settings.catalog.key.notNeeded", "No key needed"),
    saved: t("settings.catalog.key.saved", "Key saved"),
    env: t("settings.catalog.key.env", "Env detected"),
    missing: t("settings.catalog.key.missing", "Key missing"),
  }[keyStatus] || keyStatus;
  const modelValue =
    (active ? state.workspace?.model : "") ||
    String(entry.defaultModel || "") ||
    (Array.isArray(entry.models) && entry.models.length > 0
      ? String(entry.models[0]?.id || entry.models[0] || "")
      : "");
  const subtitleParts = [
    String(entry.origin || "").replace(/^catalog:/, "") || String(entry.id || ""),
    spec ? `${t("provider.settings.keySpec", "Key spec")}: ${spec}` : "",
    statusLabel,
  ].filter(Boolean);
  const modal = formModal({
    title: String(entry.label || entry.id || providerId),
    subtitle: subtitleParts.join(" · "),
    submitLabel: t("provider.settings.save", "Save"),
    cancelLabel: t("common.cancel", "Cancel"),
    fields: [
      {
        name: "kind",
        label: t("provider.settings.kind", "API compatibility"),
        type: "select",
        value: kind,
        options: [
          { value: "openai", label: t("provider.settings.kind.openai", "OpenAI compatible (/v1/chat/completions)") },
          { value: "anthropic", label: t("provider.settings.kind.anthropic", "Anthropic compatible (/v1/messages)") },
        ],
      },
      {
        name: "baseUrl",
        label: t("provider.settings.baseUrl", "Base URL"),
        value: String(entry.baseUrl || ""),
        placeholder: "https://api.example.com/v1",
        required: true,
      },
      {
        name: "model",
        label: t("provider.settings.model", "Default model (optional)"),
        value: modelValue,
        placeholder: t("provider.settings.model.placeholder", "Model id"),
      },
      {
        name: "apiKey",
        label: t("provider.settings.apiKey", "API key"),
        type: "password",
        value: "",
        placeholder: spec || t("provider.settings.apiKey.placeholder", "sk-… or env:VARIABLE"),
        hint: t(
          "provider.settings.apiKey.hint",
          "Leave blank to keep the current key. A raw key is stored in the key store; env:/cred:/key: specs are saved as-is.",
        ),
      },
      {
        name: "clearKey",
        label: t("provider.settings.clearKey", "Clear the saved API key"),
        type: "checkbox",
        value: false,
      },
      {
        name: "makeActive",
        label: t("provider.settings.makeActive", "Use as the active provider"),
        type: "checkbox",
        value: Boolean(active),
        hint: t(
          "provider.settings.makeActive.hint",
          "Saves the URL, compatibility and model to config.json and applies them to the running agent.",
        ),
      },
    ],
    onSubmit: async (values) => {
      const params = {
        providerId,
        kind: String(values.kind || "openai"),
        baseUrl: String(values.baseUrl || "").trim(),
        model: String(values.model || "").trim(),
        clearKey: Boolean(values.clearKey),
        applyActive: Boolean(values.makeActive),
      };
      const apiKey = String(values.apiKey || "").trim();
      if (apiKey) params.apiKey = apiKey;
      const response = await call("provider.settings.set", params);
      if (!response?.ok) {
        throw new Error(response?.error || "Failed to save provider settings");
      }
      await loadProviderEntries();
      renderProviderPanel();
      window.dispatchEvent(
        new CustomEvent("kantoku-provider-settings-changed", {
          detail: { providerId },
        }),
      );
      showToast(t("provider.settings.saved", "Provider settings saved"), {
        kind: "info",
      });
      if (response.needsRestart) {
        showToast(
          t(
            "provider.settings.restart",
            "Restart Kantoku to apply the new provider settings.",
          ),
          { kind: "info", timeout: 6500 },
        );
      }
    },
  });
  return modal;
}

function openProviderContextMenu(entry, anchor, { active = false, onDeleted = null } = {}) {
  if (!entry || !anchor) return;
  const providerId = String(entry.catalogId || entry.id || "");
  const providerLabel = String(entry.label || entry.name || entry.id || providerId);
  openMenu(anchor, [
    {
      label: t("left.providers.menu.delete", "Delete"),
      icon: "🗑",
      danger: true,
      onSelect: async () => {
        if (!providerId) return;
        try {
          const response = await call("provider.hide", {
            providerId,
            hidden: true,
          });
          if (!response?.ok) {
            throw new Error(
              response?.error || t("left.providers.deleteFailed", "Failed to delete provider"),
            );
          }
          await loadProviderEntries();
          if (onDeleted) await onDeleted();
          showToast(
            t("left.providers.deleted", "Removed {provider} from the list").replace(
              "{provider}",
              providerLabel,
            ),
            { kind: "info" },
          );
        } catch (error) {
          showToast(describeError(error), { kind: "error" });
        }
      },
    },
    {
      label: t("left.providers.menu.details", "Details"),
      icon: "ℹ",
      onSelect: () => openProviderSettingsDialog(entry, { active }),
    },
  ]);
}

function renderProviderPanel() {
  const container = $("provider-panel-list");
  if (!container) return;
  try {
    const query = ($("provider-panel-filter")?.value || "").trim().toLowerCase();
    const entries = (state.providerEntries || []).filter(
      (entry) => !entry.hidden && (entry.origin === "builtin" || entry.usable),
    );
    const expandedSet = loadExpandedProviders();
    const badge = $("providers-badge");
    if (badge) {
      badge.textContent = String(entries.length);
      badge.hidden = entries.length === 0;
    }

    const pref = currentSessionPref() || {};
    const activeProvider =
      pref.provider || state.selectedProvider || state.providerConfig?.providerKind || "";
    const activeModel =
      pref.model || state.selectedModel || state.providerConfig?.model || "";
    const currentBanner = $("provider-panel-current");
    if (currentBanner) {
      const label = activeProvider
        ? `${activeProvider} / ${activeModel || "default"}`
        : activeModel || "default";
      currentBanner.replaceChildren(
        h("span", { class: "provider-panel-current-label", text: t("left.providers.selected", "Selected:") }),
        h("span", { class: "provider-panel-current-value", text: label }),
      );
    }

    const nodes = [];
    for (const group of groupProviderEntries(entries)) {
      const groupCards = [];
      for (const entry of group.entries) {
        const staticModels = providerModelIds(entry);
        const liveModels = getLiveModelsForProvider(entry.id);
        const models = [...new Set([...staticModels, ...liveModels])];
        const providerMatches =
          !query ||
          String(entry.id).toLowerCase().includes(query) ||
          String(entry.label || "").toLowerCase().includes(query);
        const matchingModels = providerMatches
          ? models
          : models.filter((m) => String(m).toLowerCase().includes(query));
        if (!providerMatches && matchingModels.length === 0) continue;

        const isCollapsed = !query && !expandedSet.has(entry.id);
        const isCurrentProvider = activeProvider === entry.id;
        const modelRows = matchingModels.map((modelId) => {
          const isCurrent = isCurrentProvider && activeModel === modelId;
          const btn = h("button", {
            type: "button",
            class: `provider-model-row${isCurrent ? " active" : ""}`,
            title: state.activeSessionId
              ? t(
                  "left.providers.useInSession",
                  "Use {provider} / {model} in active session",
                )
                  .replace("{provider}", entry.id)
                  .replace("{model}", modelId)
              : t("left.providers.select", "Select {provider} / {model}")
                  .replace("{provider}", entry.id)
                  .replace("{model}", modelId),
            text: modelId,
          });
          btn.addEventListener("click", () => {
            saveSelectedProviderModel(entry.id, modelId);
            if (state.activeSessionId) {
              saveSessionPref(state.activeSessionId, {
                ...(currentSessionPref() || {}),
                provider: entry.id,
                model: modelId,
                apiKeySpec: undefined,
              });
            }
            renderSessionProviderModelControls();
            renderProviderPanel();
            renderHeader();
            saveCurrentSessionUiState();
            showToast(
              t("left.providers.selectedToast", "Selected {provider} / {model}")
                .replace("{provider}", entry.id)
                .replace("{model}", modelId),
              { kind: "info" },
            );
          });
          return btn;
        });

        const fetchBtn = h("button", {
          type: "button",
          class: "ghost tiny",
          title: t("left.providers.fetchModels", "Fetch models for {provider}").replace(
            "{provider}",
            entry.id,
          ),
          text: "↻",
        });
        fetchBtn.addEventListener("click", async (event) => {
          event.stopPropagation();
          fetchBtn.disabled = true;
          try {
            const res = await attempt("gui.models.list", { provider: entry.id });
            const fetched = res.ok && Array.isArray(res.value?.models) ? res.value.models : [];
            if (fetched.length > 0) {
              saveLiveModelsCache(entry.id, fetched);
              renderSessionProviderModelControls();
              renderProviderPanel();
              showToast(`${entry.id}: ${fetched.length} models`, { kind: "info" });
            } else {
              showToast(
                res.value?.error ||
                  describeError(res.error) ||
                  t("left.providers.noModels", "No models returned"),
                {
                kind: "error",
              });
            }
          } finally {
            fetchBtn.disabled = false;
          }
        });

        const head = h(
          "div",
          {
            class: "provider-panel-head",
            role: "button",
            tabindex: "0",
            "aria-expanded": String(!isCollapsed),
          },
          h("span", {
            class: "provider-panel-chevron",
            text: isCollapsed ? "▸" : "▾",
          }),
          h("span", {
            class: `provider-panel-name${isCurrentProvider ? " active" : ""}`,
            text: entry.label || entry.id,
          }),
          models.length > 0
            ? h("span", { class: "badge muted", text: String(models.length) })
            : null,
          entry.free === "full" ? h("span", { class: "badge ok", text: "free" }) : null,
          fetchBtn,
        );
        const toggleCollapse = () => {
          const next = loadExpandedProviders();
          if (next.has(entry.id)) next.delete(entry.id);
          else next.add(entry.id);
          saveExpandedProviders(next);
          renderProviderPanel();
        };
        head.addEventListener("click", toggleCollapse);
        head.addEventListener("keydown", (event) => {
          if (event.key === "Enter" || event.key === " ") {
            event.preventDefault();
            toggleCollapse();
          }
        });

        const bodyNode = isCollapsed
          ? null
          : modelRows.length > 0
            ? h("div", { class: "provider-panel-models" }, ...modelRows)
            : h("div", {
                class: "field-hint",
                text: t("left.providers.noCachedModels", "No cached models (click ↻)"),
              });

        const card = h(
          "div",
          { class: `provider-panel-card${isCollapsed ? " collapsed" : ""}` },
          head,
          bodyNode,
        );
        card.addEventListener("contextmenu", (event) => {
          event.preventDefault();
          event.stopPropagation();
          openProviderContextMenu(entry, card, { active: isCurrentProvider });
        });
        groupCards.push(card);
      }
      if (groupCards.length > 0) {
        nodes.push(
          h("div", { class: "provider-panel-group" },
            h("div", { class: "provider-panel-group-title", text: providerGroupLabel(group.key) }),
            ...groupCards),
        );
      }
    }
    if (nodes.length === 0) {
      container.replaceChildren(
        h("div", {
          class: "empty-state",
          text: t("left.providers.noMatching", "No matching providers or models."),
        }),
      );
    } else {
      container.replaceChildren(...nodes);
    }
  } catch (error) {
    container.replaceChildren(
      h("div", {
        class: "empty-state",
        text: t("left.providers.renderFailed", "Failed to render providers: {error}").replace(
          "{error}",
          describeError(error),
        ),
      }),
    );
  }
}

function providerEntryById(id) {
  return (
    (state.providerEntries || []).find(
      (entry) => String(entry.id) === String(id),
    ) || null
  );
}

function providerGroupLabel(groupKey) {
  return groupKey === "builtin"
    ? t("provider.group.builtin", "Built-in")
    : t("provider.group.catalog", "Free (catalog)");
}

// One option label: name, catalog marker, fully-free badge and the reason an
// unusable provider is disabled.
function providerEntryLabel(entry, { withReason = false } = {}) {
  const parts = [entry.label || entry.id];
  if (String(entry.origin || "").startsWith("catalog:")) {
    parts.push(`[${entry.id}]`);
  }
  if (providerIsFullyFree(entry)) {
    parts.push(`★ ${t("provider.badge.fullyFree", "Fully free")}`);
  }
  if (withReason && !entry.usable) {
    parts.push(`— ${providerUnusableReason(entry)}`);
  }
  return parts.join(" ");
}

function createPermissionTreeEditor({
  initialRoots = [],
  readDirs = [],
  writeDirs = [],
  denyDirs = [],
  lockedDirs = [],
} = {}) {
  const readSet = new Set(readDirs);
  const writeSet = new Set(writeDirs);
  const denySet = new Set(denyDirs);
  const normalizedLocked = [
    ...new Set(lockedDirs.filter(Boolean).map((p) => String(p).replace(/\\/g, "/").replace(/\/+$/, "").toLowerCase())),
  ];
  const isLockedPath = (dirPath) => {
    const key = String(dirPath || "").replace(/\\/g, "/").replace(/\/+$/, "").toLowerCase();
    return normalizedLocked.some((locked) => key === locked || key.startsWith(locked + "/"));
  };
  for (const locked of lockedDirs.filter(Boolean)) {
    denySet.add(locked);
  }
  const roots = [
    ...new Set([
      ...initialRoots,
      ...readSet,
      ...writeSet,
      ...denySet,
      ...lockedDirs,
    ].filter(Boolean)),
  ];
  const expanded = new Set();
  const childrenCache = new Map();
  const treeBox = h("div", { class: "perm-tree" });

  const cycleRead = (dirPath) => {
    if (isLockedPath(dirPath)) return;
    if (denySet.has(dirPath)) {
      denySet.delete(dirPath);
      readSet.add(dirPath);
    } else if (readSet.has(dirPath)) {
      readSet.delete(dirPath);
      writeSet.delete(dirPath);
      denySet.add(dirPath);
    } else {
      readSet.add(dirPath);
    }
  };
  const cycleWrite = (dirPath) => {
    if (isLockedPath(dirPath)) return;
    if (writeSet.has(dirPath)) {
      writeSet.delete(dirPath);
    } else {
      denySet.delete(dirPath);
      readSet.add(dirPath);
      writeSet.add(dirPath);
    }
  };

  const renderTree = () => {
    const rows = [];
    const appendNode = (dirPath, name, depth, hasChildren) => {
      const isExpanded = expanded.has(dirPath);
      const isLocked = isLockedPath(dirPath);
      const isDenied = isLocked || denySet.has(dirPath);
      const isRead = !isDenied && readSet.has(dirPath);
      const isWrite = !isDenied && writeSet.has(dirPath);
      const caret = h("button", {
        type: "button",
        class: "perm-caret",
        text: isLocked ? "🔒" : hasChildren ? (isExpanded ? "▾" : "▸") : "·",
        onClick: async () => {
          if (isLocked || !hasChildren) return;
          if (expanded.has(dirPath)) {
            expanded.delete(dirPath);
            renderTree();
            return;
          }
          if (!childrenCache.has(dirPath)) {
            const res = await attempt("gui.dir.list", { path: dirPath });
            childrenCache.set(dirPath, res.ok ? res.value?.dirs || [] : []);
          }
          expanded.add(dirPath);
          renderTree();
        },
      });
      const readBtn = h("button", {
        type: "button",
        class: `perm-badge${isDenied ? " deny" : isRead ? " allow" : ""}${isLocked ? " locked" : ""}`,
        text: isLocked ? "R:🔒" : isDenied ? "R:✕" : isRead ? "R:✓" : "R:—",
        title: isLocked ? "Always denied (locked)" : "Cycle Read: Allow / Deny / Inherit",
        onClick: () => {
          if (isLocked) return;
          cycleRead(dirPath);
          renderTree();
        },
      });
      const writeBtn = h("button", {
        type: "button",
        class: `perm-badge${isDenied ? " deny" : isWrite ? " allow" : ""}${isLocked ? " locked" : ""}`,
        text: isLocked ? "W:🔒" : isDenied ? "W:✕" : isWrite ? "W:✓" : "W:—",
        title: isLocked ? "Always denied (locked)" : "Toggle Write: Allow / Inherit",
        onClick: () => {
          if (isLocked) return;
          cycleWrite(dirPath);
          renderTree();
        },
      });
      rows.push(
        h(
          "div",
          { class: "perm-row", style: `padding-left: ${4 + depth * 16}px`, title: dirPath },
          caret,
          h("span", { class: "perm-name", text: name }),
          readBtn,
          writeBtn,
        ),
      );
      if (isExpanded) {
        for (const child of childrenCache.get(dirPath) || []) {
          appendNode(child.path, child.name, depth + 1, child.hasChildren);
        }
      }
    };
    for (const root of roots) {
      appendNode(root, root, 0, true);
    }
    treeBox.replaceChildren(...rows);
  };
  renderTree();

  const addRootBtn = h("button", {
    type: "button",
    class: "ghost small",
    text: "+ Add Root Folder…",
    onClick: async () => {
      const picked = await attempt("gui.folder.pick", {
        title: "Add folder to permissions tree",
        initialDir: sessionFolderPath() || state.workspace?.workspace || "",
      });
      if (picked.ok && picked.value?.path && !roots.includes(picked.value.path)) {
        roots.push(picked.value.path);
        renderTree();
      }
    },
  });

  const node = h(
    "div",
    { class: "modal-form" },
    h("div", { class: "field-hint", text: "R:✓ = Read allowed · W:✓ = Write allowed · ✕ = Explicitly blocked · 🔒 = Always denied (locked) · — = Inherit" }),
    treeBox,
    h("div", { class: "field-row" }, addRootBtn),
  );
  return {
    node,
    values: () => ({
      readDirs: [...readSet],
      writeDirs: [...writeSet],
      denyDirs: [...denySet],
    }),
  };
}

async function openPermissionsDialog() {
  if (!state.activeSessionId) {
    showToast(t("composer.attach.selectSession", "Select a session first"), { kind: "info" });
    return;
  }
  const pref = currentSessionPref() || {};
  const defaultRoots = sessionFoldersList();
  const editor = createPermissionTreeEditor({
    initialRoots: defaultRoots,
    readDirs: Array.isArray(pref.readDirs) && pref.readDirs.length > 0 ? pref.readDirs : defaultRoots,
    writeDirs:
      Array.isArray(pref.writeDirs) && pref.writeDirs.length > 0
        ? pref.writeDirs
        : pref.harness === "design" && pref.writableDir
          ? [pref.writableDir]
          : defaultRoots,
    denyDirs: Array.isArray(pref.denyDirs) ? pref.denyDirs : [],
    lockedDirs: state.workspace?.privateDir ? [state.workspace.privateDir] : [],
  });

  const harnessId = sessionHarnessId();
  const policy = harnessWritePolicy(harnessId);
  const policyText =
    policy.write === "none"
      ? t("harness.write.none", "writes are not allowed")
      : policy.write === "scoped"
        ? `${t("harness.write.scoped", "writes are limited to the harness scope")}${
            policy.writeScope.length > 0 ? ` (${policy.writeScope.join(", ")})` : ""
          }`
        : t(
            "harness.write.session",
            "writes follow this session's permission tree",
          );
  const harnessNote = h(
    "div",
    { class: "field-hint harness-note" },
    h("span", {
      text: `${t("harness.restricted", "Restricted by harness")}: ${policy.label}`,
    }),
    h("span", { class: "harness-note-policy", text: policyText }),
  );

  const modal = openModal({
    title: "Session Folder Permissions (Read / Write)",
    subtitle: "Overrides for this session. Expand ▸ on demand.",
    width: "min(680px, 92vw)",
    body: h("div", { class: "modal-form" }, harnessNote, editor.node),
    actions: [
      { label: "Cancel", className: "ghost small", onSelect: () => modal.close("cancel") },
      {
        label: "Save",
        className: "primary small",
        onSelect: () => {
          saveSessionPref(state.activeSessionId, {
            ...pref,
            ...editor.values(),
          });
          modal.close("save");
          showToast("Saved session folder permissions");
        },
      },
    ],
  });
}

function openProjectSettingsDialog(project) {
  if (!project) {
    showToast(t("project.settings.select", "Select a group first"), { kind: "info" });
    return;
  }
  const current = loadProjectSettings(project.id);
  const titleInput = h("input", {
    type: "text",
    class: "text-input",
    value: project.title || "",
    placeholder: t("project.form.title", "Group title"),
  });
  const wsRoot = state.workspace?.workspace ? [state.workspace.workspace] : [];
  const editor = createPermissionTreeEditor({
    initialRoots: wsRoot,
    readDirs: current.readDirs,
    writeDirs: current.writeDirs,
    denyDirs: current.denyDirs,
    lockedDirs: state.workspace?.privateDir ? [state.workspace.privateDir] : [],
  });
  const body = h(
    "div",
    { class: "modal-form" },
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("project.settings.titleField", "Group Title"),
      }),
      titleInput,
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("project.settings.permissions", "Group File Permissions"),
      }),
      editor.node,
    ),
  );
  const modal = openModal({
    title: t("project.settings.title", "Group Settings — {name}").replace(
      "{name}",
      project.title || project.id,
    ),
    subtitle: t(
      "project.settings.subtitle",
      "Per-group title and Read/Write folder permissions.",
    ),
    width: "min(700px, 92vw)",
    body,
    actions: [
      {
        label: t("common.cancel", "Cancel"),
        className: "ghost small",
        onSelect: () => modal.close("cancel"),
      },
      {
        label: t("common.save", "Save"),
        className: "primary small",
        onSelect: async () => {
          const nextTitle = titleInput.value.trim();
          if (nextTitle && nextTitle !== project.title) {
            try {
              await call("project.update", { projectId: project.id, title: nextTitle });
              await refreshSessionsNow();
            } catch (error) {
              showToast(describeError(error), { kind: "error" });
              return;
            }
          }
          saveProjectSettings(project.id, editor.values());
          modal.close("save");
          showToast(
            t("project.settings.saved", "Saved settings for group: {name}").replace(
              "{name}",
              nextTitle || project.title || project.id,
            ),
          );
        },
      },
    ],
  });
}

async function openSettingsDialog({ tab = "provider", search = "" } = {}) {
  await loadProviderConfig();
  if (!state.serverInfo?.version) {
    const versionRes = await attempt("rpc.version");
    if (versionRes.ok) state.serverInfo = versionRes.value;
  }
  const current = state.providerConfig || {
    providerKind: "opencode",
    baseUrl: "https://opencode.ai/zen/v1",
    model: "subq-savant-1.4-free",
    apiKeySpec: "opencode:opencode",
    apiKeyResolved: false,
  };
  const modelSuggestions = [
    ...new Set([
      current.model || "subq-savant-1.4-free",
      "subq-savant-1.4-free",
      "deepseek-v4.1-flash",
      "iceman-contributor-free",
      "big-pickle",
      "mimo-v2.6-flash-free",
      "deepseek-v4.1-flash-free",
      "gpt-4o-mini",
      "claude-sonnet-4-5",
    ]),
  ];
  const apiKeySuggestions = [
    "opencode:opencode",
    "opencode:opencode-go",
    "env:OPENCODE_API_KEY",
    "env:OPENCODE_GO_API_KEY",
    "env:OPENAI_API_KEY",
    "env:ANTHROPIC_API_KEY",
    "key:opencode",
    "key:opencode-go",
    "key:openai",
    "key:anthropic",
    "cred:kantoku-opencode",
    "cred:kantoku-opencode-go",
  ];
  const autoCfg = loadAutoContext();
  const globalPerm = loadGlobalPermissions();

  const tabBar = h("div", { class: "modal-tabs", role: "tablist" });
  const providerTabBtn = h("button", {
    type: "button",
    class: "modal-tab active",
    role: "tab",
    "aria-selected": "true",
    text: t("settings.tab.provider", "Built-in Catalog"),
  });
  const autoTabBtn = h("button", {
    type: "button",
    class: "modal-tab",
    role: "tab",
    "aria-selected": "false",
    text: t("settings.tab.autoSend", "Session Auto-Send"),
  });
  const permTabBtn = h("button", {
    type: "button",
    class: "modal-tab",
    role: "tab",
    "aria-selected": "false",
    text: t("settings.tab.permissions", "Global File Permissions"),
  });
  const catalogTabBtn = h("button", {
    type: "button",
    class: "modal-tab",
    role: "tab",
    "aria-selected": "false",
    text: t("settings.tab.catalog", "Catalog"),
  });
  const proxyTabBtn = h("button", {
    type: "button",
    class: "modal-tab",
    role: "tab",
    "aria-selected": "false",
    text: t("settings.tab.proxy", "Proxy"),
  });
  const displayTabBtn = h("button", {
    type: "button",
    class: "modal-tab",
    role: "tab",
    "aria-selected": "false",
    text: t("settings.tab.display", "Display"),
  });
  const ptyTabBtn = h("button", {
    type: "button",
    class: "modal-tab",
    role: "tab",
    "aria-selected": "false",
    text: t("settings.tab.pty", "PTY"),
  });
  const contextTabBtn = h("button", {
    type: "button",
    class: "modal-tab",
    role: "tab",
    "aria-selected": "false",
    text: t("settings.tab.context", "Context"),
  });
  const versionTabBtn = h("button", {
    type: "button",
    class: "modal-tab",
    role: "tab",
    "aria-selected": "false",
    text: t("settings.tab.version", "Version"),
  });
  tabBar.append(
    providerTabBtn,
    autoTabBtn,
    permTabBtn,
    catalogTabBtn,
    proxyTabBtn,
    displayTabBtn,
    ptyTabBtn,
    contextTabBtn,
    versionTabBtn,
  );

  const providerSelect = h(
    "select",
    { class: "select" },
    [
      { value: "opencode", label: "opencode (https://opencode.ai/zen/v1)" },
      { value: "opencode-go", label: "opencode-go (https://opencode.ai/zen/go/v1)" },
      { value: "openai", label: "openai (OpenAI / compatible)" },
      { value: "anthropic", label: "anthropic (Claude)" },
    ].map((opt) =>
      h("option", {
        value: opt.value,
        text: opt.label,
        selected: opt.value === (current.providerKind || "opencode"),
      }),
    ),
  );
  const baseUrlInput = h("input", {
    type: "text",
    class: "text-input",
    value: current.baseUrl || "https://opencode.ai/zen/v1",
    placeholder: "https://opencode.ai/zen/v1",
  });
  const modelSelect = h("select", { class: "select" });
  const modelListId = `settings-models-${Math.random().toString(36).slice(2, 8)}`;
  const modelInput = h("input", {
    type: "text",
    class: "text-input",
    value: current.model || "subq-savant-1.4-free",
    list: modelListId,
    hidden: true,
  });
  const modelDatalist = h("datalist", { id: modelListId });
  const SETTINGS_CUSTOM_MODEL = "__custom__";
  const syncProviderModelDatalist = (providerId) => {
    const entry = providerEntryById(providerId);
    const entryModels = entry ? providerModelIds(entry) : [];
    const liveModels = getLiveModelsForProvider(providerId);
    const list = [
      ...new Set([
        ...entryModels,
        ...liveModels,
        ...(providerId === current.providerKind && current.model ? [current.model] : []),
        ...(providerId === "opencode-go"
          ? ["deepseek-v4.1-flash", "iceman-contributor-free"]
          : providerId === "opencode" || providerId === "openai" || providerId === "anthropic"
            ? modelSuggestions
            : []),
      ]),
    ].filter(Boolean);
    modelDatalist.replaceChildren(...list.map((item) => h("option", { value: String(item) })));
    const curVal = modelInput.value.trim();
    const opts = [
      ...list.map((item) =>
        h("option", { value: String(item), text: String(item), selected: curVal === String(item) }),
      ),
      ...(curVal && !list.includes(curVal)
        ? [h("option", { value: curVal, text: curVal, selected: true })]
        : []),
      h("option", { value: SETTINGS_CUSTOM_MODEL, text: t("model.custom", "Custom model ID…") }),
    ];
    modelSelect.replaceChildren(...opts);
    if (curVal) modelSelect.value = curVal;
  };
  modelSelect.addEventListener("change", () => {
    if (modelSelect.value === SETTINGS_CUSTOM_MODEL) {
      modelInput.hidden = false;
      modelInput.focus();
      modelInput.select();
    } else {
      modelInput.hidden = true;
      modelInput.value = modelSelect.value;
    }
  });
  syncProviderModelDatalist(current.providerKind || "opencode");
  const fetchModelsBtn = h("button", {
    type: "button",
    class: "ghost small",
    text: t("settings.provider.fetchModels", "Fetch models"),
  });
  const fetchModelsForSettings = async ({ silent = false } = {}) => {
    const provider = providerSelect.value;
    fetchModelsBtn.disabled = true;
    try {
      const res = await attempt("gui.models.list", {
        provider,
        baseUrl: baseUrlInput.value.trim(),
        apiKeyInput: keyInput.value.trim(),
      });
      const models = res.ok && Array.isArray(res.value?.models) ? res.value.models : [];
      if (models.length > 0) {
        saveLiveModelsCache(provider, models);
        if (!modelInput.value || !models.includes(modelInput.value)) {
          modelInput.value = models[0];
        }
        syncProviderModelDatalist(provider);
        renderSessionProviderModelControls();
        renderProviderPanel();
        if (!silent) {
          showToast(`${provider}: ${models.length} models loaded`, { kind: "info" });
        }
      } else if (!silent) {
        showToast(
                res.value?.error ||
                  describeError(res.error) ||
                  t("left.providers.noModels", "No models returned"),
                {
          kind: "error",
        });
      }
    } finally {
      fetchModelsBtn.disabled = false;
    }
  };
  fetchModelsBtn.addEventListener("click", () => fetchModelsForSettings({ silent: false }));
  const keyListId = `settings-keys-${Math.random().toString(36).slice(2, 8)}`;
  const keyInput = h("input", {
    type: "text",
    class: "text-input",
    value: current.apiKeySpec || "opencode:opencode",
    list: keyListId,
    placeholder: "opencode:opencode / env:VAR / key:PROVIDER / or paste key",
  });
  const keyDatalist = h(
    "datalist",
    { id: keyListId },
    apiKeySuggestions.map((item) => h("option", { value: String(item) })),
  );

  const langSelect = h(
    "select",
    { class: "select" },
    [
      { value: "en", label: "English" },
      { value: "ja", label: "日本語 (Japanese)" },
      { value: "es", label: "Español (Spanish)" },
    ].map((opt) =>
      h("option", {
        value: opt.value,
        text: opt.label,
        selected: opt.value === getLocale(),
      }),
    ),
  );
  langSelect.addEventListener("change", () => {
    setLocale(langSelect.value);
    renderBadges();
  });

  const builtinProviderList = h("div", { class: "catalog-provider-list" });
  const providerLoaderMount = h("div", { class: "modal-form" });

  const providerPanel = h(
    "div",
    { class: "modal-form" },
    providerLoaderMount,
    h(
      "div",
      { class: "field" },
      h("label", { class: "field-label", text: t("provider.group.builtin", "Built-in Providers") }),
      builtinProviderList,
    ),
  );

  const mkCheck = (labelText, checked, hint = "") => {
    const input = h("input", { type: "checkbox", checked: Boolean(checked) });
    return {
      input,
      node: h(
        "div",
        { class: "field field-inline" },
        input,
        h("span", { class: "field-label-inline", text: labelText }),
        hint ? h("div", { class: "field-hint", text: hint }) : null,
      ),
    };
  };
  const chkAutoTitle = mkCheck(
    t("settings.autoTitle", "Auto-name untitled sessions with the LLM"),
    current.autoTitle === true,
    t(
      "settings.autoTitle.hint",
      "When a session has no title, the first message is sent to the LLM to generate one (one extra short request).",
    ),
  );
  const chkComfyui = mkCheck(
    t("settings.comfyui", "Enable ComfyUI tool (local image generation)"),
    current.comfyuiEnabled === true,
    t(
      "settings.comfyui.hint",
      "Exposes the comfyui tool for the native ComfyUI API. Off by default.",
    ),
  );
  const chkFolders = mkCheck(
    t("settings.autoSend.folders", "Session folders ([Session folders])"),
    autoCfg.includeWorkspaceFolders,
  );
  const chkMode = mkCheck(
    t(
      "settings.autoSend.mode",
      "Session harness & Design writable folder ([Session harness])",
    ),
    autoCfg.includeMode,
  );
  const chkAttach = mkCheck(
    t("settings.autoSend.attachments", "Attached file paths ([Attached files])"),
    autoCfg.includeAttachments,
  );
  const chkSessionInfo = mkCheck(
    t("settings.autoSend.sessionInfo", "Session title & provider/model ([Session info])"),
    autoCfg.includeSessionInfo,
  );
  const chkTimestamp = mkCheck(
    t("settings.autoSend.timestamp", "Current local date & time ([Timestamp])"),
    autoCfg.includeTimestamp,
  );
  const chkClaudeMd = mkCheck(
    t("settings.autoSend.claudeMd", "Read CLAUDE.md in workspace if present ([CLAUDE.md])"),
    autoCfg.includeClaudeMd,
  );
  const customTextArea = h("textarea", {
    class: "text-input",
    rows: 5,
    placeholder: t(
      "settings.autoSend.custom.placeholder",
      "Optional fixed instructions or context automatically prepended to every prompt…",
    ),
    text: autoCfg.customText || "",
  });

  const maxTurnsInput = h("input", {
    type: "number",
    class: "text-input",
    min: "0",
    step: "1",
    value: String(loadMaxTurns()),
  });
  const applyMaxTurns = () => {
    const value = Math.max(0, Math.floor(Number(maxTurnsInput.value) || 0));
    maxTurnsInput.value = String(value);
    saveMaxTurns(value);
  };
  maxTurnsInput.addEventListener("change", applyMaxTurns);

  const autoPanel = h(
    "div",
    { class: "modal-form", hidden: true },
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.maxTurns", "Max turns per run (0 = unlimited)"),
      }),
      maxTurnsInput,
      h("div", {
        class: "field-hint",
        text: t(
          "settings.maxTurns.hint",
          "0 means no limit. A positive value stops the agent loop after that many LLM turns.",
        ),
      }),
    ),
    h("div", {
      class: "field-hint",
      text: t(
        "settings.autoSend.description",
        "Choose which metadata/text blocks are automatically prepended when sending a prompt:",
      ),
    }),
    chkFolders.node,
    chkMode.node,
    chkAttach.node,
    chkSessionInfo.node,
    chkTimestamp.node,
    chkClaudeMd.node,
    chkAutoTitle.node,
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.autoSend.custom", "Custom auto-sent text"),
      }),
      customTextArea,
    ),
  );

  const globalPermEditor = createPermissionTreeEditor({
    initialRoots: state.workspace?.workspace ? [state.workspace.workspace] : [],
    readDirs: globalPerm.readDirs,
    writeDirs: globalPerm.writeDirs,
    denyDirs: globalPerm.denyDirs,
    lockedDirs: state.workspace?.privateDir ? [state.workspace.privateDir] : [],
  });
  const permPanel = h("div", { class: "modal-form", hidden: true }, globalPermEditor.node);

  // --- Catalog tab -------------------------------------------------------
  const catalogList = h("div", { class: "catalog-list" });
  const catalogProgress = h("div", { class: "catalog-progress", hidden: true });
  const catalogResults = h("div", { class: "catalog-results" });
  const catalogStatus = h("div", { class: "field-hint", text: "" });
  const progressRows = new Map();
  let catalogBusy = false;
  const catalogButtons = [];
  const catalogButton = (label, onClick) => {
    const button = h("button", { type: "button", class: "ghost small", text: label, onClick });
    catalogButtons.push(button);
    return button;
  };
  const setCatalogBusy = (busy) => {
    catalogBusy = busy;
    for (const button of catalogButtons) button.disabled = busy;
  };
  const selectedCatalogNames = () =>
    [...catalogList.querySelectorAll("input[type=checkbox][data-name]")]
      .filter((input) => input.checked)
      .map((input) => input.dataset.name);

  const renderCatalogList = (data) => {
    catalogList.replaceChildren();
    const loaders = Array.isArray(data?.loaders) ? data.loaders : [];
    if (loaders.length === 0) {
      catalogList.append(
        h("div", {
          class: "field-hint",
          text: t(
            "settings.catalog.empty",
            'No catalog loaders defined. Use "Open definition file" to add one.',
          ),
        }),
      );
    }
    for (const loader of loaders) {
      const last = loader.lastResult;
      const badges = h(
        "span",
        { class: "catalog-badges" },
        h("span", {
          class: `badge${loader.enabled === false ? " muted" : ""}`,
          text:
            loader.enabled === false
              ? t("settings.catalog.disabled", "disabled")
              : t("settings.catalog.enabled", "enabled"),
        }),
        h("span", {
          class: "badge",
          text: `${loader.providerCount || 0} ${t("settings.catalog.providers", "providers")}`,
        }),
        loader.lastUpdated
          ? h("span", {
              class: "badge muted",
              title: String(loader.lastUpdated),
              text: relativeTime(loader.lastUpdated),
            })
          : h("span", {
              class: "badge muted",
              text: t("settings.catalog.never", "never loaded"),
            }),
        last
          ? h("span", {
              class: `badge${last.ok ? "" : " attention"}`,
              title: last.error || "",
              text: last.ok
                ? t("settings.catalog.lastOk", "last: OK")
                : t("settings.catalog.lastFailed", "last: failed"),
            })
          : null,
      );
      const isPredefined = loader.name === "predefined-ai-apis";
      const defaultChecked =
        loader.enabled !== false &&
        (currentSettingsTab === "provider" ? isPredefined : !isPredefined);
      catalogList.append(
        h(
          "div",
          { class: "catalog-loader-row" },
          h("input", {
            type: "checkbox",
            checked: defaultChecked,
            dataset: { name: loader.name },
          }),
          h("span", { class: "catalog-loader-name", text: loader.name }),
          badges,
        ),
      );
    }
    if (Array.isArray(data?.errors) && data.errors.length > 0) {
      catalogList.append(
        h("pre", { class: "catalog-stderr", text: data.errors.join("\n") }),
      );
    }
    catalogStatus.textContent = `${data?.providerCount || 0} ${t(
      "settings.catalog.mergedProviders",
      "merged providers",
    )} · ${data?.path || ""}`;
  };

  const refreshCatalog = async () => {
    try {
      renderCatalogList(await call("catalog.list_loaders"));
    } catch (error) {
      catalogStatus.textContent = describeError(error);
    }
  };

  // --- Catalog providers (onboarding) -----------------------------------
  const providerSearch = h("input", {
    type: "search",
    class: "text-input catalog-provider-search",
    placeholder: t("settings.catalog.search", "Search providers…"),
    value: search,
  });
  const providerSort = h(
    "select",
    { class: "select catalog-sort", title: t("settings.catalog.sort.title", "Sort providers") },
    [
      ["default", t("settings.catalog.sort.default", "Default order")],
      ["name", t("settings.catalog.sort.name", "Name (A–Z)")],
      ["name-desc", t("settings.catalog.sort.nameDesc", "Name (Z–A)")],
      ["models", t("settings.catalog.sort.models", "Most models")],
      ["free", t("settings.catalog.sort.free", "Free first")],
      ["key", t("settings.catalog.sort.key", "Key ready first")],
      ["source", t("settings.catalog.sort.source", "Source")],
    ].map(([value, label]) =>
      h("option", { value, text: label, selected: value === "default" }),
    ),
  );
  providerSort.addEventListener("change", () => renderProviders());
  const providerFilterBox = (labelText, key) => {
    const input = h("input", { type: "checkbox", dataset: { filter: key } });
    input.addEventListener("change", () => renderProviders());
    return { input, node: h("label", { class: "catalog-filter" }, input, h("span", { text: labelText })) };
  };
  const filterOpenai = providerFilterBox(t("settings.catalog.filter.openai", "OpenAI-compatible"), "openaiOnly");
  const filterNoKey = providerFilterBox(t("settings.catalog.filter.noKey", "No key needed"), "noKeyNeeded");
  const filterHasKey = providerFilterBox(t("settings.catalog.filter.hasKey", "Has key"), "hasKey");
  const filterTools = providerFilterBox(t("settings.catalog.filter.tools", "Tools supported"), "tools");
  const filterFree = providerFilterBox(t("settings.catalog.filter.free", "Fully free"), "freeOnly");
  const filterNoCardPhone = providerFilterBox(
    t("settings.catalog.filter.noCardPhone", "No card / phone"),
    "noCardPhone",
  );
  const providerList = h("div", { class: "catalog-provider-list" });
  const providerStatus = h("div", { class: "field-hint", text: "" });
  let catalogProviders = [];
  // Provider ids added by the last Apply; flashed in the merged list so the
  // result is visible even when the list is long.
  let pendingProviderHighlight = new Set();
  const liveCatalogModels = new Map();
  providerSearch.addEventListener("input", () => renderProviders());

  const currentProviderFilter = () => ({
    text: providerSearch.value,
    openaiOnly: filterOpenai.input.checked,
    noKeyNeeded: filterNoKey.input.checked,
    hasKey: filterHasKey.input.checked,
    tools: filterTools.input.checked,
    freeOnly: filterFree.input.checked,
    noCardPhone: filterNoCardPhone.input.checked,
  });

  const providerActionButton = (label, onClick, primary = false) =>
    h("button", {
      type: "button",
      class: primary ? "primary small" : "ghost small",
      text: label,
      onClick,
    });

  const keyStatusBadge = (provider) => {
    const status = providerKeyStatus(provider);
    const labels = {
      "not-needed": t("settings.catalog.key.notNeeded", "No key needed"),
      saved: t("settings.catalog.key.saved", "Key saved"),
      env: t("settings.catalog.key.env", "Env detected"),
      missing: t("settings.catalog.key.missing", "Key missing"),
    };
    return h("span", {
      class: `badge catalog-key-badge ${status}`,
      text: labels[status] || status,
    });
  };

  // The "Fully free" classification (catalog `free` field: full/trial/limited).
  const freeBadge = (level) => {
    const labels = {
      full: t("settings.catalog.free.full", "Fully free"),
      trial: t("settings.catalog.free.trial", "Trial credits"),
      limited: t("settings.catalog.free.limited", "Limited free tier"),
    };
    const text = labels[level] || "";
    if (!text) return null;
    return h("span", {
      class: `badge catalog-free ${level}`,
      text,
      title: t(
        "settings.catalog.free.title",
        "Classification from the catalog limits/pricing fields",
      ),
    });
  };

  const pricingSummary = (pricing) => {
    if (!pricing || typeof pricing !== "object") return "";
    const parts = [];
    if (pricing.input != null || pricing.output != null) {
      parts.push(
        `$${pricing.input ?? 0} / $${pricing.output ?? 0} ${t("settings.catalog.pricing.perMtok", "per 1M tokens")}`,
      );
    }
    if (pricing.freeTier) parts.push(t("settings.catalog.pricing.freeTier", "free tier"));
    if (pricing.creditTrial) parts.push(t("settings.catalog.pricing.creditTrial", "trial credits"));
    if (pricing.expires) parts.push(t("settings.catalog.pricing.expires", "expires"));
    if (pricing.raw) parts.push(String(pricing.raw));
    return parts.join(" · ");
  };

  // Last probe result per provider id; survives the list re-render so a
  // successful test keeps its "Use in new session" shortcut visible.
  const probeResults = new Map();

  const renderProbeResult = (node, result, provider, model) => {
    node.replaceChildren();
    if (!result) return;
    const checks = probeChecks(result);
    if (checks.length === 0) {
      if (result.error) {
        node.append(h("div", { class: "catalog-probe-error", text: result.error }));
      }
      return;
    }
    for (const check of checks) {
      node.append(
        h(
          "div",
          { class: `catalog-probe-check ${check.ok ? "ok" : "failed"}` },
          h("span", { class: "catalog-probe-name", text: check.name }),
          h("span", {
            class: "catalog-probe-detail",
            text: check.ok
              ? t("settings.catalog.checkOk", "ok")
              : check.error || t("settings.catalog.checkFailed", "failed"),
          }),
        ),
      );
    }
    if (result.ok && provider) {
      node.append(
        h("button", {
          type: "button",
          class: "primary small",
          text: t("settings.catalog.useInNewSession", "Use in new session"),
          onClick: async () => {
            await useProvider(provider, model);
            modal.close("use");
            openNewSessionDialog({ projectId: activeProjectId() });
          },
        }),
      );
    }
  };

  const probeProvider = async (provider, model) => {
    const box = provider._probeBox;
    if (box) box.textContent = t("settings.catalog.probing", "Probing…");
    try {
      const result = await call("catalog.probe", { providerId: provider.id, model });
      probeResults.set(provider.id, { result, model });
      if (box) renderProbeResult(box, result, provider, model);
      await refreshProviders();
      return result;
    } catch (error) {
      if (box) box.textContent = describeError(error);
      return { ok: false, error: describeError(error) };
    }
  };

  const useProvider = async (provider, model) => {
    try {
      const response = await call("catalog.use", { providerId: provider.id, model });
      if (!response?.ok) {
        showToast(response?.error || "Failed to activate provider", { kind: "error" });
        return;
      }
      showToast(
        response.needsRestart
          ? t("settings.catalog.useRestart", "Provider saved. Restart Kantoku to apply it.")
          : t("settings.catalog.used", "Active provider updated."),
        { kind: "info" },
      );
      // Keep the "Provider Setting" tab in sync with the saved config.
      if (response.providerKind) providerSelect.value = response.providerKind;
      if (response.baseUrl) baseUrlInput.value = response.baseUrl;
      if (response.model) modelInput.value = response.model;
      if (typeof response.apiKeySpec === "string") keyInput.value = response.apiKeySpec;
      await loadProviderConfig();
    } catch (error) {
      showToast(describeError(error), { kind: "error" });
    }
  };

  const probeThenUse = async (provider, model) => {
    const result = await probeProvider(provider, model);
    if (result?.ok) {
      await useProvider(provider, model);
    } else if (result && !result.error) {
      showToast(
        t("settings.catalog.probeFailed", "Probe failed; the provider was not activated."),
        { kind: "error" },
      );
    }
  };

  const providerRow = (provider) => {
    const cachedModels = getLiveModelsForProvider(provider.id).map((id) => ({ id }));
    const models =
      Array.isArray(provider.models) && provider.models.length > 0
        ? provider.models
        : liveCatalogModels.get(provider.id) || cachedModels;
    const modelSelect = h(
      "select",
      { class: "select catalog-model-select" },
    );
    const modelInput = h("input", {
      type: "text",
      class: "text-input catalog-model-input",
      placeholder: t("settings.catalog.modelPlaceholder", "Model ID (optional)"),
      value: models.length > 0 ? models[0].id || "" : "",
      autocomplete: "off",
    });
    const populateRowModels = (list) => {
      modelSelect.replaceChildren();
      if (!Array.isArray(list) || list.length === 0) {
        modelSelect.append(
          h("option", { value: "", text: t("settings.catalog.noModels", "no models") }),
        );
        modelSelect.disabled = true;
        return;
      }
      for (const model of list) {
        const id = typeof model === "string" ? model : model.id;
        const ctx = typeof model === "object" && model.context ? ` (${model.context})` : "";
        modelSelect.append(h("option", { value: id, text: `${id}${ctx}` }));
      }
      modelSelect.disabled = false;
      if (modelInput.value && list.some((m) => (typeof m === "string" ? m : m.id) === modelInput.value)) {
        modelSelect.value = modelInput.value;
      } else if (!modelInput.value) {
        const firstId = typeof list[0] === "string" ? list[0] : list[0].id;
        modelSelect.value = firstId || "";
        modelInput.value = firstId || "";
      }
    };
    populateRowModels(models);
    modelSelect.addEventListener("change", () => {
      modelInput.value = modelSelect.value || "";
    });
    const selectedModel = () =>
      modelInput.value.trim() || (!modelSelect.disabled ? modelSelect.value : "") || "";

    const fetchRowModels = async ({ silent = false } = {}) => {
      try {
        const res = await call("catalog.models", { providerId: provider.id });
        if (!res?.ok) {
          if (!silent) {
            showToast(res?.error || "Failed to fetch models", { kind: "error" });
          }
          return [];
        }
        const fetched = Array.isArray(res.models) ? res.models : [];
        if (fetched.length > 0) {
          provider.models = fetched.map((id) => ({ id }));
          liveCatalogModels.set(provider.id, provider.models);
          saveLiveModelsCache(provider.id, fetched);
          populateRowModels(provider.models);
          await loadProviderEntries();
          const entry = providerEntryById(provider.id);
          if (entry) {
            entry.models = [...fetched];
          }
          renderSessionProviderModelControls();
        }
        if (!silent) {
          showToast(
            fetched.length > 0
              ? `${provider.name || provider.id}: ${fetched.length} models`
              : `${provider.name || provider.id}: 0 models`,
          );
        }
        return fetched;
      } catch (error) {
        if (!silent) {
          showToast(describeError(error), { kind: "error" });
        }
        return [];
      }
    };
    const probeBox = h("div", { class: "catalog-probe" });
    provider._probeBox = probeBox;
    const lastProbe = probeResults.get(provider.id);
    if (lastProbe) {
      renderProbeResult(probeBox, lastProbe.result, provider, lastProbe.model);
    }
    const keyArea = h("div", { class: "catalog-key-area", hidden: true });
    const keyInput = h("input", {
      type: "password",
      class: "text-input",
      placeholder: t("settings.catalog.key.placeholder", "Paste the API key"),
      autocomplete: "off",
    });
    const keyHints = [];
    if (provider.auth?.keyPrefix) {
      keyHints.push(
        h("div", {
          class: "field-hint",
          text: `${t("settings.catalog.key.prefix", "Key starts with")}: ${provider.auth.keyPrefix}`,
        }),
      );
    }
    if (provider.auth?.env) {
      keyHints.push(
        h("div", {
          class: "field-hint",
          text: `${t("settings.catalog.key.envHint", "Environment variable")}: ${provider.auth.env}${
            provider.envDetected
              ? ` (${t("settings.catalog.key.env", "Env detected")})`
              : ""
          }`,
        }),
      );
    }
    keyArea.append(
      h(
        "ol",
        { class: "catalog-key-guide" },
        h("li", { text: t("settings.catalog.key.step1", "Open the key page") }),
        h("li", { text: t("settings.catalog.key.step2", "Create a key") }),
        h("li", { text: t("settings.catalog.key.step3", "Paste it below") }),
        h("li", { text: t("settings.catalog.key.step4", "Test it") }),
      ),
      keyHints.length > 0
        ? h("div", { class: "catalog-key-hints" }, keyHints)
        : null,
    );
    const actions = h("span", { class: "catalog-provider-actions" });
    const status = providerKeyStatus(provider);

    const getKeyBtn = providerActionButton(
      t("settings.catalog.getKey", "Get key"),
      async () => {
        try {
          const response = await call("catalog.open_key_page", { providerId: provider.id });
          if (!response?.ok) {
            showToast(response?.error || "No key page for this provider", { kind: "error" });
            return;
          }
          keyArea.hidden = false;
          keyInput.focus();
        } catch (error) {
          showToast(describeError(error), { kind: "error" });
        }
      },
    );
    const setKeyBtn = providerActionButton(
      t("settings.catalog.setKey", "Set key"),
      () => {
        keyArea.hidden = false;
        keyInput.focus();
      },
    );

    keyArea.append(
      keyInput,
      providerActionButton(t("settings.catalog.saveKey", "Save key"), async () => {
        const key = keyInput.value;
        if (!key) {
          showToast(t("settings.catalog.key.required", "Enter a key first"), { kind: "error" });
          return;
        }
        try {
          const response = await call("catalog.set_key", { providerId: provider.id, key });
          keyInput.value = "";
          if (!response?.ok) {
            showToast(response?.error || "Failed to save the key", { kind: "error" });
            return;
          }
          showToast(t("settings.catalog.key.savedToast", "Key saved."));
          const fetched = await fetchRowModels({ silent: true });
          await refreshProviders();
          await loadProviderEntries();
          const probeModel = selectedModel() || (fetched[0] || "");
          if (probeModel) {
            await probeProvider(provider, probeModel);
          }
        } catch (error) {
          showToast(describeError(error), { kind: "error" });
        }
      }),
    );

    if (status === "not-needed") {
      actions.append(
        providerActionButton(
          t("settings.catalog.useNow", "Use now"),
          () => probeThenUse(provider, selectedModel()),
          true,
        ),
        getKeyBtn,
        setKeyBtn,
      );
    } else if (status === "missing") {
      actions.append(getKeyBtn, setKeyBtn);
    } else {
      actions.append(
        providerActionButton(
          t("settings.catalog.use", "Use"),
          () => useProvider(provider, selectedModel()),
          true,
        ),
        providerActionButton(t("settings.catalog.test", "Test"), () =>
          probeProvider(provider, selectedModel()),
        ),
        providerActionButton(
          t("settings.catalog.fetchModels", "Models"),
          () => fetchRowModels(),
        ),
        getKeyBtn,
        setKeyBtn,
      );
      if (provider.hasKey) {
        actions.append(
          providerActionButton(t("settings.catalog.removeKey", "Remove key"), async () => {
            try {
              await call("catalog.delete_key", { providerId: provider.id });
              await refreshProviders();
              await loadProviderEntries();
            } catch (error) {
              showToast(describeError(error), { kind: "error" });
            }
          }),
        );
      }
    }

    // Remove (hide) a provider from the session provider pickers, or put it
    // back. The catalog data and any saved key are left alone.
    const listHidden = Boolean(providerEntryById(provider.id)?.hidden);
    actions.append(
      providerActionButton(
        listHidden
          ? t("settings.catalog.unhide", "Add back to list")
          : t("settings.catalog.hide", "Remove from list"),
        async () => {
          try {
            const response = await call("provider.hide", {
              providerId: provider.id,
              hidden: !listHidden,
            });
            if (!response?.ok) {
              showToast(response?.error || "Failed to update the list", { kind: "error" });
              return;
            }
            await loadProviderEntries();
            await refreshProviders();
          } catch (error) {
            showToast(describeError(error), { kind: "error" });
          }
        },
      ),
    );

    const row = h(
      "div",
      {
        class: "catalog-provider-row",
        dataset: { providerId: provider.id || "" },
      },
      h(
        "div",
        { class: "catalog-provider-head" },
        h("span", { class: "catalog-loader-name", text: provider.name || provider.id }),
        h("span", { class: "badge muted", text: providerEndpointType(provider) }),
        freeBadge(provider.free),
        keyStatusBadge(provider),
        provider.auth?.card
          ? h("span", {
              class: "badge catalog-cap failed",
              text: t("settings.catalog.auth.card", "Card required"),
            })
          : null,
        provider.auth?.phone
          ? h("span", {
              class: "badge catalog-cap failed",
              text: t("settings.catalog.auth.phone", "Phone required"),
            })
          : null,
        !provider.auth?.keyUrl && !provider.auth?.anonymous
          ? h("span", {
              class: "badge muted",
              text: t("settings.catalog.auth.noKeyPage", "No key URL"),
            })
          : null,
        capabilityBadges(provider).map((badge) =>
          h("span", {
            class: `badge catalog-cap ${badge.ok ? "ok" : "failed"}`,
            text: `${badge.name} ${badge.ok ? "✓" : "✗"}`,
          }),
        ),
        h("span", { class: "catalog-provider-id", text: provider.id }),
      ),
      h(
        "div",
        { class: "catalog-provider-meta" },
        h("span", {
          class: "field-hint",
          text: freeLimitsSummary(provider.limits),
        }),
        pricingSummary(provider.pricing)
          ? h("span", {
              class: "field-hint catalog-pricing",
              text: pricingSummary(provider.pricing),
            })
          : null,
        provider.source
          ? h("span", { class: "badge muted", text: provider.source })
          : null,
        provider.auth?.signup
          ? h("span", {
              class: "field-hint",
              text: `${t("settings.catalog.auth.signup", "Signup")}: ${provider.auth.signup}`,
            })
          : null,
        // Catalog descriptions are untrusted: `text` assigns textContent.
        provider.notes
          ? h("span", { class: "field-hint catalog-provider-notes", text: provider.notes })
          : null,
      ),
      h("div", { class: "catalog-provider-controls" }, modelSelect, modelInput, actions),
      keyArea,
      probeBox,
    );
    row.addEventListener("contextmenu", (event) => {
      event.preventDefault();
      event.stopPropagation();
      openProviderContextMenu(provider, row, {
        active: false,
        onDeleted: async () => {
          await refreshProviders();
        },
      });
    });
    return row;
  };

  const providerSortLabel = (provider) =>
    String(provider.name || provider.id || "").toLowerCase();
  const providerFreeRank = (provider) => {
    switch (String(provider.free || "unknown")) {
      case "full":
        return 0;
      case "trial":
        return 1;
      case "limited":
        return 2;
      default:
        return 3;
    }
  };
  const providerKeyRank = (provider) => {
    switch (providerKeyStatus(provider)) {
      case "not-needed":
        return 0;
      case "saved":
        return 1;
      case "env":
        return 2;
      default:
        return 3;
    }
  };
  const sortProviders = (list) => {
    const mode = providerSort.value || "default";
    const sorted = [...list];
    switch (mode) {
      case "name":
        sorted.sort((a, b) => providerSortLabel(a).localeCompare(providerSortLabel(b)));
        break;
      case "name-desc":
        sorted.sort((a, b) => providerSortLabel(b).localeCompare(providerSortLabel(a)));
        break;
      case "models":
        sorted.sort(
          (a, b) =>
            (Array.isArray(b.models) ? b.models.length : 0) -
              (Array.isArray(a.models) ? a.models.length : 0) ||
            providerSortLabel(a).localeCompare(providerSortLabel(b)),
        );
        break;
      case "free":
        sorted.sort(
          (a, b) =>
            providerFreeRank(a) - providerFreeRank(b) ||
            providerSortLabel(a).localeCompare(providerSortLabel(b)),
        );
        break;
      case "key":
        sorted.sort(
          (a, b) =>
            providerKeyRank(a) - providerKeyRank(b) ||
            providerSortLabel(a).localeCompare(providerSortLabel(b)),
        );
        break;
      case "source":
        sorted.sort(
          (a, b) =>
            String(a.source || "").localeCompare(String(b.source || "")) ||
            providerSortLabel(a).localeCompare(providerSortLabel(b)),
        );
        break;
      default:
        break;
    }
    return sorted;
  };

  const renderProviders = () => {
    providerList.replaceChildren();
    const filter = currentProviderFilter();
    let visible = filterProviders(catalogProviders, filter);
    if (filter.noCardPhone) {
      visible = visible.filter((p) => !p.auth?.card && !p.auth?.phone);
    }
    visible = sortProviders(visible);
    if (visible.length === 0) {
      providerList.append(
        h("div", {
          class: "field-hint",
          text: t(
            "settings.catalog.noProviders",
            "No providers in the merged catalog. Load a catalog above first.",
          ),
        }),
      );
      return;
    }
    for (const provider of visible) {
      providerList.append(providerRow(provider));
    }
    if (pendingProviderHighlight.size > 0) {
      const wanted = pendingProviderHighlight;
      pendingProviderHighlight = new Set();
      let first = null;
      for (const row of providerList.querySelectorAll(".catalog-provider-row")) {
        if (!wanted.has(row.dataset.providerId || "")) continue;
        row.classList.add("flash");
        if (!first) first = row;
      }
      if (first) first.scrollIntoView({ block: "center" });
    }
  };

  const refreshProviders = async () => {
    try {
      const data = await call("catalog.providers");
      catalogProviders = Array.isArray(data?.providers) ? data.providers : [];
      const usableCount = catalogProviders.filter((provider) => provider?.usable).length;
      providerStatus.textContent = `${catalogProviders.length} ${t(
        "settings.catalog.providerCount",
        "catalog providers",
      )} · ${usableCount} ${t("settings.catalog.usableCount", "usable")}`;
      renderProviders();
      loadProviderEntries().then(() => renderBuiltinProviders());
    } catch (error) {
      providerStatus.textContent = describeError(error);
    }
  };

  const renderBuiltinProviders = () => {
    builtinProviderList.replaceChildren();
    const builtins = (state.providerEntries || []).filter(
      (entry) => entry.origin === "builtin",
    );
    if (builtins.length === 0) {
      builtinProviderList.append(
        h("div", { class: "field-hint", text: "Loading built-in providers…" }),
      );
      return;
    }
    for (const entry of builtins) {
      const asCatalog = {
        id: entry.id,
        name: entry.label || entry.id,
        endpoints:
          entry.kind === "anthropic"
            ? { openai: null, anthropic: entry.baseUrl || "" }
            : { openai: entry.baseUrl || "", anthropic: null },
        auth: {
          anonymous: entry.id === "opencode" && entry.auth?.kind === "opencode",
          env: entry.auth?.env || (entry.id === "opencode-go" ? "OPENCODE_GO_API_KEY" : ""),
          keyUrl: entry.auth?.keyUrl || "",
        },
        models: Array.isArray(entry.models) ? entry.models : [],
        hasKey: Boolean(entry.hasKey),
        envDetected: Boolean(entry.envDetected),
        capability: entry.capability || null,
        free: entry.free || "unknown",
      };
      builtinProviderList.append(providerRow(asCatalog));
    }
  };
  renderBuiltinProviders();

  const providerToolbar = h(
    "div",
    { class: "catalog-provider-toolbar" },
    providerSearch,
    providerSort,
    filterOpenai.node,
    filterNoKey.node,
    filterHasKey.node,
    filterTools.node,
    filterFree.node,
    filterNoCardPhone.node,
  );

  // Sequential capability test over every usable provider, with progress and
  // a cancel button.
  const testAllStatus = h("span", { class: "field-hint", text: "" });
  let testAllCancelled = false;
  const testAllButton = h("button", {
    type: "button",
    class: "ghost small",
    text: t("settings.catalog.testAll", "Test all usable"),
    onClick: async () => {
      const targets = catalogProviders.filter((provider) => provider.usable);
      if (targets.length === 0) {
        showToast(
          t("settings.catalog.testAll.none", "No usable providers to test."),
        );
        return;
      }
      testAllCancelled = false;
      testAllButton.disabled = true;
      testAllCancel.hidden = false;
      try {
        for (let index = 0; index < targets.length; ++index) {
          if (testAllCancelled) break;
          const provider = targets[index];
          const model = provider.models?.[0]?.id || "";
          testAllStatus.textContent = `${index + 1}/${targets.length}: ${
            provider.name || provider.id
          }…`;
          try {
            const result = await call("catalog.probe", {
              providerId: provider.id,
              model,
            });
            probeResults.set(provider.id, { result, model });
          } catch (error) {
            probeResults.set(provider.id, {
              result: { ok: false, error: describeError(error) },
              model,
            });
          }
        }
        testAllStatus.textContent = testAllCancelled
          ? t("settings.catalog.testAll.cancelled", "Cancelled.")
          : t("settings.catalog.testAll.done", "Done.");
        await refreshProviders();
      } finally {
        testAllButton.disabled = false;
        testAllCancel.hidden = true;
      }
    },
  });
  const testAllCancel = h("button", {
    type: "button",
    class: "ghost small",
    text: t("settings.catalog.cancel", "Cancel"),
    hidden: true,
    onClick: () => {
      testAllCancelled = true;
    },
  });
  const testAllRow = h(
    "div",
    { class: "field-row catalog-test-all" },
    testAllButton,
    testAllCancel,
    testAllStatus,
  );

  const providerSection = h(
    "div",
    { class: "catalog-provider-section" },
    h("div", {
      class: "field-hint",
      text: t(
        "settings.catalog.providerHint",
        "Providers from the merged catalog. Save a key to the credential store, probe its capabilities, then activate it as the current provider.",
      ),
    }),
    providerToolbar,
    testAllRow,
    providerStatus,
    providerList,
  );

  const diffBlock = (title, items, kind) => {
    if (!Array.isArray(items) || items.length === 0) return null;
    return h(
      "div",
      { class: `catalog-diff ${kind}` },
      h("div", { class: "catalog-diff-title", text: `${title} (${items.length})` }),
      h("div", { class: "catalog-diff-items", text: items.join(", ") }),
    );
  };

  const removeCatalogResult = async (name, card, discard, added = []) => {
    try {
      const response = await call(
        discard ? "catalog.discard" : "catalog.commit",
        { names: [name] },
      );
      if (discard || response?.ok) {
        card.remove();
        if (discard) {
          showToast(`${t("settings.catalog.discarded", "Discarded")}: ${name}`);
        } else {
          const addedCount = Array.isArray(added) ? added.length : 0;
          showToast(
            addedCount > 0
              ? t("settings.catalog.appliedCount", "Applied {name}: {count} provider(s) added")
                  .replace("{name}", name)
                  .replace("{count}", String(addedCount))
              : `${t("settings.catalog.applied", "Applied")}: ${name}`,
          );
          if (addedCount > 0) {
            // Clear filters so the new entries are guaranteed to be visible,
            // switch to the Catalog list and flash the added rows.
            providerSearch.value = "";
            for (const box of [
              filterOpenai,
              filterNoKey,
              filterHasKey,
              filterTools,
              filterFree,
              filterNoCardPhone,
            ]) {
              box.input.checked = false;
            }
            pendingProviderHighlight = new Set(added.map(String));
            if (currentSettingsTab !== "catalog") {
              setActiveTab("catalog");
            }
          }
        }
      } else {
        showToast(
          response?.failed?.[0]?.error || response?.reloadError || "Commit failed",
          { kind: "error" },
        );
      }
      await refreshCatalog();
      await refreshProviders();
    } catch (error) {
      showToast(describeError(error), { kind: "error" });
    }
  };

  const renderCatalogResults = (response) => {
    catalogResults.replaceChildren();
    const results = Array.isArray(response?.results) ? response.results : [];
    for (const result of results) {
      const added = Array.isArray(result.diff?.added) ? result.diff.added : [];
      const actions = h("span", { class: "catalog-result-actions" });
      if (result.ok && result.staged) {
        actions.append(
          h("button", {
            type: "button",
            class: "primary small",
            text: t("settings.catalog.apply", "Apply"),
            onClick: () => removeCatalogResult(result.name, card, false, added),
          }),
          h("button", {
            type: "button",
            class: "ghost small",
            text: t("settings.catalog.discard", "Discard"),
            onClick: () => removeCatalogResult(result.name, card, true),
          }),
        );
      }
      const card = h(
        "div",
        { class: `catalog-result ${result.ok ? "ok" : "failed"}` },
        h(
          "div",
          { class: "catalog-result-head" },
          h("span", { class: "catalog-loader-name", text: result.name }),
          h("span", {
            class: `badge${result.ok ? "" : " attention"}`,
            text: result.ok
              ? `${result.providerCount || 0} ${t("settings.catalog.providers", "providers")}`
              : t("settings.catalog.failed", "failed"),
          }),
          actions,
        ),
        result.ok
          ? h(
              "div",
              { class: "catalog-diff-list" },
              diffBlock(t("settings.catalog.diff.added", "Added"), result.diff?.added, "added") ||
                null,
              diffBlock(t("settings.catalog.diff.removed", "Removed"), result.diff?.removed, "removed") ||
                null,
              diffBlock(
                t("settings.catalog.diff.changed", "Changed limits"),
                result.diff?.changedLimits,
                "changed",
              ) ||
                null,
              (result.diff?.added || []).length === 0 &&
                (result.diff?.removed || []).length === 0 &&
                (result.diff?.changedLimits || []).length === 0
                ? h("div", {
                    class: "field-hint",
                    text: t("settings.catalog.noChanges", "No changes"),
                  })
                : null,
            )
          : h(
              "div",
              { class: "catalog-failure" },
              h("div", { text: result.error || t("settings.catalog.failed", "failed") }),
              result.stderrTail
                ? h("pre", {
                    class: "catalog-stderr",
                    text: t("settings.catalog.stderr", "stderr (tail)") + "\n" + result.stderrTail,
                  })
                : null,
            ),
      );
      catalogResults.append(card);
    }
  };

  const runCatalogLoad = async (all) => {
    if (catalogBusy) return;
    const names = selectedCatalogNames();
    if (!all && names.length === 0) {
      showToast(t("settings.catalog.selectFirst", "Select at least one loader"));
      return;
    }
    setCatalogBusy(true);
    progressRows.clear();
    catalogProgress.replaceChildren();
    catalogProgress.hidden = false;
    catalogResults.replaceChildren();
    try {
      const response = await call(
        "catalog.load",
        all ? { all: true } : { names },
      );
      renderCatalogResults(response);
      if (Array.isArray(response?.unknown) && response.unknown.length > 0) {
        showToast(
          `${t("settings.catalog.unknown", "Unknown loader")}: ${response.unknown.join(", ")}`,
          { kind: "error" },
        );
      }
    } catch (error) {
      showToast(describeError(error), { kind: "error" });
    } finally {
      setCatalogBusy(false);
      await refreshCatalog();
    }
  };

  const handleCatalogProgress = (params) => {
    const name = String(params?.name || "");
    if (!name) return;
    catalogProgress.hidden = false;
    let row = progressRows.get(name);
    if (!row) {
      row = h("div", { class: "catalog-progress-row" });
      progressRows.set(name, row);
      catalogProgress.append(row);
    }
    const index = Number(params.index) || 0;
    const total = Number(params.total) || 0;
    if (params.state === "running") {
      row.className = "catalog-progress-row running";
      row.textContent = `${name}: ${t("settings.catalog.loading", "loading…")} (${index}/${total})`;
    } else {
      row.className = `catalog-progress-row ${params.ok ? "ok" : "failed"}`;
      row.textContent = `${name}: ${
        params.ok
          ? t("settings.catalog.done", "done")
          : params.error || t("settings.catalog.failed", "failed")
      }`;
    }
  };
  const unsubscribeCatalogProgress = rpc.on("catalog.progress", handleCatalogProgress);
  // A provider settings dialog opened from the left pane (or another modal)
  // can change baseUrl/kind/key; keep this Catalog tab in sync.
  const onProviderSettingsChanged = () => {
    refreshProviders();
    refreshCatalog();
  };
  window.addEventListener(
    "kantoku-provider-settings-changed",
    onProviderSettingsChanged,
  );

  const catalogToolbar = h(
    "div",
    { class: "field-row catalog-toolbar" },
    catalogButton(
      t("settings.catalog.loadSelected", "Load selected"),
      () => runCatalogLoad(false),
    ),
    catalogButton(
      t("settings.catalog.loadAll", "Load all"),
      () => runCatalogLoad(true),
    ),
    catalogButton(
      t("settings.catalog.openDefinition", "Open definition file"),
      async () => {
        try {
          const response = await call("catalog.open_definition");
          showToast(
            response?.ok
              ? `${t("settings.catalog.opened", "Opened")}: ${response.path}`
              : response?.error || "Failed to open definition file",
            { kind: response?.ok ? "info" : "error" },
          );
        } catch (error) {
          showToast(describeError(error), { kind: "error" });
        }
      },
    ),
    catalogButton(
      t("settings.catalog.openCatalogUrl", "Open Free Providers Catalog"),
      async () => {
        try {
          const response = await call("catalog.open_url", {
            url: "https://github.com/RitOnchain/awesome-free-ai-apis",
          });
          showToast(
            response?.ok
              ? `${t("settings.catalog.opened", "Opened")}: ${response.url}`
              : response?.error || "Failed to open catalog URL",
            { kind: response?.ok ? "info" : "error" },
          );
        } catch (error) {
          showToast(describeError(error), { kind: "error" });
        }
      },
    ),
    catalogButton(t("settings.catalog.reload", "Reload"), async () => {
      try {
        const response = await call("catalog.reload");
        if (!response?.ok) {
          showToast(response?.error || "Reload failed", { kind: "error" });
        }
        await refreshCatalog();
      } catch (error) {
        showToast(describeError(error), { kind: "error" });
      }
    }),
  );

  const catalogLoaderMount = h("div", { class: "modal-form" });
  const loaderSection = h(
    "div",
    { class: "modal-form" },
    h("div", {
      class: "field-hint",
      text: t(
        "settings.catalog.hint",
        "Catalog loaders fetch and normalize provider lists. Loading only stages a diff; Apply commits it and reloads the merged catalog.",
      ),
    }),
    catalogToolbar,
    catalogList,
    catalogProgress,
    catalogResults,
    catalogStatus,
  );

  const catalogPanel = h(
    "div",
    { class: "modal-form", hidden: true },
    catalogLoaderMount,
    providerSection,
  );


  const proxyStatusBadge = h("span", {
    class: "badge muted",
    text: t("settings.proxy.status.stopped", "Stopped"),
  });
  const proxyToggleBtn = h("button", {
    type: "button",
    class: "ghost small",
    text: t("settings.proxy.start", "Start"),
  });
  const proxyEnabledChk = mkCheck(
    t(
      "settings.proxy.enabled",
      "Enable the local LLM endpoint (start now and on launch)",
    ),
    false,
  );
  const proxyPortInput = h("input", {
    type: "number",
    class: "text-input",
    min: "1024",
    max: "65535",
    value: "18080",
  });
  const proxyApiModeSelect = h(
    "select",
    { class: "select" },
    [
      { value: "both", label: t("settings.proxy.mode.both", "Both (OpenAI + Anthropic)") },
      {
        value: "openai",
        label: t(
          "settings.proxy.mode.openai",
          "OpenAI compatible (/v1/chat/completions, /v1/models)",
        ),
      },
      {
        value: "anthropic",
        label: t("settings.proxy.mode.anthropic", "Anthropic compatible (/v1/messages)"),
      },
    ].map((opt) => h("option", { value: opt.value, text: opt.label })),
  );
  const proxyPrimaryProviderSelect = h("select", { class: "select" });
  const proxyModelListId = `proxy-models-${Math.random().toString(36).slice(2, 8)}`;
  const proxyPrimaryModelInput = h("input", {
    type: "text",
    class: "text-input",
    list: proxyModelListId,
    placeholder: "(default for selected provider)",
  });
  const proxyPrimaryModelDatalist = h("datalist", { id: proxyModelListId });
  const proxyFallbackChk = mkCheck(
    t("settings.proxy.fallback", "Automatically fall back to other usable free providers on error (429 / 5xx)"),
    true,
  );
  const proxyEndpointHint = h("div", { class: "field-hint" });
  const proxyStatsLine = h("div", { class: "field-hint", text: "" });
  let proxyLoaded = false;

  const updateProxyEndpointHint = () => {
    const port = Number(proxyPortInput.value) || 18080;
    const mode = proxyApiModeSelect.value || "both";
    const lines = [];
    if (mode === "both" || mode === "openai") {
      lines.push(`OpenAI: http://127.0.0.1:${port}/v1`);
    }
    if (mode === "both" || mode === "anthropic") {
      lines.push(`Anthropic: http://127.0.0.1:${port}`);
    }
    proxyEndpointHint.textContent = `${t(
      "settings.proxy.bind",
      "Local endpoint (127.0.0.1 only)",
    )}: ${lines.join("  |  ")}`;
  };

  const syncProxyModelDatalist = () => {
    const pid = proxyPrimaryProviderSelect.value;
    const entry = pid ? providerEntryById(pid) : null;
    const models = [
      ...new Set([
        ...(entry ? providerModelIds(entry) : []),
        ...(pid ? getLiveModelsForProvider(pid) : []),
      ]),
    ];
    proxyPrimaryModelDatalist.replaceChildren(
      ...models.map((m) => h("option", { value: String(m) })),
    );
  };

  const syncProxyProviderOptions = (selectedId = "") => {
    const usable = visibleProviderEntries(state.providerEntries || []);
    const options = [
      h("option", {
        value: "",
        text: "Auto (first usable free provider)",
        selected: !selectedId,
      }),
      ...usable.map((entry) =>
        h("option", {
          value: entry.id,
          text: providerEntryLabel(entry),
          selected: entry.id === selectedId,
        }),
      ),
    ];
    proxyPrimaryProviderSelect.replaceChildren(...options);
    syncProxyModelDatalist();
  };

  const applyProxyStatusToUi = (status) => {
    if (!status) return;
    const running = Boolean(status.running);
    const port = Number(status.port || status.config?.port || 18080);
    proxyStatusBadge.className = `badge ${running ? "ok" : "muted"}`;
    proxyStatusBadge.textContent = running
      ? t("settings.proxy.status.running", "Running on 127.0.0.1:{port}").replace(
          "{port}",
          String(port),
        )
      : t("settings.proxy.status.stopped", "Stopped");
    proxyToggleBtn.textContent = running
      ? t("settings.proxy.stop", "Stop")
      : t("settings.proxy.start", "Start");
    if (status.config) {
      proxyEnabledChk.input.checked = Boolean(status.config.enabled);
      proxyPortInput.value = String(status.config.port || 18080);
      proxyApiModeSelect.value = status.config.apiMode || "both";
      syncProxyProviderOptions(status.config.primaryProvider || "");
      proxyPrimaryModelInput.value = status.config.primaryModel || "";
      proxyFallbackChk.input.checked = status.config.fallbackFree !== false;
    }
    if (status.stats) {
      const s = status.stats;
      const last = s.lastProvider ? ` · Last: ${s.lastProvider}/${s.lastModel || ""}` : "";
      const err = s.lastError ? ` · Error: ${s.lastError}` : "";
      proxyStatsLine.textContent = t(
        "settings.proxy.stats",
        "Requests: {total} (ok: {ok}, failed: {failed}, fallbacks: {fallbacks}){last}{error}",
      )
        .replace("{total}", String(s.requestsTotal || 0))
        .replace("{ok}", String(s.requestsSucceeded || 0))
        .replace("{failed}", String(s.requestsFailed || 0))
        .replace("{fallbacks}", String(s.fallbacksTriggered || 0))
        .replace("{last}", last)
        .replace("{error}", err);
    }
    updateProxyEndpointHint();
  };

  const refreshProxyStatus = async () => {
    try {
      await loadProviderEntries();
      const status = await call("proxy.status");
      proxyLoaded = true;
      applyProxyStatusToUi(status);
    } catch (error) {
      proxyStatsLine.textContent = describeError(error);
    }
  };

  proxyPortInput.addEventListener("input", updateProxyEndpointHint);
  proxyApiModeSelect.addEventListener("change", updateProxyEndpointHint);
  proxyPrimaryProviderSelect.addEventListener("change", syncProxyModelDatalist);
  proxyToggleBtn.addEventListener("click", async () => {
    proxyToggleBtn.disabled = true;
    try {
      const cur = await call("proxy.status");
      if (cur?.running) {
        const stopped = await call("proxy.stop");
        applyProxyStatusToUi(stopped);
      } else {
        const started = await call("proxy.start", {
          port: Math.max(1024, Math.min(65535, Number(proxyPortInput.value) || 18080)),
          apiMode: proxyApiModeSelect.value,
          primaryProvider: proxyPrimaryProviderSelect.value,
          primaryModel: proxyPrimaryModelInput.value.trim(),
          fallbackFree: proxyFallbackChk.input.checked,
        });
        if (!started?.ok && started?.error) {
          showToast(started.error, { kind: "error" });
        }
        applyProxyStatusToUi(started?.status || started);
      }
    } catch (error) {
      showToast(describeError(error), { kind: "error" });
    } finally {
      proxyToggleBtn.disabled = false;
    }
  });
  updateProxyEndpointHint();

  const proxyPanel = h(
    "div",
    { class: "modal-form", hidden: true },
    h("div", {
      class: "field-hint",
      text: t(
        "settings.proxy.hint",
        "Expose a localhost-only OpenAI / Anthropic compatible endpoint that forwards requests to your selected provider and transparently falls back to other usable free providers on error.",
      ),
    }),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.proxy.status.label", "Local LLM status"),
      }),
      h("div", { class: "field-row" }, proxyStatusBadge, proxyToggleBtn),
    ),
    proxyEnabledChk.node,
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.proxy.port", "Listen port (127.0.0.1)"),
      }),
      proxyPortInput,
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.proxy.apiMode", "API compatibility"),
      }),
      proxyApiModeSelect,
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.proxy.primaryProvider", "Provider"),
      }),
      proxyPrimaryProviderSelect,
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.proxy.primaryModel", "Model (optional)"),
      }),
      proxyPrimaryModelInput,
      proxyPrimaryModelDatalist,
    ),
    proxyFallbackChk.node,
    proxyEndpointHint,
    proxyStatsLine,
  );

  const chatDisplay = loadChatDisplaySettings();
  const chatFontSizeInput = h("input", {
    type: "number",
    class: "text-input",
    min: "10",
    max: "24",
    step: "1",
    value: String(chatDisplay.fontSize),
  });
  const chatLineHeightInput = h("input", {
    type: "number",
    class: "text-input",
    min: "1",
    max: "2.5",
    step: "0.05",
    value: String(chatDisplay.lineHeight),
  });
  const chatUserIndentInput = h("input", {
    type: "number",
    class: "text-input",
    min: "0",
    max: "100",
    step: "1",
    value: String(chatDisplay.userIndent),
  });
  const chatSupervisorIndentInput = h("input", {
    type: "number",
    class: "text-input",
    min: "0",
    max: "100",
    step: "1",
    value: String(chatDisplay.supervisorIndent),
  });
  const chatToolIndentInput = h("input", {
    type: "number",
    class: "text-input",
    min: "0",
    max: "100",
    step: "1",
    value: String(chatDisplay.toolIndent),
  });
  const chkHideRepeatedHeaders = mkCheck(
    t(
      "settings.chat.hideRepeatedHeaders",
      "Hide repeated SUPERVISOR / [Chat] / provider-model headers until they change",
    ),
    chatDisplay.hideRepeatedHeaders,
  );
  const translationLanguageSelect = h(
    "select",
    { class: "select" },
    TRANSLATION_LANGUAGE_OPTIONS.map((option) =>
      h("option", {
        value: option.value,
        text: option.label,
        selected: option.value === chatDisplay.translationLanguage,
      }),
    ),
  );
  const approvalDisplaySelect = h(
    "select",
    { class: "select" },
    [
      {
        value: "inline",
        label: t("settings.approval.inline", "Inline in chat"),
      },
      {
        value: "dialog",
        label: t("settings.approval.dialog", "Dialog window"),
      },
    ].map((option) =>
      h("option", {
        value: option.value,
        text: option.label,
        selected: option.value === chatDisplay.approvalDisplay,
      }),
    ),
  );
  const applyChatDisplayFromInputs = () => {
    const fontSize = clampNumber(
      chatFontSizeInput.value,
      10,
      24,
      DEFAULT_CHAT_FONT_SIZE,
    );
    const lineHeight = clampNumber(
      chatLineHeightInput.value,
      1,
      2.5,
      DEFAULT_CHAT_LINE_HEIGHT,
    );
    const userIndent = clampNumber(
      chatUserIndentInput.value,
      0,
      100,
      DEFAULT_CHAT_USER_INDENT,
    );
    const supervisorIndent = clampNumber(
      chatSupervisorIndentInput.value,
      0,
      100,
      DEFAULT_CHAT_SUPERVISOR_INDENT,
    );
    const toolIndent = clampNumber(
      chatToolIndentInput.value,
      0,
      100,
      DEFAULT_CHAT_TOOL_INDENT,
    );
    const settings = {
      fontSize,
      lineHeight,
      userIndent,
      supervisorIndent,
      toolIndent,
      hideRepeatedHeaders: Boolean(chkHideRepeatedHeaders.input.checked),
      translationLanguage:
        translationLanguageSelect.value || DEFAULT_CHAT_TRANSLATION_LANGUAGE,
      approvalDisplay:
        approvalDisplaySelect.value === "dialog" ? "dialog" : "inline",
    };
    applyChatDisplaySettings(settings);
    saveChatDisplaySettings(settings);
    chat?.setHideRepeatedHeaders?.(settings.hideRepeatedHeaders);
  };
  chatFontSizeInput.addEventListener("input", applyChatDisplayFromInputs);
  chatLineHeightInput.addEventListener("input", applyChatDisplayFromInputs);
  chatUserIndentInput.addEventListener("input", applyChatDisplayFromInputs);
  chatSupervisorIndentInput.addEventListener("input", applyChatDisplayFromInputs);
  chatToolIndentInput.addEventListener("input", applyChatDisplayFromInputs);
  chkHideRepeatedHeaders.input.addEventListener(
    "change",
    applyChatDisplayFromInputs,
  );
  translationLanguageSelect.addEventListener(
    "change",
    applyChatDisplayFromInputs,
  );
  approvalDisplaySelect.addEventListener(
    "change",
    applyChatDisplayFromInputs,
  );
  const resetChatDisplay = () => {
    chatFontSizeInput.value = String(DEFAULT_CHAT_FONT_SIZE);
    chatLineHeightInput.value = String(DEFAULT_CHAT_LINE_HEIGHT);
    chatUserIndentInput.value = String(DEFAULT_CHAT_USER_INDENT);
    chatSupervisorIndentInput.value = String(DEFAULT_CHAT_SUPERVISOR_INDENT);
    chatToolIndentInput.value = String(DEFAULT_CHAT_TOOL_INDENT);
    chkHideRepeatedHeaders.input.checked = DEFAULT_CHAT_HIDE_REPEATED_HEADERS;
    translationLanguageSelect.value = DEFAULT_CHAT_TRANSLATION_LANGUAGE;
    approvalDisplaySelect.value = DEFAULT_CHAT_APPROVAL_DISPLAY;
    applyChatDisplayFromInputs();
  };
  const resetChatDisplayBtn = h("button", {
    type: "button",
    class: "ghost small",
    text: t("settings.chat.reset", "Reset"),
    onClick: resetChatDisplay,
  });

  const themeSelect = h(
    "select",
    { class: "select" },
    [
      { value: "dark", label: t("settings.theme.dark", "Dark") },
      { value: "light", label: t("settings.theme.light", "Light") },
    ].map((opt) =>
      h("option", {
        value: opt.value,
        text: opt.label,
        selected: opt.value === (state.theme || "dark"),
      }),
    ),
  );
  themeSelect.addEventListener("change", () => {
    saveThemeSetting(themeSelect.value);
  });

  const ptyShellSelect = h(
    "select",
    { class: "select" },
    [
      { value: "powershell", label: t("settings.pty.powershell", "PowerShell") },
      { value: "bash", label: t("settings.pty.bash", "bash") },
      { value: "custom", label: t("settings.pty.custom", "Custom command") },
    ].map((option) =>
      h("option", {
        value: option.value,
        text: option.label,
        selected: option.value === loadPtyShell(),
      }),
    ),
  );
  const ptyShellCommandInput = h("input", {
    type: "text",
    class: "text-input",
    value: loadPtyShellCommand(),
    placeholder: t(
      "settings.pty.command.placeholder",
      "e.g. pwsh.exe -NoLogo",
    ),
    spellcheck: "false",
    autocomplete: "off",
  });
  const ptyShellCommandField = h(
    "div",
    { class: "field" },
    h("label", {
      class: "field-label",
      text: t("settings.pty.command", "Shell command line"),
    }),
    ptyShellCommandInput,
    h("div", {
      class: "field-hint",
      text: t(
        "settings.pty.command.hint",
        "Passed as the full command line to launch (Windows) / shell executable (POSIX).",
      ),
    }),
  );
  const syncPtySettingsControls = () => {
    ptyShellCommandField.hidden = ptyShellSelect.value !== "custom";
    ptyShellCommandInput.disabled = ptyShellSelect.value !== "custom";
  };
  ptyShellSelect.addEventListener("change", () => {
    savePtyShell(ptyShellSelect.value);
    syncPtySettingsControls();
  });
  ptyShellCommandInput.addEventListener("input", () => {
    savePtyShellCommand(ptyShellCommandInput.value);
  });
  ptyShellCommandInput.addEventListener("change", () => {
    savePtyShellCommand(ptyShellCommandInput.value);
  });
  syncPtySettingsControls();
  const ptyPanel = h(
    "div",
    { class: "modal-form", hidden: true },
    h("div", {
      class: "field-hint",
      text: t(
        "settings.pty.hint",
        "Shell used when starting the workspace PTY. Kill the running PTY and reopen it to apply.",
      ),
    }),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.pty.shell", "PTY shell"),
      }),
      ptyShellSelect,
    ),
    ptyShellCommandField,
    h("div", {
      class: "field-hint",
      text: t(
        "settings.pty.preset.hint",
        "PowerShell and bash resolve the platform default (on Windows, Git Bash is auto-detected for bash). Choose Custom command to launch another shell or pass arguments.",
      ),
    }),
  );

  const displayPanel = h(
    "div",
    { class: "modal-form", hidden: true },
    h(
      "div",
      { class: "field" },
      h("label", { class: "field-label", text: t("settings.theme", "Theme") }),
      themeSelect,
    ),
    h("div", { class: "field" }, h("label", { class: "field-label", text: t("settings.language", "UI Language") }), langSelect),
    chkComfyui.node,
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.chat.fontSize", "Chat font size (px)"),
      }),
      h("div", { class: "field-row" }, chatFontSizeInput, resetChatDisplayBtn),
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.chat.lineHeight", "Chat line spacing"),
      }),
      chatLineHeightInput,
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.chat.userIndent", "USER indentation (px)"),
      }),
      chatUserIndentInput,
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t(
          "settings.chat.supervisorIndent",
          "SUPERVISOR indentation (px)",
        ),
      }),
      chatSupervisorIndentInput,
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t(
          "settings.chat.toolIndent",
          "🛠️ / ⚡ (tools / activity) indentation (px)",
        ),
      }),
      chatToolIndentInput,
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t(
          "settings.chat.translationLanguage",
          "Translation target language",
        ),
      }),
      translationLanguageSelect,
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t(
          "settings.approval.display",
          "Approval request display",
        ),
      }),
      approvalDisplaySelect,
    ),
    chkHideRepeatedHeaders.node,
  );

  const initialContextWindow = (() => {
    const configured = Number(current.contextWindow);
    if (Number.isFinite(configured) && configured > 0) {
      return Math.floor(
        Math.min(
          CONTEXT_WINDOW_MAX_TOKENS,
          Math.max(CONTEXT_WINDOW_MIN_TOKENS, configured),
        ),
      );
    }
    return currentContextWindowTokens();
  })();
  const contextWindowInput = h("input", {
    type: "number",
    class: "text-input",
    min: String(CONTEXT_WINDOW_MIN_TOKENS),
    max: String(CONTEXT_WINDOW_MAX_TOKENS),
    step: "1024",
    value: String(initialContextWindow),
  });
  const contextWindowValue = h("div", { class: "field-hint" });
  const syncContextWindowHint = () => {
    const value = clampNumber(
      contextWindowInput.value,
      CONTEXT_WINDOW_MIN_TOKENS,
      CONTEXT_WINDOW_MAX_TOKENS,
      DEFAULT_CONTEXT_WINDOW_TOKENS,
    );
    contextWindowValue.textContent = t(
      "settings.context.current",
      "Current limit: {tokens} tokens ({value}) · used for the top bar, Resources panel, and automatic context compaction.",
    )
      .replace("{tokens}", formatTokens(value).replace(/\.0(?=[kMB]?$)/, ""))
      .replace("{value}", String(Math.floor(value)));
  };
  contextWindowInput.addEventListener("input", syncContextWindowHint);
  syncContextWindowHint();
  const resetContextWindowBtn = h("button", {
    type: "button",
    class: "ghost small",
    text: t("settings.context.reset", "Reset to default (200k)"),
    onClick: () => {
      contextWindowInput.value = String(DEFAULT_CONTEXT_WINDOW_TOKENS);
      syncContextWindowHint();
    },
  });
  const contextPanel = h(
    "div",
    { class: "modal-form", hidden: true },
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.context.window", "Context window size (tokens)"),
      }),
      h("div", { class: "field-row" }, contextWindowInput, resetContextWindowBtn),
      contextWindowValue,
    ),
    h("div", {
      class: "field-hint",
      text: t(
        "settings.context.hint",
        "Set this to the active model's context window. It controls the used / max display in the top bar and Resources panel as well as when the agent automatically compacts context.",
      ),
    }),
  );

  const appVersion = String(state.serverInfo?.version || "").trim();
  const protocolVersion = String(
    state.serverInfo?.protocolVersion || state.workspace?.protocolVersion || "",
  ).trim();
  const versionNotice = (text) => h("div", { class: "version-notice", text });
  const versionPanel = h(
    "div",
    { class: "modal-form", hidden: true },
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.version.app", "Kantoku version"),
      }),
      h("div", {
        class: "version-value",
        text: appVersion || t("settings.version.unknown", "Unknown"),
      }),
      protocolVersion
        ? h("div", {
            class: "field-hint",
            text: `${t("settings.version.protocol", "RPC protocol")}: ${protocolVersion}`,
          })
        : null,
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.version.copyright", "Copyright"),
      }),
      versionNotice(
        t(
          "settings.version.kantoku",
          "Kantoku — Copyright (c) 2026 2nek — MIT License",
        ),
      ),
    ),
    h(
      "div",
      { class: "field" },
      h("label", {
        class: "field-label",
        text: t("settings.version.thirdParty", "Third-party copyright notices"),
      }),
      h(
        "div",
        { class: "version-notices" },
        versionNotice(
          t(
            "settings.version.thirdParty.json",
            "nlohmann/json — MIT License — Copyright (c) 2013-2023 Niels Lohmann",
          ),
        ),
        versionNotice(
          t(
            "settings.version.thirdParty.xterm",
            "xterm.js / @xterm/addon-fit — MIT License — Copyright (c) 2014-2024 The xterm.js authors",
          ),
        ),
        versionNotice(
          t(
            "settings.version.thirdParty.webview2",
            "Microsoft Edge WebView2 Runtime / SDK — Copyright (c) Microsoft Corporation. All rights reserved.",
          ),
        ),
        versionNotice(
          t(
            "settings.version.thirdParty.libcurl",
            "libcurl (POSIX builds) — curl License — Copyright (c) 1996-2024 Daniel Stenberg and contributors",
          ),
        ),
        versionNotice(
          t(
            "settings.version.thirdParty.catalog",
            "Free provider catalog data: Free-LLM (nejib1) / awesome-free-ai-apis (RitOnchain) — subject to their respective licenses",
          ),
        ),
      ),
    ),
  );

  let currentSettingsTab = tab;
  const setActiveTab = (which) => {
    currentSettingsTab = which;
    providerTabBtn.classList.toggle("active", which === "provider");
    providerTabBtn.setAttribute("aria-selected", String(which === "provider"));
    autoTabBtn.classList.toggle("active", which === "auto");
    autoTabBtn.setAttribute("aria-selected", String(which === "auto"));
    permTabBtn.classList.toggle("active", which === "perm");
    permTabBtn.setAttribute("aria-selected", String(which === "perm"));
    catalogTabBtn.classList.toggle("active", which === "catalog");
    catalogTabBtn.setAttribute("aria-selected", String(which === "catalog"));
    proxyTabBtn.classList.toggle("active", which === "proxy");
    proxyTabBtn.setAttribute("aria-selected", String(which === "proxy"));
    displayTabBtn.classList.toggle("active", which === "display");
    displayTabBtn.setAttribute("aria-selected", String(which === "display"));
    ptyTabBtn.classList.toggle("active", which === "pty");
    ptyTabBtn.setAttribute("aria-selected", String(which === "pty"));
    contextTabBtn.classList.toggle("active", which === "context");
    contextTabBtn.setAttribute("aria-selected", String(which === "context"));
    versionTabBtn.classList.toggle("active", which === "version");
    versionTabBtn.setAttribute("aria-selected", String(which === "version"));
    providerPanel.hidden = which !== "provider";
    autoPanel.hidden = which !== "auto";
    permPanel.hidden = which !== "perm";
    catalogPanel.hidden = which !== "catalog";
    proxyPanel.hidden = which !== "proxy";
    displayPanel.hidden = which !== "display";
    ptyPanel.hidden = which !== "pty";
    contextPanel.hidden = which !== "context";
    versionPanel.hidden = which !== "version";
    if (which === "provider") {
      providerLoaderMount.append(loaderSection);
    } else if (which === "catalog") {
      catalogLoaderMount.append(loaderSection);
    }
    if (which === "provider" || which === "catalog") {
      for (const cb of catalogList.querySelectorAll('input[type="checkbox"][data-name]')) {
        const isPre = cb.dataset.name === "predefined-ai-apis";
        cb.checked = which === "provider" ? isPre : !isPre;
      }
    }
  };
  providerTabBtn.addEventListener("click", () => {
    setActiveTab("provider");
    refreshCatalog();
  });
  autoTabBtn.addEventListener("click", () => setActiveTab("auto"));
  permTabBtn.addEventListener("click", () => setActiveTab("perm"));
  catalogTabBtn.addEventListener("click", () => {
    setActiveTab("catalog");
    refreshCatalog();
    refreshProviders();
  });
  proxyTabBtn.addEventListener("click", () => {
    setActiveTab("proxy");
    refreshProxyStatus();
  });
  displayTabBtn.addEventListener("click", () => setActiveTab("display"));
  ptyTabBtn.addEventListener("click", () => setActiveTab("pty"));
  contextTabBtn.addEventListener("click", () => setActiveTab("context"));
  versionTabBtn.addEventListener("click", () => setActiveTab("version"));

  const body = h(
    "div",
    {},
    tabBar,
    providerPanel,
    autoPanel,
    permPanel,
    catalogPanel,
    proxyPanel,
    displayPanel,
    ptyPanel,
    contextPanel,
    versionPanel,
  );
  const modal = openModal({
    title: t("settings.title", "Settings"),
    subtitle: current.apiKeyResolved
      ? "API key is currently resolved."
      : "API key is not resolved yet — set a reference or paste a key.",
    className: "settings-modal",
    body,
    onClose: () => {
      unsubscribeCatalogProgress();
      window.removeEventListener(
        "kantoku-provider-settings-changed",
        onProviderSettingsChanged,
      );
    },
    actions: [
      { label: "Cancel", className: "ghost small", onSelect: () => modal.close("cancel") },
      {
        label: "Save",
        className: "primary small",
        onSelect: async () => {
          if (!modelInput.value.trim()) {
            setActiveTab("provider");
            modelInput.focus();
            showToast("Default Model is required", { kind: "error" });
            return;
          }
          saveGlobalPermissions(globalPermEditor.values());
          saveAutoContext({
            includeWorkspaceFolders: chkFolders.input.checked,
            includeMode: chkMode.input.checked,
            includeAttachments: chkAttach.input.checked,
            includeSessionInfo: chkSessionInfo.input.checked,
            includeTimestamp: chkTimestamp.input.checked,
            includeClaudeMd: chkClaudeMd.input.checked,
            customText: customTextArea.value,
          });
          try {
            if (proxyLoaded) {
              await call("proxy.config.set", {
                enabled: proxyEnabledChk.input.checked,
                port: Math.max(1024, Math.min(65535, Number(proxyPortInput.value) || 18080)),
                apiMode: proxyApiModeSelect.value,
                primaryProvider: proxyPrimaryProviderSelect.value,
                primaryModel: proxyPrimaryModelInput.value.trim(),
                fallbackFree: proxyFallbackChk.input.checked,
              });
            }
            const contextWindow = Math.floor(
              clampNumber(
                contextWindowInput.value,
                CONTEXT_WINDOW_MIN_TOKENS,
                CONTEXT_WINDOW_MAX_TOKENS,
                DEFAULT_CONTEXT_WINDOW_TOKENS,
              ),
            );
            const saved = await call("gui.config.save", {
              providerKind: providerSelect.value,
              baseUrl: baseUrlInput.value.trim(),
              model: modelInput.value.trim(),
              apiKeyInput: keyInput.value.trim(),
              autoTitle: chkAutoTitle.input.checked,
              comfyuiEnabled: chkComfyui.input.checked,
              contextWindow,
            });
            state.providerConfig = saved;
            if (Number.isFinite(Number(saved?.contextWindow))) {
              try {
                localStorage.setItem(
                  CONTEXT_WINDOW_STORAGE_KEY,
                  String(Math.floor(Number(saved.contextWindow))),
                );
              } catch {
                // Storage unavailable; state.providerConfig still applies.
              }
            }
            if (state.workspace) {
              state.workspace.model = saved.model || state.workspace.model;
            }
            await loadProviderEntries();
            renderHeader();
            renderResources();
            modal.close("save");
            showToast(
              saved.apiKeyResolved
                ? `Saved (${saved.providerKind} / ${saved.model})`
                : `Saved (${saved.providerKind} / ${saved.model}) — API key unresolved`,
              { kind: saved.apiKeyResolved ? "info" : "error" },
            );
          } catch (error) {
            showToast(describeError(error), { kind: "error" });
          }
        },
      },
    ],
  });

  if (providerSelect && baseUrlInput && modelInput && keyInput) {
    providerSelect.addEventListener("change", () => {
      if (providerSelect.value === "opencode") {
        baseUrlInput.value = "https://opencode.ai/zen/v1";
        if (!modelInput.value || modelInput.value === "gpt-4o-mini" || modelInput.value === "deepseek-v4.1-flash") {
          modelInput.value = "subq-savant-1.4-free";
        }
        if (!keyInput.value || keyInput.value.startsWith("env:") || keyInput.value === "opencode:opencode-go") {
          keyInput.value = "opencode:opencode";
        }
      } else if (providerSelect.value === "opencode-go") {
        baseUrlInput.value = "https://opencode.ai/zen/go/v1";
        if (!modelInput.value || modelInput.value === "gpt-4o-mini" || modelInput.value === "subq-savant-1.4-free") {
          modelInput.value = "deepseek-v4.1-flash";
        }
        if (!keyInput.value || keyInput.value.startsWith("env:") || keyInput.value === "opencode:opencode") {
          keyInput.value = "opencode:opencode-go";
        }
      } else if (providerSelect.value === "anthropic") {
        baseUrlInput.value = "https://api.anthropic.com";
        if (keyInput.value === "opencode:opencode" || keyInput.value === "opencode:opencode-go") {
          keyInput.value = "env:ANTHROPIC_API_KEY";
        }
      } else {
        baseUrlInput.value = "https://api.openai.com/v1";
        if (keyInput.value === "opencode:opencode" || keyInput.value === "opencode:opencode-go") {
          keyInput.value = "env:OPENAI_API_KEY";
        }
      }
      syncProviderModelDatalist(providerSelect.value);
      fetchModelsForSettings({ silent: true });
    });
    keyInput.addEventListener("change", () => {
      if (keyInput.value.trim()) {
        fetchModelsForSettings({ silent: false });
      }
    });
  }

  setActiveTab(tab);
  if (tab === "provider") {
    refreshCatalog();
  } else if (tab === "catalog") {
    refreshCatalog();
    refreshProviders();
  }
}

// ---------------------------------------------------------------------------
// Session branching / fork / labels / context_edit pruning
// ---------------------------------------------------------------------------

async function branchSession(entryId) {
  if (!state.activeSessionId || !entryId) return;
  if (isActiveRunInProgress()) {
    showToast(
      t(
        "session.branch.running",
        "Cannot switch branches while the agent is running",
      ),
      { kind: "info" },
    );
    return;
  }
  try {
    await call("session.branch", { sessionId: state.activeSessionId, entryId });
    showToast(
      t(
        "session.branch.done",
        "Branched here; the active leaf moved to this message",
      ),
    );
    await loadActiveSession({ seen: false });
    await refreshSessionsNow();
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

async function forkSession(
  sessionId,
  { entryId = "", purpose = "", useWorktree = false } = {},
) {
  if (!sessionId) return;
  const params = {
    sessionId,
    ...(entryId ? { entryId } : {}),
    purpose,
    useWorktree: Boolean(useWorktree),
  };
  try {
    const result = await call("session.fork", params);
    const newSessionId = result?.sessionId || "";
    if (newSessionId) {
      const allPrefs = state.sessionPrefs || loadSessionPrefs();
      const sourceWorktree = sessionWorktreeInfo(sessionId);
      const pref = buildForkSessionPref({
        sourcePref: allPrefs[sessionId] || {},
        sourceIsWorktree: isWorktreeActive(sourceWorktree),
        resultWorktree: result?.data?.worktree || null,
        resultCwd: result?.data?.cwd || "",
        workspace: state.workspace?.workspace || "",
      });
      saveSessionPref(newSessionId, pref);
    }
    if (useWorktree && result?.data?.worktreeSkipped) {
      showToast(
        t(
          "worktree.skipped",
          "Git worktree was not created (not a Git repository); using the folder directly.",
        ),
        { kind: "info" },
      );
    }
    showToast(t("session.fork.done", "Session forked"));
    await refreshSessionsNow();
    if (newSessionId) {
      if (state.collapsedSessions.has(sessionId)) {
        state.collapsedSessions.delete(sessionId);
        saveCollapsed();
      }
      await selectSession(newSessionId);
    }
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

function openForkSessionDialog({
  sessionId = state.activeSessionId,
  entryId = "",
  entryPreview = "",
  title = "",
} = {}) {
  if (!sessionId) {
    showToast(t("composer.attach.selectSession", "Select a session first"), {
      kind: "info",
    });
    return;
  }
  const session = state.sessions.find((item) => item.sessionId === sessionId);
  const active = state.activeSessionId === sessionId ? state.activeSession : null;
  const sourceName =
    String(
      session?.purpose ||
        session?.title ||
        active?.info?.purpose ||
        active?.session?.title ||
        sessionId,
    ).trim() || sessionId;
  const targetText = entryId
    ? t("session.fork.fromMessage", "From message {entryId}: {preview}")
        .replace("{entryId}", entryId)
        .replace("{preview}", String(entryPreview || "").trim())
    : t("session.fork.fromActiveLeaf", "From active leaf");
  const defaultPurpose =
    String(title || "").trim() ||
    t("session.fork.defaultTitle", "{name} (fork)").replace(
      "{name}",
      sourceName,
    );
  formModal({
    title: t("session.fork.dialogTitle", "Fork session"),
    subtitle: `${sourceName} — ${targetText}`,
    fields: [
      {
        name: "purpose",
        label: t("session.fork.purpose", "Session name"),
        value: defaultPurpose,
        placeholder: t(
          "session.fork.purpose.placeholder",
          "Name for the forked session",
        ),
        required: true,
      },
      {
        name: "useWorktree",
        label: t("session.fork.useWorktree", "Create a Git worktree"),
        type: "checkbox",
        value: false,
        hint: t(
          "session.fork.useWorktree.hint",
          "Create a new Git worktree for the fork",
        ),
      },
    ],
    submitLabel: t("session.fork.submit", "Fork"),
    cancelLabel: t("common.cancel", "Cancel"),
    onSubmit: async (values) => {
      const purpose = String(values.purpose || "").trim();
      await forkSession(sessionId, {
        entryId,
        purpose,
        useWorktree: Boolean(values.useWorktree),
      });
    },
  });
}

function labelEntry(entryId) {
  if (!state.activeSessionId || !entryId) return;
  formModal({
    title: t("session.label.title", "Label entry"),
    subtitle: entryId,
    fields: [
      {
        name: "note",
        label: t("session.label.field", "Label"),
        placeholder: t(
          "session.label.placeholder",
          "e.g. keep for the final summary",
        ),
        required: true,
      },
    ],
    submitLabel: t("session.label.submit", "Add label"),
    onSubmit: async (values) => {
      await call("gui.session.label", {
        sessionId: state.activeSessionId,
        targetId: entryId,
        note: values.note,
      });
      showToast(t("session.label.done", "Label added"));
      await loadActiveSession({ seen: false });
    },
  });
}

async function pruneEntry(entryId) {
  if (!state.activeSessionId || !entryId) return;
  const ok = await confirmDialog({
    title: t("session.prune.title", "Prune from context?"),
    message: t(
      "session.prune.message",
      "The entry stays in the session log, but it is excluded from the model context from now on (context_edit).",
    ),
    details: entryId,
    confirmLabel: t("session.prune.confirm", "Prune"),
    danger: true,
  });
  if (!ok) return;
  try {
    await call("gui.context.prune", {
      sessionId: state.activeSessionId,
      targetId: entryId,
      exclude: true,
    });
    showToast(t("session.prune.done", "Pruned from context"));
    await loadActiveSession({ seen: false });
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

// ---------------------------------------------------------------------------
// Task operations (checkbox, bulk bar, per-task menu, create/import)
// ---------------------------------------------------------------------------

function parseList(text) {
  return String(text || "")
    .split(/[,\n]/)
    .map((part) => part.trim())
    .filter(Boolean);
}

async function applyTaskPlan(taskId, plan) {
  return attempt("task.status", {
    taskId,
    status: plan.status,
    complete: Boolean(plan.complete),
    actor: "user",
    reason: plan.reason || "GUI action",
  });
}

async function runTaskAction(actionId, task) {
  const action = TASK_ACTIONS.find((item) => item.id === actionId);
  const actionLabel = action
    ? t(`tasks.action.${action.id}.label`, action.label)
    : actionId;
  const plan = taskActionPlan(actionId, task);
  if (!plan) {
    showToast(
      t("tasks.action.notApplicable", "{action} does not apply to {id}")
        .replace("{action}", actionLabel)
        .replace("{id}", task.id),
      { kind: "info" },
    );
    return;
  }
  if (actionId === "cancel" || actionId === "takeover") {
    const ok = await confirmDialog({
      title:
        actionId === "cancel"
          ? t("tasks.action.cancel.confirmTitle", "Cancel {id}?").replace("{id}", task.id)
          : t("tasks.action.takeover.confirmTitle", "Takeover {id}?").replace(
              "{id}",
              task.id,
            ),
      message:
        actionId === "cancel"
          ? t("tasks.action.cancel.confirmMessage", "{title} will be cancelled.").replace(
              "{title}",
              task.title || task.id,
            )
          : t(
              "tasks.action.takeover.confirmMessage",
              "{title} will be marked done as a manual takeover.",
            ).replace("{title}", task.title || task.id),
      confirmLabel: actionLabel,
      danger: actionId === "cancel",
    });
    if (!ok) return;
  }
  const result = await applyTaskPlan(task.id, plan);
  if (!result.ok) showToast(describeError(result.error), { kind: "error" });
  await refreshTasksNow();
}

async function runBulkTaskAction(actionId, taskIds) {
  const action = TASK_ACTIONS.find((item) => item.id === actionId);
  const actionLabel = action
    ? t(`tasks.action.${action.id}.label`, action.label)
    : actionId;
  const tasks = taskIds.map((id) => state.tasks.find((task) => task.id === id)).filter(Boolean);
  const { applicable, skipped } = planBulkAction(actionId, tasks);
  if (applicable.length === 0) {
    showToast(
      t("tasks.bulk.none", "No selected task supports {action}").replace(
        "{action}",
        actionLabel,
      ),
      { kind: "info" },
    );
    return;
  }
  if (actionId === "cancel") {
    const ok = await confirmDialog({
      title: t("tasks.bulk.cancelConfirmTitle", "Cancel {count} task(s)?").replace(
        "{count}",
        String(applicable.length),
      ),
      message: t(
        "tasks.bulk.cancelConfirmMessage",
        "Cancelled tasks stop being scheduled.",
      ),
      confirmLabel: t("tasks.bulk.cancelConfirmLabel", "Cancel tasks"),
      danger: true,
    });
    if (!ok) return;
  }
  let failed = 0;
  for (const { task, plan } of applicable) {
    const result = await applyTaskPlan(task.id, plan);
    if (!result.ok) failed += 1;
  }
  await refreshTasksNow();
  tasksView.clearSelection();
  showToast(
    t("tasks.bulk.result", "{action}: {updated} updated{skipped}{failed}")
      .replace("{action}", actionLabel)
      .replace("{updated}", String(applicable.length - failed))
      .replace(
        "{skipped}",
        skipped.length
          ? t("tasks.bulk.skipped", " · {count} skipped").replace(
              "{count}",
              String(skipped.length),
            )
          : "",
      )
      .replace(
        "{failed}",
        failed
          ? t("tasks.bulk.failed", " · {count} failed").replace(
              "{count}",
              String(failed),
            )
          : "",
      ),
    { kind: failed ? "error" : "info" },
  );
}

async function toggleTask(task, done) {
  const plan = toggleTaskPlan(task, done);
  if (!plan) {
    await refreshTasksNow();
    return;
  }
  const result = await applyTaskPlan(task.id, plan);
  if (!result.ok) showToast(describeError(result.error), { kind: "error" });
  await refreshTasksNow();
}

function openTaskForm({ parent = null, task = null } = {}) {
  const editing = Boolean(task);
  const fields = [
    {
      name: "title",
      label: t("tasks.form.title", "Title"),
      required: true,
      value: task?.title || "",
    },
    {
      name: "priority",
      label: t("tasks.form.priority", "Priority"),
      type: "number",
      value: task?.priority ?? 0,
      min: 0,
      max: 9,
    },
    {
      name: "labels",
      label: t("tasks.form.labels", "Labels"),
      placeholder: t("tasks.form.labels.placeholder", "comma separated"),
      value: (task?.labels || []).join(", "),
    },
  ];
  if (!editing) {
    fields.splice(
      1,
      0,
      {
        name: "projectId",
        label: t("tasks.form.project", "Group"),
        type: "select",
        value: parent ? parent.projectId || "" : activeProjectId() || "",
        options: [
          { value: "", label: t("tasks.form.noProject", "(no group)") },
          ...state.projects.map((project) => ({ value: project.id, label: project.title })),
        ],
      },
      {
        name: "parentId",
        label: t("tasks.form.parent", "Parent task"),
        type: "select",
        value: parent?.id || "",
        options: [
          { value: "", label: t("tasks.form.noParent", "(root task)") },
          ...state.tasks.map((item) => ({
            value: item.id,
            label: `${item.id} · ${truncate(item.title || "", 40)}`,
          })),
        ],
      },
    );
    fields.push(
      {
        name: "dependsOn",
        label: t("tasks.form.dependsOn", "Depends on"),
        placeholder: t("tasks.form.dependsOn.placeholder", "comma separated task ids"),
      },
      {
        name: "spec",
        label: t("tasks.fold.spec", "Spec"),
        type: "textarea",
        rows: 3,
        placeholder: t("tasks.form.spec.placeholder", "Free text or a JSON object"),
      },
    );
  }
  formModal({
    title: editing
      ? t("tasks.form.editTitle", "Edit {id}").replace("{id}", task.id)
      : parent
        ? t("tasks.form.childTitle", "New child of {id}").replace("{id}", parent.id)
        : t("tasks.form.newTitle", "New task"),
    fields,
    submitLabel: editing
      ? t("tasks.form.update", "Update")
      : t("tasks.form.create", "Create"),
    onSubmit: async (values) => {
      if (editing) {
        const params = { taskId: task.id, title: values.title };
        params.priority = Number(values.priority) || 0;
        params.labels = parseList(values.labels);
        await call("task.update", params);
        showToast(
          t("tasks.form.updated", "Updated {id}").replace("{id}", task.id),
        );
      } else {
        const params = { title: values.title, priority: Number(values.priority) || 0 };
        if (values.projectId) params.projectId = values.projectId;
        if (values.parentId) params.parentId = values.parentId;
        const labels = parseList(values.labels);
        if (labels.length) params.labels = labels;
        const dependencies = parseList(values.dependsOn);
        if (dependencies.length) params.dependsOn = dependencies;
        if (String(values.spec || "").trim()) {
          try {
            params.spec = JSON.parse(values.spec);
          } catch {
            params.spec = { text: values.spec };
          }
        }
        const created = await call("task.create", params);
        showToast(
          t("tasks.form.created", "Created {id}").replace("{id}", created.id),
        );
      }
      await refreshTasksNow();
    },
  });
}

function openTaskImport() {
  formModal({
    title: t("tasks.import.title", "Import Markdown cards"),
    subtitle: t(
      "tasks.import.subtitle",
      "Each card starts with a heading such as “## T-10 Title” and may declare “Depends on: T-1”.",
    ),
    width: "560px",
    fields: [
      {
        name: "markdown",
        label: t("tasks.import.markdown", "Markdown"),
        type: "textarea",
        rows: 14,
        required: true,
        placeholder: t(
          "tasks.import.placeholder",
          "## T-10 First card\nDepends on: T-1\n\nBody…",
        ),
      },
      {
        name: "overwrite",
        label: t("tasks.import.overwrite", "Overwrite tasks with the same id"),
        type: "checkbox",
        value: false,
      },
    ],
    submitLabel: t("tasks.import.submit", "Import"),
    onSubmit: async (values) => {
      const result = await call("task.import", {
        markdown: values.markdown,
        overwrite: Boolean(values.overwrite),
      });
      if (!result.ok && result.errors?.length) {
        throw new Error(result.errors.join("\n"));
      }
      showToast(
        t("tasks.import.done", "Imported {count} task(s)").replace(
          "{count}",
          String(result.importedIds?.length || 0),
        ),
      );
      if (result.errors?.length) {
        showToast(
          t("tasks.import.errors", "{count} card(s) had errors").replace(
            "{count}",
            String(result.errors.length),
          ),
          { kind: "error" },
        );
      }
      await refreshTasksNow();
    },
  });
}

function taskMenu(task, anchor) {
  const actions = TASK_ACTIONS.filter((action) => taskActionPlan(action.id, task));
  const statusLabel = t(`tasks.status.${task.status}`, String(task.status));
  openMenu(anchor, [
    { heading: `${task.id} · ${statusLabel}` },
    ...actions.map((action) => ({
      label: t(`tasks.action.${action.id}.label`, action.label),
      title: t(`tasks.action.${action.id}.title`, action.title),
      icon: action.icon,
      danger: action.danger,
      onSelect: () => runTaskAction(action.id, task),
    })),
    "separator",
    {
      label: t("tasks.menu.edit", "Edit…"),
      icon: "✎",
      onSelect: () => openTaskForm({ task }),
    },
    {
      label: t("tasks.menu.newChild", "New child…"),
      icon: "＋",
      onSelect: () => openTaskForm({ parent: task }),
    },
    {
      label: t("tasks.menu.delete", "Delete"),
      icon: "⌫",
      danger: true,
      onSelect: async () => {
        const ok = await confirmDialog({
          title: t("tasks.menu.delete.title", "Delete {id}?").replace(
            "{id}",
            task.id,
          ),
          message: t(
            "tasks.menu.delete.message",
            "The task file is removed. This cannot be undone.",
          ),
          confirmLabel: t("tasks.menu.delete.confirm", "Delete"),
          danger: true,
        });
        if (!ok) return;
        try {
          await call("task.delete", { taskId: task.id });
          await refreshTasksNow();
        } catch (error) {
          showToast(describeError(error), { kind: "error" });
        }
      },
    },
  ]);
}

// ---------------------------------------------------------------------------
// Pinned group ordering
// ---------------------------------------------------------------------------

async function reorderPinned(kind, fromId, toId) {
  try {
    if (kind === "session") {
      const ids = state.graphNodes
        .filter((item) => item.pinned)
        .sort((a, b) => (a.pinOrder || 0) - (b.pinOrder || 0))
        .map((item) => item.sessionId);
      const ordered = reorderIds(ids, fromId, toId);
      for (const [index, id] of ordered.entries()) {
        await call("session.pin", { sessionId: id, pinned: true, order: index + 1 });
      }
    } else {
      const ids = state.projects
        .filter((item) => item.pinned)
        .sort((a, b) => (a.pinOrder || 0) - (b.pinOrder || 0))
        .map((item) => item.id);
      const ordered = reorderIds(ids, fromId, toId);
      for (const [index, id] of ordered.entries()) {
        await call("project.pin", { projectId: id, pinned: true, order: index + 1 });
      }
    }
    await refreshSessionsNow();
  } catch (error) {
    showToast(describeError(error), { kind: "error" });
  }
}

// ---------------------------------------------------------------------------
// Approvals
// ---------------------------------------------------------------------------

async function decideApproval(approvalId, decision) {
  await call("approval.decide", { approvalId, decision });
  await refreshEscalationsNow();
}

async function allowApprovalFolder({ approvalId, request, folder }) {
  const sid = request.sessionId || state.activeSessionId;
  if (sid && folder) {
    const pref = (state.sessionPrefs && state.sessionPrefs[sid]) || {};
    const baseFolders = Array.isArray(pref.folders) && pref.folders.length > 0
      ? pref.folders
      : sessionFoldersList();
    const readDirs = [...new Set([...(pref.readDirs || baseFolders), folder])];
    const isWrite = request.tool === "write" || request.tool === "edit";
    const writeDirs = isWrite
      ? [...new Set([...(pref.writeDirs || baseFolders), folder])]
      : pref.writeDirs;
    saveSessionPref(sid, {
      ...pref,
      readDirs,
      ...(writeDirs ? { writeDirs } : {}),
    });
  }
  await decideApproval(approvalId || request.id, "approved");
  if (folder) {
    showToast(
      t("approval.folderAllowed", "Permanently allowed folder: {folder}").replace(
        "{folder}",
        folder,
      ),
    );
  }
}

function openApprovalModal(request) {
  if (!request) return;
  const body = h("div", { class: "approval-body" });
  if (request.reason) body.append(h("div", { class: "card-question", text: request.reason }));
  body.append(
    h("div", { class: "approval-meta" },
      request.tool ? h("span", { class: "chip", text: request.tool }) : null,
      request.sessionId ? h("span", { class: "chip muted", text: request.sessionId }) : null,
      h("span", { class: "chip muted", text: request.id }),
    ),
  );
  if (request.arguments) {
    body.append(
      h("pre", { class: "json" },
        h("code", { text: JSON.stringify(request.arguments, null, 2) }),
      ),
    );
  }
  const modal = openModal({
    title: "Approval required",
    subtitle: "A destructive or privileged operation is waiting.",
    className: "approval-modal",
    body,
    actions: [
      {
        label: "Deny",
        className: "ghost small",
        onSelect: async () => {
          await decideApproval(request.id, "denied");
          modal.close();
        },
      },
      {
        label: "Approve (Session)",
        className: "primary small",
        autofocus: true,
        onSelect: async () => {
          await decideApproval(request.id, "approved");
          modal.close();
        },
      },
      ...(request.arguments?.folder
        ? [
            {
              label: t("approval.allowFolder", "Always Allow Folder"),
              className: "primary small",
              onSelect: async () => {
                const folder = String(request.arguments.folder);
                await allowApprovalFolder({
                  approvalId: request.id,
                  request,
                  folder,
                });
                modal.close();
              },
            },
          ]
        : []),
      { label: "Later", className: "ghost small", onSelect: () => modal.close("later") },
    ],
  });
}

function getApprovalDisplayMode() {
  return loadChatDisplaySettings().approvalDisplay === "dialog"
    ? "dialog"
    : "inline";
}

function maybeShowInlineApproval() {
  const pending = state.approvals.filter(
    (request) => !seenApprovalIds.has(request.id),
  );
  for (const request of pending) {
    seenApprovalIds.add(request.id);
    if (!request.sessionId || request.sessionId === state.activeSessionId) {
      chat.addApproval(request);
    } else {
      showToast(
        t(
          "approval.otherSession",
          "Approval requested in another session ({id})",
        ).replace("{id}", String(request.sessionId)),
        { kind: "info" },
      );
    }
  }
}

function maybeOpenApproval() {
  const next = state.approvals.find((request) => !seenApprovalIds.has(request.id));
  if (!next) return;
  seenApprovalIds.add(next.id);
  openApprovalModal(next);
}

// ---------------------------------------------------------------------------
// Composer
// ---------------------------------------------------------------------------

function currentAttachments(sessionId = state.activeSessionId) {
  if (!sessionId) return [];
  if (!state.sessionAttachments) state.sessionAttachments = {};
  return state.sessionAttachments[sessionId] || [];
}

function setAttachments(paths, sessionId = state.activeSessionId) {
  if (!sessionId) return;
  if (!state.sessionAttachments) state.sessionAttachments = {};
  state.sessionAttachments[sessionId] = [
    ...new Set((paths || []).map((item) => String(item || "").trim()).filter(Boolean)),
  ];
  renderAttachments();
  saveCurrentSessionUiState(sessionId);
}

function renderAttachments() {
  const box = $("composer-attachments");
  if (!box) return;
  const list = currentAttachments();
  if (list.length === 0) {
    box.hidden = true;
    box.replaceChildren();
    return;
  }
  box.hidden = false;
  box.replaceChildren(
    ...list.map((filePath, index) =>
      h(
        "span",
        { class: "attachment-chip", title: filePath },
        h("span", { class: "attachment-chip-name", text: `📎 ${basename(filePath)}` }),
        h("button", {
          type: "button",
          class: "attachment-chip-remove",
          title: t("composer.attachment.remove", "Remove attachment"),
          "aria-label": t("composer.attachment.removeOne", "Remove {name}").replace(
            "{name}",
            basename(filePath),
          ),
          text: "×",
          onClick: () => {
            const next = [...list];
            next.splice(index, 1);
            setAttachments(next);
          },
        }),
      ),
    ),
  );
}

async function pickAttachments() {
  if (!state.activeSessionId) {
    showToast(t("composer.attach.selectSession", "Select a session first"), { kind: "info" });
    return;
  }
  const res = await attempt("gui.file.pick", {
    title: t("composer.attach.pickTitle", "Select files to attach"),
    initialDir: sessionFolderPath() || state.workspace?.workspace || "",
    multiple: true,
  });
  if (res.ok && Array.isArray(res.value?.paths) && res.value.paths.length > 0) {
    setAttachments([...currentAttachments(), ...res.value.paths]);
  } else if (!res.ok) {
    showToast(describeError(res.error), { kind: "error" });
  }
}

const SLASH_COMMANDS = [
  { cmd: "/help", desc: "Show available slash commands", takesArgs: false },
  { cmd: "/new", desc: "Create a new session", takesArgs: false },
  { cmd: "/tree", desc: "Show branches and switch branch", takesArgs: false },
  { cmd: "/branch", desc: "Switch the active branch to an entry: /branch <entryId>", takesArgs: true },
  { cmd: "/fork", desc: "Fork this session into a new session: /fork [title]", takesArgs: true },
  { cmd: "/attach", desc: "Attach one or more files to the prompt", takesArgs: false },
  { cmd: "/folder", desc: "Manage session folders (/folder or /folder add <path>)", takesArgs: true },
  { cmd: "/permissions", desc: "Open Read/Write folder permissions tree", takesArgs: false },
  { cmd: "/mode", desc: "Alias for /harness: /mode plan|build|design|coding", takesArgs: true },
  { cmd: "/harness", desc: "Switch harness: /harness <id> (no id = current)", takesArgs: true },
  { cmd: "/model", desc: "Set active session model: /model <name>", takesArgs: true },
  { cmd: "/models", desc: "List the active provider's models", takesArgs: false },
  { cmd: "/provider", desc: "Set provider: /provider <id> (usable providers)", takesArgs: true },
  { cmd: "/mcp", desc: "MCP subcommands: /mcp <list|enable|disable|register> ...", takesArgs: true },
  { cmd: "/skill", desc: "Skill subcommands: /skill <list|load <name>>", takesArgs: true },
  { cmd: "/settings", desc: "Open provider settings dialog", takesArgs: false },
  { cmd: "/clear", desc: "Clear composer draft and attachments", takesArgs: false },
  { cmd: "/cancel", desc: "Cancel the currently running agent turn", takesArgs: false },
];

let slashSelection = 0;

function matchingSlashCommands(text) {
  const trimmed = String(text || "").trimStart();
  if (!trimmed.startsWith("/") || trimmed.includes("\n")) return [];
  const firstToken = trimmed.split(/\s+/)[0].toLowerCase();
  if (trimmed.includes(" ")) {
    return SLASH_COMMANDS.filter((item) => item.cmd === firstToken);
  }
  return SLASH_COMMANDS.filter((item) => item.cmd.startsWith(firstToken));
}

function hideSlashMenu() {
  const menu = $("slash-menu");
  if (!menu) return;
  menu.hidden = true;
  menu.replaceChildren();
}

function applySlashSuggestion(item, { executeIfNoArgs = false } = {}) {
  const input = $("composer-input");
  if (!input || !item) return;
  hideSlashMenu();
  if (!item.takesArgs && executeIfNoArgs) {
    input.value = "";
    autosizeComposer();
    runSlashCommand(item.cmd);
    return;
  }
  input.value = item.takesArgs ? `${item.cmd} ` : item.cmd;
  autosizeComposer();
  input.focus();
}

function renderSlashMenu() {
  const menu = $("slash-menu");
  const input = $("composer-input");
  if (!menu || !input) return;
  const matches = matchingSlashCommands(input.value);
  if (matches.length === 0) {
    hideSlashMenu();
    return;
  }
  if (slashSelection >= matches.length) slashSelection = 0;
  menu.hidden = false;
  menu.replaceChildren(
    ...matches.map((item, idx) =>
      h(
        "button",
        {
          type: "button",
          class: `slash-item${idx === slashSelection ? " active" : ""}`,
          role: "option",
          "aria-selected": String(idx === slashSelection),
          onMouseDown: (event) => {
            event.preventDefault();
            applySlashSuggestion(item, { executeIfNoArgs: true });
          },
        },
        h("span", { class: "slash-cmd", text: item.cmd }),
        h("span", { class: "slash-desc", text: item.desc }),
      ),
    ),
  );
}

async function runSlashCommand(rawText) {
  const trimmed = String(rawText || "").trim();
  const spaceIdx = trimmed.search(/\s/);
  const cmd = (spaceIdx === -1 ? trimmed : trimmed.slice(0, spaceIdx)).toLowerCase();
  const arg = spaceIdx === -1 ? "" : trimmed.slice(spaceIdx + 1).trim();

  if (cmd === "/help") {
    const lines = SLASH_COMMANDS.map((c) => `${c.cmd} — ${c.desc}`).join("\n");
    chat.appendNoticeEvent({ name: "commands", text: lines });
    return true;
  }
  if (cmd === "/new") {
    openNewSessionDialog({ projectId: activeProjectId() });
    return true;
  }
  if (cmd === "/tree") {
    if (!state.activeSessionId) {
      showToast(t("composer.attach.selectSession", "Select a session first"), {
        kind: "info",
      });
      return true;
    }
    openBranchSwitcherModal();
    return true;
  }
  if (cmd === "/branch") {
    if (!state.activeSessionId) {
      showToast(t("composer.attach.selectSession", "Select a session first"), {
        kind: "info",
      });
      return true;
    }
    if (!arg) {
      showToast(t("slash.branch.usage", "Usage: /branch <entryId>"), {
        kind: "info",
      });
      return true;
    }
    await branchSession(arg.trim());
    return true;
  }
  if (cmd === "/fork") {
    if (!state.activeSessionId) {
      showToast(t("composer.attach.selectSession", "Select a session first"), {
        kind: "info",
      });
      return true;
    }
    openForkSessionDialog({ sessionId: state.activeSessionId, title: arg });
    return true;
  }
  if (cmd === "/attach") {
    await pickAttachments();
    return true;
  }
  if (cmd === "/settings") {
    await openSettingsDialog();
    return true;
  }
  if (cmd === "/clear") {
    const input = $("composer-input");
    if (input) {
      input.value = "";
      autosizeComposer();
    }
    setAttachments([]);
    saveCurrentSessionUiState();
    showToast("Cleared composer and attachments");
    return true;
  }
  if (cmd === "/cancel") {
    await interruptActiveRun();
    return true;
  }
  if (cmd === "/folder") {
    if (!state.activeSessionId) {
      showToast(t("composer.attach.selectSession", "Select a session first"), { kind: "info" });
      return true;
    }
    if (arg.toLowerCase().startsWith("add ")) {
      const folder = arg.slice(4).trim();
      if (folder) {
        const folders = [...new Set([...sessionFoldersList(), folder])];
        const pref = currentSessionPref() || {};
        saveSessionPref(state.activeSessionId, { ...pref, cwd: folders[0], folders });
        renderHeader();
        showToast(`Added folder: ${folder}`);
        return true;
      }
    }
    openSessionFoldersDialog();
    return true;
  }
  if (cmd === "/permissions") {
    await openPermissionsDialog();
    return true;
  }
  if (cmd === "/mode" || cmd === "/harness") {
    if (!state.activeSessionId) {
      showToast(t("composer.attach.selectSession", "Select a session first"), { kind: "info" });
      return true;
    }
    const requested = arg.toLowerCase();
    if (!requested) {
      showToast(
        `Harness: ${sessionHarnessLabel()} (${(state.harnesses || [])
          .map((item) => item.id)
          .join(", ") || "coding, design, supervisor"})`,
      );
      return true;
    }
    const alias = { plan: "design", build: "coding" };
    const target = alias[requested] || requested;
    if (
      state.harnesses.length > 0 &&
      !state.harnesses.some((item) => String(item.id) === target)
    ) {
      showToast(
        `Unknown harness: ${target}. Available: ${state.harnesses
          .map((item) => item.id)
          .join(", ")}`,
        { kind: "info" },
      );
      return true;
    }
    await setHarness(target, { reason: "user" });
    return true;
  }
  if (cmd === "/model") {
    if (!state.activeSessionId) {
      showToast(t("composer.attach.selectSession", "Select a session first"), { kind: "info" });
      return true;
    }
    if (!arg) {
      showToast(`Current model: ${sessionModelLabel()}`);
      return true;
    }
    const pref = currentSessionPref() || {};
    saveSessionPref(state.activeSessionId, { ...pref, model: arg });
    renderHeader();
    showToast(`Model set to ${arg}`);
    return true;
  }
  if (cmd === "/models") {
    const provider = sessionProviderLabel();
    await loadProviderEntries();
    const forceRefresh = arg.trim().toLowerCase() === "refresh";
    const entry = providerEntryById(provider);
    if (entry) {
      const cached = getLiveModelsForProvider(provider);
      let models = [...new Set([...providerModelIds(entry), ...cached])];
      if (entry.group !== "builtin" && (forceRefresh || models.length === 0)) {
        const live = await attempt("catalog.models", { providerId: provider });
        if (live.ok && live.value?.ok && Array.isArray(live.value.models) && live.value.models.length > 0) {
          models = live.value.models;
          entry.models = [...models];
          saveLiveModelsCache(provider, models);
          renderSessionProviderModelControls();
        }
      }
      const currentModel = sessionModelLabel();
      const text =
        models.length === 0
          ? `(no models listed for ${entry.label || entry.id})\nCurrent model: ${currentModel}`
          : `Current: ${currentModel}\n\n${models.map((m) => `- ${m}`).join("\n")}`;
      chat.appendNoticeEvent({ name: `models (${entry.label || provider})`, text });
      return true;
    }
    if (!forceRefresh) {
      const cached = getLiveModelsForProvider(provider);
      if (cached.length > 0) {
        const currentModel = sessionModelLabel();
        const text = `Current: ${currentModel}\n\n${cached.map((m) => `- ${m}`).join("\n")}`;
        chat.appendNoticeEvent({ name: `models (${provider})`, text });
        return true;
      }
    }
    const res = await attempt("gui.models.list", { provider });
    if (!res.ok) {
      showToast(describeError(res.error), { kind: "error" });
      return true;
    }
    const models = res.value?.models || [];
    if (models.length > 0 && provider) {
      saveLiveModelsCache(provider, models);
      renderSessionProviderModelControls();
    }
    const currentModel = sessionModelLabel();
    if (!res.value?.ok && models.length === 0) {
      chat.appendNoticeEvent({
        name: `models (${provider})`,
        text: `Failed to fetch models: ${res.value?.error || "unknown error"}\nCurrent model: ${currentModel}`,
      });
      return true;
    }
    const text =
      models.length === 0
        ? `(no models returned)\nCurrent model: ${currentModel}`
        : `Current: ${currentModel}\n\n${models.map((m) => `- ${m}`).join("\n")}`;
    chat.appendNoticeEvent({ name: `models (${res.value?.providerKind || provider})`, text });
    return true;
  }
  if (cmd === "/provider") {
    if (!state.activeSessionId) {
      showToast(t("composer.attach.selectSession", "Select a session first"), { kind: "info" });
      return true;
    }
    await loadProviderEntries();
    const usable = visibleProviderEntries(state.providerEntries);
    const valid = usable.map((entry) => entry.id);
    const requested = arg.trim().toLowerCase();
    if (!requested) {
      showToast(`Usable providers: ${valid.join(", ") || "(none)"}`, { kind: "info" });
      return true;
    }
    const match =
      usable.find((entry) => entry.id.toLowerCase() === requested) ||
      usable.find((entry) =>
        String(entry.label || "").toLowerCase().startsWith(requested),
      );
    if (!match) {
      showToast(`Unknown or unusable provider: ${arg}. Usable: ${valid.join(", ")}`, {
        kind: "info",
      });
      return true;
    }
    const pref = currentSessionPref() || {};
    saveSessionPref(state.activeSessionId, { ...pref, provider: match.id });
    renderHeader();
    showToast(`Provider set to ${match.id}`);
    return true;
  }
  if (cmd === "/mcp") {
    const parts = arg ? arg.match(/(?:[^\s"]+|"[^"]*")+/g) || [] : [];
    const stripQuotes = (s) => s.replace(/^"(.*)"$/, "$1");
    const sub = (parts[0] || "list").toLowerCase();
    if (sub === "list") {
      const res = await attempt("mcp.list");
      if (!res.ok) {
        showToast(describeError(res.error), { kind: "error" });
        return true;
      }
      const servers = res.value?.servers || [];
      const text =
        servers.length === 0
          ? "(no MCP servers configured)"
          : servers
              .map(
                (s) =>
                  `${s.name} [${s.transport}] ${s.enabled ? "enabled" : "disabled"}${s.toolCount ? ` (${s.toolCount} tools)` : ""}`,
              )
              .join("\n");
      chat.appendNoticeEvent({ name: "mcp", text });
      return true;
    }
    if (sub === "enable" || sub === "disable") {
      const server = stripQuotes(parts[1] || "");
      if (!server) {
        showToast(`Usage: /mcp ${sub} <server>`, { kind: "info" });
        return true;
      }
      const res = await attempt(`mcp.${sub}`, { server });
      if (res.ok) {
        showToast(`MCP ${server} ${sub}d`);
        await refreshWorkspaceData();
      } else {
        showToast(describeError(res.error), { kind: "error" });
      }
      return true;
    }
    if (sub === "register") {
      const name = stripQuotes(parts[1] || "");
      const target = stripQuotes(parts[2] || "");
      const extraArgs = parts.slice(3).map(stripQuotes);
      if (!name || !target) {
        showToast("Usage: /mcp register <name> <command-or-url> [args...]", {
          kind: "info",
        });
        return true;
      }
      const params =
        target.startsWith("http://") || target.startsWith("https://")
          ? { name, url: target, enable: true }
          : { name, command: target, args: extraArgs, enable: true };
      const res = await attempt("mcp.register", params);
      if (res.ok) {
        showToast(`Registered & enabled MCP: ${name}`);
        await refreshWorkspaceTrust();
        await refreshWorkspaceData();
      } else {
        showToast(describeError(res.error), { kind: "error" });
      }
      return true;
    }
    showToast("Usage: /mcp <list|enable|disable|register>", { kind: "info" });
    return true;
  }
  if (cmd === "/skill") {
    const parts = arg ? arg.match(/(?:[^\s"]+|"[^"]*")+/g) || [] : [];
    const stripQuotes = (s) => s.replace(/^"(.*)"$/, "$1");
    const sub = (parts[0] || "list").toLowerCase();
    if (sub === "list") {
      const res = await attempt("skill.list");
      if (!res.ok) {
        showToast(describeError(res.error), { kind: "error" });
        return true;
      }
      const skills = res.value?.skills || [];
      const text =
        skills.length === 0
          ? "(no skills found)"
          : skills.map((s) => `- ${s.name}: ${s.description || ""}`).join("\n");
      chat.appendNoticeEvent({ name: "skills", text });
      return true;
    }
    if (sub === "load") {
      const name = stripQuotes(parts[1] || "");
      if (!name) {
        showToast("Usage: /skill load <name>", { kind: "info" });
        return true;
      }
      const res = await attempt("skill.load", { name });
      if (!res.ok) {
        showToast(describeError(res.error), { kind: "error" });
        return true;
      }
      chat.appendNoticeEvent({ name: `skill:${name}`, text: res.value?.content || "" });
      return true;
    }
    showToast("Usage: /skill <list|load <name>>", { kind: "info" });
    return true;
  }
  showToast(`Unknown command: ${cmd} (type /help)`, { kind: "info" });
  return true;
}

function autosizeComposer() {
  const input = $("composer-input");
  input.style.height = "auto";
  input.style.height = `${Math.min(220, Math.max(38, input.scrollHeight))}px`;
}

function hideHistoryMenu() {
  const menu = $("history-menu");
  if (!menu) return;
  menu.hidden = true;
  delete menu.dataset.scope;
  menu.replaceChildren();
}

function toggleHistoryMenu(scope = "global") {
  const menu = $("history-menu");
  const input = $("composer-input");
  if (!menu || !input) return;
  if (!menu.hidden && menu.dataset.scope === scope) {
    hideHistoryMenu();
    return;
  }
  hideSlashMenu();
  const sessionScope = scope === "session";
  const sessionId = state.activeSessionId;
  const items = sessionScope ? loadSessionInputHistory(sessionId) : loadInputHistory();
  const titleTemplate = sessionScope
    ? t("history.session.title", "Session history ({count})")
    : t("history.title", "All input history ({count})");
  const emptyText = sessionScope
    ? (sessionId
        ? t("history.session.empty", "No input history for this session yet.")
        : t("history.session.noSession", "Select a session first."))
    : t("history.empty", "No input history yet.");
  const header = h(
    "div",
    { class: "history-head" },
    h("span", {
      text: titleTemplate.replace("{count}", String(items.length)),
    }),
    items.length > 0
      ? h("button", {
          type: "button",
          class: "ghost tiny-chip",
          text: t("history.clear", "Clear"),
          onClick: (event) => {
            event.stopPropagation();
            if (sessionScope) {
              saveSessionInputHistory(sessionId, []);
            } else {
              saveInputHistory([]);
            }
            hideHistoryMenu();
          },
        })
      : null,
  );
  const rows =
    items.length > 0
      ? items.map((entry) =>
          h(
            "button",
            {
              type: "button",
              class: "history-item",
              title: entry,
              onClick: () => {
                input.value = entry;
                autosizeComposer();
                saveCurrentSessionUiState();
                hideHistoryMenu();
                input.focus();
              },
            },
            h("span", { class: "history-item-text", text: entry.replace(/\s+/g, " ") }),
          ),
        )
      : [h("div", { class: "history-empty", text: emptyText })];
  menu.dataset.scope = scope;
  menu.setAttribute(
    "aria-label",
    sessionScope ? "Session input history" : "Global input history",
  );
  menu.replaceChildren(header, ...rows);
  menu.hidden = false;
}

function updateProofreadButtonState() {
  const button = $("proofread-button");
  if (!button) return;
  const input = $("composer-input");
  const hasText = Boolean(input?.value.trim());
  button.disabled = proofreadingComposer || !hasText;
  button.textContent = proofreadingComposer
    ? t("composer.proofreading", "Proofreading…")
    : t("composer.proofread", "✍ Proofread");
}

async function proofreadComposerPrompt() {
  if (proofreadingComposer) return;
  const input = $("composer-input");
  if (!input) return;
  const originalText = input.value;
  const text = originalText.trim();
  if (!text) {
    showToast(
      t("composer.proofread.empty", "Enter a prompt to proofread first"),
      { kind: "info" },
    );
    return;
  }
  proofreadingComposer = true;
  hideSlashMenu();
  renderBadges();
  try {
    const corrected = String(
      (await proofreadPromptWithSessionLlm(text)) || "",
    ).trim();
    if (!corrected) {
      throw new Error(
        t(
          "composer.proofread.emptyResult",
          "The LLM returned an empty corrected prompt",
        ),
      );
    }
    if (input.value.trim() !== text) {
      showToast(
        t(
          "composer.proofread.changed",
          "The prompt changed while proofreading; result was not applied",
        ),
        { kind: "info" },
      );
      return;
    }
    input.value = corrected;
    autosizeComposer();
    renderSlashMenu();
    saveCurrentSessionUiState();
    input.focus();
    showToast(
      t("composer.proofread.done", "Prompt proofread and updated"),
    );
  } catch (error) {
    showToast(error?.message || String(error), { kind: "error" });
  } finally {
    proofreadingComposer = false;
    renderBadges();
  }
}

async function submitComposer(mode = "send") {
  const steer = mode === "steer";
  const queue = mode === "queue";
  const input = $("composer-input");
  const text = input.value.trim();
  const attachments = currentAttachments();
  if (!text && attachments.length === 0) return;
  const sessionIdBeforeSend = state.activeSessionId;
  if (text) recordInputHistory(text, sessionIdBeforeSend);
  hideHistoryMenu();

  if (!steer && !queue && text.startsWith("/") && attachments.length === 0) {
    hideSlashMenu();
    input.value = "";
    autosizeComposer();
    saveCurrentSessionUiState();
    await runSlashCommand(text);
    return;
  }

  if (!steer && !queue && !state.activeSessionId) {
    if (autoCreatingSession) return;
    autoCreatingSession = true;
    renderBadges();
    try {
      const created = await autoCreateSessionForChat(text);
      if (!created) return;
      if (text && !sessionIdBeforeSend && state.activeSessionId) {
        recordSessionInputHistory(state.activeSessionId, text);
      }
    } finally {
      autoCreatingSession = false;
      renderBadges();
    }
  }
  if (!state.activeSessionId) return;

  if (queue && !isActiveRunInProgress()) {
    showToast(t("composer.queue.idle", "Nothing is running to queue behind"), {
      kind: "info",
    });
    return;
  }
  if (!steer && !queue && isActiveRunInProgress()) {
    // Enter/Return is intentionally inert while this session's LLM is
    // thinking. Use Add queue or Steer to interact with the running turn.
    return;
  }
  hideSlashMenu();
  input.value = "";
  autosizeComposer();
  const sessionId = state.activeSessionId;

  const displayText =
    attachments.length > 0
      ? `${attachments.map((p) => `[Attached: ${p}]`).join("\n")}${text ? `\n\n${text}` : ""}`
      : text;

  const folders = sessionFoldersList();
  const autoCfg = loadAutoContext();
  const contextBlocks = [];
  if (autoCfg.includeSessionInfo) {
    const title =
      state.activeSession?.info?.purpose ||
      state.activeSession?.session?.title ||
      sessionId;
    contextBlocks.push(
      `[Session info]\ntitle: ${title}\nprovider: ${sessionProviderLabel()}\nmodel: ${sessionModelLabel()}`,
    );
  }
  if (autoCfg.includeMode) {
    const harness = sessionHarnessLabel();
    const writable = currentSessionPref()?.writableDir || "";
    contextBlocks.push(
      `[Session harness]\nharness: ${harness}${writable ? `\nwritableDir: ${writable}` : ""}`,
    );
    const mode = sessionMode();
    if (mode !== "build") {
      contextBlocks.push(`[Session mode]\nmode: ${mode}`);
    }
  }
  if (autoCfg.includeWorkspaceFolders && folders.length > 0) {
    contextBlocks.push(`[Session folders]\n${folders.map((f) => `- ${f}`).join("\n")}`);
  }
  if (autoCfg.includeAttachments && attachments.length > 0) {
    contextBlocks.push(`[Attached files]\n${attachments.map((f) => `- ${f}`).join("\n")}`);
  }
  if (autoCfg.includeTimestamp) {
    contextBlocks.push(`[Timestamp]\n${new Date().toLocaleString()}`);
  }
  if (autoCfg.includeClaudeMd) {
    const claudeRes = await attempt("gui.claude_md.read", {
      dir: sessionFolderPath() || state.workspace?.workspace || "",
    });
    if (claudeRes.ok && claudeRes.value?.found && claudeRes.value?.content) {
      contextBlocks.push(
        `[CLAUDE.md (${claudeRes.value.path})]\n${claudeRes.value.content}`,
      );
    }
  }
  if (autoCfg.customText && autoCfg.customText.trim()) {
    contextBlocks.push(autoCfg.customText.trim());
  }
  const promptBody =
    contextBlocks.length > 0
      ? `${contextBlocks.join("\n\n")}\n\n${text || "Please inspect the attached files."}`
      : text;

  setAttachments([], sessionId);

  if (steer) {
    const result = await attempt("agent.steer", { text: promptBody, sessionId });
    if (result.ok) {
      chat.appendNoticeEvent({ name: "steering", text: displayText });
      showToast("Steering message queued");
    } else {
      showToast(describeError(result.error), { kind: "error" });
    }
    return;
  }

  if (queue) {
    queueing = true;
    renderBadges();
    try {
      const result = await attempt("agent.follow_up", {
        text: promptBody,
        sessionId,
      });
      if (result.ok) {
        enqueueFollowUp(followUpQueues, sessionId, {
          id: Number(result.value?.followUpId) || 0,
          text: promptBody,
          displayText,
        });
        renderComposerQueue();
        chat.appendNoticeEvent({ name: "queued", text: displayText });
        showToast(t("composer.queue.toast", "Message queued for the next turn"));
      } else {
        showToast(describeError(result.error), { kind: "error" });
      }
    } finally {
      queueing = false;
      renderBadges();
    }
    return;
  }

  chat.appendModel({
    kind: "message",
    category: "prompt",
    role: "user",
    roleLabel: "User",
    blocks: [{ type: "text", text: displayText }],
    model: "",
    usage: null,
    ts: new Date().toISOString(),
    id: "",
    text: displayText,
  });
  sessionProgressBySession.delete(sessionId);
  chat.setProgress(null);
  const pendingModel = sessionModelLabel();
  chat.showPending(
    pendingModel && pendingModel !== "default"
      ? `Waiting for ${sessionProviderLabel()}/${pendingModel}…`
      : "Waiting for response…",
  );
  const runToken = Symbol("foreground-agent-run");
  foregroundRunTokens.set(sessionId, runToken);
  sendingSessions.add(sessionId);
  interruptRequestedSessions.delete(sessionId);
  renderBadges();
  let pendingError = null;
  let deliveredNotice = false;
  let topicShiftProposal = null;
  let promptStatus = "";
  try {
    const promptParams = { prompt: promptBody, sessionId };
    const maxTurns = loadMaxTurns();
    if (maxTurns > 0) promptParams.maxTurns = maxTurns;
    const mode = sessionMode();
    if (mode !== "build") promptParams.mode = mode;
    const pref = currentSessionPref();
    const allowedDirs = [...folders];
    if (pref?.harness === "design" && pref?.writableDir) {
      allowedDirs.push(pref.writableDir);
    }
    if (allowedDirs.length > 0) {
      promptParams.allowedDirs = [...new Set(allowedDirs)];
    }
    const globalPerm = loadGlobalPermissions();
    const projId = activeProjectId();
    const projPerm = loadProjectSettings(projId);
    const readDirs =
      Array.isArray(pref?.readDirs) && pref.readDirs.length > 0
        ? pref.readDirs
        : projPerm.readDirs.length > 0
          ? projPerm.readDirs
          : globalPerm.readDirs;
    const writeDirs =
      Array.isArray(pref?.writeDirs) && pref.writeDirs.length > 0
        ? pref.writeDirs
        : pref?.harness === "design" && pref?.writableDir
          ? [pref.writableDir]
          : projPerm.writeDirs.length > 0
            ? projPerm.writeDirs
            : globalPerm.writeDirs;
    const denyDirs = [
      ...new Set([
        ...(globalPerm.denyDirs || []),
        ...(projPerm.denyDirs || []),
        ...(Array.isArray(pref?.denyDirs) ? pref.denyDirs : []),
      ]),
    ];
    if (readDirs.length > 0) {
      promptParams.allowedReadDirs = [...new Set([...readDirs, ...folders])];
    }
    if (writeDirs.length > 0) {
      promptParams.allowedWriteDirs = [...new Set(writeDirs)];
    }
    if (denyDirs.length > 0) {
      promptParams.deniedDirs = denyDirs;
    }
    const selectedModel = sessionModelLabel();
    if (selectedModel && selectedModel !== "default") {
      promptParams.model = selectedModel;
    }
    const effectiveProvider = pref?.provider || state.selectedProvider || "";
    if (effectiveProvider) {
      promptParams.provider = effectiveProvider;
    }
    if (pref?.apiKeySpec) {
      promptParams.apiKeySpec = pref.apiKeySpec;
    }
    const promptResult = await call("agent.prompt", promptParams, { timeoutMs: 30 * 60 * 1000 });
    promptStatus = String(promptResult?.status || "");
    if (promptResult?.status === "topic_shift_proposed" && promptResult?.proposal) {
      topicShiftProposal = promptResult.proposal;
    } else if (promptResult?.status === "error" || promptResult?.error) {
      pendingError = {
        message: promptResult.error || "Agent run failed",
        detail: promptResult,
        persisted: true,
      };
    }
  } catch (error) {
    if (error.code === RPC_ERROR_CODES.UNSUPPORTED) {
      const fallback = await attempt("session.send", { sessionId, message: promptBody });
      if (fallback.ok) {
        deliveredNotice = true;
      } else {
        pendingError = { message: describeError(fallback.error), detail: fallback.error?.data || null };
      }
    } else if (error.code === RPC_ERROR_CODES.BUSY) {
      pendingError = { message: "The agent is already running. Use Steer to inject a message.", detail: error.data || null };
    } else {
      pendingError = { message: describeError(error), detail: error.data || null };
    }
  } finally {
    const stillCurrentRun = foregroundRunTokens.get(sessionId) === runToken;
    if (!stillCurrentRun || promptStatus === "backgrounded") {
      renderBadges();
      return;
    }
    foregroundRunTokens.delete(sessionId);
    const stillActive = state.activeSessionId === sessionId;
    sendingSessions.delete(sessionId);
    interruptRequestedSessions.delete(sessionId);
    if (stillActive) {
      chat.clearPending();
    }
    renderBadges();
    if (stillActive && !topicShiftProposal) {
      await reloadActiveSessionEntries(sessionId);
    }
    refreshUsageDebounced();
    if (stillActive && topicShiftProposal) {
      chat.addTopicShiftProposal(topicShiftProposal);
    }
    if (stillActive && deliveredNotice) {
      chat.appendNoticeEvent({
        name: "delivered",
        text: "The agent runtime is not configured in this host; the message was written to the session input port.",
      });
    }
    if (pendingError) {
      if (stillActive && !pendingError.persisted) {
        chat.showError(pendingError.message, pendingError.detail);
      }
      showToast(pendingError.message, { kind: "error" });
    }
  }
}

async function resolveTopicShiftProposal(proposalId, accept) {
  const sessionId = state.activeSessionId;
  const pendingModel = sessionModelLabel();
  const pendingLabel = accept
    ? t(
        "chat.topicShift.creatingChild",
        "Creating child session and starting response…",
      )
    : pendingModel && pendingModel !== "default"
      ? `Waiting for ${sessionProviderLabel()}/${pendingModel}…`
      : "Waiting for response…";
  chat.showPending(pendingLabel);
  // Only mark the parent session as actively running when continuing in-place;
  // accepting creates and runs a separate child session instead.
  if (!accept && sessionId) {
    sendingSessions.add(sessionId);
    interruptRequestedSessions.delete(sessionId);
  }
  renderBadges();
  let pendingError = null;
  let result = null;
  try {
    result = await call(
      "session.topic_shift.resolve",
      { proposalId, accept },
      { timeoutMs: 30 * 60 * 1000 },
    );
    if (result?.status === "error" || result?.error) {
      pendingError = {
        message: result.error || "Agent run failed",
        detail: result,
      };
    }
  } catch (error) {
    pendingError = { message: describeError(error), detail: error.data || null };
  } finally {
    const stillActive = state.activeSessionId === sessionId;
    if (!accept && sessionId) {
      sendingSessions.delete(sessionId);
      interruptRequestedSessions.delete(sessionId);
    }
    if (stillActive) {
      chat.clearPending();
    }
    renderBadges();
    if (accept && result?.childSessionId) {
      if (sessionId) {
        state.collapsedSessions.delete(sessionId);
        saveCollapsed();
      }
      await refreshSessionsNow();
      await selectSession(result.childSessionId);
    } else if (stillActive) {
      await reloadActiveSessionEntries(sessionId);
    }
    refreshUsageDebounced();
    if (pendingError) {
      if (stillActive) {
        chat.showError(pendingError.message, pendingError.detail);
      }
      showToast(pendingError.message, { kind: "error" });
    }
  }
  if (pendingError) {
    throw new Error(pendingError.message);
  }
}

// ---------------------------------------------------------------------------
// Tabs and panes
// ---------------------------------------------------------------------------

function setupTabs(tabbar, panels, { onActivate = null } = {}) {
  const availablePanels = Object.fromEntries(
    Object.entries(panels).filter(([, panel]) => Boolean(panel)),
  );
  const buttons = [...tabbar.querySelectorAll("[data-tab]")].filter(
    (button) => !button.hidden && Boolean(availablePanels[button.dataset.tab]),
  );
  const fallbackTab =
    buttons[0]?.dataset.tab || Object.keys(availablePanels)[0] || "";
  let currentTab = fallbackTab;
  const activate = (name) => {
    // Ignore hidden/removed tabs (for example stale "tasks" UI state).
    if (!availablePanels[name] || !buttons.some((button) => button.dataset.tab === name)) {
      name = currentTab && availablePanels[currentTab] ? currentTab : fallbackTab;
    }
    currentTab = name;
    for (const button of buttons) {
      const selected = button.dataset.tab === name;
      button.classList.toggle("active", selected);
      button.setAttribute("aria-selected", String(selected));
    }
    for (const [key, panel] of Object.entries(availablePanels)) {
      panel.classList.toggle("hidden", key !== name);
    }
    if (onActivate) onActivate(name);
  };
  for (const button of buttons) {
    button.addEventListener("click", () => activate(button.dataset.tab));
  }
  activate(currentTab);
  return { activate, activeTab: () => currentTab };
}

function setupPanes() {
  const workspace = $("workspace");
  const left = createPaneController({
    workspace,
    pane: $("pane-left"),
    handle: $("splitter-left"),
    side: "left",
    storageKey: "kantoku.pane.left",
    initial: 280,
    minimum: 200,
    maximum: 560,
  });
  const right = createPaneController({
    workspace,
    pane: $("pane-right"),
    handle: $("splitter-right"),
    side: "right",
    storageKey: "kantoku.pane.right",
    initial: 330,
    minimum: 240,
    maximum: 640,
  });
  for (const button of document.querySelectorAll("[data-collapse]")) {
    button.addEventListener("click", () => {
      if (button.dataset.collapse === "left") left.toggle();
      else right.toggle();
    });
  }
  return { left, right };
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

function subscribeEvents() {
  rpc.on("server.ready", () => {
    state.connection = "ok";
    renderHeader();
  });
  rpc.on("server.shutdown", () => {
    state.connection = "offline";
    renderHeader();
  });
  rpc.on("session.*", () => refreshSessionsDebounced());
  rpc.on("session.harness_changed", (params) => handleHarnessChanged(params));
  rpc.on("session.worktree_changed", (params) => {
    if (String(params.sessionId || "") === state.activeSessionId) {
      void refreshActiveWorktreeStatus();
    }
  });
  rpc.on("session.translation_done", (params) =>
    settleTransformEvent(params),
  );
  rpc.on("session.translation_failed", (params) =>
    settleTransformEvent(params),
  );
  rpc.on("session.paraphrase_done", (params) =>
    settleTransformEvent(params),
  );
  rpc.on("session.paraphrase_failed", (params) =>
    settleTransformEvent(params),
  );
  rpc.on("session.proofread_done", (params) =>
    settleTransformEvent(params),
  );
  rpc.on("session.proofread_failed", (params) =>
    settleTransformEvent(params),
  );
  rpc.on("project.*", () => refreshSessionsDebounced());
  rpc.on("task.*", () => refreshTasksDebounced());
  rpc.on("escalation.*", () => refreshEscalationsDebounced());
  rpc.on("triage.*", () => refreshTriageDebounced());
  rpc.on("mcp.*", () => refreshMcpDebounced());
  rpc.on("approval.*", (params) => {
    const type = String(params?.type || "");
    if (!type || type === "approval.requested") {
      autoOpenNextApproval = true;
    }
    refreshEscalationsDebounced();
  });
  rpc.on("command.decided", (params) => {
    if (
      params?.suggestionId &&
      (!params.sessionId || params.sessionId === state.activeSessionId)
    ) {
      chat.resolveCommandCard(params.suggestionId, params.decision);
    }
    if (params?.suggestionId) {
      const base = normalizeAgentStatus(state.agentStatus || {});
      let changed = false;
      const bgRuns = (base.backgroundRuns || []).map((item) => {
        if (item.approvalSuggestionId === params.suggestionId) {
          changed = true;
          return {
            ...item,
            approvalPending: false,
            approvalSuggestionId: "",
          };
        }
        return item;
      });
      if (changed) {
        state.agentStatus = { ...base, backgroundRuns: bgRuns };
        renderBackgroundBar();
        scheduleResourcesRender();
      }
    }
  });
  rpc.on("agent.*", handleAgentEvent);
}

function handleHarnessChanged(params = {}) {
  const sessionId = String(params.sessionId || "");
  if (!sessionId || sessionId !== state.activeSessionId) return;
  state.activeHarness = {
    sessionId,
    harness: String(params.harness || ""),
    previous: String(params.previous || ""),
    pending: Boolean(params.pending),
    source: "change",
  };
  const pref = currentSessionPref();
  if (pref && params.harness) {
    saveSessionPref(sessionId, { ...pref, harness: String(params.harness) });
  }
  renderHeader();
  chat.appendHarnessChange(params);
}

function handleAgentEvent(params) {
  const type = String(params.type || "");
  const sessionId = String(params.sessionId || "");
  const runId = String(params.runId || "");
  if (type === "agent.background_delivered") {
    if (sessionId && sessionId === state.activeSessionId) {
      void reloadActiveSessionEntries(sessionId);
    } else if (sessionId) {
      refreshSessionsDebounced();
    }
    scheduleResourcesRender();
    return;
  }
  if (type === "agent.background_done") {
    if (runId) backgroundedRunIds.delete(runId);
    const backgroundId = String(params.backgroundId || "");
    if (backgroundId) cancellingBackgroundIds.delete(backgroundId);
    const status = String(params.status || "");
    const deferred = params.deferred === true;
    removeBackgroundRun({ backgroundId, runId });
    if (sessionId && sessionId === state.activeSessionId) {
      if (!deferred) void reloadActiveSessionEntries(sessionId);
    } else {
      if (sessionId) {
        completionNoticeSessions.add(sessionId);
        renderBadges();
      }
      refreshSessionsDebounced();
    }
    rebuildSessionTree();
    renderSessions();
    renderBadges();
    scheduleResourcesRender();
    if (deferred) {
      showToast(
        t(
          "chat.background.deferred",
          "Background task completed ({id}). The result will be added to this session once the current task finishes.",
        ).replace("{id}", backgroundId),
        { kind: status === "error" ? "error" : "info" },
      );
    } else {
      showToast(
        t("chat.background.done", "Background task completed ({id})").replace(
          "{id}",
          backgroundId,
        ),
        { kind: status === "error" ? "error" : "info" },
      );
    }
    if (status === "error" && params.error) {
      showToast(String(params.error), { kind: "error" });
    }
    return;
  }
  if (params.backgroundId || (runId && backgroundedRunIds.has(runId))) {
    updateBackgroundRunFromEvent(type, params);
    if (
      type === "agent.command_suggestion" &&
      sessionId &&
      sessionId === state.activeSessionId
    ) {
      chat.addCommandSuggestion(params);
    }
    return;
  }
  if (type === "agent.notice" && params.name === "follow_up") {
    const targetSessionId = sessionId || state.activeSessionId;
    if (
      markFollowUpSent(followUpQueues, targetSessionId, {
        id: Number(params.followUpId) || 0,
        text: String(params.text ?? params.detail ?? ""),
      })
    ) {
      renderComposerQueue();
    }
  }
  if (type === "agent.done" && sessionId) {
    interruptRequestedSessions.delete(sessionId);
    cancellingSessionIds.delete(sessionId);
    // Any queued entry that never got consumed before the run ended cannot be
    // delivered anymore; keep it visible as cancelled rather than dropping it.
    if (cancelAllFollowUps(followUpQueues, sessionId) > 0) {
      renderComposerQueue();
    }
  }
  if (type === "agent.done" || type.startsWith("agent.")) {
    const runSessionId = sessionId || state.activeSessionId;
    const hadRun = Boolean(activeRunForSession(runSessionId));
    updateAgentRunFromEvent(type, sessionId, params);
    const hasRun = Boolean(activeRunForSession(runSessionId));
    if (
      type === "agent.done" &&
      sessionId &&
      sessionId !== state.activeSessionId
    ) {
      completionNoticeSessions.add(sessionId);
    }
    if (hadRun !== hasRun || type === "agent.done") {
      rebuildSessionTree();
      renderSessions();
      renderBadges();
    }
    scheduleResourcesRender();
  }
  if (type === "agent.progress") {
    const targetSessionId = sessionId || state.activeSessionId;
    updateSessionProgress(targetSessionId, params.progress || params);
    if (targetSessionId && targetSessionId === state.activeSessionId) {
      chat.setProgress(sessionProgressBySession.get(targetSessionId) || null);
    } else {
      renderBadges();
    }
    return;
  }
  if (sessionId && state.activeSessionId && sessionId !== state.activeSessionId) {
    if (type !== "agent.text_delta") renderBadges();
    else renderActivity();
    return;
  }
  switch (type) {
    case "agent.text_delta":
      chat.appendDelta(params);
      break;
    case "agent.tool_call":
      chat.appendToolCall(params);
      break;
    case "agent.tool_result":
      chat.appendToolResult(params);
      break;
    case "agent.command_suggestion":
      chat.addCommandSuggestion(params);
      break;
    case "agent.notice":
      chat.appendNoticeEvent(params);
      break;
    case "agent.compaction": {
      chat.appendCompactionEvent(params);
      const tokensAfter = Number(params.tokensAfter);
      if (Number.isFinite(tokensAfter) && tokensAfter >= 0) {
        state.activeContextTokens = tokensAfter;
        renderHeader();
      }
      break;
    }
    case "agent.usage": {
      const contextTokens = usageContextTokens(params.usage || {});
      if (contextTokens > 0) {
        state.activeContextTokens = contextTokens;
        renderHeader();
      }
      refreshUsageDebounced();
      break;
    }
    case "agent.step_committed":
      if (chat.stream) chat.endStream({ status: "completed" });
      break;
    case "agent.done":
      chat.endStream(params);
      refreshUsageDebounced();
      refreshActiveSessionUsage();
      refreshTasksDebounced();
      refreshActiveHarness();
      break;
    default:
      break;
  }
  if (type !== "agent.text_delta") renderBadges();
  else renderActivity();
}

async function resumeLiveStream() {
  if (!rpc.available || !state.activeSessionId) return;
  const activeId = state.activeSessionId;
  const wasRunning = isSessionRunInProgress(activeId);
  const res = await attempt("agent.status");
  if (!res.ok) return;
  applyAgentStatus(res.value || {});
  if (state.activeSessionId !== activeId) return;
  const run = activeRunForSession(activeId);
  const running = isSessionRunInProgress(activeId);
  if (run) {
    if (run.partialText) {
      chat.seedStream({
        sessionId: activeId,
        runId: run.runId || "",
        text: run.partialText,
      });
    } else if (!chat.stream && !chat.pendingNode) {
      const pendingModel = sessionModelLabel();
      chat.showPending(
        pendingModel && pendingModel !== "default"
          ? `Waiting for ${sessionProviderLabel()}/${pendingModel}…`
          : "Waiting for response…",
      );
    }
  } else if (running) {
    if (!chat.stream && !chat.pendingNode) {
      const pendingModel = sessionModelLabel();
      chat.showPending(
        pendingModel && pendingModel !== "default"
          ? `Waiting for ${sessionProviderLabel()}/${pendingModel}…`
          : "Waiting for response…",
      );
    }
  } else if (wasRunning) {
    // The turn finished while this page was booting or switching sessions;
    // pull the persisted transcript.
    await reloadActiveSessionEntries(activeId);
  }
  renderActivity();
  renderBadges();
}

async function refreshLight() {
  const [status, usage, agent] = await Promise.all([
    attempt("workspace.status"),
    attempt("usage.get"),
    attempt("agent.status"),
  ]);
  if (status.ok) applyWorkspaceStatus(status.value);
  if (usage.ok) state.usage = usage.value;
  if (agent.ok) applyAgentStatus(agent.value);
  renderHeader();
}

// ---------------------------------------------------------------------------
// Boot
// ---------------------------------------------------------------------------

const chat = new ChatView({
  timeline: $("chat-timeline"),
  onLoadOlder: () => loadOlderEntries(),
  onBranch: (entryId) => branchSession(entryId),
  onFork: (entryId) => {
    const leaf = (state.activeBranchInfo?.leaves || []).find(
      (item) => item.entryId === entryId,
    );
    openForkSessionDialog({
      sessionId: state.activeSessionId,
      entryId,
      entryPreview: leaf?.previewText || leaf?.label || "",
    });
  },
  onLabel: (entryId) => labelEntry(entryId),
  onPrune: (entryId) => pruneEntry(entryId),
  onTranslateMessage: async ({ text }) => translateChatWithSessionLlm(text),
  onParaphraseMessage: async ({ text }) =>
    paraphraseChatWithSessionLlm(text),
  onEscalateAnswer: async (params) => {
    await call("escalate.answer", params);
    await refreshEscalationsNow();
    showToast("Escalation answered");
  },
  onApprovalDecide: async (params) => {
    await call("approval.decide", params);
    await refreshEscalationsNow();
  },
  onApprovalAllowFolder: async ({ approvalId, request, folder }) => {
    await allowApprovalFolder({ approvalId, request, folder });
  },
  onTopicShiftResolve: async ({ proposalId, accept }) => {
    await resolveTopicShiftProposal(proposalId, accept);
  },
  onCommandRun: async ({ suggestionId }) => {
    const sessionId = state.activeSessionId;
    if (!sessionId) {
      throw new Error(t("chat.noSession", "No session selected"));
    }
    return await call(
      "session.command.run",
      { sessionId, suggestionId },
      { timeoutMs: 5 * 60 * 1000 },
    );
  },
  onCommandDecide: async ({ suggestionId, decision }) => {
    const sessionId = state.activeSessionId;
    return await call("session.command.decide", {
      ...(sessionId ? { sessionId } : {}),
      suggestionId,
      decision,
    });
  },
  harnessLabel: (id) => harnessDisplayLabel(id),
  providerLabel: () => sessionProviderLabel(),
  modelLabel: () => sessionModelLabel(),
  onOpenSession: (id) => selectSession(id),
  sessionLabel: (id) => {
    const sessionId = String(id || "");
    if (!sessionId) return "";
    if (sessionId === state.activeSessionId) {
      return (
        state.activeSession?.info?.purpose ||
        state.activeSession?.session?.title ||
        sessionId
      );
    }
    const session = state.sessions.find((item) => item.sessionId === sessionId);
    const node = state.graphNodes.find((item) => item.sessionId === sessionId);
    return session?.purpose || session?.title || node?.purpose || sessionId;
  },
  hideRepeatedHeaders: loadChatDisplaySettings().hideRepeatedHeaders,
});

const sessionsView = new SessionsView({
  container: $("session-tree"),
  onSelect: (id) => selectSession(id),
  onSessionMenu: (session, anchor) => sessionMenu(session, anchor),
  onProjectMenu: (group, anchor, action) => projectMenu(group, anchor, action),
  onToggleSession: (id) => {
    if (state.collapsedSessions.has(id)) state.collapsedSessions.delete(id);
    else state.collapsedSessions.add(id);
    saveCollapsed();
    renderSessions();
  },
  onToggleProject: (id) => {
    if (state.collapsedProjects.has(id)) state.collapsedProjects.delete(id);
    else state.collapsedProjects.add(id);
    saveCollapsed();
    renderSessions();
  },
  onDropSession: (sessionId, target) => moveSession(sessionId, target),
  onPin: (session, pinned) =>
    runAction("session.pin", { sessionId: session.id, pinned }),
  onReorderPin: (kind, fromId, toId) => reorderPinned(kind, fromId, toId),
});

const tasksView = new TasksView({
  container: $("task-tree"),
  summaryLabel: $("task-summary-label"),
  filterInput: $("task-filter"),
  statusSelect: $("task-status-filter"),
  bulkBar: $("task-bulk-bar"),
  onToggle: (task, done) => toggleTask(task, done),
  onBulkAction: (actionId, taskIds) => runBulkTaskAction(actionId, taskIds),
  onTaskAction: (actionId, task) => runTaskAction(actionId, task),
  onTaskMenu: (task, anchor) => taskMenu(task, anchor),
  onCreateChild: (task) => openTaskForm({ parent: task }),
});

const resourcesView = new ResourcesView({
  container: $("resources"),
  onMcpToggle: async (server, enable) => {
    await call(enable ? "mcp.enable" : "mcp.disable", { server });
    await refreshMcpNow();
  },
  onSelectSession: (id) => selectSession(id),
  onCancelSession: async (sessionId) => {
    cancellingSessionIds.add(sessionId);
    scheduleResourcesRender();
    try {
      await call("agent.cancel", { sessionId });
      showToast(t("composer.interrupt.toast", "Interrupt requested"));
    } catch (error) {
      cancellingSessionIds.delete(sessionId);
      scheduleResourcesRender();
      showToast(describeError(error), { kind: "error" });
      throw error;
    }
  },
  onCancelBackground: async (backgroundId) => {
    cancellingBackgroundIds.add(backgroundId);
    renderBackgroundBar();
    scheduleResourcesRender();
    try {
      await call("agent.cancel", { backgroundId });
      showToast(t("composer.interrupt.toast", "Interrupt requested"));
    } catch (error) {
      cancellingBackgroundIds.delete(backgroundId);
      renderBackgroundBar();
      scheduleResourcesRender();
      showToast(describeError(error), { kind: "error" });
      throw error;
    }
  },
  cancellingSessionIds,
  cancellingBackgroundIds,
  onOpenPty: (session) => ptyPanel.openForSession(session),
  // Command suggestions are executed explicitly from the chat card.
});

const graphView = new GraphView({
  container: $("graph-view"),
  onSelectSession: (id) => selectSession(id),
  onSessionMenu: (session, anchor) => sessionMenu(session, anchor),
  onConnect: (fromSession, toSession, ports) =>
    runAction("session.connect", buildConnectParams(fromSession, toSession, ports)),
  onDisconnect: (edge, event) => editGraphEdge(edge, event?.target),
  onMoveSession: (sessionId, target) => moveSession(sessionId, target),
  onSetLayout: (sessionId, layout) => saveGraphLayout(sessionId, layout),
  onResetLayout: () => resetGraphLayout(),
});

const ptyPanel = createPtyPanel($("pty-host"), {
  rpc,
  onRequestTab: () => rightTabs?.activate("pty"),
});
const viewerPanel = createViewerPanel($("viewer-host"));
const filesPanel = createFilesPanel($("file-tree"), {
  call: (method, params) => call(method, params),
  getWorkspace: () => state.workspace?.workspace || "",
  onSelectFile: (path) => openFilePreview(path),
});

// ---------------------------------------------------------------------------
// Global search, pane focus and keyboard shortcuts
// ---------------------------------------------------------------------------

function focusPane(which) {
  if (which === "left") {
    const active = $("pane-left").querySelector(".session-row.active");
    const first = $("pane-left").querySelector(".session-row, .task-row");
    (active || first || $("pane-left").querySelector(".tab"))?.focus();
    return;
  }
  if (which === "right") {
    const visible = [...$("pane-right").querySelectorAll(".pane-body:not(.hidden)")];
    const target = visible[0]?.querySelector(
      "button:not([disabled]), [tabindex], summary, .graph-node",
    );
    (target || $("pane-right").querySelector(".tab.active"))?.focus();
  }
}

function projectGroupNode(projectId) {
  return [...$("session-tree").querySelectorAll(".project-group")].find(
    (node) => node.dataset.projectId === projectId,
  );
}

function openSearch() {
  const input = h("input", {
    type: "search",
    class: "text-input search-input",
    placeholder: "Search sessions and groups…",
    "aria-label": "Search",
  });
  const results = h("div", { class: "search-results" });
  const modal = openModal({
    title: "Search",
    body: h("div", { class: "search-body" }, input, results),
    className: "search-modal",
    width: "540px",
    actions: [{ label: "Close", className: "ghost small", onSelect: () => modal.close() }],
  });
  let index = 0;

  const resultButton = (icon, label, hint, onSelect) => {
    const button = h(
      "button",
      { type: "button", class: "search-result" },
      h("span", { class: "menu-icon", text: icon }),
      h("span", { class: "search-label", text: label }),
      hint ? h("span", { class: "menu-hint", text: hint }) : null,
    );
    button.addEventListener("click", () => {
      modal.close();
      onSelect();
    });
    return button;
  };

  const paint = () => {
    const query = input.value.trim().toLowerCase();
    results.replaceChildren();
    index = 0;
    if (!query) {
      results.append(
        h("div", {
          class: "empty-hint",
          text: "Type to filter Sessions and Groups.",
        }),
      );
      return;
    }
    const matches = [];
    for (const session of state.sessions) {
      const text = `${session.purpose || ""} ${session.sessionId}`.toLowerCase();
      if (!text.includes(query)) continue;
      matches.push(
        resultButton("⑂", session.purpose || session.sessionId, session.sessionId, () =>
          selectSession(session.sessionId),
        ),
      );
    }
    for (const project of state.projects) {
      const text = `${project.id} ${project.title || ""}`.toLowerCase();
      if (!text.includes(query)) continue;
      matches.push(
        resultButton("▣", project.title || project.id, project.id, () => {
          state.collapsedProjects.delete(project.id);
          saveCollapsed();
          renderSessions();
          projectGroupNode(project.id)?.scrollIntoView({ block: "center" });
        }),
      );
    }
    if (matches.length === 0) {
      results.append(h("div", { class: "empty-hint", text: "No matches." }));
      return;
    }
    results.append(...matches.slice(0, 24));
    results.querySelector("button")?.classList.add("active");
  };

  const move = (delta) => {
    const buttons = [...results.querySelectorAll("button")];
    if (buttons.length === 0) return;
    index = (index + delta + buttons.length) % buttons.length;
    buttons.forEach((button, i) => button.classList.toggle("active", i === index));
    buttons[index].scrollIntoView({ block: "nearest" });
  };

  input.addEventListener("input", paint);
  input.addEventListener("keydown", (event) => {
    if (event.key === "ArrowDown") {
      event.preventDefault();
      move(1);
    } else if (event.key === "ArrowUp") {
      event.preventDefault();
      move(-1);
    } else if (event.key === "Enter") {
      event.preventDefault();
      results.querySelectorAll("button")[index]?.click();
    }
  });
  paint();
  window.setTimeout(() => input.focus(), 0);
}

function openShortcutHelp() {
  const rows = shortcuts.list().map(({ combo, description }) =>
    h(
      "div",
      { class: "shortcut-row" },
      h("kbd", { text: combo }),
      h("span", { class: "shortcut-desc", text: description }),
    ),
  );
  openModal({
    title: "Keyboard shortcuts",
    body: h("div", { class: "shortcut-list" }, rows),
    actions: [{ label: "Close", className: "ghost small" }],
  });
}

function setupShortcuts() {
  shortcuts
    .add("Ctrl+1", "Focus the navigation pane", () => focusPane("left"))
    .add("Ctrl+2", "Focus the chat composer", () => $("composer-input").focus())
    .add("Ctrl+3", "Focus the resources / graph pane", () => focusPane("right"))
    .add("Ctrl+Enter", "Add the composer message to the queue", () => submitComposer("queue"))
    .add("Ctrl+F", "Search sessions and groups", () => openSearch())
    .add("Ctrl+N", "Create a session", () => createSession({ projectId: activeProjectId() }))
    .add("Ctrl+G", "Show the session graph", () => rightTabs.activate("graph"))
    .add("Ctrl+Shift+H", "Cycle the session harness", () => cycleHarness())
    .add("Tab", "Cycle Build/Plan/Readonly mode", () => cycleSessionMode())
    .add("Ctrl+B", "Toggle the navigation pane", () => panes.left.toggle())
    .add("Ctrl+Shift+B", "Toggle the resources pane", () => panes.right.toggle())
    .add("?", "Show the shortcut list", () => openShortcutHelp(), { allowInInput: false })
    .install(document);
}

async function initializeLocale() {
  if (hasSavedLocale()) return;
  const res = await attempt("gui.locale.get");
  if (res.ok && res.value?.locale) {
    setLocale(res.value.locale, { persist: false });
  }
}

// Memory hits for the Resources panel. Loaded after the workspace is shown,
// so a slow search does not delay the session list or the chat.
async function refreshMemoryHits() {
  if (!rpc.available) return;
  const memory = await attempt("memory.query", { limit: 12 });
  if (!memory.ok) return;
  state.memoryHits = memory.value.fragments || [];
  renderResources();
}

// Loads everything that depends on the active workspace. Runs at startup and
// again after a workspace switch (see onWorkspaceChanged).
async function loadWorkspaceData() {
  try {
    // Independent reads go out together. Workspace data waits for the GUI state
    // (it picks the last active session); provider config runs alongside it.
    await Promise.all([
      loadGuiStateFromDisk(),
      syncWorkspaceRegistryFromDisk(),
      refreshWorkspaceTrust(),
    ]);
    const workspaceReady = refreshWorkspaceData();
    const providerReady = loadProviderConfig();
    await workspaceReady;
    endWorkspaceSwitchCursor();
    void refreshMemoryHits();
    await Promise.all([resumeLiveStream(), providerReady]);
    if (state.workspace?.workspace) recordWorkspace(state.workspace.workspace);
    void checkOrphanWorktrees();
  } finally {
    // A failed load must not leave the busy cursor on.
    endWorkspaceSwitchCursor();
  }
}

// Clears everything that belongs to the previous workspace. The page is not
// reloaded on a switch, so each piece of workspace state is reset here.
function resetWorkspaceScopedState() {
  Object.assign(state, {
    workspace: null,
    projects: [],
    sessions: [],
    graphNodes: [],
    graphEdges: [],
    tasks: [],
    taskSummary: null,
    escalations: [],
    approvals: [],
    triage: [],
    mcp: { available: false, servers: [], error: "" },
    usage: null,
    agentStatus: null,
    activeSessionId: "",
    activeSession: null,
    activeBranchInfo: null,
    activeContextTokens: null,
    activeSessionLastTs: "",
    activeWorktreeStatus: null,
    harnesses: [],
    harnessErrors: [],
    activeHarness: null,
    providerEntries: [],
    memoryHits: [],
    leftTree: null,
    taskForest: null,
  });
  sendingSessions.clear();
  foregroundRunTokens.clear();
  backgroundingSessions.clear();
  backgroundedRunIds.clear();
  backgroundPreviewOpenIds.clear();
  cancellingBackgroundIds.clear();
  cancellingSessionIds.clear();
  backgroundBarView = null;
  pendingTransforms.clear();
  earlyTransformResults.clear();
  sessionProgressBySession.clear();
  interruptPendingSessions.clear();
  interruptRequestedSessions.clear();
  followUpQueues.clear();
  seenApprovalIds.clear();
  completionNoticeSessions.clear();
  autoOpenNextApproval = false;
  lastRunningSessionKey = "";
  autoCreatingSession = false;
  queueing = false;
  proofreadingComposer = false;
  docsFiles = [];
  docsLoaded = false;
  docsActiveContent = "";
  workspaceTrustedPaths = new Set();
  workspaceTrustLoaded = false;
  lineagePopoverOpen = false;
  jumpCursor = 0;
  // Bumping these makes a file preview or session selection still in flight
  // drop its result instead of rendering it into the new workspace.
  filePreviewToken += 1;
  selectionToken += 1;
  chat.clear();
  chat.setTitle("");
  viewerPanel.showEmpty();
  closeDocPreview();
}

// The native side sends this after it has switched the runtime to another
// workspace. Requests still in flight belong to the old workspace, so they
// fail now instead of writing into the new one.
async function onWorkspaceChanged() {
  window.clearTimeout(workspaceSwitchFallbackTimer);
  rpc.cancelPending(WORKSPACE_CHANGED_REASON);
  resetWorkspaceScopedState();
  // Pty ids are numbered per runtime, so the old attachment must not carry over.
  ptyPanel.resetForWorkspace();
  renderHeader();
  await loadWorkspaceData();
  ptyPanel.refresh();
  filesPanel.refresh();
  if (rightTabs?.activeTab() === "docs") void refreshDocs();
  if (leftTabs?.activeTab() === "files") filesPanel.ensureLoaded(state.workspace?.workspace || "");
}

async function boot() {
  // A page reloaded by a workspace switch keeps the busy cursor until its
  // session data is in (ended below, after refreshWorkspaceData).
  try {
    if (sessionStorage.getItem(WORKSPACE_SWITCH_FLAG) === "1") {
      document.documentElement.classList.add("is-switching");
    }
  } catch {
    // Storage unavailable: no busy cursor on reload.
  }
  await initializeLocale();
  loadSelectedProviderModel();
  loadCollapsed();
  loadTheme();
  applyTranslations();
  panes = setupPanes();
  leftTabs = setupTabs(
    $("left-tabs"),
    {
      providers: $("panel-providers"),
      sessions: $("panel-sessions"),
      files: $("panel-files"),
    },
    {
      onActivate: (name) => {
        if (name === "providers") {
          if (!(state.providerEntries || []).length) loadProviderEntries();
          else renderProviderPanel();
        }
        if (name === "files") filesPanel.ensureLoaded(state.workspace?.workspace || "");
        saveCurrentSessionUiState();
      },
    },
  );
  rightTabs = setupTabs(
    $("right-tabs"),
    {
      resources: $("panel-resources"),
      graph: $("panel-graph"),
      docs: $("panel-docs"),
      viewer: $("panel-viewer"),
      pty: $("panel-pty"),
    },
    {
      onActivate: (name) => {
        ptyPanel.setVisible(name === "pty");
        if (name === "docs" && !docsLoaded) refreshDocs();
        saveCurrentSessionUiState();
      },
    },
  );
  // Deep links for previews and debugging: ?tab=providers, ?tab=graph or ?tab=pty.
  const requestedTab = new URLSearchParams(window.location.search).get("tab");
  if (requestedTab === "providers") leftTabs.activate("providers");
  if (requestedTab === "files") leftTabs.activate("files");
  if (requestedTab === "graph") rightTabs.activate("graph");
  if (requestedTab === "docs") rightTabs.activate("docs");
  if (requestedTab === "viewer") rightTabs.activate("viewer");
  if (requestedTab === "pty") rightTabs.activate("pty");
  $("provider-panel-filter")?.addEventListener("input", () => renderProviderPanel());
  $("provider-panel-refresh")?.addEventListener("click", () => loadProviderEntries());
  $("docs-filter")?.addEventListener("input", () => renderDocsList());
  $("docs-refresh")?.addEventListener("click", () => refreshDocs());
  $("files-refresh")?.addEventListener("click", () => filesPanel.refresh());
  $("docs-back")?.addEventListener("click", () => closeDocPreview());
  $("docs-copy")?.addEventListener("click", async () => {
    const copied = await copyText(docsActiveContent);
    showToast(
      copied
        ? t("docs.copied", "Markdown copied")
        : t("docs.copyFailed", "Failed to copy Markdown"),
      { kind: copied ? "info" : "error" },
    );
  });
  $("provider-panel-settings")?.addEventListener("click", () =>
    openSettingsDialog({ tab: "catalog" }),
  );
  ptyPanel.render();
  setupShortcuts();

  $("settings-button").addEventListener("click", () => openSettingsDialog());
  $("header-project")?.addEventListener("click", () => {
    const id = activeProjectId();
    const project = state.projects.find((item) => item.id === id) || state.projects[0];
    openProjectSettingsDialog(project);
  });
  $("shortcut-help").addEventListener("click", () => openShortcutHelp());
  $("new-task-button").addEventListener("click", () => openTaskForm());
  $("import-tasks-button").addEventListener("click", () => openTaskImport());

  $("workspace-button").addEventListener("click", (event) =>
    openWorkspaceMenu(event.currentTarget),
  );
  $("workspace-button").addEventListener("contextmenu", (event) => {
    event.preventDefault();
    openWorkspaceTrustMenu(event.currentTarget);
  });
  $("workspace-trust")?.addEventListener("click", (event) =>
    openWorkspaceTrustMenu(event.currentTarget),
  );
  $("workspace-trust")?.addEventListener("contextmenu", (event) => {
    event.preventDefault();
    openWorkspaceTrustMenu(event.currentTarget);
  });
  $("workspace-pin").addEventListener("click", () => {
    const path = state.workspace?.workspace || "";
    if (!path) return;
    const entry = loadWorkspaceRegistry().entries.find((item) => item.path === path);
    setWorkspacePinned(path, !entry?.pinned);
  });
  $("new-session-button").addEventListener("click", () =>
    openNewSessionDialog({ projectId: activeProjectId() }),
  );
  $("new-project-button").addEventListener("click", () => createProjectInline());
  $("attention-jump").addEventListener("click", () => jumpTo("attention"));
  $("attention-chip").addEventListener("click", () => jumpTo("attention"));
  $("unread-chip").addEventListener("click", () => jumpTo("unread"));

  const input = $("composer-input");
  let composing = false;
  input.addEventListener("compositionstart", () => {
    composing = true;
  });
  input.addEventListener("compositionend", () => {
    composing = false;
  });
  input.addEventListener("input", () => {
    autosizeComposer();
    renderSlashMenu();
    updateProofreadButtonState();
    saveCurrentSessionUiState();
  });
  chat.timeline.addEventListener(
    "scroll",
    debounce(() => saveCurrentSessionUiState(), 150),
  );
  window.addEventListener("beforeunload", () => saveCurrentSessionUiState());
  input.addEventListener("keydown", (event) => {
    const menu = $("slash-menu");
    const menuOpen = menu && !menu.hidden;
    if (menuOpen) {
      const matches = matchingSlashCommands(input.value);
      if (event.key === "ArrowDown" && matches.length > 0) {
        event.preventDefault();
        slashSelection = (slashSelection + 1) % matches.length;
        renderSlashMenu();
        return;
      }
      if (event.key === "ArrowUp" && matches.length > 0) {
        event.preventDefault();
        slashSelection = (slashSelection - 1 + matches.length) % matches.length;
        renderSlashMenu();
        return;
      }
      if (event.key === "Escape") {
        event.preventDefault();
        hideSlashMenu();
        return;
      }
      if (event.key === "Tab" && matches.length > 0) {
        event.preventDefault();
        applySlashSuggestion(matches[slashSelection] || matches[0]);
        return;
      }
    }
    // Japanese IME: Enter confirms a conversion, it must not send the message.
    if (
      event.key === "Enter" &&
      !event.shiftKey &&
      !composing &&
      !event.isComposing &&
      event.keyCode !== 229
    ) {
      event.preventDefault();
      if (isActiveRunInProgress()) return;
      if (menuOpen) {
        const matches = matchingSlashCommands(input.value);
        const exact = matches.find(
          (item) => item.cmd === input.value.trim().split(/\s+/)[0].toLowerCase(),
        );
        if (!exact && matches.length > 0) {
          applySlashSuggestion(matches[slashSelection] || matches[0], {
            executeIfNoArgs: true,
          });
          return;
        }
      }
      submitComposer("send");
    }
  });
  $("session-history-button")?.addEventListener("click", (event) => {
    event.stopPropagation();
    toggleHistoryMenu("session");
  });
  $("history-button")?.addEventListener("click", (event) => {
    event.stopPropagation();
    toggleHistoryMenu("global");
  });
  document.addEventListener("click", (event) => {
    const menu = $("history-menu");
    const sessionButton = $("session-history-button");
    const globalButton = $("history-button");
    if (
      menu &&
      !menu.hidden &&
      !menu.contains(event.target) &&
      event.target !== sessionButton &&
      event.target !== globalButton
    ) {
      hideHistoryMenu();
    }
    if (lineagePopoverOpen) {
      const lineageBar = $("chat-lineage-bar");
      if (lineageBar && !lineageBar.contains(event.target)) {
        lineagePopoverOpen = false;
        renderLineageBar();
      }
    }
  });
  document.addEventListener("keydown", (event) => {
    if (event.key === "Escape" && lineagePopoverOpen) {
      lineagePopoverOpen = false;
      renderLineageBar();
    }
  });
  $("permissions-button")?.addEventListener("click", () => openPermissionsDialog());
  $("attach-button")?.addEventListener("click", () => pickAttachments());
  $("proofread-button")?.addEventListener("click", () => proofreadComposerPrompt());
  $("harness-pill")?.addEventListener("click", () => openHarnessMenu());
  $("mode-pill")?.addEventListener("click", () => toggleBuildPlanMode());
  $("composer-provider-pill")?.addEventListener("click", () => {
    if ($("pane-left")?.classList.contains("collapsed")) panes?.left?.toggle();
    leftTabs?.activate("providers");
  });
  $("chat-meta")?.addEventListener("click", () => {
    if (state.activeSessionId) openSessionFoldersDialog();
  });
  $("chat-copy-id")?.addEventListener("click", () => copySessionId());
  $("send-button").addEventListener("click", () => submitComposer("send"));
  $("steer-button").addEventListener("click", () => submitComposer("steer"));
  $("queue-button")?.addEventListener("click", () => submitComposer("queue"));
  $("background-button")?.addEventListener("click", () => backgroundActiveRun());
  $("interrupt-button")?.addEventListener("click", () => interruptActiveRun());

  subscribeEvents();
  rpc.on("gui.workspace_changed", () => {
    void onWorkspaceChanged().catch((error) => {
      // A load superseded by a newer switch is cancelled on purpose.
      if (error?.message === WORKSPACE_CHANGED_REASON) return;
      console.error(error);
      showToast(describeError(error), { kind: "error" });
    });
  });

  if (rpc.available) {
    state.connection = "pending";
  } else {
    state.connection = "offline";
  }
  renderHeader();

  if (rpc.available) {
    const [ping, version] = await Promise.all([attempt("rpc.ping"), attempt("rpc.version")]);
    state.connection = ping.ok ? "ok" : "bad";
    if (version.ok) state.serverInfo = version.value;
    renderHeader();
  }

  await loadWorkspaceData();

  if (!rpc.available) {
    chat.setTitle("Native bridge unavailable");
    chat.showEmpty(
      "Open this UI inside kantoku.exe",
      "The WebView2 bridge is required to reach the Kantoku core.",
    );
  }

  window.setInterval(() => {
    if (document.hidden || !rpc.available) return;
    refreshLight();
  }, POLL_INTERVAL_MS);

  input.focus();
}

boot().catch((error) => {
  endWorkspaceSwitchCursor();
  console.error(error);
  showToast(describeError(error), { kind: "error", timeout: 0 });
});
