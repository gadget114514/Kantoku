// Chat timeline: Markdown rendering, folded tool output, Escalation and
// approval cards, and tail-only DOM updates while an agent response streams.

import {
  h,
  copyText,
  isNearBottom,
  scrollToBottom,
  showToast,
} from "./dom.js";
import { renderMarkdown, markdownToText } from "./markdown.js";
import {
  entryToModel,
  summarizeToolInput,
  usageSummary,
} from "./chat-model.js";
import { formatClock, formatTokens } from "./format.js";
import { formatHarnessChange } from "./harness.js";

function jsonBlock(value) {
  let text;
  try {
    text = typeof value === "string" ? value : JSON.stringify(value, null, 2);
  } catch {
    text = String(value);
  }
  return h("pre", { class: "json" }, h("code", { text: text ?? "" }));
}

function fold({ className = "", title, hint = "", body, open = false, icon = "▸" }) {
  return h(
    "details",
    { class: `fold ${className}`.trim(), open },
    h(
      "summary",
      {},
      h("span", { class: "fold-icon", text: icon, "aria-hidden": "true" }),
      h("span", { class: "fold-title", text: title }),
      hint ? h("span", { class: "fold-hint", text: hint }) : null,
    ),
    h("div", { class: "fold-body" }, body),
  );
}

const CONTEXT_TAG_RE =
  /^\[(Session folders|Session info|Session harness|Attached files|Timestamp|CLAUDE\.md[^\]]*|SESSION PURPOSE|Attached:[^\]]*)\](?:\s*(.*))?$/;

function splitContextSections(source) {
  const text = String(source ?? "").replace(/\r\n?/g, "\n");
  if (!text.trim()) return { contexts: [], mainText: "" };
  const chunks = text.split(/\n{2,}/);
  const contexts = [];
  const mainChunks = [];
  let inLeadingContext = true;
  for (const chunk of chunks) {
    const trimmed = chunk.trim();
    if (!trimmed) continue;
    const lines = trimmed.split("\n");
    const firstLine = lines[0].trim();
    const match = firstLine.match(CONTEXT_TAG_RE);
    if (inLeadingContext && match) {
      const title = `[${match[1]}]`;
      const rest = [match[2] || "", ...lines.slice(1)]
        .map((line) => line.trimEnd())
        .filter((line, idx, arr) => idx > 0 || line.length > 0 || arr.length === 1)
        .join("\n")
        .trim();
      contexts.push({ title, body: rest || trimmed });
    } else {
      inLeadingContext = false;
      mainChunks.push(chunk);
    }
  }
  return { contexts, mainText: mainChunks.join("\n\n").trim() };
}

function extractUrls(source) {
  const text = String(source ?? "");
  const matches = text.match(/https?:\/\/[^\s<>"'`)\]]+/gi) || [];
  const unique = [];
  const seen = new Set();
  for (const raw of matches) {
    const cleaned = raw.replace(/[.,;:!?]+$/, "");
    if (!cleaned || seen.has(cleaned)) continue;
    seen.add(cleaned);
    unique.push(cleaned);
  }
  return unique;
}

function renderUrlFold(source) {
  const urls = extractUrls(source);
  if (urls.length === 0) return null;
  const rows = urls.map((url) =>
    h(
      "div",
      { class: "url-fold-row" },
      h("code", { class: "url-fold-value", text: url }),
      h("button", {
        type: "button",
        class: "tiny",
        "data-copy-text": url,
        text: "Copy",
      }),
    ),
  );
  return fold({
    className: "url-fold",
    title: urls.length === 1 ? "URL" : `URLs (${urls.length})`,
    hint: urls[0],
    body: h("div", { class: "url-fold-list" }, ...rows),
    open: false,
  });
}

function renderContextFolds(contexts) {
  if (!Array.isArray(contexts) || contexts.length === 0) return null;
  const buildFold = (ctx) =>
    fold({
      className: "context-fold",
      title: ctx.title,
      hint: markdownToText(ctx.body, 80),
      body: h("div", { class: "md", html: renderMarkdown(ctx.body) }),
      open: false,
    });
  if (contexts.length === 1) {
    return buildFold(contexts[0]);
  }
  return fold({
    className: "context-fold context-group",
    title: `Context (${contexts.length})`,
    hint: contexts.map((ctx) => ctx.title).join(", "),
    body: h("div", { class: "tool-group-body" }, ...contexts.map(buildFold)),
    open: false,
  });
}

export class ChatView {
  constructor({
    timeline,
    onBranch = null,
    onFork = null,
    onLabel = null,
    onPrune = null,
    onEscalateAnswer = null,
    onApprovalDecide = null,
    onTopicShiftResolve = null,
    harnessLabel = null,
    providerLabel = null,
  } = {}) {
    this.timeline = timeline;
    this.onBranch = onBranch;
    this.onFork = onFork;
    this.onLabel = onLabel;
    this.onPrune = onPrune;
    this.onEscalateAnswer = onEscalateAnswer;
    this.onApprovalDecide = onApprovalDecide;
    this.onTopicShiftResolve = onTopicShiftResolve;
    this.harnessLabel = harnessLabel;
    this.providerLabel = providerLabel;
    this.sessionId = "";
    this.header = null;
    this.stream = null;
    this.escalationIds = new Set();
    this.approvalIds = new Set();
    this.topicProposalIds = new Set();
    this.timeline.addEventListener("click", (event) => this.handleClick(event));
  }

  handleClick(event) {
    const copyButton = event.target.closest("button[data-copy]");
    if (copyButton) {
      const holder = copyButton.closest(".code-block") || copyButton.closest(".fold");
      const code = holder ? holder.querySelector("pre code") : null;
      if (code) {
        copyText(code.textContent).then((ok) => {
          copyButton.textContent = ok ? "Copied" : "Copy failed";
          window.setTimeout(() => {
            copyButton.textContent = "Copy";
          }, 1400);
        });
      }
      return;
    }
    const copyRawButton = event.target.closest("button[data-copy-text]");
    if (copyRawButton) {
      const text = copyRawButton.dataset.copyText || "";
      copyText(text).then((ok) => {
        copyRawButton.textContent = ok ? "Copied" : "Copy failed";
        window.setTimeout(() => {
          copyRawButton.textContent = "Copy";
        }, 1400);
      });
      return;
    }
    const branchButton = event.target.closest("button[data-branch]");
    if (branchButton && this.onBranch) {
      this.onBranch(branchButton.dataset.branch);
      return;
    }
    const forkButton = event.target.closest("button[data-fork-entry]");
    if (forkButton && this.onFork) {
      this.onFork(forkButton.dataset.forkEntry);
      return;
    }
    const labelButton = event.target.closest("button[data-label]");
    if (labelButton && this.onLabel) {
      this.onLabel(labelButton.dataset.label);
      return;
    }
    const pruneButton = event.target.closest("button[data-prune]");
    if (pruneButton && this.onPrune) {
      this.onPrune(pruneButton.dataset.prune);
      return;
    }
    const copyMessage = event.target.closest("button[data-copy-message]");
    if (copyMessage) {
      const article = copyMessage.closest(".message");
      const text = article ? article.innerText : "";
      copyText(text).then((ok) => {
        if (ok) showToast("Message copied");
      });
    }
  }

  setTitle(text, meta = "") {
    const title = document.getElementById("chat-title");
    const metaElement = document.getElementById("chat-meta");
    if (title) title.textContent = text || "No session selected";
    if (metaElement) metaElement.textContent = meta || "";
  }

  clear() {
    this.clearPending();
    this.stream = null;
    this.timeline.replaceChildren();
    this.escalationIds.clear();
    this.approvalIds.clear();
    this.topicProposalIds.clear();
  }

  loadSession({ sessionId, header, entries = [], escalations = [], approvals = [] }) {
    this.clear();
    this.sessionId = sessionId || "";
    this.header = header || null;
    const title = header?.title || header?.id || sessionId || "";
    this.setTitle(title, header?.createdAt ? formatClock(header.createdAt) : "");
    if (entries.length === 0) {
      this.showEmpty(
        "No transcript yet",
        "Send a message below to start the session.",
      );
    }
    let activityGroup = null;
    const flushActivityGroup = () => {
      if (!activityGroup) return;
      const summary = [...new Set(activityGroup.labels)].slice(0, 4).join(", ");
      if (activityGroup.count === 1 && !activityGroup.hasTools) {
        this.timeline.append(activityGroup.nodes[0]);
      } else {
        const title = activityGroup.allTools
          ? `Tools (${activityGroup.count})`
          : `Activity (${activityGroup.count})`;
        this.timeline.append(
          fold({
            className: "tool-group activity-group",
            title,
            hint: summary || "non-conversation activity",
            body: h("div", { class: "tool-group-body" }, ...activityGroup.nodes),
            open: false,
          }),
        );
      }
      activityGroup = null;
    };
    const isToolEntry = (model) => {
      if (!model || model.kind !== "message") return false;
      if (model.role === "tool") return true;
      if (
        Array.isArray(model.blocks) &&
        model.blocks.length > 0 &&
        model.blocks.every((b) => b.type === "tool" || b.type === "tool_result")
      ) {
        return true;
      }
      const trimmed = String(model.text || "").trimStart();
      return (
        trimmed.startsWith("[TOOL CALL ") ||
        trimmed.startsWith("[TOOL RESULT ")
      );
    };
    const isNonConversationEntry = (model) => {
      if (!model) return false;
      if (isToolEntry(model)) return true;
      if (model.kind === "message") {
        return model.role === "system" || model.role === "developer";
      }
      return model.kind !== "harness";
    };
    for (const entry of entries) {
      const model = entryToModel(entry);
      if (!model) continue;
      if (isNonConversationEntry(model)) {
        const tool = isToolEntry(model);
        if (!activityGroup) {
          activityGroup = { count: 0, labels: [], nodes: [], allTools: true, hasTools: false };
        }
        activityGroup.count += 1;
        if (tool) activityGroup.hasTools = true;
        else activityGroup.allTools = false;
        for (const block of model.blocks || []) {
          if (block.name) activityGroup.labels.push(block.name);
        }
        const match = String(model.text || "").match(/^\[TOOL (?:CALL|RESULT)\s+([^\]]+)\]/);
        if (match && match[1]) activityGroup.labels.push(match[1]);
        if (!tool && (model.title || model.roleLabel)) {
          activityGroup.labels.push(model.title || model.roleLabel);
        }
        const node = this.buildModelNode(model);
        if (node) activityGroup.nodes.push(node);
      } else {
        flushActivityGroup();
        this.appendModel(model);
      }
    }
    flushActivityGroup();
    this.decorateEntries(entries);
    for (const escalation of escalations) this.addEscalation(escalation);
    for (const approval of approvals) this.addApproval(approval);
    scrollToBottom(this.timeline);
  }

  // Marks messages that later entries pruned from the context or labelled,
  // so the non-destructive edits are visible in the timeline.
  decorateEntries(entries) {
    const pruned = new Set();
    const labels = new Map();
    for (const entry of entries || []) {
      if (!entry || !entry.targetId) continue;
      const targetId = String(entry.targetId);
      if (entry.type === "context_edit" && entry.exclude) pruned.add(targetId);
      if (entry.type === "label") {
        if (!labels.has(targetId)) labels.set(targetId, []);
        labels.get(targetId).push(String(entry.note || "label"));
      }
    }
    const findArticle = (targetId) => {
      const escaped = window.CSS?.escape ? CSS.escape(targetId) : targetId.replace(/"/g, '\\"');
      return this.timeline.querySelector(`[data-entry-id="${escaped}"]`);
    };
    for (const [targetId, notes] of labels) {
      const head = findArticle(targetId)?.querySelector(".message-head");
      if (!head) continue;
      for (const note of notes) {
        head.append(
          h("span", { class: "chip label-chip", title: note, text: `🏷 ${note}` }),
        );
      }
    }
    for (const targetId of pruned) {
      const article = findArticle(targetId);
      if (!article) continue;
      article.classList.add("context-pruned");
      article
        .querySelector(".message-head")
        ?.append(
          h("span", {
            class: "chip warn pruned-chip",
            title: "Excluded from the model context (context_edit)",
            text: "✂ pruned",
          }),
        );
    }
  }

  showEmpty(title, hint = "") {
    this.timeline.append(
      h(
        "div",
        { class: "chat-empty" },
        h("div", { class: "chat-empty-title", text: title }),
        hint ? h("div", { class: "chat-empty-hint", text: hint }) : null,
      ),
    );
  }

  // Long sessions are loaded tail-first; this tells the user that older
  // entries exist and where the full transcript lives.
  prependTruncationNotice(shown, matched, path = "") {
    this.timeline.prepend(
      h(
        "div",
        { class: "notice tone-info truncation" },
        h("span", { class: "notice-icon", text: "…" }),
        h(
          "div",
          { class: "notice-main" },
          h(
            "div",
            { class: "notice-head" },
            h("span", { class: "notice-title", text: "Earlier entries hidden" }),
            path ? h("span", { class: "notice-meta", text: path }) : null,
          ),
          h("div", {
            class: "notice-text",
            text: `Showing the latest ${shown} of ${matched} entries. The full transcript is in the session log.`,
          }),
        ),
      ),
    );
  }

  appendEntry(entry) {
    const model = entryToModel(entry);
    this.appendModel(model);
  }

  buildModelNode(model) {
    if (!model) return null;
    switch (model.kind) {
      case "message":
        return this.renderMessage(model);
      case "input":
        return this.renderInput(model);
      case "output":
        return this.renderOutput(model);
      case "notice":
        return this.renderNotice(model);
      case "usage":
        return this.renderUsage(model);
      case "harness":
        return this.renderHarnessChange(model);
      default:
        return fold({
          className: "raw",
          title: model.title || model.type || "Entry",
          hint: model.ts ? formatClock(model.ts) : "",
          body: jsonBlock(model.value),
        });
    }
  }

  appendModel(model) {
    const node = this.buildModelNode(model);
    if (node) this.timeline.append(node);
    return node;
  }

  renderBlock(block) {
    switch (block.type) {
      case "text":
        return h("div", { class: "md", html: renderMarkdown(block.text) });
      case "tool": {
        const rawJson = typeof block.input === "string"
          ? block.input
          : JSON.stringify(block.input ?? {}, null, 2);
        const body = rawJson.length > 180 || rawJson.split("\n").length > 4
          ? h(
              "div",
              { class: "fold-nested-wrap" },
              h("div", { class: "field-hint", text: summarizeToolInput(block.input) || "Arguments" }),
              fold({
                className: "raw",
                title: "Arguments JSON",
                hint: `${rawJson.length} chars`,
                body: jsonBlock(block.input),
                open: false,
              }),
            )
          : jsonBlock(block.input);
        return fold({
          className: "tool",
          title: `Tool: ${block.name}`,
          hint: summarizeToolInput(block.input),
          body,
        });
      }
      case "tool_result": {
        const text = String(block.text || "");
        const lines = text.split("\n");
        const isLarge = text.length > 240 || lines.length > 4;
        const body = isLarge
          ? h(
              "div",
              { class: "fold-nested-wrap" },
              h("pre", { class: "json fold-preview" }, h("code", { text: lines.slice(0, 4).join("\n").slice(0, 240) })),
              fold({
                className: "raw",
                title: "Full output",
                hint: `${lines.length} lines · ${text.length} chars`,
                body: h("pre", { class: "json" }, h("code", { text })),
                open: false,
              }),
            )
          : h("pre", { class: "json" }, h("code", { text }));
        return fold({
          className: `tool-result${block.error ? " error" : ""}`,
          title: `Result: ${block.name}`,
          hint: markdownToText(text, 90),
          body,
        });
      }
      case "thinking":
        return fold({
          className: "thinking",
          title: "Reasoning",
          hint: markdownToText(block.text, 90),
          body: h("div", { class: "md", html: renderMarkdown(block.text) }),
        });
      case "image":
        return h("div", { class: "chip muted", text: `[image ${block.media}]` });
      default:
        return fold({
          className: "raw",
          title: "Raw block",
          body: jsonBlock(block.value),
        });
    }
  }

  renderMessage(model) {
    const article = h("article", {
      class: `message role-${model.role}`,
      dataset: { entryId: model.id || "" },
    });
    const rawModel = String(model.model || "");
    const provider =
      rawModel && !rawModel.includes("/") && this.providerLabel
        ? String(this.providerLabel() || "")
        : "";
    const modelChip = rawModel ? (provider ? `${provider}/${rawModel}` : rawModel) : "";
    article.append(
      h(
        "header",
        { class: "message-head" },
        h("span", { class: "role", text: model.roleLabel }),
        modelChip ? h("span", { class: "chip", text: modelChip }) : null,
        model.ts ? h("time", { class: "time", text: formatClock(model.ts) }) : null,
        model.usage
          ? h("span", { class: "chip", title: "Token usage", text: usageSummary(model.usage) })
          : null,
        h(
          "span",
          { class: "message-actions" },
          model.id
            ? h("button", {
                type: "button",
                class: "tiny",
                "data-branch": model.id,
                title: "Switch this session's active leaf to this message (in-place branch)",
                text: "Branch here",
              })
            : null,
          model.id
            ? h("button", {
                type: "button",
                class: "tiny",
                "data-fork-entry": model.id,
                title: "Fork a new session file from this message",
                text: "Fork",
              })
            : null,
          model.id
            ? h("button", {
                type: "button",
                class: "tiny",
                "data-label": model.id,
                title: "Add a label to this message",
                text: "Label",
              })
            : null,
          model.id
            ? h("button", {
                type: "button",
                class: "tiny warn",
                "data-prune": model.id,
                title: "Exclude this entry from the model context (context_edit)",
                text: "Prune",
              })
            : null,
          h("button", {
            type: "button",
            class: "tiny",
            "data-copy-message": "",
            title: "Copy this message",
            text: "Copy",
          }),
        ),
      ),
    );
    const body = h("div", { class: "message-body" });
    const toolNodes = [];
    const toolNames = [];
    for (const block of model.blocks) {
      if (block.type === "tool" || block.type === "tool_result") {
        if (block.name) toolNames.push(block.name);
        toolNodes.push(this.renderBlock(block));
      } else if (block.type === "text" && (model.role === "user" || model.role === "assistant")) {
        const { contexts, mainText } = splitContextSections(block.text);
        const contextFold = renderContextFolds(contexts);
        if (contextFold) body.append(contextFold);
        if (mainText) {
          const mdNode = h("div", { class: "md", html: renderMarkdown(mainText) });
          body.append(
            fold({
              className: `message-fold ${model.role === "user" ? "user-prompt-fold" : "assistant-reply-fold"}`,
              title: model.role === "user" ? "Prompt" : "Reply",
              hint: markdownToText(mainText, 90),
              body: mdNode,
              open: true,
            }),
          );
          const urlFold = renderUrlFold(mainText);
          if (urlFold) body.append(urlFold);
        }
      } else {
        body.append(this.renderBlock(block));
        if (block.type === "text") {
          const urlFold = renderUrlFold(block.text);
          if (urlFold) body.append(urlFold);
        }
      }
    }
    if (toolNodes.length > 0) {
      body.append(
        fold({
          className: "tool-group",
          title: `Tools (${toolNodes.length})`,
          hint: [...new Set(toolNames)].join(", "),
          body: h("div", { class: "tool-group-body" }, ...toolNodes),
          open: false,
        }),
      );
    }
    if (model.role === "system" || model.role === "developer") {
      article.append(
        fold({
          className: "system-message",
          title: model.roleLabel || "System",
          hint: markdownToText(model.text, 90),
          body,
          open: false,
        }),
      );
    } else {
      article.append(body);
    }
    return article;
  }

  renderInput(model) {
    const article = h("article", { class: "message role-input" });
    article.append(
      h(
        "header",
        { class: "message-head" },
        h("span", { class: "role", text: "Input" }),
        model.fromSession
          ? h("span", { class: "chip", text: `from ${model.fromSession}` })
          : null,
        model.port ? h("span", { class: "chip", text: `${model.port}@v${model.version}` }) : null,
        model.ts ? h("time", { class: "time", text: formatClock(model.ts) }) : null,
      ),
      fold({
        className: "input-body",
        title: "Input payload",
        hint: markdownToText(model.text, 90),
        body: h("div", { class: "message-body md", html: renderMarkdown(model.text) }),
        open: false,
      }),
    );
    return article;
  }

  renderOutput(model) {
    return fold({
      className: "output",
      title: `Session output v${model.version}`,
      hint: markdownToText(typeof model.output === "string" ? model.output : JSON.stringify(model.output), 90),
      body: jsonBlock(model.output),
    });
  }

  renderNotice(model) {
    const body = model.text
      ? fold({
          className: "notice-text",
          title: "Details",
          hint: markdownToText(model.text, 90),
          body: h("div", { class: "md", html: renderMarkdown(model.text) }),
          open: false,
        })
      : null;
    return h(
      "article",
      { class: `notice tone-${model.tone || "info"}` },
      h("span", { class: "notice-icon", text: this.noticeIcon(model.tone), "aria-hidden": "true" }),
      h(
        "div",
        { class: "notice-main" },
        h(
          "div",
          { class: "notice-head" },
          h("span", { class: "notice-title", text: model.title }),
          model.meta ? h("span", { class: "notice-meta", text: model.meta }) : null,
          model.ts ? h("time", { class: "time", text: formatClock(model.ts) }) : null,
        ),
        body,
      ),
    );
  }

  noticeIcon(tone) {
    switch (tone) {
      case "compaction":
        return "⤓";
      case "branch":
        return "⑂";
      case "model":
        return "◈";
      case "task":
        return "☑";
      case "edit":
        return "✂";
      case "move":
        return "↪";
      default:
        return "·";
    }
  }

  renderUsage(model) {
    const summary = usageSummary(model.usage);
    if (!summary) return null;
    return h(
      "div",
      { class: "usage-line" },
      h("span", { class: "chip", text: model.role ? `usage · ${model.role}` : "usage" }),
      h("span", { class: "usage-text", text: summary }),
    );
  }

  harnessLabelFor(id) {
    if (this.harnessLabel) {
      try {
        return String(this.harnessLabel(id) || id || "");
      } catch {
        // Fall through to the plain id.
      }
    }
    const key = String(id || "");
    return key ? key.charAt(0).toUpperCase() + key.slice(1) : "";
  }

  renderHarnessChange(model = {}) {
    const previous = String(model.previous || "");
    const harness = String(model.harness || "");
    const pending = Boolean(model.pending);
    return h(
      "div",
      {
        class: `harness-separator${pending ? " pending" : ""}`,
        dataset: { from: previous, to: harness },
        title: pending ? "Applies from the next turn" : "",
      },
      h("span", {
        class: "harness-separator-label",
        text: formatHarnessChange(previous, harness, (id) => this.harnessLabelFor(id)),
      }),
      pending
        ? h("span", { class: "harness-separator-pending", text: "next turn" })
        : null,
    );
  }

  appendHarnessChange(params = {}) {
    const previous = String(params.previous || "");
    const harness = String(params.harness || "");
    if (!harness) return null;
    const last = this.timeline.lastElementChild;
    if (
      last?.classList?.contains("harness-separator") &&
      last.dataset.from === previous &&
      last.dataset.to === harness
    ) {
      return last;
    }
    const node = this.renderHarnessChange({
      previous,
      harness,
      pending: Boolean(params.pending),
    });
    this.timeline.append(node);
    this.follow();
    return node;
  }

  // --- Streaming -----------------------------------------------------------

  showPending(label = "Waiting for response") {
    this.clearPending();
    const article = h(
      "article",
      { class: "message role-assistant pending-response", "aria-live": "polite" },
      h(
        "div",
        { class: "message-head" },
        h("span", { class: "role", text: "Supervisor" }),
        h("span", { class: "chip streaming-chip", text: "waiting…" }),
      ),
      h(
        "div",
        { class: "pending-body" },
        h("span", { class: "typing-dots", "aria-hidden": "true" },
          h("span"),
          h("span"),
          h("span"),
        ),
        h("span", { class: "pending-label", text: label }),
      ),
    );
    this.pendingNode = article;
    this.timeline.append(article);
    this.follow();
  }

  clearPending() {
    if (this.pendingNode) {
      this.pendingNode.remove();
      this.pendingNode = null;
    }
  }

  beginStream(params = {}) {
    this.clearPending();
    if (this.stream) this.endStream();
    const article = h("article", {
      class: "message role-assistant streaming",
      dataset: { runId: params.runId || "", sessionId: params.sessionId || "" },
    });
    const body = h("div", { class: "md stream-body" });
    const extras = h("div", { class: "stream-extras" });
    article.append(
      h(
        "header",
        { class: "message-head" },
        h("span", { class: "role", text: "Supervisor" }),
        h("span", { class: "chip streaming-chip", text: "streaming…" }),
      ),
      body,
      extras,
    );
    this.timeline.append(article);
    this.stream = {
      runId: params.runId || "",
      sessionId: params.sessionId || "",
      article,
      body,
      extras,
      buffer: "",
      frame: 0,
    };
    this.follow();
    return this.stream;
  }

  appendDelta(params) {
    const text = String(params.text ?? "");
    if (!text) return;
    if (!this.stream || (params.runId && this.stream.runId !== params.runId)) {
      this.beginStream(params);
    }
    this.stream.buffer += text;
    this.schedulePaint();
  }

  schedulePaint() {
    const stream = this.stream;
    if (!stream || stream.frame) return;
    stream.frame = window.requestAnimationFrame(() => {
      stream.frame = 0;
      if (this.stream !== stream) return;
      // Only the tail message is repainted; the rest of the timeline is
      // untouched while tokens stream in.
      stream.body.innerHTML =
        renderMarkdown(stream.buffer) +
        '<span class="stream-caret" aria-hidden="true"></span>';
      this.follow();
    });
  }

  endStream(params = {}) {
    const stream = this.stream;
    if (!stream) return;
    if (typeof params.text === "string" && params.text.length >= stream.buffer.length) {
      stream.buffer = params.text;
    }
    if (stream.frame) window.cancelAnimationFrame(stream.frame);
    stream.frame = 0;
    stream.body.replaceChildren(
      fold({
        className: "message-fold assistant-reply-fold",
        title: "Reply",
        hint: markdownToText(stream.buffer, 90),
        body: h("div", { class: "md", html: renderMarkdown(stream.buffer) }),
        open: true,
      }),
    );
    const urlFold = renderUrlFold(stream.buffer);
    if (urlFold) stream.extras.append(urlFold);
    stream.article.classList.remove("streaming");
    const chip = stream.article.querySelector(".streaming-chip");
    if (chip) {
      const status = String(params.status || "completed");
      chip.textContent = status;
      chip.className = `chip status-${status}`;
    }
    if (params.error) {
      stream.extras.append(
        h("div", { class: "inline-error", text: String(params.error) }),
      );
    }
    this.stream = null;
    this.follow();
  }

  ensureStreamToolGroup() {
    if (!this.stream) return null;
    if (!this.stream.toolGroup) {
      const groupBody = h("div", { class: "tool-group-body" });
      const details = fold({
        className: "tool-group",
        title: "Tools (0)",
        hint: "",
        body: groupBody,
        open: false,
      });
      this.stream.extras.append(details);
      this.stream.toolGroup = {
        details,
        titleEl: details.querySelector(".fold-title"),
        hintEl: details.querySelector(".fold-hint"),
        body: groupBody,
        count: 0,
        names: [],
      };
    }
    return this.stream.toolGroup;
  }

  appendToolCall(params) {
    if (!this.stream) this.beginStream(params);
    const group = this.ensureStreamToolGroup();
    const toolName = params.tool || "tool";
    group.count += 1;
    if (!group.names.includes(toolName)) group.names.push(toolName);
    if (group.titleEl) group.titleEl.textContent = `Tools (${group.count})`;
    if (group.hintEl) group.hintEl.textContent = group.names.join(", ");
    const details = fold({
      className: "tool",
      title: `Tool: ${toolName}`,
      hint: summarizeToolInput(params.arguments),
      body: jsonBlock(params.arguments),
    });
    group.body.append(details);
    this.follow();
  }

  appendToolResult(params) {
    if (!this.stream) this.beginStream(params);
    const group = this.ensureStreamToolGroup();
    const toolName = params.tool || "tool";
    group.count += 1;
    if (!group.names.includes(toolName)) group.names.push(toolName);
    if (group.titleEl) group.titleEl.textContent = `Tools (${group.count})`;
    if (group.hintEl) group.hintEl.textContent = group.names.join(", ");
    const text = String(params.text ?? params.detail ?? "");
    const details = fold({
      className: "tool-result",
      title: `Result: ${toolName}`,
      hint: markdownToText(text, 90),
      body: h("pre", { class: "json" }, h("code", { text })),
    });
    group.body.append(details);
    this.follow();
  }

  appendNoticeEvent(params) {
    const text = params.text || params.detail || "";
    const title = params.name ? `Notice: ${params.name}` : "Notice";
    this.timeline.append(
      h(
        "article",
        { class: "notice tone-info" },
        h("span", { class: "notice-icon", text: "·" }),
        h(
          "div",
          { class: "notice-main" },
          h("div", { class: "notice-head" }, h("span", { class: "notice-title", text: title })),
          text
            ? fold({
                className: "notice-text",
                title: "Details",
                hint: markdownToText(text, 90),
                body: h("div", { class: "md", html: renderMarkdown(text) }),
                open: false,
              })
            : null,
        ),
      ),
    );
    this.follow();
  }

  appendCompactionEvent(params) {
    this.timeline.append(
      this.renderNotice({
        kind: "notice",
        tone: "compaction",
        title: "Context compacted",
        text: String(params.summary || params.text || ""),
        meta:
          params.tokensBefore != null
            ? `${formatTokens(params.tokensBefore)} → ${formatTokens(params.tokensAfter)} tokens`
            : "",
      }),
    );
    this.follow();
  }

  showError(message, detail = null) {
    this.clearPending();
    this.timeline.append(
      h(
        "article",
        { class: "notice tone-error" },
        h("span", { class: "notice-icon", text: "!" }),
        h(
          "div",
          { class: "notice-main" },
          h("div", { class: "notice-head" }, h("span", { class: "notice-title", text: "Error" })),
          h("div", { class: "notice-text", text: String(message || "Unknown error") }),
          detail
            ? fold({
                className: "raw",
                title: "Details",
                body: jsonBlock(detail),
              })
            : null,
        ),
      ),
    );
    this.follow();
  }

  // --- Escalation / approval cards ----------------------------------------

  addEscalation(escalation) {
    const id = String(escalation.id || "");
    if (!id || this.escalationIds.has(id)) return;
    this.escalationIds.add(id);
    if (escalation.answered) return;

    const options = Array.isArray(escalation.expect)
      ? escalation.expect.map(String)
      : [];
    let selected = options[0] || "";
    let freeAnswer = "";

    const optionRow =
      options.length > 0
        ? h(
            "div",
            { class: "option-row" },
            options.map((option) => {
              const button = h("button", {
                type: "button",
                class: `option${option === selected ? " active" : ""}`,
                text: option,
              });
              button.addEventListener("click", () => {
                selected = option;
                for (const sibling of optionRow.querySelectorAll(".option")) {
                  sibling.classList.toggle("active", sibling === button);
                }
                sync();
              });
              return button;
            }),
          )
        : null;
    const answerInput =
      options.length === 0
        ? h("input", {
            type: "text",
            class: "text-input",
            placeholder: "Answer",
            oninput: (event) => {
              freeAnswer = event.target.value;
              sync();
            },
          })
        : null;
    const rationale = h("input", {
      type: "text",
      class: "text-input",
      placeholder: "Rationale (required)",
    });
    const answerButton = h("button", {
      type: "button",
      class: "primary small",
      text: "Answer",
    });
    const sync = () => {
      const answer = options.length > 0 ? selected : freeAnswer.trim();
      answerButton.disabled = !answer || !rationale.value.trim();
    };
    rationale.addEventListener("input", sync);
    sync();

    const context = escalation.context
      ? fold({ className: "raw", title: "Context", body: jsonBlock(escalation.context) })
      : null;
    const card = h(
      "article",
      { class: "card escalation", dataset: { escalationId: id } },
      h(
        "header",
        { class: "card-head" },
        h("span", { class: "card-title", text: `! ESCALATION ${id}` }),
        escalation.taskId ? h("span", { class: "chip", text: escalation.taskId }) : null,
        escalation.createdAt ? h("time", { class: "time", text: formatClock(escalation.createdAt) }) : null,
      ),
      h("div", { class: "card-question", text: escalation.question || "" }),
      escalation.guidance
        ? h("div", { class: "card-guidance", text: escalation.guidance })
        : null,
      optionRow,
      answerInput,
      h("div", { class: "card-answer-row" }, rationale, answerButton),
      context,
      h("div", { class: "card-error", hidden: true }),
    );
    answerButton.addEventListener("click", async () => {
      const answer = options.length > 0 ? selected : freeAnswer.trim();
      answerButton.disabled = true;
      try {
        if (this.onEscalateAnswer) {
          await this.onEscalateAnswer({
            escalationId: id,
            answer,
            rationale: rationale.value.trim(),
          });
        }
        card.classList.add("resolved");
        card.querySelector(".card-answer-row").replaceChildren(
          h("span", { class: "resolved-note", text: "Answered" }),
        );
      } catch (error) {
        const errorBox = card.querySelector(".card-error");
        errorBox.hidden = false;
        errorBox.textContent = error?.message || String(error);
        answerButton.disabled = false;
      }
    });
    this.timeline.append(card);
    this.follow();
  }

  addApproval(request) {
    const id = String(request.id || "");
    if (!id || this.approvalIds.has(id)) return;
    this.approvalIds.add(id);
    const decide = async (decision, buttons) => {
      buttons.forEach((button) => {
        button.disabled = true;
      });
      try {
        if (this.onApprovalDecide) {
          await this.onApprovalDecide({ approvalId: id, decision });
        }
        card.classList.add("resolved");
        card.querySelector(".card-actions").replaceChildren(
          h("span", { class: "resolved-note", text: decision === "approved" ? "Approved" : "Denied" }),
        );
      } catch (error) {
        const errorBox = card.querySelector(".card-error");
        errorBox.hidden = false;
        errorBox.textContent = error?.message || String(error);
        buttons.forEach((button) => {
          button.disabled = false;
        });
      }
    };
    const approve = h("button", { type: "button", class: "primary small", text: "Approve" });
    const deny = h("button", { type: "button", class: "ghost small", text: "Deny" });
    approve.addEventListener("click", () => decide("approved", [approve, deny]));
    deny.addEventListener("click", () => decide("denied", [approve, deny]));
    const card = h(
      "article",
      { class: "card approval", dataset: { approvalId: id } },
      h(
        "header",
        { class: "card-head" },
        h("span", { class: "card-title", text: "APPROVAL REQUIRED" }),
        request.tool ? h("span", { class: "chip", text: request.tool }) : null,
      ),
      request.reason ? h("div", { class: "card-question", text: request.reason }) : null,
      request.arguments
        ? fold({
            className: "raw",
            title: "Arguments",
            body: jsonBlock(request.arguments),
          })
        : null,
      h("div", { class: "card-actions" }, approve, deny),
      h("div", { class: "card-error", hidden: true }),
    );
    this.timeline.append(card);
    this.follow();
  }

  addTopicShiftProposal(proposal) {
    const id = String(proposal?.proposalId || "");
    if (!id || this.topicProposalIds.has(id)) return;
    this.topicProposalIds.add(id);
    const title = String(proposal?.title || "New topic");
    const harness = String(proposal?.harness || "");
    const confidence =
      typeof proposal?.confidence === "number"
        ? `${Math.round(proposal.confidence * 100)}%`
        : "";
    const decide = async (accept, buttons) => {
      buttons.forEach((button) => {
        button.disabled = true;
      });
      try {
        if (this.onTopicShiftResolve) {
          await this.onTopicShiftResolve({ proposalId: id, accept, proposal });
        }
        card.classList.add("resolved");
        card.querySelector(".card-actions").replaceChildren(
          h("span", {
            class: "resolved-note",
            text: accept ? `Started new session: ${title}` : "Continuing in this session",
          }),
        );
      } catch (error) {
        const errorBox = card.querySelector(".card-error");
        errorBox.hidden = false;
        errorBox.textContent = error?.message || String(error);
        buttons.forEach((button) => {
          button.disabled = false;
        });
      }
    };
    const continueHere = h("button", {
      type: "button",
      class: "primary small",
      text: "Continue here",
    });
    const newSession = h("button", {
      type: "button",
      class: "ghost small",
      text: "New session",
    });
    continueHere.addEventListener("click", () => decide(false, [continueHere, newSession]));
    newSession.addEventListener("click", () => decide(true, [continueHere, newSession]));
    const promptText = String(proposal?.prompt || "");
    const { contexts, mainText } = splitContextSections(promptText);
    const promptPreview = [];
    const contextFold = renderContextFolds(contexts);
    if (contextFold) promptPreview.push(contextFold);
    if (mainText) {
      promptPreview.push(
        fold({
          className: "message-fold user-prompt-fold",
          title: "Prompt",
          hint: markdownToText(mainText, 90),
          body: h("div", { class: "md", html: renderMarkdown(mainText) }),
          open: false,
        }),
      );
      const urlFold = renderUrlFold(mainText);
      if (urlFold) promptPreview.push(urlFold);
    }
    const card = h(
      "article",
      { class: "card approval topic-shift", dataset: { proposalId: id } },
      h(
        "header",
        { class: "card-head" },
        h("span", { class: "card-title", text: "TOPIC SHIFT SUGGESTED" }),
        harness ? h("span", { class: "chip", text: harness }) : null,
        confidence ? h("span", { class: "chip", text: confidence }) : null,
      ),
      h("div", { class: "card-question", text: `New session: ${title}` }),
      h("div", {
        class: "card-guidance",
        text: "This prompt looks like a new topic, so it has not been sent yet. Choose whether to continue in this session or start a new child session.",
      }),
      ...promptPreview,
      h("div", { class: "card-actions" }, continueHere, newSession),
      h("div", { class: "card-error", hidden: true }),
    );
    this.timeline.append(card);
    this.follow();
  }

  follow() {
    if (isNearBottom(this.timeline, 160)) scrollToBottom(this.timeline);
  }
}
