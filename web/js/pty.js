// Right pane, PTY tab: a workspace-scoped shell rendered with xterm.js.
//
// The backend only owns the PTY process and streams raw output bytes (base64
// over JSON-RPC); xterm.js performs VT parsing, UTF-8 decoding, scrollback,
// colors, alternate screen, keyboard encoding, IME and terminal replies.

import { Terminal } from "../vendor/xterm/xterm.mjs";
import { FitAddon } from "../vendor/xterm/addon-fit.mjs";
import { h, showToast } from "./dom.js";
import { RPC_ERROR_CODES } from "./bridge.js";

const DEFAULT_COLS = 80;
const DEFAULT_ROWS = 24;
const MIN_COLS = 20;
const MAX_COLS = 500;
const MIN_ROWS = 5;
const MAX_ROWS = 200;
const SCROLLBACK_LINES = 5000;
const PTY_SHELL_STORAGE_KEY = "kantoku.pty.shell.v1";
const PTY_SHELL_COMMAND_STORAGE_KEY = "kantoku.pty.shellCommand.v1";

export function loadPtyShell() {
  try {
    const value = localStorage.getItem(PTY_SHELL_STORAGE_KEY);
    return value === "bash" || value === "custom" ? value : "powershell";
  } catch {
    return "powershell";
  }
}

export function savePtyShell(shell) {
  try {
    localStorage.setItem(
      PTY_SHELL_STORAGE_KEY,
      shell === "bash" || shell === "custom" ? shell : "powershell",
    );
  } catch {
    // Storage unavailable; the selection still applies until restart.
  }
}

export function loadPtyShellCommand() {
  try {
    return localStorage.getItem(PTY_SHELL_COMMAND_STORAGE_KEY) || "";
  } catch {
    return "";
  }
}

export function savePtyShellCommand(command) {
  try {
    localStorage.setItem(PTY_SHELL_COMMAND_STORAGE_KEY, String(command || ""));
  } catch {
    // Storage unavailable; the command still applies until restart.
  }
}

function describeError(error) {
  return error?.message || String(error);
}

// xterm.js accepts Uint8Array writes and keeps the UTF-8 decoder state across
// chunks, so raw PTY bytes can be handed over without lossy JSON strings.
function decodeBase64(base64) {
  if (!base64 || typeof base64 !== "string") return new Uint8Array(0);
  let binary;
  try {
    binary = window.atob(base64);
  } catch {
    return new Uint8Array(0);
  }
  const bytes = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; i += 1) {
    bytes[i] = binary.charCodeAt(i);
  }
  return bytes;
}

function clampSize(cols, rows) {
  return {
    cols: Math.max(MIN_COLS, Math.min(MAX_COLS, Number(cols) || DEFAULT_COLS)),
    rows: Math.max(MIN_ROWS, Math.min(MAX_ROWS, Number(rows) || DEFAULT_ROWS)),
  };
}

export function createPtyPanel(container, { rpc = null, onRequestTab = null } = {}) {
  let built = false;
  let visible = false;
  let activeId = "";
  let ptys = [];
  let available = null;
  let term = null;
  let fitAddon = null;
  let attaching = false;
  let pendingOutputs = [];
  let attachToken = 0;
  let lastSeq = 0;
  let lastSize = { cols: 0, rows: 0 };
  let writeChain = Promise.resolve();
  let fitTimer = 0;
  let startPromise = null;
  let spawning = false;

  let tabBar = null;
  let status = null;
  let killButton = null;
  let newButton = null;
  let screenWrap = null;
  let xtermHost = null;
  let hint = null;

  const setStatus = (text, kind = "") => {
    if (!status) return;
    status.textContent = text;
    status.className = `pty-status ${kind}`.trim();
  };

  const syncControls = () => {
    const active = ptys.find((item) => item.ptyId === activeId) || null;
    if (tabBar) {
      tabBar.replaceChildren();
      if (ptys.length === 0) {
        tabBar.append(
          h("span", {
            class: "pty-tab-empty",
            text: available === false ? "PTY unavailable" : "No PTY",
          }),
        );
      } else {
        ptys.forEach((info, index) => {
          const label = `#${index + 1}`;
          const suffix = info.running ? "" : " (exited)";
          const title = `${info.ptyId}${info.sessionId ? ` · ${info.sessionId}` : ""}${suffix}`;
          const isActive = info.ptyId === activeId;
          tabBar.append(
            h(
              "button",
              {
                type: "button",
                class: `pty-tab${isActive ? " active" : ""}${info.running ? "" : " exited"}`,
                title,
                "aria-pressed": isActive ? "true" : "false",
                onclick: () => {
                  if (info.ptyId !== activeId) attachTo(info.ptyId);
                },
              },
              h("span", { class: "pty-tab-label", text: label }),
              h("span", {
                class: "pty-tab-close",
                role: "button",
                title: `Close ${label}`,
                "aria-label": `Close ${label}`,
                text: "×",
                onclick: (event) => {
                  event.stopPropagation();
                  killPty(info.ptyId);
                },
              }),
            ),
          );
        });
      }
      // Keep activeId valid when list changed.
      if (activeId && !ptys.some((item) => item.ptyId === activeId)) {
        // refresh() handles reset; just don't fight it here.
      } else if (!activeId && ptys.length > 0) {
        // leave selection to refresh/startWorkspace
      }
    }
    if (killButton) killButton.disabled = !activeId;
    if (newButton) {
      newButton.disabled = !rpc?.available || available === false || spawning;
    }
    if (active && !active.running && activeId && !attaching) {
      setStatus(`exited (${active.exitCode})`, active.exitCode === 0 ? "" : "bad");
    }
  };

  const ensureTerminal = () => {
    if (term) return;
    term = new Terminal({
      cursorBlink: true,
      convertEol: false,
      fontFamily:
        '"Cascadia Mono", Consolas, "SFMono-Regular", Menlo, monospace',
      fontSize: 13,
      lineHeight: 1.15,
      scrollback: SCROLLBACK_LINES,
      theme: {
        background: "#0a0c10",
        foreground: "#e6e9ef",
        cursor: "#3ddc97",
        cursorAccent: "#05070a",
        selectionBackground: "rgba(110, 168, 254, 0.35)",
        black: "#0f1217",
        red: "#ff6b6b",
        green: "#3ddc97",
        yellow: "#f5b74e",
        blue: "#6ea8fe",
        magenta: "#c792ea",
        cyan: "#4dd0e1",
        white: "#e6e9ef",
        brightBlack: "#5b6675",
        brightRed: "#ff8a8a",
        brightGreen: "#6ee7b7",
        brightYellow: "#ffd166",
        brightBlue: "#90c2ff",
        brightMagenta: "#d8a8f5",
        brightCyan: "#7de2ef",
        brightWhite: "#ffffff",
      },
    });
    fitAddon = new FitAddon();
    term.loadAddon(fitAddon);
    term.open(xtermHost);
    // xterm.js emits both user input and protocol replies (DA/DSR/CPR etc.)
    // through onData; everything goes back to the PTY as input.
    term.onData((data) => {
      if (activeId) sendInput(data);
    });
    term.onResize(({ cols, rows }) => {
      if (activeId) sendResize(cols, rows);
    });
  };

  const fitTerminal = () => {
    if (!term || !visible) return;
    const rect = screenWrap?.getBoundingClientRect();
    if (!rect || rect.width < 60 || rect.height < 40) return;
    try {
      fitAddon.fit();
    } catch {
      // The pane may be transitioning between hidden and visible.
    }
  };

  const scheduleFit = () => {
    window.clearTimeout(fitTimer);
    fitTimer = window.setTimeout(() => {
      if (!visible) return;
      fitTerminal();
      if (activeId && term) sendResize(term.cols, term.rows);
    }, 80);
  };

  const sendInput = (data) => {
    if (!activeId || !rpc?.available || !data) return;
    const ptyId = activeId;
    writeChain = writeChain
      .then(() => rpc.request("pty.write", { ptyId, data }))
      .catch((error) => {
        if (ptyId === activeId) {
          setStatus(`write failed: ${describeError(error)}`, "bad");
        }
      });
  };

  const sendResize = (cols, rows) => {
    if (!activeId || !rpc?.available) return;
    const size = clampSize(cols, rows);
    if (size.cols === lastSize.cols && size.rows === lastSize.rows) return;
    lastSize = size;
    rpc
      .request("pty.resize", {
        ptyId: activeId,
        cols: size.cols,
        rows: size.rows,
      })
      .catch(() => {
        // The terminal may have exited between the measurement and the call.
      });
  };

  const refresh = async () => {
    if (!rpc?.available) {
      available = false;
      setStatus("Native bridge unavailable", "bad");
      syncControls();
      return;
    }
    try {
      const result = await rpc.request("pty.list");
      available = Boolean(result.available);
      ptys = result.ptys || [];
      if (activeId && !ptys.some((item) => item.ptyId === activeId)) {
        activeId = "";
        attaching = false;
        pendingOutputs = [];
        lastSeq = 0;
        lastSize = { cols: 0, rows: 0 };
        term?.reset();
        setStatus("no PTY");
      }
      if (available === false) setStatus("PTY backend is not available in this build");
      syncControls();
    } catch (error) {
      available = false;
      if (error?.code === RPC_ERROR_CODES.METHOD_NOT_FOUND) {
        setStatus("PTY is not supported by this host");
      } else {
        setStatus(describeError(error), "bad");
      }
      syncControls();
    }
  };

  const attachTo = async (id) => {
    if (!id || !rpc?.available) return;
    build();
    ensureTerminal();
    const token = ++attachToken;
    if (activeId && activeId !== id) {
      rpc.request("pty.detach", { ptyId: activeId }).catch(() => {});
    }
    activeId = id;
    lastSeq = 0;
    lastSize = { cols: 0, rows: 0 };
    attaching = true;
    pendingOutputs = [];
    syncControls();
    setStatus("attaching…");
    try {
      const result = await rpc.request("pty.attach", { ptyId: id });
      if (token !== attachToken) return;
      term.reset();
      if (result.dataBase64) {
        term.write(decodeBase64(result.dataBase64));
      }
      lastSeq = Number(result.seq) || 0;
      const pending = pendingOutputs;
      pendingOutputs = [];
      attaching = false;
      pending.sort((a, b) => a.seq - b.seq);
      for (const item of pending) {
        if (item.seq && item.seq <= lastSeq) continue;
        if (item.dataBase64) term.write(decodeBase64(item.dataBase64));
        lastSeq = Math.max(lastSeq, item.seq || 0);
      }
      const suffix = result.truncated ? " · history truncated" : "";
      setStatus(`attached · seq ${lastSeq}${suffix}`);
      fitTerminal();
      lastSize = { cols: 0, rows: 0 };
      sendResize(term.cols, term.rows);
      term.focus();
    } catch (error) {
      if (token !== attachToken) return;
      attaching = false;
      pendingOutputs = [];
      activeId = "";
      lastSeq = 0;
      setStatus(describeError(error), "bad");
      syncControls();
    }
  };

  const spawnPty = async () => {
    if (spawning) return "";
    if (!rpc?.available || available === false) {
      showToast("PTY is not available in this host", { kind: "error" });
      return "";
    }
    spawning = true;
    syncControls();
    build();
    ensureTerminal();
    fitTerminal();
    const size = clampSize(term?.cols || DEFAULT_COLS, term?.rows || DEFAULT_ROWS);
    const shellSetting = loadPtyShell();
    const presetCommand =
      shellSetting === "custom" ? loadPtyShellCommand().trim() : "";
    const shellParam =
      shellSetting === "custom"
        ? presetCommand
          ? ""
          : "powershell"
        : shellSetting;
    try {
      const result = await rpc.request("pty.spawn", {
        command: presetCommand,
        shell: shellParam,
        cols: size.cols,
        rows: size.rows,
        scrollback: SCROLLBACK_LINES,
      });
      await refresh();
      await attachTo(result.ptyId);
      return result.ptyId;
    } catch (error) {
      setStatus(describeError(error), "bad");
      showToast(describeError(error), { kind: "error" });
      return "";
    } finally {
      spawning = false;
      syncControls();
    }
  };

  const startWorkspace = () => {
    if (startPromise) return startPromise;
    startPromise = (async () => {
      if (!rpc?.available) {
        available = false;
        setStatus("Native bridge unavailable", "bad");
        syncControls();
        return "";
      }
      await refresh();
      if (!visible) return activeId;
      if (activeId && ptys.some((item) => item.ptyId === activeId)) {
        await attachTo(activeId);
        return activeId;
      }
      if (ptys.length > 0) {
        const target = ptys.find((item) => item.running) || ptys[0];
        await attachTo(target.ptyId);
        return target.ptyId;
      }
      if (available !== false) {
        return await spawnPty();
      }
      return "";
    })().finally(() => {
      startPromise = null;
    });
    return startPromise;
  };

  // The workspace has one shared PTY; opening it attaches to or starts that
  // terminal instead of creating a per-session shell.
  const openForSession = async () => {
    build();
    if (onRequestTab) onRequestTab();
    else setVisible(true);
    return activeId;
  };

  const killPty = async (id) => {
    if (!id || !rpc?.available) return;
    const wasActive = id === activeId;
    try {
      await rpc.request("pty.kill", { ptyId: id, exitCode: 0 });
      if (wasActive) {
        ++attachToken;
        attaching = false;
        pendingOutputs = [];
        activeId = "";
        lastSeq = 0;
        term?.reset();
      }
      await refresh();
      if (wasActive && ptys.length > 0) {
        const next = ptys.find((item) => item.running) || ptys[0];
        await attachTo(next.ptyId);
        return;
      }
      if (wasActive) {
        setStatus("killed");
      }
      syncControls();
    } catch (error) {
      setStatus(describeError(error), "bad");
    }
  };

  const killActive = () => killPty(activeId);

  const setVisible = (next) => {
    build();
    const want = Boolean(next);
    if (visible === want) {
      if (want) scheduleFit();
      return;
    }
    visible = want;
    if (visible) {
      ensureTerminal();
      window.requestAnimationFrame(() => {
        if (!visible) return;
        fitTerminal();
        startWorkspace();
      });
      scheduleFit();
    } else if (activeId && rpc?.available) {
      rpc.request("pty.detach", { ptyId: activeId }).catch(() => {});
    }
  };

  const build = () => {
    if (built) return;
    built = true;

    tabBar = h("div", { class: "pty-tabs", "aria-label": "PTY tabs" });
    status = h("span", { class: "pty-status", text: "not attached" });
    killButton = h("button", {
      type: "button",
      class: "small ghost pty-kill",
      text: "Kill",
      title: "Terminate the active PTY",
    });
    killButton.addEventListener("click", () => killActive());
    newButton = h("button", {
      type: "button",
      class: "small ghost pty-new",
      text: "+",
      title: "New PTY tab",
      "aria-label": "New PTY tab",
    });
    newButton.addEventListener("click", () => spawnPty());

    xtermHost = h("div", { class: "pty-xterm" });
    screenWrap = h(
      "div",
      {
        class: "pty-screen-wrap",
        role: "application",
        "aria-label": "PTY terminal",
      },
      xtermHost,
    );
    screenWrap.addEventListener("mousedown", () => {
      term?.focus();
    });

    if (typeof ResizeObserver !== "undefined") {
      const observer = new ResizeObserver(() => {
        if (visible) scheduleFit();
      });
      observer.observe(screenWrap);
    }
    window.addEventListener("resize", () => {
      if (visible) scheduleFit();
    });

    hint = h("div", {
      class: "pty-note",
      text: "Workspace PTY terminals. '+' opens a new tab. The shell is configured in Settings → PTY.",
    });

    container.replaceChildren(
      h(
        "div",
        { class: "pty-panel" },
        h(
          "div",
          { class: "pty-head" },
          h("span", { class: "chip", text: "PTY" }),
          tabBar,
          newButton,
          killButton,
        ),
        h("div", { class: "pty-status-line" }, status),
        screenWrap,
        hint,
      ),
    );

    if (rpc) {
      rpc.on("pty.output", (params) => {
        if (!params || params.ptyId !== activeId) return;
        const seq = Number(params.seq) || 0;
        if (attaching) {
          pendingOutputs.push({ seq, dataBase64: params.dataBase64 || "" });
          return;
        }
        if (seq && seq <= lastSeq) return;
        if (params.dataBase64) term.write(decodeBase64(params.dataBase64));
        lastSeq = Math.max(lastSeq, seq);
      });
      rpc.on("pty.exit", (params) => {
        if (params.ptyId === activeId) {
          const code = Number(params.exitCode);
          setStatus(
            `exited (${Number.isFinite(code) ? code : "?"})`,
            code === 0 ? "" : "bad",
          );
        }
        refresh();
      });
    }
  };

  // Drops the attachment to the previous workspace's PTY without detaching it:
  // the old runtime is gone from the page, and the ids are not shared with the new one.
  const resetForWorkspace = () => {
    ++attachToken;
    activeId = "";
    attaching = false;
    pendingOutputs = [];
    lastSeq = 0;
    lastSize = { cols: 0, rows: 0 };
    ptys = [];
    startPromise = null;
    term?.reset();
    setStatus("no PTY");
    syncControls();
  };

  return {
    render: async () => {
      build();
      await refresh();
      return undefined;
    },
    setVisible,
    openForSession,
    refresh,
    resetForWorkspace,
    attachTo,
    spawn: spawnPty,
  };
}
