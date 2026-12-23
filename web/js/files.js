// Left pane, Files tab: lazy directory tree whose primary root is the current
// workspace folder, with shortcuts for the home folder and every filesystem
// root so the whole machine can be browsed.

import { h, copyText, showToast } from "./dom.js";
import { formatFileSize, formatTimestamp } from "./format.js";
import { openMenu } from "./menu.js";
import { t } from "./i18n.js";

function basename(path) {
  const text = String(path || "").replace(/[\\/]+$/, "");
  const cut = Math.max(text.lastIndexOf("/"), text.lastIndexOf("\\"));
  return cut >= 0 ? text.slice(cut + 1) : text;
}

function fileIcon(entry) {
  if (entry.kind === "dir") return "📁";
  const ext = String(entry.name || "").toLowerCase().split(".").pop() || "";
  if (["png", "jpg", "jpeg", "gif", "webp", "bmp", "ico", "svg", "avif", "tif", "tiff"].includes(ext)) {
    return "🖼";
  }
  if (["js", "mjs", "cjs", "ts", "tsx", "jsx", "c", "h", "cpp", "cc", "cxx", "hpp", "cs", "py", "rs", "go", "java", "json", "yml", "yaml", "xml", "html", "css", "md", "sh", "ps1", "bat", "cmake"].includes(ext)) {
    return "📝";
  }
  return "📄";
}

export function createFilesPanel(
  container,
  { call = null, getWorkspace = () => "", onSelectFile = () => {}, onOpenDirectory = null } = {},
) {
  let loadedWorkspace = null;
  let workspace = "";
  let home = "";
  let roots = [];
  let homeLoaded = false;
  const children = new Map();
  const errors = new Map();
  const loading = new Set();
  const expanded = new Set();
  let selectedPath = "";
  let renderToken = 0;

  const errorText = (error) => error?.message || String(error || "");

  async function revealPath(path) {
    try {
      const result = await call("gui.fs.reveal", { path });
      if (!result?.ok) {
        showToast(
          result?.error || t("files.revealFailed", "Failed to open file manager"),
          { kind: "error" },
        );
      }
    } catch (error) {
      showToast(errorText(error), { kind: "error" });
    }
  }

  async function copyPath(path) {
    const copied = await copyText(path);
    showToast(
      copied
        ? t("files.pathCopied", "Path copied")
        : t("files.copyPathFailed", "Failed to copy path"),
      { kind: copied ? "info" : "error" },
    );
  }

  container.addEventListener("contextmenu", (event) => {
    if (event.target.closest?.(".file-row")) return;
    if (!workspace) return;
    event.preventDefault();
    const point = {
      getBoundingClientRect: () => ({
        left: event.clientX,
        right: event.clientX,
        top: event.clientY,
        bottom: event.clientY,
      }),
      contains: () => false,
      focus: () => {},
    };
    openMenu(point, [
      { heading: basename(workspace) || workspace },
      {
        label: t("files.menu.reveal", "Show in Explorer"),
        icon: "📂",
        onSelect: () => revealPath(workspace),
      },
      {
        label: t("files.menu.copyPath", "Copy path"),
        icon: "⧉",
        onSelect: () => copyPath(workspace),
      },
    ]);
  });

  async function loadDirectory(path, { force = false } = {}) {
    if (!path || (!force && children.has(path))) return;
    if (loading.has(path)) return;
    loading.add(path);
    try {
      const result = await call("gui.fs.list", { path });
      if (!result?.ok) {
        errors.set(path, result?.error || t("files.error", "Failed to read folder"));
        children.delete(path);
      } else {
        errors.delete(path);
        children.set(path, {
          entries: Array.isArray(result.entries) ? result.entries : [],
          truncated: Boolean(result.truncated),
        });
      }
    } catch (error) {
      errors.set(path, errorText(error));
    } finally {
      loading.delete(path);
    }
  }

  function renderBranch(parent, node, depth) {
    const path = String(node.path || "");
    const isDir = node.kind === "dir";
    const isExpanded = isDir && expanded.has(path);
    const row = h("div", {
      class: `file-row${selectedPath === path ? " selected" : ""}${isDir ? " is-dir" : " is-file"}${
        node.hidden ? " is-hidden" : ""
      }`,
      role: "treeitem",
      tabindex: "0",
      title: path,
      dataset: { path, kind: node.kind || "file" },
    });
    row.style.setProperty("--depth", String(Math.min(depth, 24)));
    const caret = h("span", {
      class: `file-caret${isDir ? "" : " spacer"}`,
      text: isDir ? (isExpanded ? "▾" : "▸") : "",
      "aria-hidden": "true",
    });
    const icon = h("span", { class: "file-icon", text: fileIcon(node), "aria-hidden": "true" });
    const name = h("span", { class: "file-name", text: node.name || basename(path) || path });
    const meta = h("span", { class: "file-meta" });
    if (!isDir) {
      if (node.size != null) meta.textContent = formatFileSize(node.size);
      if (node.modifiedAt) {
        meta.title = `${formatTimestamp(node.modifiedAt)}`;
        if (node.size != null) meta.textContent += " · ";
        meta.textContent += formatTimestamp(node.modifiedAt).slice(5);
      }
    } else if (node.modifiedAt) {
      meta.textContent = formatTimestamp(node.modifiedAt).slice(5);
    }
    row.append(caret, icon, name, meta);
    parent.append(row);

    const activate = async () => {
      if (!isDir) {
        selectedPath = path;
        container.querySelectorAll(".file-row.selected").forEach((el) => el.classList.remove("selected"));
        row.classList.add("selected");
        onSelectFile(path, node);
        return;
      }
      if (expanded.has(path)) {
        expanded.delete(path);
        paint();
      } else {
        expanded.add(path);
        if (!children.has(path)) {
          paint();
          await loadDirectory(path, { force: errors.has(path) });
          paint();
          return;
        }
        paint();
      }
      if (onOpenDirectory) onOpenDirectory(path);
    };
    row.addEventListener("click", activate);
    row.addEventListener("keydown", (event) => {
      if (event.key === "Enter" || event.key === " ") {
        event.preventDefault();
        activate();
      }
    });
    row.addEventListener("contextmenu", (event) => {
      event.preventDefault();
      event.stopPropagation();
      openMenu(row, [
        { heading: node.name || basename(path) || path },
        {
          label: t("files.menu.reveal", "Show in Explorer"),
          icon: "📂",
          onSelect: () => revealPath(path),
        },
        {
          label: t("files.menu.copyPath", "Copy path"),
          icon: "⧉",
          onSelect: () => copyPath(path),
        },
      ]);
    });

    if (!isDir || !isExpanded) return;
    const branch = h("div", { class: "file-children", role: "group" });
    parent.append(branch);
    const hintRow = (className, text) => {
      const node = h("div", {
        class: `file-hint${className ? ` ${className}` : ""}`,
        text,
      });
      node.style.setProperty("--depth", String(Math.min(depth + 1, 24)));
      return node;
    };
    if (loading.has(path) && !children.has(path)) {
      branch.append(hintRow("", t("files.loading", "Loading…")));
    } else if (errors.has(path)) {
      branch.append(hintRow("error", errors.get(path)));
    } else {
      const data = children.get(path) || { entries: [], truncated: false };
      for (const entry of data.entries) {
        renderBranch(branch, entry, depth + 1);
      }
      if (data.truncated) {
        branch.append(hintRow("", t("files.truncated", "… truncated")));
      }
    }
  }

  function paint() {
    container.replaceChildren();
    if (!workspace && roots.length === 0) {
      container.append(
        h("div", {
          class: "docs-empty",
          text: loadedWorkspace === null ? t("files.loading", "Loading…") : t("files.empty", "No folders"),
        }),
      );
      return;
    }
    const rootNodes = [];
    const seen = new Set();
    if (workspace) {
      rootNodes.push({
        name: `${t("files.workspaceRoot", "Current folder")} · ${basename(workspace) || workspace}`,
        path: workspace,
        kind: "dir",
      });
      seen.add(workspace.toLowerCase());
    }
    if (home && !seen.has(home.toLowerCase())) {
      rootNodes.push({
        name: `${t("files.home", "Home")} · ${basename(home) || home}`,
        path: home,
        kind: "dir",
      });
      seen.add(home.toLowerCase());
    }
    for (const root of roots || []) {
      const path = String(root.path || "");
      if (!path) continue;
      const key = path.toLowerCase();
      if (seen.has(key)) continue;
      seen.add(key);
      rootNodes.push({
        name: root.name || root.path || path,
        path,
        kind: "dir",
        hidden: root.hidden,
      });
    }
    const tree = h("div", { class: "file-tree-list", role: "tree", "aria-label": t("files.tree", "Files") });
    for (const node of rootNodes) {
      renderBranch(tree, node, 0);
    }
    container.append(tree);
  }

  async function refresh({ keepExpanded = false } = {}) {
    const token = ++renderToken;
    loadedWorkspace = null;
    try {
      const result = await call("gui.fs.roots", {});
      if (token !== renderToken) return;
      if (!result?.ok) {
        container.replaceChildren(
          h("div", {
            class: "docs-empty",
            text: result?.error || t("files.error", "Failed to load folders"),
          }),
        );
        return;
      }
      workspace = String(result.workspace || getWorkspace() || "");
      home = String(result.home || "");
      roots = Array.isArray(result.roots) ? result.roots : [];
      loadedWorkspace = workspace;
      if (!keepExpanded) {
        children.clear();
        errors.clear();
        loading.clear();
        expanded.clear();
      }
      if (workspace) {
        expanded.add(workspace);
        await loadDirectory(workspace);
      }
      if (token !== renderToken) return;
      paint();
    } catch (error) {
      if (token !== renderToken) return;
      container.replaceChildren(
        h("div", { class: "docs-empty", text: errorText(error) }),
      );
    }
  }

  function ensureLoaded(currentWorkspace = "") {
    const next = String(currentWorkspace || "");
    if (loadedWorkspace === null || (next && loadedWorkspace !== next)) {
      loadedWorkspace = null;
      workspace = next;
      refresh();
      return true;
    }
    return false;
  }

  function refreshDirectory(path) {
    return loadDirectory(path, { force: true }).then(() => {
      if (expanded.has(path) || children.has(path)) paint();
    });
  }

  return {
    refresh,
    ensureLoaded,
    refreshDirectory,
    selectPath: (path) => {
      selectedPath = String(path || "");
      paint();
    },
  };
}
