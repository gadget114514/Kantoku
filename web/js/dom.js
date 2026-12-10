// Tiny DOM helpers.  Untrusted strings always go through textContent; only
// sanitized Markdown may be assigned with `html`.

export function h(tag, attributes = {}, ...children) {
  const node = document.createElement(tag);
  for (const [key, value] of Object.entries(attributes || {})) {
    if (value == null || value === false) continue;
    if (key === "class") node.className = value;
    else if (key === "dataset") Object.assign(node.dataset, value);
    else if (key === "text") node.textContent = value;
    else if (key === "html") node.innerHTML = value;
    else if (key.startsWith("on") && typeof value === "function") {
      node.addEventListener(key.slice(2).toLowerCase(), value);
    } else if (value === true) node.setAttribute(key, "");
    else node.setAttribute(key, String(value));
  }
  appendChildren(node, children);
  return node;
}

function appendChildren(node, children) {
  for (const child of children.flat(Infinity)) {
    if (child == null || child === false) continue;
    node.append(child instanceof Node ? child : document.createTextNode(String(child)));
  }
}

export function showToast(message, { kind = "info", timeout = 4200 } = {}) {
  const stack = document.getElementById("toast-stack");
  if (!stack) return;
  const toast = h(
    "div",
    { class: `toast ${kind}`, role: "status" },
    h("span", { class: "toast-text", text: String(message) }),
    h("button", {
      type: "button",
      class: "toast-close",
      "aria-label": "Dismiss",
      text: "×",
      onclick: () => toast.remove(),
    }),
  );
  stack.append(toast);
  if (timeout > 0) window.setTimeout(() => toast.remove(), timeout);
}

export async function copyText(text) {
  const value = String(text ?? "");
  try {
    if (navigator.clipboard && window.isSecureContext) {
      await navigator.clipboard.writeText(value);
      return true;
    }
  } catch {
    // Fall through to the selection based fallback.
  }
  const area = document.createElement("textarea");
  area.value = value;
  area.setAttribute("readonly", "");
  area.style.position = "fixed";
  area.style.opacity = "0";
  document.body.append(area);
  area.select();
  let copied = false;
  try {
    copied = document.execCommand("copy");
  } catch {
    copied = false;
  }
  area.remove();
  return copied;
}

// Keeps a scroll container pinned to the bottom while the user has not
// scrolled away (streaming updates must not fight manual scrolling).
export function isNearBottom(element, threshold = 120) {
  return (
    element.scrollHeight - element.scrollTop - element.clientHeight <= threshold
  );
}

export function scrollToBottom(element) {
  element.scrollTop = element.scrollHeight;
}
