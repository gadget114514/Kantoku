// Right pane, Viewer tab: source/text and image preview for files selected in
// the left Files tree. Rendering only; file bytes arrive from gui.fs.read.

import { h, copyText, showToast } from "./dom.js";
import { formatFileSize, formatTimestamp } from "./format.js";
import { t } from "./i18n.js";

function basename(path) {
  const text = String(path || "").replace(/[\\/]+$/, "");
  const cut = Math.max(text.lastIndexOf("/"), text.lastIndexOf("\\"));
  return cut >= 0 ? text.slice(cut + 1) : text;
}

export function createViewerPanel(container) {
  let current = null;
  const iconEl = h("span", { class: "viewer-icon", "aria-hidden": "true", text: "📄" });
  const nameEl = h("span", { class: "viewer-name", text: t("viewer.empty", "No file selected") });
  const metaEl = h("span", { class: "viewer-meta" });
  const copyButton = h("button", {
    type: "button",
    class: "small ghost viewer-copy",
    text: t("viewer.copy", "Copy"),
    title: t("viewer.copy.title", "Copy file content"),
    hidden: true,
  });
  const pathEl = h("div", { class: "viewer-path" });
  const bodyEl = h("div", { class: "viewer-body scroll", id: "viewer-body" });
  container.append(
    h("div", { class: "viewer-head" }, iconEl, nameEl, metaEl, copyButton),
    pathEl,
    bodyEl,
  );

  copyButton.addEventListener("click", async () => {
    if (!current || current.kind !== "text") return;
    const ok = await copyText(String(current.content || ""));
    showToast(
      ok ? t("viewer.copied", "Copied") : t("viewer.copyFailed", "Copy failed"),
      { kind: ok ? "info" : "error" },
    );
  });

  const setHeader = ({ name = "", path = "", meta = "", icon = "📄", canCopy = false } = {}) => {
    iconEl.textContent = icon;
    nameEl.textContent = name || basename(path) || t("viewer.empty", "No file selected");
    nameEl.title = name || path || "";
    metaEl.textContent = meta;
    pathEl.textContent = path || "";
    pathEl.title = path || "";
    copyButton.hidden = !canCopy;
  };

  const showEmpty = () => {
    current = null;
    setHeader({ meta: "" });
    pathEl.textContent = "";
    bodyEl.replaceChildren(
      h("div", {
        class: "viewer-empty",
        text: t("viewer.empty.hint", "Select a file in the left Files tab to preview it here."),
      }),
    );
  };

  const showLoading = (path) => {
    current = null;
    setHeader({
      name: basename(path),
      path,
      meta: t("viewer.loading", "Loading…"),
      icon: "⏳",
    });
    bodyEl.replaceChildren(
      h("div", { class: "viewer-empty", text: t("viewer.loading", "Loading…") }),
    );
  };

  const showError = (path, message) => {
    current = null;
    setHeader({ name: basename(path), path, meta: t("viewer.error", "Error"), icon: "⚠" });
    bodyEl.replaceChildren(
      h("div", { class: "viewer-notice error", text: String(message || t("viewer.error", "Error")) }),
    );
  };

  const showFile = (value = {}) => {
    current = value;
    const path = String(value.fullPath || value.path || "");
    const name = String(value.name || basename(path));
    const kind = String(value.kind || "binary");
    const metaParts = [];
    if (value.modifiedAt) metaParts.push(formatTimestamp(value.modifiedAt));
    if (value.size != null) metaParts.push(formatFileSize(value.size));
    const icon =
      kind === "image" ? "🖼" : kind === "text" ? "📝" : "📄";
    setHeader({
      name,
      path,
      meta: metaParts.join(" · "),
      icon,
      canCopy: kind === "text",
    });
    bodyEl.replaceChildren();
    bodyEl.scrollTop = 0;
    if (kind === "image" && value.base64) {
      const mime = String(value.mime || "image/png");
      const img = h("img", {
        class: "viewer-image",
        src: `data:${mime};base64,${value.base64}`,
        alt: name,
      });
      img.addEventListener("load", () => {
        if (current !== value) return;
        const dims = `${img.naturalWidth} × ${img.naturalHeight}px`;
        metaEl.textContent = [dims, ...metaParts].filter(Boolean).join(" · ");
      });
      bodyEl.append(h("div", { class: "viewer-image-wrap" }, img));
      return;
    }
    if (kind === "text") {
      if (value.truncated) {
        bodyEl.append(
          h("div", {
            class: "viewer-notice",
            text: t("viewer.truncated", "Truncated to 1 MB for preview."),
          }),
        );
      }
      bodyEl.append(
        h(
          "pre",
          { class: "viewer-source" },
          h("code", { text: String(value.content ?? "") }),
        ),
      );
      return;
    }
    const reason =
      value.reason === "too_large"
        ? t("viewer.tooLarge", "File is too large to preview.")
        : t("viewer.binary", "Binary file cannot be previewed.");
    bodyEl.append(h("div", { class: "viewer-notice", text: reason }));
  };

  showEmpty();
  return { showEmpty, showLoading, showError, showFile };
}
