// Right pane, PTY tab: a lightweight terminal view over the pty.* RPC
// methods.  The C++ VT buffer renders the screen; this module only paints the
// snapshot and forwards keystrokes, so full-screen TUI escape sequences do not
// have to be parsed in JavaScript.

import { h, showToast } from "./dom.js";
import { RPC_ERROR_CODES } from "./bridge.js";

const DEFAULT_COLS = 80;
const DEFAULT_ROWS = 24;
const MAX_SCROLLBACK_LINES = 2000;

function describeError(error) {
  return error?.message || String(error);
}

function keyToBytes(event) {
  const key = event.key;
  if (event.ctrlKey && !event.altKey && !event.metaKey && !event.shiftKey && key.length === 1) {
    // Ctrl+V stays with the browser so the paste event can forward the
    // clipboard; every other control key is sent as its 0x01..0x1f byte.
    if (key.toLowerCase() !== "v") {
      const code = key.toUpperCase().charCodeAt(0);
      if (code >= 64 && code <= 95) {
        return String.fromCharCode(code & 0x1f);
      }
    }
  }
  if (event.altKey && key.length === 1) {
    return `\x1b${key}`;
  }
  switch (key) {
    case "Enter":
      return "\r";
    case "Backspace":
      return "\x7f";
    case "Tab":
      return "\t";
    case "Escape":
      return "\x1b";
    case "ArrowUp":
      return "\x1b[A";
    case "ArrowDown":
      return "\x1b[B";
    case "ArrowRight":
      return "\x1b[C";
    case "ArrowLeft":
      return "\x1b[D";
    case "Home":
      return "\x1b[H";
    case "End":
      return "\x1b[F";
    case "PageUp":
      return "\x1b[5~";
    case "PageDown":
      return "\x1b[6~";
    case "Insert":
      return "\x1b[2~";
    case "Delete":
      return "\x1b[3~";
    default:
      break;
  }
  if (key.length === 1 && !event.metaKey) {
    // Printable text goes through the textarea input event so IME
    // composition works; only control and special keys are mapped here.
    return null;
  }
  return null;
}

export function createPtyPanel(container, { rpc = null, onRequestTab = null } = {}) {
  let built = false;
  let visible = false;
  let activeId = "";
  let ptys = [];
  let available = null;
  let scrollback = [];
  let screen = null;
  let writeChain = Promise.resolve();
  let renderQueued = false;
  let resizeTimer = 0;
  let lastSize = { cols: 0, rows: 0 };
  let charWidthCache = { font: "", width: 8 };
  let attachToken = 0;

  let select = null;
  let status = null;
  let killButton = null;
  let newButton = null;
  let commandInput = null;
  let spawnButton = null;
  let screenEl = null;
  let screenWrap = null;
  let keys = null;
  let hint = null;

  const setStatus = (text, kind = "") => {
    if (!status) return;
    status.textContent = text;
    status.className = `pty-status ${kind}`.trim();
  };

  const syncControls = () => {
    const active = ptys.find((item) => item.ptyId === activeId) || null;
    if (select) {
      select.replaceChildren();
      if (ptys.length === 0) {
        select.append(
          h("option", {
            value: "",
            text: available === false ? "PTY unavailable" : "No PTY",
          }),
        );
      } else {
        for (const info of ptys) {
          const suffix = info.running ? "" : " (exited)";
          const session = info.sessionId ? ` · ${info.sessionId}` : "";
          select.append(
            h("option", {
              value: info.ptyId,
              text: `${info.ptyId}${session}${suffix}`,
            }),
          );
        }
        select.value = activeId && ptys.some((item) => item.ptyId === activeId)
          ? activeId
          : ptys[0].ptyId;
      }
      select.disabled = ptys.length === 0;
    }
    if (killButton) killButton.disabled = !activeId;
    if (newButton) newButton.disabled = !rpc?.available || available === false;
    if (spawnButton) spawnButton.disabled = !rpc?.available || available === false;
    if (commandInput) commandInput.disabled = !rpc?.available || available === false;
    if (active && !active.running && activeId) {
      setStatus(`exited (${active.exitCode})`, active.exitCode === 0 ? "" : "bad");
    }
  };

  const appendStyledRun = (fragment, run) => {
    if (!run || !run.text) return;
    const classes = ["pty-run"];
    if (run.bold) classes.push("pty-bold");
    if (run.dim) classes.push("pty-dim");
    if (run.italic) classes.push("pty-italic");
    if (run.underline) classes.push("pty-underline");
    if (run.strike) classes.push("pty-strike");
    if (run.cursor) classes.push("pty-cursor");
    const span = h("span", { class: classes.join(" "), text: String(run.text) });
    if (run.fg) span.style.color = String(run.fg);
    if (run.bg) span.style.backgroundColor = String(run.bg);
    fragment.append(span);
  };

  const renderScreen = () => {
    if (!screenEl) return;
    if (!screen) {
      screenEl.replaceChildren(
        h("span", {
          class: "pty-empty",
          text: "No terminal attached. Starting the workspace shell…",
        }),
      );
      return;
    }
    const styledRows = Array.isArray(screen.styledVisible)
      ? screen.styledVisible
      : null;
    const visibleLines = screen.visible || [];
    const fragment = document.createDocumentFragment();
    let lineCount = 0;
    if (styledRows && styledRows.length > 0 && styledRows.some((row) => row.length > 0)) {
      const total = scrollback.length + styledRows.length;
      scrollback.forEach((line) => {
        fragment.append(document.createTextNode(String(line ?? "")));
        lineCount += 1;
        if (lineCount < total) fragment.append(document.createTextNode("\n"));
      });
      styledRows.forEach((row) => {
        for (const run of row || []) appendStyledRun(fragment, run);
        lineCount += 1;
        if (lineCount < total) fragment.append(document.createTextNode("\n"));
      });
    } else {
      const lines = [...scrollback, ...visibleLines];
      const cursorRow =
        scrollback.length + Math.max(0, Number(screen.cursorRow) || 0);
      const cursorColumn = Math.max(0, Number(screen.cursorColumn) || 0);
      lines.forEach((line, index) => {
        const text = String(line ?? "");
        if (index === cursorRow) {
          const column = Math.min(text.length, cursorColumn);
          fragment.append(document.createTextNode(text.slice(0, column)));
          fragment.append(
            h("span", {
              class: "pty-cursor",
              text: text.slice(column, column + 1) || " ",
            }),
          );
          fragment.append(document.createTextNode(text.slice(column + 1)));
        } else {
          fragment.append(document.createTextNode(text));
        }
        if (index < lines.length - 1) fragment.append(document.createTextNode("\n"));
      });
    }
    const pinned =
      screenWrap.scrollHeight - screenWrap.scrollTop - screenWrap.clientHeight <= 80;
    screenEl.replaceChildren(fragment);
    if (pinned) screenWrap.scrollTop = screenWrap.scrollHeight;
  };

  const scheduleRender = () => {
    if (renderQueued) return;
    renderQueued = true;
    window.requestAnimationFrame(() => {
      renderQueued = false;
      renderScreen();
    });
  };

  const sendInput = (data) => {
    if (!activeId || !rpc?.available || !data) return;
    const ptyId = activeId;
    writeChain = writeChain
      .then(() => rpc.request("pty.write", { ptyId, data }))
      .catch((error) => {
        setStatus(`write failed: ${describeError(error)}`, "bad");
      });
  };

  const measureSize = () => {
    if (!screenWrap || !screenEl) return null;
    const rect = screenWrap.getBoundingClientRect();
    if (rect.width < 60 || rect.height < 60) return null;
    const style = window.getComputedStyle(screenEl);
    const font = `${style.fontWeight} ${style.fontSize} ${style.fontFamily}`;
    if (charWidthCache.font !== font) {
      const canvas = document.createElement("canvas");
      const context = canvas.getContext("2d");
      context.font = font;
      charWidthCache = { font, width: context.measureText("M").width || 8 };
    }
    const lineHeight =
      parseFloat(style.lineHeight) || parseFloat(style.fontSize) * 1.4 || 18;
    const wrapStyle = window.getComputedStyle(screenWrap);
    const paddingX =
      (parseFloat(wrapStyle.paddingLeft) || 0) +
      (parseFloat(wrapStyle.paddingRight) || 0);
    const paddingY =
      (parseFloat(wrapStyle.paddingTop) || 0) +
      (parseFloat(wrapStyle.paddingBottom) || 0);
    const cols = Math.max(
      20,
      Math.floor((rect.width - paddingX - 2) / charWidthCache.width),
    );
    const rows = Math.max(
      5,
      Math.floor((rect.height - paddingY - 2) / lineHeight),
    );
    return { cols, rows };
  };

  const measureAndResize = async () => {
    const size = measureSize();
    if (!size) return;
    if (size.cols === lastSize.cols && size.rows === lastSize.rows) return;
    lastSize = size;
    if (!activeId || !rpc?.available) return;
    try {
      await rpc.request("pty.resize", {
        ptyId: activeId,
        cols: size.cols,
        rows: size.rows,
      });
    } catch {
      // The terminal may have exited between the measurement and the call.
    }
  };

  const scheduleResize = () => {
    window.clearTimeout(resizeTimer);
    resizeTimer = window.setTimeout(() => {
      measureAndResize();
    }, 150);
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
        screen = null;
        scrollback = [];
        renderScreen();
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
    const token = ++attachToken;
    if (activeId && activeId !== id) {
      rpc.request("pty.detach", { ptyId: activeId }).catch(() => {});
    }
    activeId = id;
    syncControls();
    setStatus("attaching…");
    try {
      const result = await rpc.request("pty.attach", { ptyId: id });
      if (token !== attachToken) return;
      scrollback = (result.screen?.scrollback || []).slice(-MAX_SCROLLBACK_LINES);
      screen = result.screen || null;
      setStatus(`attached · seq ${result.seq ?? 0}`);
      scheduleRender();
      scheduleResize();
      keys?.focus({ preventScroll: true });
    } catch (error) {
      if (token !== attachToken) return;
      setStatus(describeError(error), "bad");
    }
  };

  const spawnPty = async ({ command = "" } = {}) => {
    if (!rpc?.available || available === false) {
      showToast("PTY is not available in this host", { kind: "error" });
      return "";
    }
    try {
      const result = await rpc.request("pty.spawn", {
        command,
        cols: lastSize.cols || DEFAULT_COLS,
        rows: lastSize.rows || DEFAULT_ROWS,
      });
      await refresh();
      await attachTo(result.ptyId);
      return result.ptyId;
    } catch (error) {
      setStatus(describeError(error), "bad");
      showToast(describeError(error), { kind: "error" });
      return "";
    }
  };

  // The workspace has one shared PTY; opening it attaches to or starts that
  // terminal instead of creating a per-session shell.
  const openForSession = async () => {
    build();
    if (onRequestTab) onRequestTab();
    await refresh();
    if (ptys.length > 0) {
      const target = ptys.find((item) => item.running) || ptys[0];
      await attachTo(target.ptyId);
      return target.ptyId;
    }
    return spawnPty({});
  };

  const killActive = async () => {
    if (!activeId || !rpc?.available) return;
    const id = activeId;
    try {
      await rpc.request("pty.kill", { ptyId: id, exitCode: 0 });
      setStatus("killed");
      await refresh();
      if (ptys.length > 0) await attachTo(ptys[0].ptyId);
    } catch (error) {
      setStatus(describeError(error), "bad");
    }
  };

  const setVisible = (next) => {
    build();
    if (visible === Boolean(next)) {
      if (next) scheduleResize();
      return;
    }
    visible = Boolean(next);
    if (visible) {
      refresh().then(async () => {
        if (!visible) return;
        if (activeId) {
          await attachTo(activeId);
        } else if (ptys.length > 0) {
          const target = ptys.find((item) => item.running) || ptys[0];
          await attachTo(target.ptyId);
        } else if (available !== false) {
          await spawnPty({});
        }
        scheduleResize();
      });
    } else if (activeId && rpc?.available) {
      rpc.request("pty.detach", { ptyId: activeId }).catch(() => {});
    }
  };

  const build = () => {
    if (built) return;
    built = true;

    select = h("select", { class: "pty-select", "aria-label": "PTY session" });
    select.addEventListener("change", () => {
      if (select.value) attachTo(select.value);
    });
    status = h("span", { class: "pty-status", text: "not attached" });
    killButton = h("button", {
      type: "button",
      class: "small ghost pty-kill",
      text: "Kill",
      title: "Terminate the selected PTY",
    });
    killButton.addEventListener("click", () => killActive());
    newButton = h("button", {
      type: "button",
      class: "small ghost pty-new",
      text: "+",
      title: "Start a new shell",
    });
    newButton.addEventListener("click", () => spawnPty({}));
    // Workspace PTY: '+' restarts only when the current shell exited; a
    // running shell is reused by the backend.

    commandInput = h("input", {
      type: "text",
      class: "text-input small-input pty-command",
      placeholder: "Command (default: PowerShell)",
      "aria-label": "PTY command",
    });
    spawnButton = h("button", {
      type: "submit",
      class: "small primary pty-start",
      text: "Start",
    });
    const spawnForm = h(
      "form",
      { class: "pty-spawn" },
      commandInput,
      spawnButton,
    );
    spawnForm.addEventListener("submit", (event) => {
      event.preventDefault();
      const command = commandInput.value.trim();
      commandInput.value = "";
      spawnPty({ command });
    });

    screenEl = h("pre", { class: "pty-screen" });
    keys = h("textarea", {
      class: "pty-keys",
      "aria-hidden": "true",
      autocomplete: "off",
      autocapitalize: "off",
      spellcheck: "false",
    });
    keys.addEventListener("keydown", (event) => {
      if (!activeId) return;
      const data = keyToBytes(event);
      if (data == null) return;
      event.preventDefault();
      sendInput(data);
    });
    let composing = false;
    const flushKeys = () => {
      const text = keys.value;
      keys.value = "";
      if (text) sendInput(text);
    };
    keys.addEventListener("compositionstart", () => {
      composing = true;
    });
    keys.addEventListener("compositionend", () => {
      composing = false;
      // The committed text may already have produced an input event while
      // isComposing was true, so flush once more after it settles.
      window.queueMicrotask(flushKeys);
    });
    keys.addEventListener("input", (event) => {
      if (composing || event.isComposing) return;
      flushKeys();
    });
    keys.addEventListener("paste", (event) => {
      const text = event.clipboardData?.getData("text/plain") || "";
      if (!text) return;
      event.preventDefault();
      sendInput(text.replace(/\r?\n/g, "\r"));
    });
    screenWrap = h(
      "div",
      {
        class: "pty-screen-wrap",
        tabindex: "0",
        role: "application",
        "aria-label": "PTY terminal",
      },
      screenEl,
    );
    screenWrap.addEventListener("mousedown", () => {
      keys.focus({ preventScroll: true });
    });

    if (typeof ResizeObserver !== "undefined") {
      const observer = new ResizeObserver(() => {
        if (visible) scheduleResize();
      });
      observer.observe(screenWrap);
    }
    window.addEventListener("resize", () => {
      if (visible) scheduleResize();
    });

    hint = h("div", {
      class: "pty-note",
      text: "Workspace terminal (one PTY per workspace). Keys are sent to the attached PTY. Ctrl+C / arrows / paste are forwarded; switching tabs detaches and reattaches with the current screen.",
    });

    container.replaceChildren(
      h(
        "div",
        { class: "pty-panel" },
        h(
          "div",
          { class: "pty-head" },
          h("span", { class: "chip", text: "PTY" }),
          select,
          newButton,
          killButton,
        ),
        h("div", { class: "pty-status-line" }, status),
        spawnForm,
        keys,
        screenWrap,
        hint,
      ),
    );

    if (rpc) {
      rpc.on("pty.output", (params) => {
        if (params.ptyId !== activeId || !params.screen) return;
        for (const line of params.screen.scrollback || []) {
          scrollback.push(line);
        }
        if (scrollback.length > MAX_SCROLLBACK_LINES) {
          scrollback.splice(0, scrollback.length - MAX_SCROLLBACK_LINES);
        }
        screen = params.screen;
        scheduleRender();
      });
      rpc.on("pty.exit", (params) => {
        if (params.ptyId === activeId) {
          const code = Number(params.exitCode);
          setStatus(`exited (${Number.isFinite(code) ? code : "?"})`, code === 0 ? "" : "bad");
        }
        refresh();
      });
    }

    renderScreen();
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
    attachTo,
    spawn: spawnPty,
  };
}
