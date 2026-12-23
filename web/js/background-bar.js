// Background run bar under the chat pane.  Pure description helpers plus a
// DOM-reusing controller so per-token updates never rebuild the whole bar
// (keeping preview scroll position and text selection intact).

import { summarizeToolInput, streamDisplayText } from "./chat-model.js";
import { h } from "./dom.js";
import { truncate } from "./format.js";
import { t } from "./i18n.js";

function backgroundProgressText(progress) {
  if (!progress || typeof progress !== "object") return "";
  const intent = String(progress.intent || "").trim();
  const steps = Array.isArray(progress.plan) ? progress.plan : [];
  const current = steps.find(
    (step) => step && String(step.status || "") === "in_progress",
  );
  if (!intent && !current) return "";
  const stepTitle = String(current?.title || "").trim();
  const stepReason = String(current?.reason || "").trim();
  const parts = [];
  if (intent) {
    parts.push(`${t("resources.worker.intent", "Intent")}: ${intent}`);
  }
  if (stepTitle) {
    parts.push(stepReason ? `${stepTitle} (${stepReason})` : stepTitle);
  }
  return parts.join(" · ");
}

export function describeBackgroundRun(run) {
  if (run?.approvalPending) {
    return t("chat.background.approvalPending", "Approval pending");
  }
  const progressText = backgroundProgressText(run?.progress);
  if (progressText) return progressText;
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
    const partial = streamDisplayText(run?.partialText)
      .replace(/\s+/g, " ")
      .trim();
    return partial ? `${label} ${truncate(partial, 60)}` : label;
  }
  if (phase === "thinking") {
    return t("resources.worker.activity.thinking", "Waiting for LLM response…");
  }
  if (phase === "starting") {
    return t("resources.worker.activity.starting", "Starting…");
  }
  return t("chat.background.running", "Running in background…");
}

export function formatBackgroundPreview(run) {
  const text = streamDisplayText(run?.partialText).trim();
  if (text) return text;
  const tool = String(run?.lastTool || "").trim();
  if (tool) {
    const summary = summarizeToolInput(run?.lastArguments ?? "", tool);
    return summary ? `${tool}: ${summary}` : tool;
  }
  return t("chat.background.preview.empty", "Waiting for output…");
}

export class BackgroundBarView {
  constructor({ bar, onTogglePreview = null, onStop = null } = {}) {
    this.bar = bar;
    this.onTogglePreview = onTogglePreview;
    this.onStop = onStop;
    // backgroundId -> { root, statusEl, previewBtn, stopBtn, previewEl }
    this.items = new Map();
    this.runs = [];
    this.openIds = new Set();
    this.cancellingIds = new Set();
    this.framePending = false;
  }

  render(runs = [], { openIds = new Set(), cancellingIds = new Set() } = {}) {
    this.runs = Array.isArray(runs) ? runs : [];
    this.openIds = openIds;
    this.cancellingIds = cancellingIds;
    this.scheduleRender();
  }

  scheduleRender() {
    if (this.framePending) return;
    const raf =
      typeof requestAnimationFrame === "function"
        ? requestAnimationFrame
        : null;
    if (!raf) {
      this.renderNow();
      return;
    }
    this.framePending = true;
    raf(() => {
      this.framePending = false;
      this.renderNow();
    });
  }

  renderNow() {
    const bar = this.bar;
    if (!bar) return;
    const runs = this.runs || [];
    if (runs.length === 0) {
      bar.hidden = true;
      for (const item of this.items.values()) {
        item.root.remove();
      }
      this.items.clear();
      return;
    }
    bar.hidden = false;
    const seen = new Set();
    const ordered = [];
    for (const run of runs) {
      const bgId = String(run?.backgroundId || "");
      if (!bgId) continue;
      seen.add(bgId);
      let item = this.items.get(bgId);
      if (!item) {
        item = this.createItem(bgId);
        this.items.set(bgId, item);
      }
      this.updateItem(item, bgId, run);
      ordered.push(item.root);
    }
    for (const [bgId, item] of [...this.items.entries()]) {
      if (seen.has(bgId)) continue;
      item.root.remove();
      this.items.delete(bgId);
    }
    for (let index = 0; index < ordered.length; index += 1) {
      const root = ordered[index];
      const current =
        bar.children && index < bar.children.length
          ? bar.children[index]
          : null;
      if (current !== root) {
        bar.insertBefore(root, current || null);
      }
    }
  }

  createItem(bgId) {
    const previewBtn = h("button", {
      type: "button",
      class: "small ghost bg-bar-btn",
      text: t("chat.background.preview", "Output"),
      title: t(
        "chat.background.preview.title",
        "Toggle live background output preview",
      ),
    });
    previewBtn.addEventListener("click", () => {
      if (this.onTogglePreview) {
        this.onTogglePreview(bgId);
        return;
      }
      if (this.openIds.has(bgId)) this.openIds.delete(bgId);
      else this.openIds.add(bgId);
      this.scheduleRender();
    });

    const stopBtn = h("button", {
      type: "button",
      class: "small ghost danger bg-bar-btn",
      text: t("chat.background.stop", "Stop"),
      title: t("chat.background.stop.title", "Stop this background task"),
    });
    stopBtn.addEventListener("click", async () => {
      if (this.cancellingIds.has(bgId) || stopBtn.disabled) return;
      stopBtn.disabled = true;
      stopBtn.textContent = t("chat.background.stopping", "Stopping…");
      if (this.onStop) {
        try {
          await this.onStop(bgId);
        } catch {
          // The app callback restores state and reports errors.
        }
      }
    });

    const statusEl = h("span", { class: "bg-bar-status" });
    const row = h(
      "div",
      { class: "bg-bar-row" },
      h("span", { class: "bg-bar-spinner", "aria-hidden": "true" }),
      h("span", { class: "chip tiny-chip bg-bar-id", text: bgId }),
      statusEl,
      h("div", { class: "bg-bar-actions" }, previewBtn, stopBtn),
    );
    const previewEl = h("pre", { class: "bg-bar-preview mono" });
    previewEl.hidden = true;
    const root = h("div", { class: "bg-bar-item" }, row, previewEl);
    return { root, statusEl, previewBtn, stopBtn, previewEl };
  }

  updateItem(item, bgId, run) {
    const statusText = describeBackgroundRun(run);
    if (item.statusEl.textContent !== statusText) {
      item.statusEl.textContent = statusText;
    }
    if (item.statusEl.getAttribute("title") !== statusText) {
      item.statusEl.setAttribute("title", statusText);
    }

    const isOpen = this.openIds.has(bgId);
    const previewLabel = isOpen
      ? t("chat.background.hide", "Hide")
      : t("chat.background.preview", "Output");
    if (item.previewBtn.textContent !== previewLabel) {
      item.previewBtn.textContent = previewLabel;
    }
    item.previewEl.hidden = !isOpen;

    const previewText = formatBackgroundPreview(run);
    if (item.previewEl.textContent !== previewText) {
      const stick =
        item.previewEl.scrollHeight -
          item.previewEl.scrollTop -
          item.previewEl.clientHeight <
        24;
      item.previewEl.textContent = previewText;
      if (stick) item.previewEl.scrollTop = item.previewEl.scrollHeight;
    }

    const stopping = this.cancellingIds.has(bgId);
    item.stopBtn.disabled = stopping;
    const stopLabel = stopping
      ? t("chat.background.stopping", "Stopping…")
      : t("chat.background.stop", "Stop");
    if (item.stopBtn.textContent !== stopLabel) {
      item.stopBtn.textContent = stopLabel;
    }
  }
}
