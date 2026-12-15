import { sliceCodePoints } from "./format.js";

// Sanitizing Markdown renderer.
//
// Everything is HTML-escaped first and only a fixed set of Markdown constructs
// is re-introduced afterwards, so worker output and any other external text can
// never inject markup (design 7.3, "Markdown 描画時はサニタイズ").  Raw HTML in
// the source is therefore shown literally instead of being interpreted.

const HTML_ESCAPES = {
  "&": "&amp;",
  "<": "&lt;",
  ">": "&gt;",
  '"': "&quot;",
  "'": "&#39;",
};

export function escapeHtml(value) {
  return String(value ?? "").replace(/[&<>"']/g, (character) => HTML_ESCAPES[character]);
}

function renderInline(escaped) {
  return escaped
    .replace(/`([^`\n]+)`/g, "<code>$1</code>")
    .replace(/\*\*([^*\n]+)\*\*/g, "<strong>$1</strong>")
    .replace(/__([^_\n]+)__/g, "<strong>$1</strong>")
    .replace(/~~([^~\n]+)~~/g, "<del>$1</del>")
    .replace(/(^|[^*])\*([^*\n]+)\*/g, "$1<em>$2</em>")
    .replace(/\[([^\]\n]+)\]\(([^)\s]+)\)/g, (match, label, url) => {
      // External navigation is forbidden by the host, so links are rendered as
      // inert text: the label plus the URL for copying.
      if (!/^(https?:\/\/|mailto:)/i.test(url)) return label;
      return `<span class="md-link">${label}</span><span class="md-url">${url}</span>`;
    });
}

function extractFences(source) {
  const lines = source.split("\n");
  const kept = [];
  const blocks = [];
  for (let index = 0; index < lines.length; index += 1) {
    const line = lines[index];
    const open = line.match(/^[ \t]*(`{3,}|~{3,})(.*)$/);
    if (!open) {
      kept.push(line);
      continue;
    }
    const fence = open[1];
    const info = open[2].trim();
    const character = fence[0];
    const closing = new RegExp(`^[ \\t]*${character}{${fence.length},}[ \\t]*$`);
    const body = [];
    index += 1;
    while (index < lines.length && !closing.test(lines[index])) {
      body.push(lines[index]);
      index += 1;
    }
    blocks.push({ info, body: body.join("\n") });
    kept.push(`\u0000CODE${blocks.length - 1}\u0000`);
  }
  return { lines: kept, blocks };
}

function renderCodeBlock(block) {
  const language = escapeHtml(sliceCodePoints(block.info.split(/\s+/)[0] || "text", 0, 24));
  const body = escapeHtml(block.body);
  return (
    `<div class="code-block">` +
    `<div class="code-head"><span class="code-lang">${language}</span>` +
    `<button type="button" class="code-copy" data-copy>Copy</button></div>` +
    `<pre><code>${body}</code></pre>` +
    `</div>`
  );
}

function isTableSeparator(line) {
  return /^[ \t]*\|?[ \t]*:?-{2,}:?[ \t]*(\|[ \t]*:?-{2,}:?[ \t]*)+\|?[ \t]*$/.test(line);
}

function splitTableRow(line) {
  let row = line.trim();
  if (row.startsWith("|")) row = row.slice(1);
  if (row.endsWith("|")) row = row.slice(0, -1);
  return row.split("|").map((cell) => cell.trim());
}

export function renderMarkdown(source) {
  const text = String(source ?? "")
    .replace(/\u0000/g, "")
    .replace(/\r\n?/g, "\n");
  const { lines, blocks: codeBlocks } = extractFences(text);

  const output = [];
  let paragraph = [];
  let listType = null;
  let listItems = [];

  const flushParagraph = () => {
    if (paragraph.length === 0) return;
    const body = renderInline(escapeHtml(paragraph.join("\n"))).replace(/\n/g, "<br>");
    output.push(`<p>${body}</p>`);
    paragraph = [];
  };

  const flushList = () => {
    if (listType === null) return;
    output.push(`<${listType} class="md-list">${listItems.join("")}</${listType}>`);
    listType = null;
    listItems = [];
  };

  const flushAll = () => {
    flushParagraph();
    flushList();
  };

  for (let index = 0; index < lines.length; index += 1) {
    const line = lines[index];
    const code = line.match(/^\u0000CODE(\d+)\u0000$/);
    if (code) {
      flushAll();
      output.push(`\u0000CODE${code[1]}\u0000`);
      continue;
    }
    if (line.trim() === "") {
      flushAll();
      continue;
    }

    const heading = line.match(/^(#{1,6})[ \t]+(.+)$/);
    if (heading) {
      flushAll();
      const level = heading[1].length;
      output.push(`<h${level}>${renderInline(escapeHtml(heading[2].trim()))}</h${level}>`);
      continue;
    }

    if (/^[ \t]*([-*_])(?:[ \t]*\1){2,}[ \t]*$/.test(line)) {
      flushAll();
      output.push("<hr>");
      continue;
    }

    if (/^[ \t]*>/.test(line)) {
      flushAll();
      const quote = [];
      while (index < lines.length && /^[ \t]*>/.test(lines[index])) {
        quote.push(lines[index].replace(/^[ \t]*>[ \t]?/, ""));
        index += 1;
      }
      index -= 1;
      output.push(`<blockquote>${renderMarkdown(quote.join("\n"))}</blockquote>`);
      continue;
    }

    if (line.includes("|") && index + 1 < lines.length && isTableSeparator(lines[index + 1])) {
      flushAll();
      const header = splitTableRow(line);
      const rows = [];
      index += 2;
      while (index < lines.length && lines[index].includes("|") && lines[index].trim() !== "") {
        rows.push(splitTableRow(lines[index]));
        index += 1;
      }
      index -= 1;
      const head = header
        .map((cell) => `<th>${renderInline(escapeHtml(cell))}</th>`)
        .join("");
      const body = rows
        .map(
          (row) =>
            `<tr>${row
              .map((cell) => `<td>${renderInline(escapeHtml(cell))}</td>`)
              .join("")}</tr>`,
        )
        .join("");
      output.push(
        `<div class="table-wrap"><table><thead><tr>${head}</tr></thead><tbody>${body}</tbody></table></div>`,
      );
      continue;
    }

    const item = line.match(/^([ \t]*)([-*+]|\d+[.)])[ \t]+(.*)$/);
    if (item) {
      flushParagraph();
      const type = /\d/.test(item[2]) ? "ol" : "ul";
      if (listType !== null && listType !== type) flushList();
      listType = type;
      const indent = item[1].replace(/\t/g, "  ").length;
      const depth = Math.min(3, Math.floor(indent / 2));
      listItems.push(
        `<li class="depth-${depth}">${renderInline(escapeHtml(item[3]))}</li>`,
      );
      continue;
    }

    paragraph.push(line);
  }
  flushAll();

  return output
    .join("\n")
    .replace(/\u0000CODE(\d+)\u0000/g, (match, index) =>
      renderCodeBlock(codeBlocks[Number(index)] || { info: "", body: "" }),
    );
}

// One-line plain text for summaries (<details> headers, notifications).
export function markdownToText(source, max = 120) {
  const text = String(source ?? "")
    .replace(/\r\n?/g, "\n")
    .replace(/```[\s\S]*?```/g, " [code] ")
    .replace(/`([^`]+)`/g, "$1")
    .replace(/!\[[^\]]*\]\([^)]*\)/g, "")
    .replace(/\[([^\]]+)\]\([^)]*\)/g, "$1")
    .replace(/[#>*_~|-]+/g, " ")
    .replace(/\s+/g, " ")
    .trim();
  if (!(max > 0)) return "";
  const chars = Array.from(text);
  return chars.length > max ? `${chars.slice(0, max - 1).join("")}…` : text;
}
