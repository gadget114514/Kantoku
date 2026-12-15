// Small formatting helpers shared by the header, the trees and the chat view.

export function formatTokens(value) {
  const number = Number(value) || 0;
  const magnitude = Math.abs(number);
  if (magnitude < 1000) return String(number);
  if (magnitude < 1000000) return `${(number / 1000).toFixed(1)}k`;
  if (magnitude < 1000000000) return `${(number / 1000000).toFixed(2)}M`;
  return `${(number / 1000000000).toFixed(2)}B`;
}

export function formatCost(value) {
  const number = Number(value) || 0;
  if (number > 0 && number < 0.01) return `$${number.toFixed(4)}`;
  return `$${number.toFixed(2)}`;
}

// Cache hit ratio: cached prompt tokens over all prompt tokens.  cacheWrite
// tokens are the tokens that were written into the cache, so they count as
// prompt tokens that were not served from it.
export function cacheRate(totals) {
  if (!totals) return 0;
  const read = Number(totals.cacheReadTokens) || 0;
  const input = Number(totals.inputTokens) || 0;
  const write = Number(totals.cacheWriteTokens) || 0;
  const denominator = read + input + write;
  if (denominator <= 0) return 0;
  return Math.round((read / denominator) * 100);
}

export function contextUsed(totals) {
  if (!totals) return 0;
  return Number(totals.totalTokens) || 0;
}

export function basename(path) {
  const text = String(path || "").replace(/[\\/]+$/, "");
  const cut = Math.max(text.lastIndexOf("/"), text.lastIndexOf("\\"));
  return cut >= 0 ? text.slice(cut + 1) : text;
}

export function codePointLength(text) {
  return Array.from(String(text ?? "")).length;
}

export function sliceCodePoints(text, start, end) {
  return Array.from(String(text ?? "")).slice(start, end).join("");
}

export function shortenPath(path, max = 42) {
  const text = String(path || "");
  if (!(max > 0)) return "";
  const chars = Array.from(text);
  if (chars.length <= max) return text;
  const tail = chars.slice(chars.length - (max - 1)).join("");
  return `…${tail}`;
}

export function relativeTime(iso) {
  if (!iso) return "";
  const then = Date.parse(iso);
  if (Number.isNaN(then)) return "";
  const seconds = Math.max(0, (Date.now() - then) / 1000);
  if (seconds < 45) return "just now";
  if (seconds < 3600) return `${Math.round(seconds / 60)}m ago`;
  if (seconds < 86400) return `${Math.round(seconds / 3600)}h ago`;
  if (seconds < 86400 * 7) return `${Math.round(seconds / 86400)}d ago`;
  const date = new Date(then);
  return `${date.getMonth() + 1}/${date.getDate()}`;
}

export function formatClock(iso) {
  if (!iso) return "";
  const date = new Date(iso);
  if (Number.isNaN(date.getTime())) return "";
  return `${String(date.getHours()).padStart(2, "0")}:${String(date.getMinutes()).padStart(2, "0")}`;
}

export function formatTimestamp(iso) {
  if (!iso) return "–";
  const date = new Date(iso);
  if (Number.isNaN(date.getTime())) return String(iso);
  const pad = (value) => String(value).padStart(2, "0");
  return `${date.getFullYear()}-${pad(date.getMonth() + 1)}-${pad(date.getDate())} ${pad(date.getHours())}:${pad(date.getMinutes())}`;
}

export function formatFileSize(value) {
  const bytes = Number(value) || 0;
  if (bytes < 1024) return `${bytes} B`;
  if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`;
  if (bytes < 1024 * 1024 * 1024) return `${(bytes / (1024 * 1024)).toFixed(1)} MB`;
  return `${(bytes / (1024 * 1024 * 1024)).toFixed(2)} GB`;
}

export function clamp(value, minimum, maximum) {
  return Math.min(maximum, Math.max(minimum, value));
}

export function truncate(text, max = 80) {
  const value = String(text ?? "").replace(/\s+/g, " ").trim();
  if (!(max > 0)) return "";
  const chars = Array.from(value);
  return chars.length > max ? `${chars.slice(0, max - 1).join("")}…` : value;
}

export function naturalCompare(a, b) {
  return String(a).localeCompare(String(b), undefined, { numeric: true });
}

export function percent(value, total) {
  if (!total) return 0;
  return clamp(Math.round((Number(value) / Number(total)) * 100), 0, 100);
}
