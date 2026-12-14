#!/usr/bin/env node
// Read-only helper for the Kantoku session graph (see SKILL.md).
// Usage:
//   node session-graph.mjs status [--json]
//   node session-graph.mjs latest
//   node session-graph.mjs input <sessionId> [--json]
//   node session-graph.mjs summary <sessionId> [--limit 12] [--chars 800] [--json]
// Options before the command: --data-dir <dir> (default: <cwd>/.kantoku,
// or KANTOKU_DATA_DIR).

import fs from "node:fs";
import path from "node:path";

const argv = process.argv.slice(2);
let dataDirArg = process.env.KANTOKU_DATA_DIR || "";
const rest = [];
for (let i = 0; i < argv.length; i += 1) {
  const arg = argv[i];
  if (arg === "--data-dir") {
    dataDirArg = argv[i + 1] || "";
    i += 1;
    continue;
  }
  if (arg.startsWith("--data-dir=")) {
    dataDirArg = arg.slice("--data-dir=".length);
    continue;
  }
  rest.push(arg);
}

const command = rest[0] || "status";
const positional = [];
const flags = {};
for (let i = 1; i < rest.length; i += 1) {
  const arg = rest[i];
  if (!arg.startsWith("--")) {
    positional.push(arg);
    continue;
  }
  const eq = arg.indexOf("=");
  if (eq >= 0) {
    flags[arg.slice(2, eq)] = arg.slice(eq + 1);
  } else if (rest[i + 1] && !rest[i + 1].startsWith("--")) {
    flags[arg.slice(2)] = rest[i + 1];
    i += 1;
  } else {
    flags[arg.slice(2)] = true;
  }
}

const dataDir = dataDirArg
  ? path.resolve(dataDirArg)
  : path.join(process.cwd(), ".kantoku");
const graphPath = path.join(dataDir, "graph.json");
const sessionsDir = path.join(dataDir, "sessions");
const jsonOut = Boolean(flags.json);
const limit = Math.max(1, Number(flags.limit) || 12);
const chars = Math.max(120, Number(flags.chars) || 800);

function fail(message) {
  console.error(message);
  process.exit(1);
}

function readGraph() {
  if (!fs.existsSync(graphPath)) {
    fail(
      `graph.json not found: ${graphPath}\n` +
        `Run this from the workspace root (which contains .kantoku/) or pass --data-dir <dir>.`,
    );
  }
  const text = fs.readFileSync(graphPath, "utf8");
  try {
    return JSON.parse(text);
  } catch (error) {
    fail(`graph.json is not valid JSON (is the GUI writing it?): ${error.message}`);
  }
}

function transcriptNames() {
  if (!fs.existsSync(sessionsDir)) return [];
  return fs
    .readdirSync(sessionsDir)
    .filter((name) => name.endsWith(".jsonl"))
    .map((name) => {
      const file = path.join(sessionsDir, name);
      const stat = fs.statSync(file);
      return { name, file, mtimeMs: stat.mtimeMs };
    });
}

function transcriptPath(sessionId) {
  if (!sessionId) fail("a session id is required");
  const matches = transcriptNames().filter((item) => item.name.includes(sessionId));
  if (matches.length === 0) {
    fail(`session transcript not found for ${sessionId} under ${sessionsDir}`);
  }
  const exact = matches.find(
    (item) =>
      item.name.endsWith(`_${sessionId}.jsonl`) || item.name === `${sessionId}.jsonl`,
  );
  return (exact || matches[0]).file;
}

function readTranscript(sessionId) {
  const file = transcriptPath(sessionId);
  const entries = fs
    .readFileSync(file, "utf8")
    .split(/\r?\n/)
    .filter((line) => line.trim().length > 0)
    .map((line) => {
      try {
        return JSON.parse(line);
      } catch {
        return null;
      }
    })
    .filter(Boolean);
  const header = entries.find((entry) => entry.type === "session") || {};
  return {
    file,
    header,
    entries,
    inputs: entries.filter((entry) => entry.type === "session_input"),
    outputs: entries.filter((entry) => entry.type === "session_output"),
  };
}

function textOf(content) {
  if (content == null) return "";
  if (typeof content === "string") return content;
  if (Array.isArray(content)) {
    return content
      .map((block) => {
        if (typeof block === "string") return block;
        if (block && typeof block === "object") {
          return block.text ?? block.content ?? JSON.stringify(block);
        }
        return String(block);
      })
      .join("\n");
  }
  if (typeof content === "object") return JSON.stringify(content);
  return String(content);
}

function oneLine(value, max = 300) {
  const text = typeof value === "string" ? value : JSON.stringify(value);
  const flat = String(text ?? "").replace(/\s+/g, " ").trim();
  return flat.length > max ? `${flat.slice(0, max)}…` : flat;
}

function nodeLabel(node) {
  return `${node.sessionId} (${node.purpose || "untitled"})`;
}

function latestOutputValue(node, port) {
  const stored = node?.outValues?.[port];
  if (!stored) return null;
  return stored;
}

function latestInputValue(node, port) {
  const list = node?.inValues?.[port];
  if (!Array.isArray(list) || list.length === 0) return null;
  return list[list.length - 1];
}

function parseEdge(edge, side) {
  const ref = String(edge[side] || "");
  const marker = ".out.";
  const inMarker = ".in.";
  if (side === "from") {
    const index = ref.indexOf(marker);
    if (index < 0) return { sessionId: ref, port: "" };
    return { sessionId: ref.slice(0, index), port: ref.slice(index + marker.length) };
  }
  const index = ref.indexOf(inMarker);
  if (index < 0) return { sessionId: ref, port: "" };
  return { sessionId: ref.slice(0, index), port: ref.slice(index + inMarker.length) };
}

function describeNode(node, graph) {
  const inputs = Object.entries(node.inValues || {}).map(([port, list]) => ({
    port,
    latest: list[list.length - 1] || null,
    count: list.length,
  }));
  const outputs = Object.entries(node.outValues || {}).map(([port, value]) => ({
    port,
    ...value,
  }));
  const incoming = (graph.edges || [])
    .filter((edge) => parseEdge(edge, "to").sessionId === node.sessionId)
    .map((edge) => ({
      from: parseEdge(edge, "from").sessionId,
      fromPort: parseEdge(edge, "from").port,
      toPort: parseEdge(edge, "to").port,
      when: edge.when,
    }));
  const outgoing = (graph.edges || [])
    .filter((edge) => parseEdge(edge, "from").sessionId === node.sessionId)
    .map((edge) => ({
      to: parseEdge(edge, "to").sessionId,
      fromPort: parseEdge(edge, "from").port,
      toPort: parseEdge(edge, "to").port,
      when: edge.when,
    }));
  return {
    sessionId: node.sessionId,
    purpose: node.purpose,
    status: node.status,
    projectId: node.projectId,
    parentSessionId: node.parentSessionId,
    ports: node.ports,
    outputVersion: node.outputVersion,
    lastSeenOutputVersion: node.lastSeenOutputVersion,
    pinned: node.pinned,
    inputs,
    outputs,
    incoming,
    outgoing,
  };
}

function printStatus(graph) {
  const nodes = graph.nodes || [];
  const edges = graph.edges || [];
  if (jsonOut) {
    console.log(
      JSON.stringify(
        {
          dataDir,
          nodes: nodes.map((node) => describeNode(node, graph)),
          edges,
        },
        null,
        2,
      ),
    );
    return;
  }
  console.log(`data: ${dataDir}`);
  console.log(`nodes: ${nodes.length}  edges: ${edges.length}`);
  for (const raw of nodes) {
    const node = describeNode(raw, graph);
    console.log("");
    console.log(
      `[${node.sessionId}] ${node.purpose || "untitled"} | status=${node.status}` +
        ` | project=${node.projectId || "-"} | parent=${node.parentSessionId || "-"}`,
    );
    console.log(
      `  ports in=[${(node.ports?.in || []).map((p) => p.name ?? p).join(", ")}]` +
        ` out=[${(node.ports?.out || []).map((p) => p.name ?? p).join(", ")}]` +
        ` outputVersion=${node.outputVersion} lastSeen=${node.lastSeenOutputVersion}`,
    );
    for (const input of node.inputs) {
      const latest = input.latest || {};
      console.log(
        `  in.${input.port} <- ${latest.fromSession || "?"} v${latest.version ?? 0}` +
          ` (${input.count} value${input.count === 1 ? "" : "s"}): ${oneLine(latest.value)}`,
      );
    }
    for (const output of node.outputs) {
      console.log(`  out.${output.port} v${output.version ?? 0}: ${oneLine(output.value)}`);
    }
    for (const edge of node.incoming) {
      console.log(
        `  <- ${edge.from}.out.${edge.fromPort} => in.${edge.toPort} (${edge.when})`,
      );
    }
    for (const edge of node.outgoing) {
      console.log(
        `  -> ${edge.to}.in.${edge.toPort} from out.${edge.fromPort} (${edge.when})`,
      );
    }
  }
  if (edges.length > 0) {
    console.log("");
    console.log("edges:");
    for (const edge of edges) {
      console.log(`  ${edge.from} -> ${edge.to} (${edge.when || "first_publish"})`);
    }
  }
}

function printInput(sessionId) {
  const graph = readGraph();
  const node = (graph.nodes || []).find((item) => item.sessionId === sessionId);
  const transcript = readTranscript(sessionId);
  const incoming = (graph.edges || []).filter(
    (edge) => parseEdge(edge, "to").sessionId === sessionId,
  );
  const upstream = incoming.map((edge) => {
    const source = (graph.nodes || []).find(
      (item) => item.sessionId === parseEdge(edge, "from").sessionId,
    );
    const port = parseEdge(edge, "from").port;
    return {
      from: parseEdge(edge, "from").sessionId,
      fromPort: port,
      toPort: parseEdge(edge, "to").port,
      when: edge.when,
      value: source ? latestOutputValue(source, port) : null,
    };
  });
  if (jsonOut) {
    console.log(
      JSON.stringify(
        {
          sessionId,
          purpose: node?.purpose ?? transcript.header.title,
          ports: node?.ports ?? null,
          incoming: upstream,
          latestInputs: describeNode(node || { sessionId, inValues: {} }, graph).inputs,
          history: transcript.inputs,
        },
        null,
        2,
      ),
    );
    return;
  }
  console.log(`session: ${sessionId} (${node?.purpose ?? transcript.header.title ?? "untitled"})`);
  console.log(`file: ${transcript.file}`);
  if (incoming.length === 0) {
    console.log("incoming edges: none");
  } else {
    console.log("incoming edges:");
    for (const item of upstream) {
      console.log(
        `  ${item.from}.out.${item.fromPort} -> in.${item.toPort} (${item.when || "first_publish"})`,
      );
      console.log(
        item.value
          ? `    upstream out.${item.fromPort} v${item.value.version}: ${oneLine(item.value.value)}`
          : `    upstream has no out.${item.fromPort} value yet (not published)`,
      );
    }
  }
  const latest = {};
  for (const [port, list] of Object.entries(node?.inValues || {})) {
    latest[port] = list[list.length - 1] || null;
  }
  console.log("latest input values:");
  if (Object.keys(latest).length === 0) console.log("  (none)");
  for (const [port, value] of Object.entries(latest)) {
    console.log(
      `  ${port} <- ${value?.fromSession || "?"} v${value?.version ?? 0}` +
        ` at ${value?.at || "?"}: ${oneLine(value?.value)}`,
    );
  }
  console.log(`session_input history (${transcript.inputs.length}):`);
  if (transcript.inputs.length === 0) console.log("  (none)");
  for (const [index, entry] of transcript.inputs.entries()) {
    const meta = [
      entry.fromSession ? `from=${entry.fromSession}` : "",
      entry.port ? `port=${entry.port}` : "",
      entry.version != null ? `v${entry.version}` : "",
      entry.usedVersion != null ? `used=${entry.usedVersion}` : "",
      entry.diff ? "diff" : "",
    ]
      .filter(Boolean)
      .join(" ");
    console.log(
      `  [${index + 1}] ${entry.ts || "?"} ${meta}: ${oneLine(entry.content, chars)}`,
    );
  }
}

function printSummary(sessionId) {
  const graph = readGraph();
  const node = (graph.nodes || []).find((item) => item.sessionId === sessionId);
  const transcript = readTranscript(sessionId);
  const messages = transcript.entries.filter(
    (entry) =>
      entry.type === "message" &&
      ["user", "assistant", "supervisor", "system"].includes(String(entry.role)),
  );
  const recent = messages.slice(-limit);
  if (jsonOut) {
    console.log(
      JSON.stringify(
        {
          sessionId,
          file: transcript.file,
          header: transcript.header,
          node: node ? describeNode(node, graph) : null,
          recentMessages: recent,
          outputs: transcript.outputs,
          inputs: transcript.inputs,
        },
        null,
        2,
      ),
    );
    return;
  }
  console.log(`session: ${sessionId}`);
  console.log(`file: ${transcript.file}`);
  console.log(
    `title/purpose: ${transcript.header.title || node?.purpose || "untitled"}` +
      ` | status=${node?.status || "?"}` +
      ` | project=${node?.projectId || "-"}` +
      ` | parent=${node?.parentSessionId || "-"}`,
  );
  console.log(`last ${recent.length} of ${messages.length} messages:`);
  for (const entry of recent) {
    console.log(`  [${entry.ts || "?"}] ${entry.role}: ${oneLine(textOf(entry.content), chars)}`);
  }
  console.log(`published outputs (${transcript.outputs.length}):`);
  if (transcript.outputs.length === 0) console.log("  (none)");
  for (const entry of transcript.outputs) {
    console.log(`  v${entry.version ?? "?"}: ${oneLine(entry.output, chars)}`);
  }
  const inputs = describeNode(node || { sessionId, inValues: {} }, graph).inputs;
  console.log(`latest inputs (${inputs.length}):`);
  if (inputs.length === 0) console.log("  (none)");
  for (const input of inputs) {
    const value = input.latest || {};
    console.log(
      `  in.${input.port} <- ${value.fromSession || "?"} v${value.version ?? 0}: ` +
        oneLine(value.value, chars),
    );
  }
}

function printLatest() {
  const items = transcriptNames().sort((a, b) => b.mtimeMs - a.mtimeMs);
  if (items.length === 0) fail(`no transcripts under ${sessionsDir}`);
  const newest = items[0];
  const sessionId =
    (newest.name.match(/(sess_[A-Za-z0-9_]+)\.jsonl$/) || [])[1] || "";
  const transcript = readTranscript(sessionId);
  const last = [...transcript.entries]
    .reverse()
    .find((entry) => entry.type === "message" || entry.type === "session_input");
  console.log(`latest: ${sessionId || newest.name}`);
  console.log(`file: ${newest.file}`);
  console.log(`title: ${transcript.header.title || "untitled"}`);
  if (last) {
    const who = last.type === "session_input" ? `input:${last.fromSession || "?"}` : last.role;
    console.log(`tail: ${oneLine(textOf(last.content), chars)} (${who}, ${last.ts || "?"})`);
  }
  console.log("Confirm this is the current session before writing a summary.");
}

switch (command) {
  case "status":
    printStatus(readGraph());
    break;
  case "latest":
    printLatest();
    break;
  case "input":
    printInput(positional[0]);
    break;
  case "summary":
    printSummary(positional[0]);
    break;
  default:
    fail(`unknown command: ${command} (use status | latest | input <id> | summary <id>)`);
}
