// Right pane, Resources tab: workers, MCP servers, usage breakdown,
// logs, related files, skills and memory notes (design 7.2).

import { h, copyText, showToast } from "./dom.js";
import { cacheRate, formatCost, formatTokens, percent, relativeTime, shortenPath, truncate } from "./format.js";
import { t } from "./i18n.js";
import { summarizeToolInput } from "./chat-model.js";

function toSet(value) {
  if (value instanceof Set) return value;
  if (Array.isArray(value)) return new Set(value);
  return new Set();
}

function section(
  title,
  count,
  children,
  { open = true, className = "", openState = null } = {},
) {
  const stateKey = className || title;
  const rememberedOpen =
    openState && openState.has(stateKey) ? openState.get(stateKey) : open;
  const details = h(
    "details",
    { class: `res-section ${className}`.trim(), open: rememberedOpen },
    h(
      "summary",
      { class: "res-head" },
      h("span", { class: "res-title", text: title }),
      count != null ? h("span", { class: "res-count", text: String(count) }) : null,
    ),
    h("div", { class: "res-body" }, children),
  );
  if (openState) {
    details.addEventListener("toggle", () => {
      const nextOpen =
        typeof details.open === "boolean"
          ? details.open
          : !(details.hasAttribute ? details.hasAttribute("open") : false);
      openState.set(stateKey, nextOpen);
    });
  }
  return details;
}

function empty(text) {
  return h("div", { class: "res-empty", text });
}

function roleLabel(role) {
  const key = String(role || "");
  return t(`resources.role.${key}`, key.charAt(0).toUpperCase() + key.slice(1));
}

function copyRow(label, value, { title = "" } = {}) {
  if (!value) return null;
  const button = h("button", {
    type: "button",
    class: "copy-chip",
    title: title || t("resources.copy.label", "Copy {label}").replace("{label}", label),
    text: "⧉",
  });
  button.addEventListener("click", async () => {
    const ok = await copyText(value);
    showToast(
      ok
        ? t("resources.copied", "{label} copied").replace("{label}", label)
        : t("resources.copyFailed", "Copy failed"),
      { kind: ok ? "info" : "error" },
    );
  });
  return h(
    "div",
    { class: "res-row path-row" },
    h("span", { class: "res-label", text: label }),
    h("span", { class: "res-value mono", title: value, text: shortenPath(value, 46) }),
    button,
  );
}

function workerProgressText(progress) {
  if (!progress || typeof progress !== "object") return "";
  const intent = String(progress.intent || "").trim();
  const steps = Array.isArray(progress.plan) ? progress.plan : [];
  const current = steps.find(
    (step) => step && String(step.status || "") === "in_progress",
  );
  const stepTitle = String(current?.title || "").trim();
  const stepReason = String(current?.reason || "").trim();
  const parts = [];
  if (intent) {
    parts.push(`${t("resources.worker.intent", "Intent")}: ${intent}`);
  }
  if (stepTitle) {
    parts.push(stepReason ? `${stepTitle} (${stepReason})` : stepTitle);
  }
  if (parts.length === 0 && progress.reason) {
    parts.push(String(progress.reason).trim());
  }
  return parts.join(" · ");
}

function workerPhaseText(run) {
  const phase = String(run?.phase || "");
  if (phase === "compacting") {
    return t("resources.worker.activity.compacting", "Compacting context…");
  }
  if (phase === "tool") {
    const tool = String(run?.lastTool || "").trim();
    if (tool) {
      const summary = summarizeToolInput(run?.lastArguments ?? "", tool);
      const label = t("resources.worker.activity.tool", "Running {tool}").replace(
        "{tool}",
        tool,
      );
      return summary ? `${label}: ${summary}` : label;
    }
    return t("resources.worker.activity.running", "Working…");
  }
  if (phase === "streaming" || String(run?.partialText || "").trim()) {
    const label = t(
      "resources.worker.activity.streaming",
      "Generating response…",
    );
    const partial = String(run?.partialText || "")
      .replace(/\s+/g, " ")
      .trim();
    return partial ? `${label} ${truncate(partial, 60)}` : label;
  }
  if (phase === "thinking") {
    return t(
      "resources.worker.activity.thinking",
      "Waiting for LLM response…",
    );
  }
  if (phase === "starting") {
    return t("resources.worker.activity.starting", "Starting…");
  }
  return t("resources.worker.activity.running", "Working…");
}

function usageRoles(usage) {
  const roles = usage && usage.byRole && typeof usage.byRole === "object" ? usage.byRole : {};
  return Object.entries(roles)
    .map(([role, totals]) => ({
      role,
      totals,
      tokens: Number(totals.totalTokens) || 0,
      cost: Number(totals.cost) || 0,
      cache: cacheRate(totals),
    }))
    .sort((a, b) => b.tokens - a.tokens);
}

export class ResourcesView {
  constructor({
    container,
    onMcpToggle = null,
    onSelectSession = null,
    onCancelSession = null,
    onCancelBackground = null,
    onOpenPty = null,
    cancellingSessionIds = null,
    cancellingBackgroundIds = null,
  } = {}) {
    this.container = container;
    this.onMcpToggle = onMcpToggle;
    this.onSelectSession = onSelectSession;
    this.onCancelSession = onCancelSession;
    this.onCancelBackground = onCancelBackground;
    this.onOpenPty = onOpenPty;
    this.cancellingSessionIds = cancellingSessionIds;
    this.cancellingBackgroundIds = cancellingBackgroundIds;
    this.sectionOpenState = new Map();
  }

  renderSection(title, count, children, options = {}) {
    const rendered = section(title, count, children, {
      ...options,
      openState: this.sectionOpenState,
    });
    return rendered;
  }

  render(state = {}) {
    const {
      mcp = { available: false, servers: [] },
      sessions = [],
      activeSession = null,
      activeSessionId = "",
      usage = null,
      tasks = [],
      agentStatus = null,
      workspace = null,
      graphNodes = [],
      memoryHits = [],
      skills = [],
      sessionProgress = null,
      context = null,
      cancellingSessionIds = null,
      cancellingBackgroundIds = null,
    } = state;

    this.container.replaceChildren();
    this.container.append(
      this.renderBackgroundSessions(
        sessions,
        activeSessionId,
        agentStatus,
        graphNodes,
        sessionProgress,
        cancellingSessionIds ?? this.cancellingSessionIds,
        cancellingBackgroundIds ?? this.cancellingBackgroundIds,
      ),
    );
    this.container.append(
      this.renderWorkers(sessions, activeSessionId, agentStatus, graphNodes, sessionProgress),
    );
    this.container.append(this.renderMcp(mcp));
    this.container.append(this.renderSkills(skills));
    this.container.append(this.renderContext(context));
    this.container.append(this.renderUsage(usage));
    this.container.append(this.renderLogs(activeSession, workspace));
    this.container.append(this.renderFiles(activeSession, tasks, workspace));
    this.container.append(this.renderMemory(tasks, memoryHits));
  }

  renderBackgroundSessions(
    sessions,
    activeSessionId,
    agentStatus,
    graphNodes,
    sessionProgress,
    cancellingSessionIds = this.cancellingSessionIds,
    cancellingBackgroundIds = this.cancellingBackgroundIds,
  ) {
    const activeId = String(activeSessionId || "");
    const activeRuns = Array.isArray(agentStatus?.activeRuns)
      ? agentStatus.activeRuns
      : [];
    const backgroundSessions = activeRuns.filter((run) => {
      const sid = String(run?.sessionId || "");
      return sid && sid !== activeId;
    });
    const backgroundRuns = Array.isArray(agentStatus?.backgroundRuns)
      ? agentStatus.backgroundRuns.filter((run) => Boolean(run?.backgroundId))
      : [];
    const cancellingSessions = toSet(cancellingSessionIds);
    const cancellingBackgrounds = toSet(cancellingBackgroundIds);
    const sessionById = new Map(
      sessions.map((item) => [String(item.sessionId || ""), item]),
    );
    const nodeById = new Map(
      graphNodes.map((item) => [String(item.sessionId || ""), item]),
    );
    const sessionTitleFor = (sessionId) => {
      const session = sessionById.get(sessionId);
      const node = nodeById.get(sessionId);
      return (
        session?.purpose ||
        session?.title ||
        node?.purpose ||
        sessionId
      );
    };
    const body = [];
    for (const run of backgroundSessions) {
      const sessionId = String(run.sessionId || "");
      const title = sessionTitleFor(sessionId);
      const open = h("button", {
        type: "button",
        class: "worker-run-title",
        text: title,
        title: t("resources.backgroundSession.open.title", "Switch to this background session: {title}\n{id}")
          .replace("{title}", title)
          .replace("{id}", sessionId),
      });
      if (this.onSelectSession) {
        open.addEventListener("click", () => this.onSelectSession(sessionId));
      }
      const progress =
        sessionProgress && typeof sessionProgress.get === "function"
          ? sessionProgress.get(sessionId)
          : null;
      const progressText = workerProgressText(progress || run.progress);
      const phaseText = workerPhaseText(run);
      const detailParts = [];
      if (progressText) detailParts.push(progressText);
      if (phaseText && phaseText !== progressText) detailParts.push(phaseText);
      if (detailParts.length === 0) detailParts.push(sessionId);
      const detailText = detailParts.join(" · ");

      const actions = h("div", { class: "bg-session-actions" });
      if (this.onSelectSession) {
        const focusBtn = h("button", {
          type: "button",
          class: "small ghost",
          text: t("resources.backgroundSession.open", "Open"),
          title: t("resources.backgroundSession.open.hint", "Bring this session to the foreground"),
        });
        focusBtn.addEventListener("click", () => this.onSelectSession(sessionId));
        actions.append(focusBtn);
      }
      if (this.onCancelSession) {
        const cancelling = cancellingSessions.has(sessionId);
        const stopBtn = h("button", {
          type: "button",
          class: "small ghost danger",
          text: cancelling
            ? t("resources.backgroundSession.stopping", "Stopping…")
            : t("resources.backgroundSession.stop", "Stop"),
          title: t("resources.backgroundSession.stop.hint", "Stop this background session"),
          disabled: cancelling,
        });
        if (cancelling) stopBtn.disabled = true;
        stopBtn.addEventListener("click", async () => {
          stopBtn.disabled = true;
          try {
            await this.onCancelSession(sessionId);
          } catch {
            stopBtn.disabled = false;
          }
        });
        actions.append(stopBtn);
      }

      body.push(
        h(
          "div",
          { class: "worker-row running bg-session-row" },
          h("span", { class: "status-dot running", text: "●" }),
          h(
            "div",
            { class: "worker-run-main" },
            h(
              "div",
              { class: "worker-run-top" },
              open,
              actions,
            ),
            h("div", {
              class: "worker-detail",
              text: detailText,
              title: detailText,
            }),
          ),
        ),
      );
    }
    for (const run of backgroundRuns) {
      const backgroundId = String(run.backgroundId || "");
      const sessionId = String(run.sessionId || "");
      const title = sessionTitleFor(sessionId);
      const open = h("button", {
        type: "button",
        class: "worker-run-title",
        text: title,
        title: t(
          "resources.backgroundTask.open.title",
          "Open this background task's session: {title}\n{id}",
        )
          .replace("{title}", title)
          .replace("{id}", sessionId),
      });
      if (this.onSelectSession && sessionId) {
        open.addEventListener("click", () => this.onSelectSession(sessionId));
      }
      const progress =
        run.progress ||
        (sessionProgress && typeof sessionProgress.get === "function"
          ? sessionProgress.get(sessionId)
          : null);
      const progressText = workerProgressText(progress);
      const phaseText = workerPhaseText(run);
      const detailParts = [];
      if (progressText) detailParts.push(progressText);
      if (phaseText && phaseText !== progressText) detailParts.push(phaseText);
      if (detailParts.length === 0 && sessionId) detailParts.push(sessionId);
      const detailText = detailParts.join(" · ");

      const actions = h("div", { class: "bg-session-actions" });
      if (this.onSelectSession && sessionId && sessionId !== activeId) {
        const focusBtn = h("button", {
          type: "button",
          class: "small ghost",
          text: t("resources.backgroundSession.open", "Open"),
          title: t("resources.backgroundSession.open.hint", "Bring this session to the foreground"),
        });
        focusBtn.addEventListener("click", () => this.onSelectSession(sessionId));
        actions.append(focusBtn);
      }
      if (this.onCancelBackground) {
        const cancelling = cancellingBackgrounds.has(backgroundId);
        const stopBtn = h("button", {
          type: "button",
          class: "small ghost danger",
          text: cancelling
            ? t("resources.backgroundTask.stopping", "Stopping…")
            : t("resources.backgroundSession.stop", "Stop"),
          title: t(
            "resources.backgroundTask.stop.hint",
            "Stop this background task",
          ),
          disabled: cancelling,
        });
        if (cancelling) stopBtn.disabled = true;
        stopBtn.addEventListener("click", async () => {
          stopBtn.disabled = true;
          try {
            await this.onCancelBackground(backgroundId);
          } catch {
            stopBtn.disabled = false;
          }
        });
        actions.append(stopBtn);
      }
      const badges = [
        h("span", {
          class: "chip tiny-chip bg-id-chip",
          text: backgroundId,
          title: t(
            "resources.backgroundTask.id.title",
            "Background task ID: {id}",
          ).replace("{id}", backgroundId),
        }),
      ];
      if (run.approvalPending) {
        badges.push(
          h("span", {
            class: "chip tiny-chip approval-pending-chip",
            text: t(
              "resources.backgroundTask.approvalPending",
              "Approval pending",
            ),
            title: t(
              "resources.backgroundTask.approvalPending.title",
              "This background task is waiting for danger-command approval",
            ),
          }),
        );
      }
      body.push(
        h(
          "div",
          {
            class: "worker-row running bg-session-row bg-task-row",
            dataset: { backgroundId },
          },
          h("span", { class: "status-dot running", text: "●" }),
          h(
            "div",
            { class: "worker-run-main" },
            h(
              "div",
              { class: "worker-run-top" },
              open,
              ...badges,
              actions,
            ),
            h("div", {
              class: "worker-detail",
              text: detailText,
              title: detailText,
            }),
          ),
        ),
      );
    }
    const total = backgroundSessions.length + backgroundRuns.length;
    if (body.length === 0) {
      body.push(
        empty(
          t(
            "resources.backgroundSessions.empty",
            "No background tasks running.",
          ),
        ),
      );
    }
    return this.renderSection(
      t("resources.section.backgroundSessions", "BACKGROUND TASKS"),
      total,
      body,
      { open: total > 0, className: "background-sessions" },
    );
  }

  renderWorkers(sessions, activeSessionId, agentStatus, graphNodes, sessionProgress) {
    const running = sessions.filter((item) => String(item.status) === "active");
    const runs = Number(agentStatus?.runs) || 0;
    const body = [];
    let workerCount = 0;
    const allActiveRuns = Array.isArray(agentStatus?.activeRuns)
      ? agentStatus.activeRuns
      : agentStatus?.running
        ? [
            {
              sessionId: agentStatus.sessionId || "",
              runId: agentStatus.runId || "",
            },
          ]
        : [];
    const activeRuns = allActiveRuns.filter((run) => {
      const sid = String(run?.sessionId || "");
      return !activeSessionId || !sid || sid === String(activeSessionId);
    });
    const sessionById = new Map(
      sessions.map((item) => [String(item.sessionId || ""), item]),
    );
    const nodeById = new Map(
      graphNodes.map((item) => [String(item.sessionId || ""), item]),
    );
    const activeRunSessionIds = new Set(
      allActiveRuns.map((run) => String(run?.sessionId || "")).filter(Boolean),
    );
    for (const run of activeRuns) {
      const sessionId = String(run?.sessionId || "");
      const session = sessionById.get(sessionId);
      const node = nodeById.get(sessionId);
      const title =
        session?.purpose ||
        session?.title ||
        node?.purpose ||
        sessionId ||
        t("resources.worker.agentRun", "agent run");
      const open = h("button", {
        type: "button",
        class: "worker-run-title",
        text: title,
        title: `${title}\n${sessionId}`,
      });
      if (this.onSelectSession && sessionId) {
        open.addEventListener("click", () => this.onSelectSession(sessionId));
      }
      const progress =
        sessionProgress && typeof sessionProgress.get === "function"
          ? sessionProgress.get(sessionId)
          : null;
      const progressText = workerProgressText(progress || run.progress);
      const phaseText = workerPhaseText(run);
      const detailParts = [];
      if (progressText) detailParts.push(progressText);
      if (phaseText && phaseText !== progressText) detailParts.push(phaseText);
      if (detailParts.length === 0 && sessionId) detailParts.push(sessionId);
      const detailText = detailParts.join(" · ");
      body.push(
        h(
          "div",
          { class: "worker-row running" },
          h("span", { class: "status-dot running", text: "●" }),
          h(
            "div",
            { class: "worker-run-main" },
            h(
              "div",
              { class: "worker-run-top" },
              open,
              h("span", {
                class: "chip",
                text:
                  run.runId ||
                  t("resources.worker.run", "run {id}").replace(
                    "{id}",
                    String(runs),
                  ),
                title: sessionId,
              }),
            ),
            h("div", {
              class: "worker-detail",
              text: detailText,
              title: detailText,
            }),
          ),
        ),
      );
      workerCount += 1;
    }
    for (const session of running) {
      if (activeRunSessionIds.has(String(session.sessionId || ""))) continue;
      const node = graphNodes.find((item) => item.sessionId === session.sessionId);
      const open = h(
        "button",
        {
          type: "button",
          class: "worker-main",
          title: t("resources.worker.open", "Open this session"),
        },
        h("span", {
          class: `status-dot ${session.attention ? "attention" : session.unread ? "unread" : "running"}`,
          text: session.attention ? "!" : session.unread ? "*" : "●",
        }),
        h("span", { class: "worker-name", text: truncate(session.purpose || session.sessionId, 28) }),
        h("span", { class: "worker-time", text: relativeTime(node?.updatedAt || "") }),
      );
      open.addEventListener("click", () => {
        if (this.onSelectSession) this.onSelectSession(session.sessionId);
      });
      body.push(h("div", { class: "worker-row clickable" }, open));
      workerCount += 1;
    }
    if (body.length === 0) body.push(empty(t("resources.workers.empty", "No workers running.")));
    return this.renderSection(t("resources.section.workers", "WORKERS"), workerCount, body, { className: "workers" });
  }

  renderMcp(mcp) {
    const body = [];
    const servers = mcp.servers || [];
    if (!mcp.available) {
      body.push(empty(mcp.error
        ? t("resources.mcp.unavailable", "MCP unavailable: {error}").replace("{error}", String(mcp.error))
        : t("resources.mcp.notConnected", "MCP manager is not connected.")));
    } else if (servers.length === 0) {
      body.push(empty(t("resources.mcp.empty", "No MCP servers configured.")));
    }
    const warnings = Array.isArray(mcp.warnings) ? mcp.warnings : [];
    for (const warning of warnings) {
      body.push(
        h("div", {
          class: "field-hint mcp-warning",
          text: `⚠ ${warning}`,
        }),
      );
    }
    const tools = servers.reduce((sum, server) => sum + (Number(server.toolCount) || 0), 0);
    if (servers.length > 0) {
      body.push(
        h("div", {
          class: "mcp-total",
          text: t("resources.mcp.total", "{servers} servers · {tools} tools enabled")
            .replace("{servers}", String(servers.length))
            .replace("{tools}", String(tools)),
        }),
      );
    }
    for (const server of servers) {
      const kind = server.connected ? "running" : server.enabled ? "attention" : server.error ? "bad" : "idle";
      const toggle = h("button", {
        type: "button",
        class: `small ghost mcp-toggle${server.enabled ? " on" : ""}`,
        text: server.enabled
          ? t("resources.mcp.disable", "Disable")
          : t("resources.mcp.enable", "Enable"),
        title: server.enabled
          ? t("resources.mcp.disconnect.title", "Disconnect this MCP server")
          : t("resources.mcp.connect.title", "Connect this MCP server"),
      });
      toggle.addEventListener("click", async () => {
        toggle.disabled = true;
        try {
          if (this.onMcpToggle) await this.onMcpToggle(server.name, !server.enabled);
        } catch (error) {
          toggle.disabled = false;
          showToast(error?.message || String(error), { kind: "error" });
        }
      });
      body.push(
        h(
          "div",
          { class: "mcp-row" },
          h("span", { class: `status-dot ${kind}`, text: server.connected ? "●" : server.enabled ? "◔" : "○" }),
          h(
            "div",
            { class: "mcp-main" },
            h("div", { class: "mcp-name", text: server.name }),
            h("div", {
              class: "mcp-meta",
              text: `${server.transport || "stdio"} · ${t("resources.mcp.tools", "{count} tools").replace("{count}", String(server.toolCount || 0))}${
                server.processId ? ` · pid ${server.processId}` : ""
              }${server.error ? ` · ${server.error}` : ""}`,
            }),
          ),
          toggle,
        ),
      );
    }
    return this.renderSection(t("resources.section.mcp", "MCP SERVERS"), servers.length, body, { className: "mcp" });
  }

  renderContext(context) {
    const used = Number(context?.used) || 0;
    const max = Number(context?.max) || 0;
    const ratio = max > 0 ? percent(used, max) : 0;
    const over = Boolean(context?.over) || (max > 0 && used > max);
    const maxLabel = formatTokens(max).replace(/\.0(?=[kMB]?$)/, "");
    const valueText = `${formatTokens(used)} / ${maxLabel} (${ratio}%)`;
    const fill = h("span", {
      class: `context-card-fill${ratio >= 90 || over ? " hot" : ""}`,
    });
    fill.style.setProperty("--ratio", `${ratio}%`);
    const body = h(
      "div",
      { class: "context-card" },
      h(
        "div",
        { class: "context-card-head" },
        h("span", {
          class: "context-card-label",
          text: t(
            "resources.context.scope",
            "Active session usage / limit",
          ),
        }),
        h("span", {
          class: `context-card-value${over ? " over" : ""}`,
          text: valueText,
          title: valueText,
        }),
      ),
      h("div", { class: "context-card-bar" }, fill),
    );
    return this.renderSection(t("resources.section.context", "CONTEXT"), null, body, {
      className: "context",
    });
  }

  renderUsage(usage) {
    const body = [];
    const totals = usage?.totals || null;
    if (!totals) {
      body.push(empty(t("resources.usage.empty", "Usage is not available yet.")));
    } else {
      body.push(
        h(
          "div",
          { class: "usage-grid" },
          h("span", { class: "muted", text: t("resources.usage.total", "Total") }),
          h("span", { class: "mono", text: formatTokens(totals.totalTokens) }),
          h("span", { class: "muted", text: t("resources.usage.cache", "Cache") }),
          h("span", { class: "mono", text: `${cacheRate(totals)}%` }),
          h("span", { class: "muted", text: t("resources.usage.cost", "Cost") }),
          h("span", {
            class: "mono",
            text: totals.costKnown === true ? formatCost(totals.cost) : "–",
          }),
          h("span", {
            class: "muted",
            text: t("resources.usage.sessions", "Sessions"),
            title: t(
              "resources.usage.sessions.title",
              "Number of session files (.jsonl) included in these usage totals (including archived sessions)",
            ),
          }),
          h("span", {
            class: "mono",
            text: String(usage.sessions ?? 0),
            title: t(
              "resources.usage.sessions.title",
              "Number of session files (.jsonl) included in these usage totals (including archived sessions)",
            ),
          }),
        ),
      );
      const roles = usageRoles(usage);
      const maximum = roles.reduce((max, item) => Math.max(max, item.tokens), 1);
      for (const item of roles) {
        const bar = h("span", { class: "role-bar-fill" });
        bar.style.setProperty("--ratio", `${percent(item.tokens, maximum)}%`);
        body.push(
          h(
            "div",
            { class: "role-row" },
            h("span", { class: "role-name", text: roleLabel(item.role) }),
            h("span", { class: "role-bar" }, bar),
            h("span", { class: "role-value mono", text: formatTokens(item.tokens) }),
            h("span", { class: "role-cache muted", text: item.cache ? `${item.cache}%` : "" }),
          ),
        );
      }
      if (roles.length === 0) body.push(empty(t("resources.usage.roles.empty", "No role breakdown recorded.")));
    }
    return this.renderSection(t("resources.section.usage", "USAGE"), null, body, { className: "usage" });
  }

  renderLogs(activeSession, workspace) {
    const body = [
      copyRow(t("resources.logs.session", "session"), activeSession?.path),
      copyRow(t("resources.logs.dataDir", "data dir"), workspace?.dataDir),
      copyRow(t("resources.logs.workspace", "workspace"), workspace?.workspace),
    ].filter(Boolean);
    if (body.length === 0) body.push(empty(t("resources.logs.empty", "No log paths resolved.")));
    else {
      body.push(
        h("div", {
          class: "res-note",
          text: t("resources.logs.note", "Raw process logs live under <data-dir>/logs/."),
        }),
      );
    }
    return this.renderSection(t("resources.section.logs", "LOGS"), null, body, { open: false, className: "logs" });
  }

  renderFiles(activeSession, tasks, workspace) {
    const files = new Map();
    if (activeSession?.path) files.set(activeSession.path, "session");
    for (const task of tasks) {
      const artifacts = task.artifacts;
      if (!artifacts || typeof artifacts !== "object") continue;
      const collect = (value, key) => {
        if (typeof value === "string" && /[\\/]/.test(value)) {
          if (!files.has(value)) files.set(value, `${task.id} ${key}`);
        } else if (Array.isArray(value)) {
          value.forEach((item, index) => collect(item, `${key}[${index}]`));
        } else if (value && typeof value === "object") {
          for (const [childKey, childValue] of Object.entries(value)) {
            collect(childValue, childKey);
          }
        }
      };
      collect(artifacts, "artifact");
    }
    if (workspace?.workspace) files.set(workspace.workspace, "workspace root");
    const body = [...files.entries()].slice(0, 24).map(([path, label]) =>
      copyRow(label, path),
    );
    if (body.length === 0) body.push(empty(t("resources.files.empty", "No related files recorded.")));
    return this.renderSection(t("resources.section.files", "FILES"), files.size, body, { open: false, className: "files" });
  }

  renderMemory(tasks, memoryHits = []) {
    const entries = [];
    for (const frag of memoryHits || []) {
      const kind = frag.kind
        ? t(`resources.memory.kind.${frag.kind}`, String(frag.kind))
        : t("resources.memory.recall", "recall");
      entries.push({
        label: frag.taskId || kind,
        text: `${frag.path ? `${frag.path}:${frag.startLine || 1} — ` : ""}${frag.text || ""}`,
        title: frag.path || frag.sourceId || "",
      });
    }
    for (const task of tasks) {
      for (const note of task.notes || []) {
        entries.push({ label: task.id, text: String(note), title: task.id });
      }
    }
    const body = entries.slice(-16).map((item) =>
      h(
        "div",
        { class: "memory-hit", title: item.title },
        h("span", { class: "chip", text: item.label }),
        h("span", { class: "memory-text", text: truncate(item.text, 160) }),
      ),
    );
    if (body.length === 0) body.push(empty(t("resources.memory.empty", "No memory notes yet.")));
    return this.renderSection(t("resources.section.memory", "MEMORY"), entries.length, body, { open: false, className: "memory" });
  }

  renderSkills(skills = []) {
    const list = Array.isArray(skills) ? skills : [];
    const body = list.map((item) =>
      h(
        "div",
        { class: "memory-hit", title: item.path || item.name },
        h("span", { class: "chip", text: item.name }),
        h("span", { class: "memory-text", text: truncate(item.description || "", 160) }),
      ),
    );
    if (body.length === 0) body.push(empty(t("resources.skills.empty", "No skills loaded.")));
    return this.renderSection(t("resources.section.skills", "SKILLS"), list.length, body, {
      open: list.length > 0,
      className: "skills",
    });
  }
}
