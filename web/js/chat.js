// Chat timeline: Markdown rendering, folded tool output, Escalation and
// approval cards, and tail-only DOM updates while an agent response streams.

import {
  h,
  copyText,
  isNearBottom,
  scrollToBottom,
  showToast,
} from "./dom.js";
import { escapeHtml, renderMarkdown, markdownToText } from "./markdown.js";
import {
  entryToModel,
  splitAssistantReasoning,
  streamDisplayText,
  summarizeToolInput,
  usageSummary,
} from "./chat-model.js";
import { formatClock, formatTokens, sliceCodePoints } from "./format.js";
import { formatHarnessChange } from "./harness.js";
import { t } from "./i18n.js";
import {
  branchPointInfo,
  resolveBranchPointTarget,
} from "./branch-ui.js";

function actorLabel(role) {
  return role === "user"
    ? t("chat.actor.user", "USER")
    : t("chat.actor.supervisor", "SUPERVISOR");
}

function jsonBlock(value) {
  let text;
  try {
    text = typeof value === "string" ? value : JSON.stringify(value, null, 2);
  } catch {
    text = String(value);
  }
  return h("pre", { class: "json" }, h("code", { text: text ?? "" }));
}

function fold({ className = "", title, hint = "", body, open = false, icon = "▸", tooltip = "" }) {
  return h(
    "details",
    { class: `fold ${className}`.trim(), open },
    h(
      "summary",
      tooltip ? { title: tooltip } : {},
      h("span", { class: "fold-icon", text: icon, "aria-hidden": "true" }),
      h("span", { class: "fold-title", text: title }),
      hint ? h("span", { class: "fold-hint", text: hint }) : null,
    ),
    h("div", { class: "fold-body" }, body),
  );
}

function looksLikeDiff(text) {
  const value = String(text || "");
  if (/^diff --git /m.test(value)) return true;
  return (
    /^@@ -\d+(?:,\d+)? \+\d+(?:,\d+)? @@/m.test(value) &&
    /^(---|\+\+\+) /m.test(value)
  );
}

function diffBlock(text) {
  return h("pre", { class: "json diff" }, h("code", { text: String(text || "") }));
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
        text: t("chat.copy", "Copy"),
      }),
    ),
  );
  return fold({
    className: "url-fold",
    title: "🔗",
    tooltip: urls.length === 1
      ? t("chat.urls.one", "URL")
      : t("chat.urls.many", "URLs ({count})").replace("{count}", String(urls.length)),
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
      title: "📎",
      tooltip: ctx.title,
      hint: markdownToText(ctx.body, 80),
      body: h("div", { class: "md", html: renderMarkdown(ctx.body) }),
      open: false,
    });
  if (contexts.length === 1) {
    return buildFold(contexts[0]);
  }
  return fold({
    className: "context-fold context-group",
    title: "📎",
    tooltip: t("chat.context.count", "Context ({count})").replace("{count}", String(contexts.length)),
    hint: contexts.map((ctx) => ctx.title).join(", "),
    body: h("div", { class: "tool-group-body" }, ...contexts.map(buildFold)),
    open: false,
  });
}

export class ChatView {
  constructor({
    timeline,
    onLoadOlder = null,
    onBranch = null,
    onFork = null,
    onLabel = null,
    onPrune = null,
    onEscalateAnswer = null,
    onApprovalDecide = null,
    onApprovalAllowFolder = null,
    onTopicShiftResolve = null,
    onCommandRun = null,
    onCommandDecide = null,
    harnessLabel = null,
    providerLabel = null,
    modelLabel = null,
    hideRepeatedHeaders = false,
    onTranslateMessage = null,
    onParaphraseMessage = null,
    onOpenSession = null,
    sessionLabel = null,
  } = {}) {
    this.timeline = timeline;
    this.onBranch = onBranch;
    this.onFork = onFork;
    this.onLabel = onLabel;
    this.onPrune = onPrune;
    this.onEscalateAnswer = onEscalateAnswer;
    this.onApprovalDecide = onApprovalDecide;
    this.onApprovalAllowFolder = onApprovalAllowFolder;
    this.onTopicShiftResolve = onTopicShiftResolve;
    this.onCommandRun = onCommandRun;
    this.onCommandDecide = onCommandDecide;
    this.harnessLabel = harnessLabel;
    this.providerLabel = providerLabel;
    this.modelLabel = modelLabel;
    this.hideRepeatedHeaders = Boolean(hideRepeatedHeaders);
    this.onTranslateMessage = onTranslateMessage;
    this.onParaphraseMessage = onParaphraseMessage;
    this.onOpenSession = onOpenSession;
    this.sessionLabel = sessionLabel;
    this.translatableTextByArticle = new WeakMap();
    this.sessionId = "";
    this.header = null;
    this.activeLeaf = "";
    this.leaves = [];
    this.branchPoints = {};
    this.branchInfo = { activeLeaf: "", leaves: [], branchPoints: {} };
    this.hasMultipleBranches = false;
    this.stream = null;
    this.progress = null;
    this.pendingToolNodes = [];
    this.virtualParent = null;
    this.virtualParentBody = null;
    this.virtualParentLabels = [];
    this.virtualParentToolDetails = [];
    this.virtualParentCount = 0;
    this.virtualParentAllTools = true;
    this.activeToolDetail = "";
    this.activityCounts = { commands: 0, thoughts: 0, reads: 0, edits: 0, writes: 0, tools: 0 };
    this.lastChatNode = null;
    this.escalationIds = new Set();
    this.approvalIds = new Set();
    this.topicProposalIds = new Set();
    this.commandIds = new Set();
    // Paging: the timeline shows a tail window of the session. Scrolling to the
    // top asks the app for an older page via onLoadOlder(), which returns a
    // promise of { entries, hasOlder } (entries are older than the window).
    this.onLoadOlder = onLoadOlder;
    this.hasOlder = false;
    this.loadingOlder = false;
    this.lastLoad = null;
    this.timeline.addEventListener("click", (event) => this.handleClick(event));
    this.timeline.addEventListener("scroll", () => this.maybeLoadOlder(), { passive: true });
  }

  maybeLoadOlder() {
    if (!this.hasOlder || this.loadingOlder || !this.onLoadOlder) return;
    if (this.timeline.scrollTop > 120) return;
    // A rebuild would drop the live streaming bubble or pending placeholder,
    // so older pages wait until the run has finished.
    if (this.stream || this.pendingNode) return;
    const requestedFor = this.lastLoad;
    this.loadingOlder = true;
    Promise.resolve()
      .then(() => this.onLoadOlder())
      .then((page) => {
        // The window was reloaded while this page was in flight; the page's
        // cursor belongs to the old window, so drop it.
        if (this.lastLoad !== requestedFor) return;
        if (page && Array.isArray(page.entries) && page.entries.length > 0) {
          this.prependEntries(page.entries, { hasOlder: Boolean(page.hasOlder) });
        } else if (page) {
          this.setHasOlder(Boolean(page.hasOlder));
        }
      })
      .catch(() => {})
      .finally(() => {
        this.loadingOlder = false;
      });
  }

  setHasOlder(hasOlder) {
    this.hasOlder = hasOlder;
    if (this.lastLoad) this.lastLoad.hasOlder = hasOlder;
    this.timeline.querySelectorAll(".older-entries-hint").forEach((node) => node.remove());
    if (hasOlder) {
      this.timeline.prepend(
        h("div", {
          class: "older-entries-hint",
          text: t("chat.olderHint", "Scroll up to load earlier messages"),
        }),
      );
    }
  }

  // Re-renders the timeline with older entries in front of the current window,
  // keeping the visible content anchored (no jump to the bottom).
  prependEntries(olderEntries, { hasOlder = false } = {}) {
    if (!this.lastLoad) return;
    // The window is rebuilt, so the browser's own scroll anchoring cannot
    // follow the old nodes. Remember the message at the top of the view and
    // its offset, then put that message back where it was.
    const anchor = this.topVisibleEntry();
    const load = this.lastLoad;
    this.loadSession({
      ...load,
      entries: [...olderEntries, ...load.entries],
      hasOlder,
      scrollToEnd: false,
    });
    if (anchor) this.restoreEntryOffset(anchor.entryId, anchor.offset);
  }

  // First message whose bottom edge is inside the visible part of the timeline,
  // with its offset from the top of the timeline.
  topVisibleEntry() {
    const box = this.timeline.getBoundingClientRect();
    // Entries can sit inside grouping wrappers, so walk every tagged node in
    // document order rather than only the direct children.
    for (const node of this.timeline.querySelectorAll("[data-entry-id]")) {
      const rect = node.getBoundingClientRect();
      if (rect.bottom > box.top) {
        return { entryId: node.dataset.entryId, offset: rect.top - box.top };
      }
    }
    return null;
  }

  // Puts the anchor message back at its old offset. Markdown, images and
  // highlighting can change heights a frame or two after the rebuild, so the
  // check runs for a few frames; each run only corrects the remaining drift.
  restoreEntryOffset(entryId, offset, frames = 4) {
    const escaped = window.CSS?.escape ? CSS.escape(entryId) : entryId.replace(/"/g, '\\"');
    const step = () => {
      const node = this.timeline.querySelector(`[data-entry-id="${escaped}"]`);
      if (node) {
        const box = this.timeline.getBoundingClientRect();
        const drift = node.getBoundingClientRect().top - box.top - offset;
        if (Math.abs(drift) >= 0.5) this.timeline.scrollTop += drift;
      }
      if (--frames > 0) window.requestAnimationFrame(step);
    };
    step();
  }

  handleClick(event) {
    const copyButton = event.target.closest("button[data-copy]");
    if (copyButton) {
      const holder = copyButton.closest(".code-block") || copyButton.closest(".fold");
      const code = holder ? holder.querySelector("pre code") : null;
      if (code) {
        copyText(code.textContent).then((ok) => {
          copyButton.textContent = ok
            ? t("chat.copied", "Copied")
            : t("chat.copyFailed", "Copy failed");
          window.setTimeout(() => {
            copyButton.textContent = t("chat.copy", "Copy");
          }, 1400);
        });
      }
      return;
    }
    const copyRawButton = event.target.closest("button[data-copy-text]");
    if (copyRawButton) {
      const text = copyRawButton.dataset.copyText || "";
      copyText(text).then((ok) => {
        copyRawButton.textContent = ok
          ? t("chat.copied", "Copied")
          : t("chat.copyFailed", "Copy failed");
        window.setTimeout(() => {
          copyRawButton.textContent = t("chat.copy", "Copy");
        }, 1400);
      });
      return;
    }
    const branchPointButton = event.target.closest("button[data-branch-point]");
    if (branchPointButton && this.onBranch) {
      const pointId = branchPointButton.dataset.branchPoint || "";
      const direction =
        branchPointButton.dataset.branchDirection === "prev" ? -1 : 1;
      const target = resolveBranchPointTarget(
        this.branchInfo,
        pointId,
        direction,
      );
      if (target) this.onBranch(target);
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
    const translateButton = event.target.closest("button[data-translate]");
    if (translateButton) {
      this.transformMessageArticle(translateButton, "translate");
      return;
    }
    const paraphraseButton = event.target.closest("button[data-paraphrase]");
    if (paraphraseButton) {
      this.transformMessageArticle(paraphraseButton, "paraphrase");
      return;
    }
    const copyMessage = event.target.closest("button[data-copy-message]");
    if (copyMessage) {
      const article = copyMessage.closest(".message");
      const text = article
        ? this.translatableTextByArticle.get(article) || article.innerText
        : "";
      copyText(text).then((ok) => {
        if (ok) showToast(t("chat.messageCopied", "Message copied"));
      });
    }
  }

  async transformMessageArticle(button, kind = "translate") {
    const paraphrase = kind === "paraphrase";
    const handler = paraphrase
      ? this.onParaphraseMessage
      : this.onTranslateMessage;
    if (!button || button.disabled || !handler) return;
    const article = button.closest("article.message");
    if (!article) return;
    const text = String(this.translatableTextByArticle.get(article) || "").trim();
    if (!text) return;
    const labels = paraphrase
      ? {
          busy: t("chat.paraphrasing", "Paraphrasing…"),
          empty: t(
            "chat.paraphrase.empty",
            "The LLM returned an empty paraphrase",
          ),
          done: t(
            "chat.paraphrase.done",
            "Paraphrase appended to the message box",
          ),
          blockClass: "message-paraphrase",
          blockLabel: t("chat.paraphrase.label", "Paraphrase"),
        }
      : {
          busy: t("chat.translating", "Translating…"),
          empty: t(
            "chat.translation.empty",
            "The LLM returned an empty translation",
          ),
          done: t(
            "chat.translation.done",
            "Translation appended to the message box",
          ),
          blockClass: "message-translation",
          blockLabel: "",
        };
    button.disabled = true;
    const originalLabel = button.textContent;
    button.textContent = labels.busy;
    try {
      const result = String((await handler({ text, article })) || "").trim();
      if (!result) {
        throw new Error(labels.empty);
      }
      // History messages keep a .message-body wrapper; live streamed replies
      // append the markdown stream body directly to the article.
      const body = article.querySelector(":scope > .message-body") || article;
      let block = body.querySelector(`:scope > .${labels.blockClass}`);
      if (!block) {
        block = h("div", { class: `message-translation ${labels.blockClass}` });
        body.append(block);
      }
      block.replaceChildren(
        ...(labels.blockLabel
          ? [
              h("div", {
                class: "message-transform-label",
                text: labels.blockLabel,
              }),
            ]
          : []),
        h("div", {
          class: "md reply-body",
          html: renderMarkdown(result),
        }),
      );
      block.scrollIntoView?.({ block: "nearest" });
      showToast(labels.done);
    } catch (error) {
      showToast(error?.message || String(error), { kind: "error" });
    } finally {
      button.disabled = false;
      button.textContent = originalLabel;
    }
  }

  setTitle(text, meta = "") {
    const title = document.getElementById("chat-title");
    const metaElement = document.getElementById("chat-meta");
    if (title) title.textContent = text || t("chat.noSession", "No session selected");
    if (metaElement) metaElement.textContent = meta || "";
  }

  clear() {
    this.clearPending();
    this.stream = null;
    this.progress = null;
    this.resetVirtualParent();
    this.pendingToolNodes = [];
    this.lastChatNode = null;
    // Paging state belongs to the session that was shown; an older-page load
    // still in flight must not prepend into whatever is shown next.
    this.sessionId = "";
    this.hasOlder = false;
    this.lastLoad = null;
    this.activeToolDetail = "";
    this.timeline.replaceChildren();
    this.escalationIds.clear();
    this.approvalIds.clear();
    this.topicProposalIds.clear();
    this.commandIds.clear();
  }

  setHideRepeatedHeaders(enabled) {
    this.hideRepeatedHeaders = Boolean(enabled);
    this.applyRepeatedHeaderVisibility();
  }

  detachBackgroundRun() {
    if (this.stream) {
      if (this.stream.frame) window.cancelAnimationFrame(this.stream.frame);
      this.stream.article?.remove();
      this.stream = null;
    }
    this.clearPending();
  }

  // Hides repeated SUPERVISOR / [Chat] / provider+model header fields until
  // the tuple changes. User messages and harness separators reset the run.
  applyRepeatedHeaderVisibility() {
    let previousKey = "";
    const nodes = this.timeline.querySelectorAll(
      ".message-head, .harness-separator",
    );
    for (const node of nodes) {
      if (node.classList.contains("harness-separator")) {
        previousKey = "";
        continue;
      }
      const article = node.closest("article.message");
      if (!article) continue;
      if (article.classList.contains("role-assistant")) {
        if (article.classList.contains("pending-response")) continue;
        const key = node.dataset.repeatKey || "";
        if (!key) continue;
        const duplicate = this.hideRepeatedHeaders && previousKey === key;
        node.classList.toggle("repeat-hidden", duplicate);
        previousKey = key;
      } else {
        previousKey = "";
      }
    }
  }

  setAssistantHeaderRepeatKey(header, { role, kind, model }) {
    if (!header) return;
    header.dataset.repeatKey = `${role || ""}\u0001${kind || ""}\u0001${model || ""}`;
  }

  loadSession({
    sessionId,
    header,
    entries = [],
    escalations = [],
    approvals = [],
    activeLeaf = "",
    leaves = [],
    branchPoints = {},
    branchInfo = null,
    hasOlder = false,
    scrollToEnd = true,
  }) {
    this.lastLoad = {
      sessionId,
      header,
      entries,
      escalations,
      approvals,
      activeLeaf,
      leaves,
      branchPoints,
      branchInfo,
    };
    this.clear();
    this.setHasOlder(Boolean(hasOlder));
    this.sessionId = sessionId || "";
    this.header = header || null;
    const info =
      branchInfo && typeof branchInfo === "object"
        ? branchInfo
        : { activeLeaf, leaves, branchPoints };
    this.branchInfo = {
      activeLeaf: String(info.activeLeaf || activeLeaf || ""),
      leaves: Array.isArray(info.leaves)
        ? info.leaves
        : Array.isArray(leaves)
          ? leaves
          : [],
      branchPoints:
        info.branchPoints && typeof info.branchPoints === "object"
          ? info.branchPoints
          : branchPoints && typeof branchPoints === "object"
            ? branchPoints
            : {},
    };
    this.activeLeaf = this.branchInfo.activeLeaf;
    this.leaves = this.branchInfo.leaves;
    this.branchPoints = this.branchInfo.branchPoints;
    this.hasMultipleBranches =
      this.leaves.length > 1 ||
      Object.keys(this.branchPoints).length > 0 ||
      Boolean(
        this.activeLeaf &&
          this.leaves.length > 0 &&
          !this.leaves.some(
            (leaf) => String(leaf?.entryId || "") === this.activeLeaf,
          ),
      );
    const title = header?.title || header?.id || sessionId || "";
    this.setTitle(title, header?.createdAt ? formatClock(header.createdAt) : "");
    if (entries.length === 0) {
      this.showEmpty(
        t("chat.empty", "No transcript yet"),
        t("chat.empty.hint", "Send a message below to start the session."),
      );
    }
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
        trimmed.startsWith("[TOOL RESULT ") ||
        /^\[tool calls?:/i.test(trimmed)
      );
    };
    const isNonConversationEntry = (model) => {
      if (!model) return false;
      if (
        model.kind === "background_result" ||
        model.kind === "session_relay"
      ) {
        return false;
      }
      if (isToolEntry(model)) return true;
      if (model.kind === "message") {
        return model.category === "activity";
      }
      return model.kind !== "harness" && model.kind !== "command_suggestion";
    };
    this.resetVirtualParent();
    this.lastChatNode = null;
    for (const entry of entries) {
      const model = entryToModel(entry);
      if (!model) continue;
      if (model.kind === "command_decision") {
        this.resolveCommandCard(model.suggestionId, model.decision);
        continue;
      }
      if (isNonConversationEntry(model)) {
        const node = this.buildModelNode(model);
        if (!node) continue;
        let label = model.title || model.roleLabel || model.type || "";
        if (isToolEntry(model)) {
          const named = (model.blocks || []).find((b) => b && b.name);
          label = named ? named.name : "tool";
        }
        this.appendToVirtualParent(node, label, 1, isToolEntry(model));
      } else {
        this.appendModel(model);
      }
    }
    this.decorateEntries(entries);
    for (const escalation of escalations) this.addEscalation(escalation);
    for (const approval of approvals) {
      if (!approval.sessionId || approval.sessionId === this.sessionId) {
        this.addApproval(approval);
      }
    }
    this.applyRepeatedHeaderVisibility();
    if (scrollToEnd) {
      scrollToBottom(this.timeline);
    }
    // Content may not fill the viewport, so a top-anchored check is needed.
    if (this.hasOlder && this.timeline.scrollHeight <= this.timeline.clientHeight) {
      setTimeout(() => this.maybeLoadOlder(), 0);
    }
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
            title: t("chat.pruned.title", "Excluded from the model context (context_edit)"),
            text: t("chat.pruned", "✂ pruned"),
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

  clearEmpty() {
    this.timeline.querySelectorAll(".chat-empty").forEach((node) => node.remove());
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
            h("span", { class: "notice-title", text: t("chat.truncated", "Earlier entries hidden") }),
            path ? h("span", { class: "notice-meta", text: path }) : null,
          ),
          h("div", {
            class: "notice-text",
            text: t(
              "chat.truncated.detail",
              "Showing the latest {shown} of {matched} entries. The full transcript is in the session log.",
            )
              .replace("{shown}", String(shown))
              .replace("{matched}", String(matched)),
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
      case "background_result":
        return this.renderBackgroundResultCard(model);
      case "session_relay":
        return this.renderChildReportCard(model);
      case "output":
        return this.renderOutput(model);
      case "notice":
        return this.renderNotice(model);
      case "usage":
        return this.renderUsage(model);
      case "harness":
        return this.renderHarnessChange(model);
      case "command_suggestion":
        return this.renderCommandSuggestion(model);
      default:
        return fold({
          className: "raw",
          title: "📄",
          tooltip: model.title || model.type || t("chat.entry", "Entry"),
          hint: model.ts ? formatClock(model.ts) : "",
          body: jsonBlock(model.value),
        });
    }
  }

  resetVirtualParent() {
    this.virtualParent = null;
    this.virtualParentBody = null;
    this.virtualParentLabels = [];
    this.virtualParentToolDetails = [];
    this.virtualParentCount = 0;
    this.virtualParentAllTools = true;
    this.activeToolDetail = "";
    this.activityCounts = { commands: 0, thoughts: 0, reads: 0, edits: 0, writes: 0, tools: 0 };
  }

  ensureVirtualParent() {
    if (this.virtualParent) return this.virtualParent;
    const body = h("div", { class: "tool-group-body virtual-parent-body" });
    const parent = fold({
      className: "tool-group virtual-parent",
      title: "🛠️",
      tooltip: "Activity",
      // fold() omits an empty hint span; keep a placeholder so
      // updateVirtualParentSummary() can populate the live counters.
      hint: "…",
      body,
      open: false,
    });
    this.virtualParent = parent;
    this.virtualParentBody = body;
    let anchor = this.lastChatNode;
    while (anchor && anchor.parentElement !== this.timeline) {
      anchor = anchor.parentElement;
    }
    if (anchor) {
      anchor.after(parent);
    } else {
      this.timeline.append(parent);
    }
    return parent;
  }

  // Maps a tool name onto the activity buckets shown in the timeline header.
  toolActivityKind(name) {
    const tool = String(name || "").trim().toLowerCase();
    if (!tool) return "";
    const base = tool.includes("__") ? tool.slice(tool.lastIndexOf("__") + 2) : tool;
    if (["bash", "exec", "shell", "command", "cmd", "powershell", "run"].includes(base)) {
      return "commands";
    }
    if (["read", "memory", "search", "grep", "glob", "ls", "list", "list_dir", "fetch"].includes(base)) {
      return "reads";
    }
    if (["edit", "patch", "apply_patch", "replace"].includes(base)) {
      return "edits";
    }
    if (["write", "create", "create_file", "delete", "remove", "mkdir"].includes(base)) {
      return "writes";
    }
    return "";
  }

  countNodeActivity(node) {
    if (!node) return;
    const counts = this.activityCounts;
    const toolNodes = [];
    if (node.classList?.contains("tool")) toolNodes.push(node);
    if (node.querySelectorAll) toolNodes.push(...node.querySelectorAll(".fold.tool"));
    const names = [];
    for (const el of toolNodes) {
      const title =
        el.querySelector(":scope > summary .fold-title")?.textContent ||
        el.querySelector(".fold-title")?.textContent ||
        "";
      const match = title.match(/🔧\s*(.+)$/);
      if (!match) continue;
      for (const name of match[1].split(",")) {
        const trimmed = name.trim();
        if (trimmed) names.push(trimmed);
      }
    }
    let detailIndex = 0;
    for (const el of toolNodes) {
      const title =
        el.querySelector(":scope > summary .fold-title")?.textContent ||
        el.querySelector(".fold-title")?.textContent ||
        "";
      const match = title.match(/🔧\s*(.+)$/);
      const hint =
        el.querySelector(":scope > summary .fold-hint")?.textContent ||
        el.querySelector(".fold-hint")?.textContent ||
        "";
      const toolName = match ? match[1].trim() : "";
      if (toolName && hint && detailIndex < 4) {
        this.virtualParentToolDetails.push(`${toolName}: ${hint}`);
      }
      if (toolName) detailIndex += 1;
    }
    counts.tools += names.length;
    for (const name of names) {
      const kind = this.toolActivityKind(name);
      if (kind) counts[kind] += 1;
    }
    let thoughts = node.classList?.contains("thinking") ? 1 : 0;
    if (node.querySelectorAll) {
      thoughts += node.querySelectorAll(".fold.thinking").length;
    }
    counts.thoughts += thoughts;
  }

  activitySummaryText() {
    const counts = this.activityCounts;
    const plural = (value, one, many) => `${value} ${value === 1 ? one : many}`;
    const parts = [];
    if (counts.commands) parts.push(plural(counts.commands, "command", "commands"));
    if (counts.thoughts) parts.push(plural(counts.thoughts, "thought", "thoughts"));
    if (counts.reads) parts.push(plural(counts.reads, "read", "reads"));
    if (counts.edits) parts.push(plural(counts.edits, "edit", "edits"));
    if (counts.writes) parts.push(plural(counts.writes, "write", "writes"));
    if (counts.tools) parts.push(plural(counts.tools, "tool", "tools"));
    return parts.join(" · ");
  }

  updateVirtualParentSummary() {
    const parent = this.virtualParent;
    if (!parent) return;
    const title = parent.querySelector(".fold-title");
    if (title) {
      title.textContent = this.virtualParentAllTools ? "🛠️" : "⚡";
    }
    const hint = parent.querySelector(".fold-hint");
    if (hint) {
      // Keep the activity counts visible right of the tool/activity icon. Tool
      // details and the currently running command stay available as tooltip.
      const summary = this.activitySummaryText();
      const details = [...new Set(this.virtualParentToolDetails)];
      const hintText =
        summary ||
        [...new Set(this.virtualParentLabels)].slice(0, 4).join(", ") ||
        `${this.virtualParentCount} event${this.virtualParentCount === 1 ? "" : "s"}`;
      const tooltipParts = [];
      if (this.activeToolDetail) {
        tooltipParts.push(`▶ ${this.activeToolDetail}`);
      }
      if (details.length > 0) {
        tooltipParts.push(details.slice(-4).join(" · "));
      }
      if (summary) tooltipParts.push(summary);
      hint.textContent = hintText;
      hint.title = tooltipParts.join(" · ") || hintText;
    }
  }

  appendToVirtualParent(node, label = "", count = 1, isTool = true) {
    if (!node) return null;
    const parent = this.ensureVirtualParent();
    this.virtualParentBody.append(node);
    this.virtualParentCount += Math.max(1, Number(count) || 1);
    if (!isTool) this.virtualParentAllTools = false;
    if (label) this.virtualParentLabels.push(label);
    this.countNodeActivity(node);
    this.updateVirtualParentSummary();
    return parent;
  }

  moveToolGroupsToVirtualParent(article) {
    if (!article) return;
    for (const group of article.querySelectorAll(
      ":scope > .message-body > .tool-group",
    )) {
      const count = group.querySelectorAll(".tool-group-body > .fold").length || 1;
      group.open = true;
      this.appendToVirtualParent(group, "tools", count, true);
    }
  }

  appendModel(model) {
    this.clearEmpty();
    const node = this.buildModelNode(model);
    if (!node) return null;
    if (
      model.kind === "harness" ||
      model.kind === "command_suggestion" ||
      model.kind === "background_result" ||
      model.kind === "session_relay"
    ) {
      this.resetVirtualParent();
      this.timeline.append(node);
      this.lastChatNode = node;
      this.applyRepeatedHeaderVisibility();
      this.follow();
      return node;
    }
    const hasTextBlocks =
      Array.isArray(model.blocks) &&
      model.blocks.some(
        (block) => block.type === "text" && String(block.text || "").trim(),
      );
    const isChat =
      model.kind === "message" &&
      (model.category === "chat" ||
        model.category === "prompt" ||
        ((model.role === "user" || model.role === "assistant") && hasTextBlocks));
    if (isChat) {
      this.resetVirtualParent();
      this.timeline.append(node);
      this.lastChatNode = node;
      if (model.role === "assistant") {
        this.maybeGroupAssistant(node);
      }
      this.applyRepeatedHeaderVisibility();
      this.moveToolGroupsToVirtualParent(node);
      this.follow(model.category === "prompt");
    } else {
      const isTool =
        model.kind === "message" &&
        Array.isArray(model.blocks) &&
        model.blocks.length > 0 &&
        model.blocks.every(
          (block) => block.type === "tool" || block.type === "tool_result",
        );
      this.appendToVirtualParent(
        node,
        model.roleLabel || model.title || model.type || "",
        1,
        isTool,
      );
      this.follow();
    }
    return node;
  }

  // Consecutive assistant replies are folded into one collapsible run so a
  // burst of supervisor/agent output does not flood the timeline.
  maybeGroupAssistant(node, reveal = false) {
    if (!node?.matches?.("article.message.role-assistant")) return null;
    if (
      node.classList.contains("streaming") ||
      node.classList.contains("pending-response")
    ) {
      return null;
    }
    const isAssistant = (el) =>
      el?.matches?.("article.message.role-assistant") &&
      !el.classList.contains("streaming") &&
      !el.classList.contains("pending-response");
    const isRun = (el) => el?.matches?.("details.assistant-run");
    const countOf = (run) =>
      run?.querySelectorAll?.(".assistant-run-body > article.message").length ||
      0;

    const prev = node.previousElementSibling;
    if (isRun(prev)) {
      const body = prev.querySelector(".assistant-run-body");
      if (!body) return prev;
      body.append(node);
      prev.open = true;
      const title = prev.querySelector(".fold-title");
      if (title) title.textContent = `[${t("chat.label", "Chat")}] (${countOf(prev)})`;
      return prev;
    }
    if (!isAssistant(prev)) return null;

    const body = h("div", { class: "assistant-run-body" });
    const run = fold({
      className: "assistant-run",
      title: `[${t("chat.label", "Chat")}] (2)`,
      tooltip: t("chat.responses", "Responses"),
      hint: "",
      body,
      open: reveal,
    });
    this.timeline.insertBefore(run, prev);
    body.append(prev, node);
    return run;
  }

  renderToolMarkerText(text, role = "") {
    const value = String(text || "");
    const actor = actorLabel(role);
    const calls = value.match(/^\[tool calls?:\s*([^\]]*)\]\s*([\s\S]*)$/i);
    if (calls) {
      const names = calls[1]
        .split(",")
        .map((name) => name.trim())
        .filter(Boolean);
      const payload = calls[2].trim();
      let payloadSummary = payload;
      if (payload) {
        try {
          const parsed = JSON.parse(payload);
          payloadSummary =
            names.length === 1
              ? summarizeToolInput(parsed, names[0]) || payload
              : summarizeToolInput(parsed);
        } catch {
          payloadSummary = markdownToText(payload, 120);
        }
      }
      return fold({
        className: "tool",
        title: `[${actor}] 🔧 ${names.join(", ") || t("chat.tool", "tool")}`,
        tooltip: t("chat.tool.calls", "Tool calls ({actor})").replace("{actor}", actor),
        hint: payload ? payloadSummary : names.join(", "),
        body: payload
          ? h("pre", { class: "json" }, h("code", { text: payload }))
          : h("div", {
              class: "field-hint",
              text: t("chat.tool.noArgs", "No tool arguments were recorded for this step."),
            }),
        open: true,
      });
    }
    const call = value.match(/^\[TOOL CALL\s+([^\]]+)\]\s*([\s\S]*)$/i);
    if (call) {
      const name = call[1].trim();
      const payload = call[2].trim();
      let summary = "";
      if (payload) {
        try {
          summary = summarizeToolInput(JSON.parse(payload), name);
        } catch {
          summary = "";
        }
      }
      if (!summary) summary = markdownToText(payload, 120);
      return fold({
        className: "tool",
        title: `[${actor}] 🔧 ${name}`,
        tooltip: t("chat.tool.call", "Tool: {name} ({actor})")
          .replace("{name}", name)
          .replace("{actor}", actor),
        hint: summary,
        body: payload
          ? h("pre", { class: "json" }, h("code", { text: payload }))
          : h("div", {
              class: "field-hint",
              text: t("chat.tool.noArgs", "No tool arguments were recorded for this step."),
            }),
        open: true,
      });
    }
    const result = value.match(/^\[TOOL RESULT\s+([^\]]+)\]\s*([\s\S]*)$/i);
    if (result) {
      const name = result[1].trim();
      const payload = result[2].trim();
      return fold({
        className: "tool-result",
        title: `[${actor}] 📦 ${name}`,
        tooltip: t("chat.tool.result", "Result: {name} ({actor})")
          .replace("{name}", name)
          .replace("{actor}", actor),
        hint: markdownToText(payload, 90),
        body: h("pre", { class: "json" }, h("code", { text: payload })),
        open: true,
      });
    }
    return null;
  }

  renderBlock(block, role = "") {
    switch (block.type) {
      case "text": {
        const marker = this.renderToolMarkerText(block.text, role);
        if (marker) return marker;
        return looksLikeDiff(block.text)
          ? diffBlock(block.text)
          : h("div", { class: "md", html: renderMarkdown(block.text) });
      }
      case "tool": {
        const rawJson = typeof block.input === "string"
          ? block.input
          : JSON.stringify(block.input ?? {}, null, 2);
        const summary = summarizeToolInput(block.input, block.name);
        const body = rawJson.length > 180 || rawJson.split("\n").length > 4
          ? h(
              "div",
              { class: "fold-nested-wrap" },
              h("div", { class: "field-hint", text: summary || t("chat.arguments", "Arguments") }),
              fold({
                className: "raw",
                title: "🧾",
                tooltip: t("chat.arguments.json", "Arguments JSON"),
                hint: t("chat.chars", "{count} chars").replace("{count}", String(rawJson.length)),
                body: jsonBlock(block.input),
                open: false,
              }),
            )
          : jsonBlock(block.input);
        return fold({
          className: "tool",
          title: `[${actorLabel(role)}] 🔧 ${block.name}`,
          tooltip: summary
            ? `${t("chat.tool.name", "Tool: {name}").replace("{name}", block.name)} — ${summary}`
            : t("chat.tool.name", "Tool: {name}").replace("{name}", block.name),
          hint: summary,
          body,
          open: true,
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
              h("pre", { class: "json fold-preview" }, h("code", { text: sliceCodePoints(lines.slice(0, 4).join("\n"), 0, 240) })),
              fold({
                className: "raw",
                title: "📄",
                tooltip: t("chat.fullOutput", "Full output"),
                hint: t("chat.linesChars", "{lines} lines · {chars} chars")
                  .replace("{lines}", String(lines.length))
                  .replace("{chars}", String(text.length)),
                body: h("pre", { class: "json" }, h("code", { text })),
                open: false,
              }),
            )
          : h("pre", { class: "json" }, h("code", { text }));
        return fold({
          className: `tool-result${block.error ? " error" : ""}`,
          title: `[${actorLabel(role)}] 📦 ${block.name}`,
          tooltip: t("chat.tool.resultName", "Result: {name}").replace("{name}", block.name),
          hint: markdownToText(text, 90),
          body,
          open: true,
        });
      }
      case "thinking":
        return fold({
          className: "thinking",
          title: "🧠",
          tooltip: t("chat.reasoning", "Reasoning"),
          hint: markdownToText(block.text, 90),
          body: h("div", { class: "md", html: renderMarkdown(block.text) }),
        });
      case "image":
        return h("div", { class: "chip muted", text: t("chat.image", "[image {media}]").replace("{media}", String(block.media)) });
      default:
        return fold({
          className: "raw",
          title: "🧱",
          tooltip: t("chat.rawBlock", "Raw block"),
          body: jsonBlock(block.value),
        });
    }
  }

  renderBranchNav(entryId, point) {
    if (!point || point.count < 2) return null;
    const title = t("chat.branch.point.title", "Branches from this message");
    const makeButton = (direction, label, titleText) =>
      h("button", {
        type: "button",
        class: "tiny msg-branch-nav-btn",
        "data-branch-point": entryId,
        "data-branch-direction": direction,
        title: titleText,
        "aria-label": titleText,
        text: label,
      });
    return h(
      "span",
      { class: "msg-branch-nav", title },
      h("span", {
        class: "msg-branch-nav-count",
        text: `⑂ ${point.position}/${point.count}`,
      }),
      makeButton(
        "prev",
        "‹",
        t("chat.branch.point.prev", "Previous branch"),
      ),
      makeButton(
        "next",
        "›",
        t("chat.branch.point.next", "Next branch"),
      ),
    );
  }

  renderMessage(model) {
    if (
      model.category === "activity" &&
      model.role !== "system" &&
      model.role !== "developer"
    ) {
      const wrapper = h("div", { class: "tool-message" });
      for (const block of model.blocks) {
        if (
          block.type === "tool" ||
          block.type === "tool_result" ||
          block.type === "thinking"
        ) {
          wrapper.append(this.renderBlock(block, model.role));
        } else if (block.type === "text") {
          const marker = this.renderToolMarkerText(block.text, model.role);
          wrapper.append(
            marker ||
              h("pre", { class: "json" }, h("code", { text: block.text })),
          );
        }
      }
      return wrapper;
    }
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
    const isPrompt = model.category === "prompt";
    const translatableText =
      model.role === "assistant" && !isPrompt
        ? (model.blocks || [])
            .filter((block) => block.type === "text")
            .map((block) => String(block.text || ""))
            .join("\n\n")
            .trim()
        : "";
    if (translatableText) {
      this.translatableTextByArticle.set(article, translatableText);
    }
    const canCollapse = model.role === "user" || model.role === "assistant";
    const collapseBtn = canCollapse
      ? h("button", {
          type: "button",
          class: "tiny msg-collapse",
          text: "▾",
          hidden: true,
          title: t("chat.collapse", "Collapse message"),
        })
      : null;
    const kindLabel = canCollapse
      ? h("span", {
          class: "kind-label",
          text: isPrompt ? `[${t("chat.kind.prompt", "Prompt")}]` : `[${t("chat.label", "Chat")}]`,
          title: isPrompt ? t("chat.kind.prompt", "Prompt") : t("chat.kind.reply", "Chat reply"),
        })
      : null;
    const headerContext = h("span", { class: "message-context" });
    const seenHeaderContext = new Set();
    const branchPoint = model.id
      ? branchPointInfo(this.branchPoints, model.id)
      : null;
    const branchNav = branchPoint
      ? this.renderBranchNav(model.id, branchPoint)
      : null;
    const activeLeafMarker =
      this.hasMultipleBranches && model.id && model.id === this.activeLeaf
        ? h("span", {
            class: "active-leaf-marker",
            title: t("chat.branch.activeLeaf.title", "Current active leaf"),
            text: t("chat.branch.activeLeaf", "● active leaf"),
          })
        : null;
    const messageHeader = h(
      "header",
      { class: "message-head" },
      h("span", { class: "role", text: model.roleLabel }),
      collapseBtn,
      kindLabel,
      headerContext,
      activeLeafMarker,
      branchNav,
      modelChip
        ? h("span", { class: "chip message-model-chip", text: modelChip })
        : null,
      model.ts
        ? h("time", {
            class: "time message-time",
            text: formatClock(model.ts),
          })
        : null,
      model.usage
        ? h("span", {
            class: "chip",
            title: t("chat.tokenUsage", "Token usage"),
            text: usageSummary(model.usage),
          })
        : null,
      h(
        "span",
        { class: "message-actions" },
          translatableText
            ? h("button", {
                type: "button",
                class: "tiny",
                "data-translate": "",
                title: t(
                  "chat.action.translate.title",
                  "Translate this message with the LLM and append it to the same box",
                ),
                text: t("chat.action.translate", "Translate"),
              })
            : null,
          translatableText
            ? h("button", {
                type: "button",
                class: "tiny",
                "data-paraphrase": "",
                title: t(
                  "chat.action.paraphrase.title",
                  "Translate and paraphrase this LLM reply to make it easier to understand and append it to the same box",
                ),
                text: t("chat.action.paraphrase", "Paraphrase"),
              })
            : null,
          model.id
            ? h("button", {
                type: "button",
                class: "tiny",
                "data-branch": model.id,
                title: t("chat.action.branch.title", "Switch this session's active leaf to this message (in-place branch)"),
                text: t("chat.action.branch", "Branch here"),
              })
            : null,
          model.id
            ? h("button", {
                type: "button",
                class: "tiny",
                "data-fork-entry": model.id,
                title: t("chat.action.fork.title", "Fork a new session file from this message"),
                text: t("chat.action.fork", "Fork"),
              })
            : null,
          model.id
            ? h("button", {
                type: "button",
                class: "tiny",
                "data-label": model.id,
                title: t("chat.action.label.title", "Add a label to this message"),
                text: t("chat.action.label", "Label"),
              })
            : null,
          model.id
            ? h("button", {
                type: "button",
                class: "tiny warn",
                "data-prune": model.id,
                title: t("chat.action.prune.title", "Exclude this entry from the model context (context_edit)"),
                text: t("chat.action.prune", "Prune"),
              })
            : null,
          h("button", {
            type: "button",
            class: "tiny",
            "data-copy-message": "",
            title: t("chat.action.copy.title", "Copy this message"),
            text: t("chat.copy", "Copy"),
          }),
        ),
    );
    if (model.role === "assistant" && !isPrompt) {
      this.setAssistantHeaderRepeatKey(messageHeader, {
        role: "assistant",
        kind: "chat",
        model: modelChip,
      });
    }
    article.append(messageHeader);
    const body = h("div", { class: "message-body" });
    const toolNodes = [];
    const toolNames = [];
    const toolHints = [];
    let hasReplyText = false;
    for (const block of model.blocks) {
      if (block.type === "tool" || block.type === "tool_result") {
        if (block.name) toolNames.push(block.name);
        if (block.type === "tool") {
          const summary = summarizeToolInput(block.input, block.name);
          if (block.name) {
            toolHints.push(`${block.name}${summary ? `: ${summary}` : ""}`);
          }
        }
        toolNodes.push(this.renderBlock(block, model.role));
      } else if (block.type === "text" && (model.role === "user" || model.role === "assistant")) {
        const { contexts, mainText } = splitContextSections(block.text);
        const headerContexts = [];
        const bodyContexts = [];
        for (const ctx of contexts) {
          if (ctx.title === "[Session folders]" || ctx.title === "[SESSION PURPOSE]") {
            headerContexts.push(ctx);
          } else {
            bodyContexts.push(ctx);
          }
        }
        for (const ctx of headerContexts) {
          const key = `${ctx.title}|${ctx.body}`;
          if (seenHeaderContext.has(key)) continue;
          seenHeaderContext.add(key);
          let icon = "📁";
          let text = ctx.body.trim();
          if (ctx.title === "[Session folders]") {
            icon = "📁";
            const first =
              text
                .split("\n")
                .map((line) => line.replace(/^-\s*/, "").trim())
                .filter(Boolean)[0] || text;
            text = first.split(/[\\/]/).filter(Boolean).pop() || first;
          } else if (ctx.title === "[SESSION PURPOSE]") {
            icon = "🎯";
            text = text.split("\n")[0] || t("chat.purpose", "purpose");
          }
          headerContext.append(
            h("span", {
              class: "chip message-context-chip",
              title: `${ctx.title}\n${ctx.body}`,
              text: `${icon} ${text}`,
            }),
          );
        }
        const contextFold = renderContextFolds(bodyContexts);
        if (contextFold) body.append(contextFold);
        if (mainText) {
          if (!isPrompt) hasReplyText = true;
          // Prompts and replies render directly; the header collapse button
          // and role label replace the old inner fold row. Diffs stay plain.
          body.append(
            looksLikeDiff(mainText)
              ? diffBlock(mainText)
              : h("div", {
                  class: `md ${isPrompt ? "prompt-body" : "reply-body"}`,
                  html: renderMarkdown(mainText),
                }),
          );
          const urlFold = renderUrlFold(mainText);
          if (urlFold) body.append(urlFold);
        }
      } else {
        body.append(this.renderBlock(block, model.role));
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
          title: `🛠️ (${toolNodes.length})`,
          tooltip: t("chat.tools", "Tools"),
          hint: [...new Set(toolHints.length > 0 ? toolHints : toolNames)].join(" · "),
          body: h("div", { class: "tool-group-body" }, ...toolNodes),
          open: false,
        }),
      );
    }
    // Replies are collapsible from their header; replies that only contain
    // tool calls start collapsed.
    if (collapseBtn && body.children.length > 0) {
      collapseBtn.hidden = false;
      const setCollapsed = (collapsed) => {
        body.hidden = collapsed;
        collapseBtn.textContent = collapsed ? "▸" : "▾";
        collapseBtn.title = collapsed
          ? t("chat.expand", "Expand message")
          : t("chat.collapse", "Collapse message");
        article.classList.toggle("message-collapsed", collapsed);
      };
      setCollapsed(false);
      collapseBtn.addEventListener("click", () => setCollapsed(!body.hidden));
    }
    if (model.role === "system" || model.role === "developer") {
      article.append(
        fold({
          className: "system-message",
          title: "⚙️",
          tooltip: model.roleLabel || t("chat.system", "System"),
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
        h("span", { class: "role", text: t("chat.input", "Input") }),
        model.fromSession
          ? h("span", {
              class: "chip",
              text: t("chat.input.from", "from {session}").replace("{session}", String(model.fromSession)),
            })
          : null,
        model.port ? h("span", { class: "chip", text: `${model.port}@v${model.version}` }) : null,
        model.ts ? h("time", { class: "time", text: formatClock(model.ts) }) : null,
      ),
      fold({
        className: "input-body",
        title: "📥",
        tooltip: t("chat.input.payload", "Input payload"),
        hint: markdownToText(model.text, 90),
        body: h("div", { class: "message-body md", html: renderMarkdown(model.text) }),
        open: false,
      }),
    );
    return article;
  }

  sessionLabelFor(id) {
    const key = String(id || "");
    if (!key) return "";
    if (this.sessionLabel) {
      try {
        const label = this.sessionLabel(key);
        if (label) return String(label);
      } catch {
        // Fall through to the raw id.
      }
    }
    return key;
  }

  renderBackgroundResultCard(model) {
    const status = String(model.status || "completed");
    const normalizedStatus = status.toLowerCase();
    const errorText = String(model.error || "");
    const failed =
      Boolean(errorText) ||
      normalizedStatus === "failed" ||
      normalizedStatus === "error";
    const cancelled =
      !failed &&
      (normalizedStatus === "cancelled" ||
        normalizedStatus === "canceled" ||
        normalizedStatus === "stopped" ||
        normalizedStatus === "interrupted");
    const icon = failed ? "!" : cancelled ? "■" : "✓";
    const title = failed
      ? t("chat.backgroundResult.failed", "Background task failed")
      : cancelled
        ? t("chat.backgroundResult.cancelled", "Background task cancelled")
        : t("chat.backgroundResult.completed", "Background task completed");
    const toneClass = failed ? " tone-error" : cancelled ? " tone-cancelled" : "";
    const statusClass = failed
      ? "status-error"
      : cancelled
        ? "status-cancelled"
        : "status-completed";
    const statusLabel = t(`chat.streamStatus.${normalizedStatus}`, status);
    const backgroundId = String(model.backgroundId || "");
    const text = String(model.text || "");
    const copyTextValue = text || errorText;

    const header = h(
      "header",
      { class: "card-head background-result-head" },
      h("span", {
        class: "role-icon background-result-icon",
        text: icon,
        "aria-hidden": "true",
      }),
      h("span", { class: "card-title", text: title }),
      backgroundId
        ? h("span", {
            class: "chip background-id-chip",
            title: t("chat.backgroundResult.idTitle", "Background task: {id}").replace(
              "{id}",
              backgroundId,
            ),
            text: backgroundId,
          })
        : null,
      h("span", { class: `chip ${statusClass}`, text: statusLabel }),
      model.ts
        ? h("time", { class: "time", text: formatClock(model.ts) })
        : null,
      copyTextValue
        ? h("button", {
            type: "button",
            class: "tiny background-result-copy",
            "data-copy-text": copyTextValue,
            title: t("chat.backgroundResult.copyTitle", "Copy background result"),
            text: t("chat.copy", "Copy"),
          })
        : null,
    );

    const bodyParts = [];
    if (errorText) {
      bodyParts.push(
        h(
          "div",
          { class: "background-result-error" },
          h("span", {
            class: "background-result-error-label",
            text: t("chat.backgroundResult.errorLabel", "Error"),
          }),
          h("span", {
            class: "background-result-error-text",
            text: errorText,
          }),
        ),
      );
    }
    if (text) {
      bodyParts.push(
        h("div", {
          class: "md reply-body background-result-body",
          html: renderMarkdown(text),
        }),
      );
    } else if (!errorText) {
      bodyParts.push(
        h("div", {
          class: "field-hint",
          text: t("chat.backgroundResult.noOutput", "(no output)"),
        }),
      );
    }

    return h(
      "article",
      {
        class: `card background-result${toneClass}`,
        dataset: {
          entryId: model.id || "",
          backgroundId,
          status: normalizedStatus,
        },
      },
      header,
      ...bodyParts,
    );
  }

  renderChildReportCard(model) {
    const fromId = String(model.fromSession || "");
    const direction = model.direction === "from_parent" ? "from_parent" : "from_child";
    const label = this.sessionLabelFor(fromId) || fromId;
    const fromText = t("chat.childReport.from", "from {session}").replace(
      "{session}",
      label || "?",
    );
    const title =
      direction === "from_parent"
        ? t("chat.childReport.parentTitle", "Parent report")
        : t("chat.childReport.title", "Child report");
    const port = String(model.port || "");
    const version = model.version || 0;
    const text = String(model.text || "");
    const trimmed = text.trim();
    const isShortNotification =
      (port === "in.children" ||
        port === "children" ||
        port === "parent_summary") &&
      (/^\[(?:CHILD LEFT|CATCH-UP|CHILD JOINED|CHILD MOVED)\]/i.test(trimmed) ||
        (text.length <= 140 && !text.includes("\n")));

    let fromChip;
    if (this.onOpenSession && fromId) {
      fromChip = h("button", {
        type: "button",
        class: "chip child-report-from clickable",
        title: t("chat.childReport.openSession", "Open session: {session}").replace(
          "{session}",
          label || fromId,
        ),
        "data-open-session": fromId,
        text: fromText,
      });
      fromChip.addEventListener("click", () => {
        if (this.onOpenSession) this.onOpenSession(fromId);
      });
    } else {
      fromChip = h("span", {
        class: "chip child-report-from",
        title: fromId,
        text: fromText,
      });
    }

    let toggle = null;
    let body;
    if (isShortNotification) {
      body = trimmed
        ? h("div", {
            class: "md child-report-line",
            html: renderMarkdown(text),
          })
        : h("div", {
            class: "field-hint",
            text: t("chat.childReport.empty", "(empty report)"),
          });
    } else {
      body = trimmed
        ? h("div", {
            class: "md reply-body child-report-body",
            html: renderMarkdown(text),
          })
        : h("div", {
            class: "field-hint",
            text: t("chat.childReport.empty", "(empty report)"),
          });
      if (trimmed) {
        toggle = h("button", {
          type: "button",
          class: "tiny child-report-toggle",
          text: t("chat.childReport.collapse", "Hide report"),
        });
      }
    }

    const article = h(
      "article",
      {
        class: `card child-report${direction === "from_parent" ? " from-parent" : ""}`,
        dataset: {
          entryId: model.id || "",
          fromSession: fromId,
          port,
          direction,
        },
      },
      h(
        "header",
        { class: "card-head child-report-head" },
        h("span", { class: "card-title", text: title }),
        fromChip,
        port
          ? h("span", {
              class: "chip child-report-port",
              text: `${port}@v${version}`,
            })
          : null,
        model.ts
          ? h("time", { class: "time", text: formatClock(model.ts) })
          : null,
        toggle,
      ),
      body,
    );

    if (toggle) {
      let expanded = true;
      toggle.addEventListener("click", () => {
        expanded = !expanded;
        body.hidden = !expanded;
        toggle.textContent = expanded
          ? t("chat.childReport.collapse", "Hide report")
          : t("chat.childReport.expand", "Show report");
        article.classList.toggle("child-report-collapsed", !expanded);
      });
    }
    return article;
  }

  renderOutput(model) {
    return fold({
      className: "output",
      title: "📤",
      tooltip: t("chat.output.version", "Session output v{version}").replace("{version}", String(model.version)),
      hint: markdownToText(typeof model.output === "string" ? model.output : JSON.stringify(model.output), 90),
      body: jsonBlock(model.output),
    });
  }

  renderNotice(model) {
    const body = model.text
      ? fold({
          className: "notice-text",
          title: "ℹ️",
          tooltip: t("chat.details", "Details"),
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
      h("span", {
        class: "chip",
        text: model.role
          ? t("chat.usage.role", "usage · {role}").replace("{role}", String(model.role))
          : t("chat.usage", "usage"),
      }),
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
        title: pending ? t("chat.harness.nextTurn", "Applies from the next turn") : "",
      },
      h("span", {
        class: "harness-separator-label",
        text: formatHarnessChange(previous, harness, (id) => this.harnessLabelFor(id)),
      }),
      pending
        ? h("span", { class: "harness-separator-pending", text: t("chat.harness.nextTurn.short", "next turn") })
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

  setProgress(progress = null) {
    this.progress =
      progress && typeof progress === "object" ? { ...progress } : null;
    this.renderPendingProgress();
  }

  renderPendingProgress() {
    const container = this.pendingNode?.querySelector(".pending-progress");
    if (!container) return;
    const progress = this.progress;
    const steps = Array.isArray(progress?.plan) ? progress.plan : [];
    const hasContent = Boolean(
      progress && (progress.intent || progress.reason || steps.length > 0),
    );
    const keepVisible = isNearBottom(this.timeline, 240);
    container.replaceChildren();
    container.hidden = !hasContent;
    if (!hasContent) return;
    if (progress.intent) {
      container.append(
        h(
          "div",
          { class: "chat-progress-intent" },
          h("span", {
            class: "chat-progress-label",
            text: `${t("chat.progress.intent", "Intent")}:`,
          }),
          h("span", { text: progress.intent }),
        ),
      );
    }
    if (steps.length > 0) {
      const icons = {
        pending: "○",
        in_progress: "●",
        done: "✓",
        blocked: "!",
      };
      const list = h("ol", { class: "chat-progress-steps" });
      for (const step of steps) {
        const status = String(step.status || "pending");
        const reason = String(step.reason || "");
        list.append(
          h(
            "li",
            {
              class: `chat-progress-step ${status}`,
              dataset: { stepId: String(step.id || ""), status },
            },
            h("span", {
              class: "chat-progress-step-icon",
              text: icons[status] || "○",
            }),
            h("span", {
              class: "chat-progress-step-title",
              text: String(step.title || step.id || ""),
              title: reason || String(step.title || step.id || ""),
            }),
            reason
              ? h("span", {
                  class: "chat-progress-step-reason",
                  text: reason,
                })
              : null,
          ),
        );
      }
      container.append(list);
    }
    if (progress.reason) {
      container.append(
        h("div", { class: "chat-progress-note", text: progress.reason }),
      );
    }
    // The progress block expands the pending (Waiting for ...) box downward;
    // keep it in view unless the operator deliberately scrolled away.
    if (keepVisible) {
      scrollToBottom(this.timeline);
    }
  }

  showPending(label = null) {
    const pendingLabel = label || t("chat.waiting", "Waiting for response");
    this.clearPending();
    this.clearEmpty();
    const article = h(
      "article",
      { class: "message role-assistant pending-response", "aria-live": "polite" },
      h(
        "div",
        { class: "message-head" },
        h("span", { class: "role", text: t("chat.supervisor", "Supervisor") }),
        h("span", { class: "chip streaming-chip", text: t("chat.waiting.short", "waiting…") }),
      ),
      h(
        "div",
        { class: "pending-body" },
        h(
          "div",
          { class: "pending-status" },
          h("span", { class: "typing-dots", "aria-hidden": "true" },
            h("span"),
            h("span"),
            h("span"),
          ),
          h("span", { class: "pending-label", text: pendingLabel }),
        ),
        h("div", { class: "pending-progress", hidden: true }),
      ),
    );
    this.pendingNode = article;
    this.timeline.append(article);
    this.renderPendingProgress();
    this.follow(true);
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
    const collapseBtn = h("button", {
      type: "button",
      class: "tiny msg-collapse",
      text: "▾",
      title: t("chat.collapse", "Collapse message"),
    });
    const kindLabel = h("span", {
      class: "kind-label",
      text: `[${t("chat.label", "Chat")}]`,
      title: t("chat.kind.reply", "Chat reply"),
    });
    const setCollapsed = (collapsed) => {
      body.hidden = collapsed;
      extras.hidden = collapsed;
      collapseBtn.textContent = collapsed ? "▸" : "▾";
      collapseBtn.title = collapsed
        ? t("chat.expand", "Expand message")
        : t("chat.collapse", "Collapse message");
      article.classList.toggle("message-collapsed", collapsed);
    };
    collapseBtn.addEventListener("click", () => setCollapsed(!body.hidden));
    const provider = this.providerLabel ? String(this.providerLabel() || "") : "";
    const model = this.modelLabel ? String(this.modelLabel() || "") : "";
    const streamModel = provider && model ? `${provider}/${model}` : model || provider;
    const streamHeader = h(
      "header",
      { class: "message-head" },
      h("span", { class: "role", text: t("chat.supervisor", "Supervisor") }),
      collapseBtn,
      kindLabel,
      streamModel
        ? h("span", { class: "chip message-model-chip", text: streamModel })
        : null,
      h("time", {
        class: "time message-time",
        text: formatClock(new Date().toISOString()),
      }),
      h("span", { class: "chip streaming-chip", text: t("chat.streaming", "streaming…") }),
    );
    this.setAssistantHeaderRepeatKey(streamHeader, {
      role: "assistant",
      kind: "chat",
      model: streamModel,
    });
    article.append(streamHeader, body, extras);
    this.timeline.append(article);
    this.applyRepeatedHeaderVisibility();
    this.resetVirtualParent();
    this.lastChatNode = article;
    this.stream = {
      runId: params.runId || "",
      sessionId: params.sessionId || "",
      article,
      body,
      extras,
      collapseBtn,
      setCollapsed,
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

  // Rebuilds the in-flight assistant stream after a page reload. `text` is the
  // server-side partial buffer for the current step, so replayed deltas and
  // freshly arriving deltas never duplicate each other.
  seedStream({ sessionId = "", runId = "", text = "" } = {}) {
    const value = String(text || "");
    if (!this.stream) {
      if (!value) return null;
      this.beginStream({ sessionId, runId });
      this.stream.buffer = value;
      this.schedulePaint();
      return this.stream;
    }
    if (!value) return this.stream;
    if (value.startsWith(this.stream.buffer)) {
      this.stream.buffer = value;
      this.schedulePaint();
    } else if (!this.stream.buffer.startsWith(value)) {
      this.stream.buffer = value + this.stream.buffer;
      this.schedulePaint();
    }
    return this.stream;
  }

  schedulePaint() {
    const stream = this.stream;
    if (!stream || stream.frame) return;
    stream.frame = window.requestAnimationFrame(() => {
      stream.frame = 0;
      if (this.stream !== stream) return;
      // Only the tail message is repainted; the rest of the timeline is
      // untouched while tokens stream in.
      const displayText = streamDisplayText(stream.buffer);
      stream.body.innerHTML =
        (looksLikeDiff(displayText)
          ? `<pre class="json diff"><code>${escapeHtml(displayText)}</code></pre>`
          : renderMarkdown(displayText)) +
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
    const displayBuffer = streamDisplayText(stream.buffer);
    const split = splitAssistantReasoning(stream.buffer);
    stream.body.replaceChildren(
      ...(split.reasoning
        ? [
            fold({
              className: "thinking",
              title: "🧠",
              tooltip: t("chat.reasoning", "Reasoning"),
              hint: markdownToText(split.reasoning, 90),
              body: h("div", {
                class: "md",
                html: renderMarkdown(split.reasoning),
              }),
            }),
          ]
        : []),
      looksLikeDiff(displayBuffer)
        ? diffBlock(displayBuffer)
        : h("div", {
            class: "md reply-body",
            html: renderMarkdown(displayBuffer),
          }),
    );
    const urlFold = renderUrlFold(displayBuffer);
    if (urlFold) stream.extras.append(urlFold);
    stream.setCollapsed(false);
    stream.article.classList.remove("streaming");
    const chip = stream.article.querySelector(".streaming-chip");
    if (chip) {
      const status = String(params.status || "completed");
      chip.textContent = t(`chat.streamStatus.${status}`, status);
      chip.className = `chip status-${status}`;
    }
    const streamedText = String(displayBuffer || "").trim();
    if (streamedText) {
      this.translatableTextByArticle.set(stream.article, streamedText);
    }
    const streamHeader = stream.article.querySelector(":scope > .message-head");
    if (streamHeader && !streamHeader.querySelector(".message-actions")) {
      streamHeader.append(
        h(
          "span",
          { class: "message-actions" },
          streamedText
            ? h("button", {
                type: "button",
                class: "tiny",
                "data-translate": "",
                title: t(
                  "chat.action.translate.title",
                  "Translate this message with the LLM and append it to the same box",
                ),
                text: t("chat.action.translate", "Translate"),
              })
            : null,
          streamedText
            ? h("button", {
                type: "button",
                class: "tiny",
                "data-paraphrase": "",
                title: t(
                  "chat.action.paraphrase.title",
                  "Translate and paraphrase this LLM reply to make it easier to understand and append it to the same box",
                ),
                text: t("chat.action.paraphrase", "Paraphrase"),
              })
            : null,
          h("button", {
            type: "button",
            class: "tiny",
            "data-copy-message": "",
            title: t("chat.action.copy.title", "Copy this message"),
            text: t("chat.copy", "Copy"),
          }),
        ),
      );
    }
    if (params.error) {
      stream.extras.append(
        h("div", { class: "inline-error", text: String(params.error) }),
      );
    }
    this.stream = null;
    this.maybeGroupAssistant(stream.article, true);
    this.applyRepeatedHeaderVisibility();
    this.follow();
  }

  ensureStreamToolGroup() {
    if (!this.stream) return null;
    if (!this.stream.toolGroup) {
      const groupBody = h("div", { class: "tool-group-body" });
      const details = fold({
        className: "tool-group",
        title: "🛠️ (0)",
        tooltip: t("chat.tools", "Tools"),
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
    // Tool calls are not assistant text: keep the pending indicator until a
    // real delta starts the stream instead of replacing it with an empty
    // streaming article.
    const toolName = params.tool || t("chat.tool", "tool");
    const supervisor = t("chat.actor.supervisor", "SUPERVISOR");
    const summary = summarizeToolInput(params.arguments, toolName);
    this.activeToolDetail = summary ? `${toolName}: ${summary}` : String(toolName);
    const details = fold({
      className: "tool",
      title: `[${supervisor}] 🔧 ${toolName}`,
      tooltip: summary
        ? `${t("chat.tool.call", "Tool: {name} ({actor})")
            .replace("{name}", toolName)
            .replace("{actor}", supervisor)} — ${summary}`
        : t("chat.tool.call", "Tool: {name} ({actor})")
            .replace("{name}", toolName)
            .replace("{actor}", supervisor),
      hint: summary,
      body: jsonBlock(params.arguments),
      open: true,
    });
    this.appendToVirtualParent(details, toolName);
    this.follow();
  }

  appendToolResult(params) {
    const toolName = params.tool || t("chat.tool", "tool");
    const user = t("chat.actor.user", "USER");
    const text = String(params.text ?? params.detail ?? "");
    this.activeToolDetail = "";
    const details = fold({
      className: "tool-result",
      title: `[${user}] 📦 ${toolName}`,
      tooltip: t("chat.tool.result", "Result: {name} ({actor})")
        .replace("{name}", toolName)
        .replace("{actor}", user),
      hint: markdownToText(text, 90),
      body: h("pre", { class: "json" }, h("code", { text })),
      open: true,
    });
    this.appendToVirtualParent(details, toolName);
    this.follow();
  }

  appendNoticeEvent(params) {
    const text = params.text || params.detail || "";
    const title = params.name
      ? t("chat.notice.named", "Notice: {name}").replace("{name}", String(params.name))
      : t("chat.notice", "Notice");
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
                title: "ℹ️",
                tooltip: t("chat.details", "Details"),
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
        title: t("chat.compacted", "Context compacted"),
        text: String(params.summary || params.text || ""),
        meta:
          params.tokensBefore != null
            ? t("chat.tokensTransition", "{before} → {after} tokens")
                .replace("{before}", formatTokens(params.tokensBefore))
                .replace("{after}", formatTokens(params.tokensAfter))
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
          h("div", { class: "notice-head" }, h("span", { class: "notice-title", text: t("chat.error", "Error") })),
          h("div", {
            class: "notice-text",
            text: String(message || t("chat.unknownError", "Unknown error")),
          }),
          detail
            ? fold({
                className: "raw",
                title: "ℹ️",
                tooltip: t("chat.details", "Details"),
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
      ? fold({ className: "raw", title: "🧷",
            tooltip: "Context", body: jsonBlock(escalation.context) })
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

  applyCommandDecisionToCard(card, decision) {
    if (!card) return;
    const labels = {
      approved: ["chat.command.approved", "Approved"],
      always: ["chat.command.alwaysAllowed", "Always allowed in this workspace"],
      denied: ["chat.command.denied", "Denied"],
      cancelled: ["chat.command.cancelled", "Cancelled"],
      expired: ["chat.command.expired", "Approval expired"],
    };
    const [key, fallback] =
      labels[String(decision || "")] ||
      ["chat.command.expired", "Approval expired"];
    const actions = card.querySelector(".card-actions");
    if (actions) {
      actions.replaceChildren(
        h("span", { class: "resolved-note", text: t(key, fallback) }),
      );
    }
    card.classList.add("resolved");
    if (decision) card.dataset.decision = String(decision);
  }

  resolveCommandCard(suggestionId, decision) {
    const id = String(suggestionId || "");
    if (!id) return null;
    const escaped = window.CSS?.escape ? CSS.escape(id) : id.replace(/"/g, '\\"');
    const card = this.timeline.querySelector(
      `.command-suggestion[data-suggestion-id="${escaped}"]`,
    );
    if (card) this.applyCommandDecisionToCard(card, decision);
    return card;
  }

  renderCommandSuggestion(model = {}) {
    const id = String(model.id || model.suggestionId || "");
    if (id && this.commandIds) this.commandIds.add(id);
    const command = String(model.command || "");
    const cwd = String(model.cwd || "");
    const reason = String(model.reason || "");
    const tool = String(model.tool || "");
    const requiresApproval =
      Boolean(model.requiresApproval) && Boolean(this.onCommandDecide);
    const status = h("div", { class: "command-status", hidden: true });
    const outputText = h("pre", { class: "command-output-text", hidden: true });
    const outputWrap = h("div", { class: "command-output", hidden: true }, outputText);
    const errorBox = h("div", { class: "card-error", hidden: true });
    const copyBtn = h("button", {
      type: "button",
      class: "ghost small",
      text: t("chat.command.copy", "Copy"),
    });
    copyBtn.addEventListener("click", async () => {
      const ok = await copyText(command);
      if (ok) {
        copyBtn.textContent = t("chat.command.copied", "Copied");
        showToast(t("chat.command.copiedToast", "Command copied"));
        window.setTimeout(() => {
          copyBtn.textContent = t("chat.command.copy", "Copy");
        }, 1400);
      } else {
        showToast(t("chat.copyFailed", "Copy failed"), { kind: "error" });
      }
    });

    let actions = [];
    if (requiresApproval) {
      const approveBtn = h("button", {
        type: "button",
        class: "primary small",
        text: t("chat.command.approve", "Approve and run"),
      });
      const alwaysBtn = h("button", {
        type: "button",
        class: "ghost small",
        text: t("chat.command.alwaysAllow", "Always allow"),
      });
      const denyBtn = h("button", {
        type: "button",
        class: "ghost small",
        text: t("chat.command.deny", "Deny"),
      });
      const decisionButtons = [approveBtn, alwaysBtn, denyBtn];
      const decide = async (decision) => {
        errorBox.hidden = true;
        decisionButtons.forEach((button) => {
          button.disabled = true;
        });
        try {
          await this.onCommandDecide({ suggestionId: id, decision });
          this.applyCommandDecisionToCard(article, decision);
        } catch (error) {
          errorBox.hidden = false;
          errorBox.textContent = error?.message || String(error);
          decisionButtons.forEach((button) => {
            button.disabled = false;
          });
        }
      };
      approveBtn.addEventListener("click", () => decide("approved"));
      alwaysBtn.addEventListener("click", () => decide("always"));
      denyBtn.addEventListener("click", () => decide("denied"));
      actions = [approveBtn, alwaysBtn, denyBtn, copyBtn];
    } else {
      const runBtn = h("button", {
        type: "button",
        class: "primary small",
        text: t("chat.command.run", "Run"),
      });
      runBtn.addEventListener("click", async () => {
        if (runBtn.disabled) return;
        errorBox.hidden = true;
        if (!this.onCommandRun) {
          errorBox.hidden = false;
          errorBox.textContent = t("chat.command.failed", "Failed to run command");
          return;
        }
        runBtn.disabled = true;
        const originalLabel = runBtn.textContent;
        runBtn.textContent = t("chat.command.running", "Running…");
        status.hidden = false;
        status.textContent = t("chat.command.running", "Running…");
        try {
          const result = await this.onCommandRun({
            suggestionId: id,
            command,
            cwd,
          });
          const summary = [];
          const spawned = result?.spawned !== false;
          const timedOut = Boolean(result?.timedOut);
          const exitCode = result?.exitCode;
          if (!spawned) {
            summary.push(
              String(
                result?.error ||
                  t("chat.command.failed", "Failed to run command"),
              ),
            );
          } else if (timedOut) {
            summary.push(t("chat.command.timedOut", "Timed out"));
          } else if (exitCode != null && Number.isFinite(Number(exitCode))) {
            summary.push(
              t("chat.command.exitCode", "exit code {code}").replace(
                "{code}",
                String(exitCode),
              ),
            );
          }
          if (result?.truncated) {
            summary.push(t("chat.command.truncated", "output truncated"));
          }
          status.textContent = summary.join(" · ");
          outputText.textContent =
            String(result?.output ?? "") ||
            t("chat.command.noOutput", "(no output)");
          outputText.hidden = false;
          outputWrap.hidden = false;
          article.classList.add("ran");
          article.classList.toggle(
            "command-failed",
            spawned && !timedOut && result?.ok === false,
          );
        } catch (error) {
          status.hidden = true;
          errorBox.hidden = false;
          errorBox.textContent =
            error?.message ||
            String(error) ||
            t("chat.command.failed", "Failed to run command");
        } finally {
          runBtn.disabled = false;
          runBtn.textContent = originalLabel;
        }
      });
      actions = [runBtn, copyBtn];
    }

    const guidance = requiresApproval
      ? t(
          "chat.command.guidanceApproval",
          "This command may be destructive. Approve to let the AI run it, or deny it.",
        )
      : (tool === "suggest" || tool === "suggest_command")
        ? t(
            "chat.command.guidanceRecommendation",
            "The AI recommends running this command. Use Run or Copy.",
          )
        : t(
            "chat.command.guidance",
            "Not run automatically because it may be destructive. Review and run it yourself.",
          );
    const article = h(
      "article",
      {
        class: "card command-suggestion",
        dataset: {
          suggestionId: id,
          ...(requiresApproval ? { requiresApproval: "true" } : {}),
        },
      },
      h(
        "header",
        { class: "card-head" },
        h("span", {
          class: "card-title",
          text: t("chat.command.title", "COMMAND SUGGESTION"),
        }),
        tool ? h("span", { class: "chip", text: tool }) : null,
        model.ts
          ? h("time", { class: "time", text: formatClock(model.ts) })
          : null,
      ),
      h("div", {
        class: "card-question command-question",
        text: guidance,
      }),
      reason
        ? h("div", {
            class: "command-reason",
            text: `${t("chat.command.reason", "Reason")}: ${reason}`,
          })
        : null,
      h(
        "div",
        { class: "command-block" },
        h("pre", { class: "command-text" }, h("code", { text: command })),
        cwd
          ? h("div", {
              class: "command-cwd",
              title: cwd,
              text: `${t("chat.command.workdir", "Working directory")}: ${cwd}`,
            })
          : null,
      ),
      h("div", { class: "card-actions" }, actions),
      status,
      outputWrap,
      errorBox,
    );
    return article;
  }

  addCommandSuggestion(params = {}) {
    const id = String(params.suggestionId || params.id || "");
    if (id && this.commandIds.has(id)) return null;
    if (id) this.commandIds.add(id);
    const card = this.renderCommandSuggestion({
      id,
      command: params.command ?? params.text ?? "",
      cwd: params.cwd || "",
      reason: params.reason || "",
      tool: params.tool || "",
      requiresApproval: Boolean(params.requiresApproval),
      ts: params.ts || "",
    });
    this.resetVirtualParent();
    this.timeline.append(card);
    this.lastChatNode = card;
    this.applyRepeatedHeaderVisibility();
    this.follow();
    return card;
  }

  addApproval(request) {
    const id = String(request.id || "");
    if (!id || this.approvalIds.has(id)) return;
    this.approvalIds.add(id);
    const decide = async (action, buttons) => {
      buttons.forEach((button) => {
        button.disabled = true;
      });
      try {
        if (action === "allowFolder") {
          if (this.onApprovalAllowFolder) {
            await this.onApprovalAllowFolder({
              approvalId: id,
              request,
              folder: String(request.arguments?.folder || ""),
            });
          }
        } else if (this.onApprovalDecide) {
          await this.onApprovalDecide({ approvalId: id, decision: action });
        }
        card.classList.add("resolved");
        const approved = action === "approved" || action === "allowFolder";
        card.querySelector(".card-actions").replaceChildren(
          h("span", {
            class: "resolved-note",
            text: approved
              ? t("approval.approved", "Approved")
              : t("approval.denied", "Denied"),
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
    const approve = h("button", {
      type: "button",
      class: "primary small",
      text: t("approval.approve", "Approve"),
    });
    const deny = h("button", {
      type: "button",
      class: "ghost small",
      text: t("approval.deny", "Deny"),
    });
    const allowFolder =
      request.arguments?.folder && this.onApprovalAllowFolder
        ? h("button", {
            type: "button",
            class: "primary small",
            text: t("approval.allowFolder", "Always Allow Folder"),
          })
        : null;
    const buttons = [approve, deny, ...(allowFolder ? [allowFolder] : [])];
    approve.addEventListener("click", () => decide("approved", buttons));
    deny.addEventListener("click", () => decide("denied", buttons));
    if (allowFolder) {
      allowFolder.addEventListener("click", () =>
        decide("allowFolder", buttons),
      );
    }
    const card = h(
      "article",
      { class: "card approval", dataset: { approvalId: id } },
      h(
        "header",
        { class: "card-head" },
        h("span", {
          class: "card-title",
          text: t("approval.required", "APPROVAL REQUIRED"),
        }),
        request.tool ? h("span", { class: "chip", text: request.tool }) : null,
      ),
      request.reason ? h("div", { class: "card-question", text: request.reason }) : null,
      request.arguments
        ? fold({
            className: "raw",
            title: "🧾",
            tooltip: t("approval.arguments", "Arguments"),
            body: jsonBlock(request.arguments),
          })
        : null,
      h("div", { class: "card-actions" }, approve, allowFolder, deny),
      h("div", { class: "card-error", hidden: true }),
    );
    this.timeline.append(card);
    this.follow();
  }

  addTopicShiftProposal(proposal) {
    const id = String(proposal?.proposalId || "");
    if (!id || this.topicProposalIds.has(id)) return;
    this.topicProposalIds.add(id);
    const title = String(
      proposal?.title || t("chat.topicShift.defaultTitle", "New topic"),
    );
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
            text: accept
              ? t(
                  "chat.topicShift.resolvedChild",
                  "Started child session: {title}",
                ).replace("{title}", title)
              : t(
                  "chat.topicShift.resolvedContinue",
                  "Continuing in this session",
                ),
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
      text: t("chat.topicShift.continueHere", "Continue here"),
    });
    const newSession = h("button", {
      type: "button",
      class: "ghost small",
      text: t("chat.topicShift.newChild", "Start child session"),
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
          title: "📝",
          tooltip: t("chat.kind.prompt", "Prompt"),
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
        h("span", {
          class: "card-title",
          text: t("chat.topicShift.title", "TOPIC SHIFT SUGGESTED"),
        }),
        harness ? h("span", { class: "chip", text: harness }) : null,
        confidence ? h("span", { class: "chip", text: confidence }) : null,
      ),
      h("div", {
        class: "card-question",
        text: t("chat.topicShift.question", "New child session: {title}").replace(
          "{title}",
          title,
        ),
      }),
      h("div", {
        class: "card-guidance",
        text: t(
          "chat.topicShift.guidance",
          "This prompt looks like a new topic, so it has not been sent yet. Continue in this session or branch it into a new child session under this one.",
        ),
      }),
      ...promptPreview,
      h("div", { class: "card-actions" }, continueHere, newSession),
      h("div", { class: "card-error", hidden: true }),
    );
    this.timeline.append(card);
    this.follow();
  }

  follow(force = false) {
    if (force || isNearBottom(this.timeline, 160)) scrollToBottom(this.timeline);
  }
}
