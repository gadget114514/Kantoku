// Converts raw Session entries (RPC session.read) into renderable models for
// the chat timeline.  Pure: no DOM access, so it is easy to test.

import { truncate } from "./format.js";

function stringify(value) {
  if (value == null) return "";
  if (typeof value === "string") return value;
  try {
    return JSON.stringify(value, null, 2);
  } catch {
    return String(value);
  }
}

function textFromBlocks(value) {
  if (typeof value === "string") return value;
  if (Array.isArray(value)) {
    return value
      .map((block) => {
        if (typeof block === "string") return block;
        if (block && typeof block === "object") {
          if (typeof block.text === "string") return block.text;
          if (typeof block.content === "string") return block.content;
        }
        return "";
      })
      .filter(Boolean)
      .join("\n");
  }
  return stringify(value);
}

export function normalizeContent(content) {
  if (content == null) return [];
  if (typeof content === "string") return [{ type: "text", text: content }];
  if (Array.isArray(content)) {
    const blocks = [];
    for (const item of content) {
      if (typeof item === "string") {
        blocks.push({ type: "text", text: item });
        continue;
      }
      if (!item || typeof item !== "object") {
        blocks.push({ type: "text", text: String(item) });
        continue;
      }
      const type = String(item.type || "");
      if (type === "text" || type === "input_text" || type === "output_text") {
        blocks.push({ type: "text", text: String(item.text ?? "") });
      } else if (type === "tool_use" || type === "tool_call") {
        blocks.push({
          type: "tool",
          name: String(item.name || item.tool || "tool"),
          input: item.input ?? item.arguments ?? {},
          id: item.id || item.tool_use_id || "",
        });
      } else if (type === "tool_result" || type === "tool_response") {
        blocks.push({
          type: "tool_result",
          name: String(item.name || item.tool || item.tool_use_id || "result"),
          text: textFromBlocks(item.content ?? item.output ?? item.result),
          error: Boolean(item.is_error || item.isError),
        });
      } else if (type === "thinking" || type === "reasoning") {
        blocks.push({
          type: "thinking",
          text: String(item.thinking ?? item.text ?? ""),
        });
      } else if (type === "image") {
        blocks.push({ type: "image", media: String(item.media_type || "image") });
      } else {
        blocks.push({ type: "json", value: item });
      }
    }
    return blocks;
  }
  if (typeof content === "object") {
    if (Array.isArray(content.blocks)) return normalizeContent(content.blocks);
    if (typeof content.text === "string") return [{ type: "text", text: content.text }];
    return [{ type: "json", value: content }];
  }
  return [{ type: "text", text: String(content) }];
}

export function roleLabel(role) {
  switch (String(role || "")) {
    case "user":
      return "User";
    case "assistant":
      return "Supervisor";
    case "tool":
      return "Tool";
    case "system":
      return "System";
    case "worker":
      return "Worker";
    default:
      return role ? String(role) : "Assistant";
  }
}

const THINK_TAG_RE = /<\/?(?:think|thinking)(?::[A-Za-z0-9_.-]+)?\s*>/gi;
const CLOSING_THINK_TAG_RE = /<\/think(?:ing)?(?::[^>\s]+)?\s*>/gi;
const OPENING_THINK_TAG_RE = /^<think(?:ing)?(?::[^>\s]+)?\s*>/i;

// Reasoning models occasionally leak a closing marker such as
// "</think:6124c78e>" (or full <think>...</think> blocks) into message text.
// Strip the markers from answer text and recover the leading reasoning.
export function stripThinkTags(text) {
  return String(text ?? "").replace(THINK_TAG_RE, "");
}

export function splitAssistantReasoning(text) {
  const raw = String(text ?? "");
  let lastClosing = null;
  const closing = new RegExp(CLOSING_THINK_TAG_RE.source, "gi");
  for (let match; (match = closing.exec(raw));) {
    lastClosing = match;
  }
  if (!lastClosing) {
    return { reasoning: "", text: stripThinkTags(raw) };
  }
  return {
    reasoning: stripThinkTags(
      raw.slice(0, lastClosing.index),
    ).trim(),
    text: stripThinkTags(
      raw.slice(lastClosing.index + lastClosing[0].length),
    ).trim(),
  };
}

// Text shown while a response is streaming: once a reasoning block closes,
// only the final answer is rendered.
export function streamDisplayText(text) {
  const raw = String(text ?? "");
  if (!/<\/think(?:ing)?(?::[^>\s]+)?\s*>/i.test(raw)) {
    if (OPENING_THINK_TAG_RE.test(raw.trimStart())) return "";
    return stripThinkTags(raw);
  }
  return splitAssistantReasoning(raw).text;
}

function assistantBlocks(rawBlocks) {
  const blocks = [];
  for (const block of rawBlocks) {
    if (
      block.type !== "text" ||
      !/<\/?think(?:ing)?(?::|\s|>)/i.test(String(block.text || ""))
    ) {
      blocks.push(block);
      continue;
    }
    const { reasoning, text } = splitAssistantReasoning(block.text);
    if (reasoning) blocks.push({ type: "thinking", text: reasoning });
    if (text || !reasoning) blocks.push({ type: "text", text });
  }
  return blocks;
}

function isToolMarkerText(text) {
  const value = String(text || "").trimStart();
  return (
    /^\[tool calls?:/i.test(value) ||
    /^\[tool call[\s:]/i.test(value) ||
    /^\[tool result[\s:]/i.test(value)
  );
}

// Older background completion logs only carry the rendered
// [BACKGROUND TASK COMPLETED] body, without the structured extra fields.
function parseBackgroundContent(content) {
  const raw = String(content ?? "").replace(/\r\n?/g, "\n");
  const header = raw.match(/^\s*\[BACKGROUND TASK COMPLETED\]\s*/);
  const rest = header ? raw.slice(header[0].length) : raw;
  const resultMarker = rest.indexOf("\n\nresult:");
  const metaText = resultMarker >= 0 ? rest.slice(0, resultMarker) : rest;
  let text = "";
  if (resultMarker >= 0) {
    text = rest
      .slice(resultMarker + "\n\nresult:".length)
      .replace(/^\n/, "")
      .replace(/^[ \t]/, "");
    if (text.trim() === "(no text)") text = "";
  }
  const meta = {};
  for (const line of metaText.split("\n")) {
    const match = line.match(/^(id|status|error):\s?(.*)$/);
    if (match) meta[match[1]] = match[2].trim();
  }
  return { meta, text };
}

function messageModel(entry) {
  const role = String(entry.role || "assistant");
  const normalized = normalizeContent(entry.content);
  const blocks =
    role === "assistant" || role === "worker"
      ? assistantBlocks(normalized)
      : normalized;
  const rawModel = entry.model || "";
  const formattedModel =
    rawModel && entry.provider && !String(rawModel).includes("/")
      ? `${entry.provider}/${rawModel}`
      : rawModel;
  const hasText = blocks.some(
    (block) => block.type === "text" && String(block.text || "").trim(),
  );
  const hasToolBlocks = blocks.some(
    (block) => block.type === "tool" || block.type === "tool_result",
  );
  const toolMarker = isToolMarkerText(
    blocks
      .filter((block) => block.type === "text")
      .map((block) => block.text)
      .join("\n"),
  );
  const category =
    toolMarker || (!hasText && hasToolBlocks)
      ? "activity"
      : role === "user"
        ? "prompt"
        : role === "assistant" && hasText
          ? "chat"
          : "activity";
  return {
    kind: "message",
    category,
    id: entry.id || "",
    role,
    roleLabel: roleLabel(role),
    blocks,
    model: formattedModel,
    usage: entry.usage || null,
    ts: entry.ts || "",
    text: blocks
      .filter((block) => block.type === "text")
      .map((block) => block.text)
      .join("\n"),
  };
}

export function entryToModel(entry) {
  if (!entry || typeof entry !== "object") return { kind: "unknown", value: entry };
  const type = String(entry.type || "message");
  switch (type) {
    case "message":
      return messageModel(entry);
    case "session_input": {
      const port = String(entry.port || "");
      const fromSession = String(entry.fromSession || "");
      const contentText = textFromBlocks(entry.content);
      if (port === "background") {
        const parsed = parseBackgroundContent(contentText);
        return {
          kind: "background_result",
          id: entry.id || "",
          ts: entry.ts || "",
          backgroundId: String(
            entry.backgroundId ||
              parsed.meta.id ||
              fromSession.replace(/^background:/, "") ||
              "",
          ),
          status: String(entry.status || parsed.meta.status || "completed"),
          error: String(entry.error || parsed.meta.error || ""),
          text: entry.text || parsed.text,
        };
      }
      if (
        port === "in.children" ||
        port === "children" ||
        port === "parent_summary"
      ) {
        return {
          kind: "session_relay",
          direction: port === "parent_summary" ? "from_parent" : "from_child",
          id: entry.id || "",
          ts: entry.ts || "",
          fromSession,
          port,
          version: entry.version || 0,
          text: contentText,
        };
      }
      return {
        kind: "input",
        id: entry.id || "",
        ts: entry.ts || "",
        text: contentText,
        fromSession,
        port,
        version: entry.version || 0,
      };
    }
    case "session_output":
      return {
        kind: "output",
        id: entry.id || "",
        ts: entry.ts || "",
        output: entry.output,
        version: entry.version || 0,
      };
    case "compaction":
      return {
        kind: "notice",
        tone: "compaction",
        title: "Context compacted",
        text: String(entry.summary || ""),
        meta: entry.tokensBefore ? `${entry.tokensBefore} tokens before` : "",
        ts: entry.ts || "",
      };
    case "branch_summary":
      return {
        kind: "notice",
        tone: "branch",
        title: "Branch summary",
        text: String(entry.summary || ""),
        meta: entry.fromSession ? `from ${entry.fromSession}` : "",
        ts: entry.ts || "",
      };
    case "model_change":
      return {
        kind: "notice",
        tone: "model",
        title: "Model changed",
        text: String(entry.model || ""),
        meta: entry.reasoning || "",
        ts: entry.ts || "",
      };
    case "harness_change":
      return {
        kind: "harness",
        id: entry.id || "",
        previous: String(entry.previous || ""),
        harness: String(entry.harness || ""),
        reason: String(entry.reason || ""),
        ts: entry.ts || "",
      };
    case "command_suggestion":
      return {
        kind: "command_suggestion",
        id: entry.id || "",
        command: String(entry.command || ""),
        cwd: String(entry.cwd || entry.workdir || ""),
        reason: String(entry.reason || ""),
        tool: String(entry.tool || ""),
        requiresApproval: Boolean(entry.requiresApproval),
        ts: entry.ts || "",
      };
    case "command_decision":
      return {
        kind: "command_decision",
        id: entry.id || "",
        suggestionId: String(entry.suggestionId || ""),
        decision: String(entry.decision || ""),
        ts: entry.ts || "",
      };
    case "agent_error":
      return {
        kind: "notice",
        tone: "error",
        id: entry.id || "",
        title: "Error",
        text: String(entry.message || entry.error || ""),
        meta: String(entry.errorClass || ""),
        ts: entry.ts || "",
      };
    case "usage":
      return {
        kind: "usage",
        id: entry.id || "",
        role: entry.role || "",
        usage: entry.usage || {},
        ts: entry.ts || "",
      };
    case "label":
      return {
        kind: "notice",
        tone: "label",
        title: "Label",
        text: String(entry.note || ""),
        meta: entry.targetId || "",
        ts: entry.ts || "",
      };
    case "task_link":
      return {
        kind: "notice",
        tone: "task",
        title: `Task ${entry.action || "linked"}`,
        text: String(entry.taskId || ""),
        meta: entry.note || "",
        ts: entry.ts || "",
      };
    case "context_edit":
      return {
        kind: "notice",
        tone: "edit",
        title: entry.exclude ? "Context pruned" : "Context edited",
        text: String(entry.targetId || ""),
        meta: "",
        ts: entry.ts || "",
      };
    case "project_move":
      return {
        kind: "notice",
        tone: "move",
        title: "Moved group",
        text: `${entry.fromProject || "(workspace)"} → ${entry.toProject || "(workspace)"}`,
        meta: entry.actor || "",
        ts: entry.ts || "",
      };
    case "parent_change":
      return {
        kind: "notice",
        tone: "move",
        title: "Parent changed",
        text: `${entry.fromParent || "(root)"} → ${entry.toParent || "(root)"}`,
        meta: entry.actor || "",
        ts: entry.ts || "",
      };
    default:
      return {
        kind: "json",
        type,
        title: type.replace(/_/g, " "),
        value: entry,
        ts: entry.ts || "",
      };
  }
}

export function modelsForEntries(entries) {
  return (entries || []).map(entryToModel);
}

export function summarizeToolInput(input, toolName = "") {
  if (input == null) return "";
  let value = input;
  if (typeof value === "string") {
    const trimmed = value.trim();
    if (!trimmed) return "";
    if (
      (trimmed.startsWith("{") && trimmed.endsWith("}")) ||
      (trimmed.startsWith("[") && trimmed.endsWith("]"))
    ) {
      try {
        value = JSON.parse(trimmed);
      } catch {
        return truncate(trimmed, 140);
      }
    } else {
      return truncate(trimmed, 140);
    }
  }
  if (typeof value !== "object" || value === null || Array.isArray(value)) {
    return truncate(String(value), 120);
  }
  const keys = Object.keys(value);
  if (keys.length === 0) return "";
  const name = String(toolName || "").trim().toLowerCase();
  const pick = (...candidates) => {
    for (const key of candidates) {
      const candidate = value[key];
      if (candidate == null) continue;
      const text =
        typeof candidate === "string" ? candidate : JSON.stringify(candidate);
      if (String(text).trim()) return String(text);
    }
    return "";
  };
  const commandTools = ["bash", "exec", "shell", "command", "cmd", "powershell", "run"];
  if (commandTools.includes(name)) {
    return truncate(
      pick("command", "cmd", "script", "code", "input"),
      160,
    );
  }
  if (name === "mcp") {
    const action = pick("action");
    const target = pick("name", "server", "tool");
    const endpoint = pick("command", "url", "pipe");
    if (action && target) {
      return truncate(
        `${action} ${target}${endpoint ? ` (${endpoint})` : ""}`,
        160,
      );
    }
    if (target) return truncate(target, 160);
    if (action) return truncate(`${action} ${endpoint}`.trim(), 160);
    if (endpoint) return truncate(endpoint, 160);
  }
  if (name.startsWith("mcp__")) {
    const tool = name.split("__").slice(2).join("__") || name;
    const detail = pick(
      "command",
      "cmd",
      "path",
      "file",
      "query",
      "pattern",
      "url",
      "text",
      "root",
      "cwd",
    );
    return truncate(detail ? `${tool}: ${detail}` : tool, 160);
  }
  if (["mcp_enable", "mcp_disable", "mcp_register"].includes(name)) {
    return truncate(pick("server", "name", "command", "url", "pipe"), 160);
  }
  if (["read", "write", "edit", "delete", "remove", "mkdir", "list_dir"].includes(name)) {
    const path = pick("path", "file", "dir", "directory");
    if (path) {
      if (name === "read") {
        const start = pick("start_line");
        const end = pick("end_line");
        if (start || end) return truncate(`${path} (${start || "1"}-${end || ""})`, 140);
      }
      return truncate(path, 140);
    }
  }
  if (name === "session") {
    const action = pick("action");
    const target = pick("targetId", "id", "sessionId", "title", "name");
    if (action && target) return truncate(`${action} ${target}`, 120);
    if (action) return truncate(action, 120);
  }
  if (["memory", "query", "search", "skill_load", "skill"].includes(name)) {
    const query = pick("query", "text", "q", "pattern", "name", "skill");
    if (query) return truncate(query, 120);
  }
  if (name === "progress") {
    const action = pick("action");
    const intent = pick("intent");
    const step = pick("stepId");
    const status = pick("status");
    const reason = pick("reason");
    const detail =
      intent || [step, status].filter(Boolean).join(" ") || reason;
    if (action && detail) return truncate(`${action} ${detail}`, 160);
    if (detail) return truncate(detail, 160);
    if (action) return truncate(action, 160);
  }
  for (const key of [
    "command",
    "path",
    "url",
    "query",
    "text",
    "name",
    "title",
    "id",
    "action",
  ]) {
    if (value[key] != null) return truncate(`${key}: ${value[key]}`, 140);
  }
  const parts = keys.slice(0, 3).map((key) => {
    const candidate = value[key];
    const text =
      typeof candidate === "string" ? candidate : JSON.stringify(candidate);
    return `${key}: ${text}`;
  });
  return truncate(parts.join(" · "), 140);
}

export function usageSummary(usage) {
  if (!usage || typeof usage !== "object") return "";
  const parts = [];
  if (usage.inputTokens) parts.push(`in ${usage.inputTokens}`);
  if (usage.outputTokens) parts.push(`out ${usage.outputTokens}`);
  if (usage.cacheReadTokens) parts.push(`cache ${usage.cacheReadTokens}`);
  if (usage.totalTokens) parts.push(`total ${usage.totalTokens}`);
  return parts.join(" · ");
}
