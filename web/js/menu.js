// Lightweight popup menu rendered into #menu-root.

import { h } from "./dom.js";

let closeCurrent = null;
let draggingMenuKey = null;

export function closeMenu() {
  const root = document.getElementById("menu-root");
  if (root) {
    root.hidden = true;
    root.replaceChildren();
  }
  if (closeCurrent) {
    const cleanup = closeCurrent;
    closeCurrent = null;
    cleanup();
  }
}

export function openMenu(anchor, items, { align = "start" } = {}) {
  const root = document.getElementById("menu-root");
  if (!root || !anchor) return;
  closeMenu();
  root.hidden = false;

  const panel = h("div", { class: "menu-panel", role: "menu" });
  for (const item of items) {
    if (item === "separator") {
      panel.append(h("div", { class: "menu-separator", role: "separator" }));
      continue;
    }
    if (item.heading) {
      panel.append(h("div", { class: "menu-heading", text: item.heading }));
      continue;
    }
    const button = h(
      "button",
      {
        type: "button",
        class: `menu-item${item.danger ? " danger" : ""}${item.active ? " active" : ""}`,
        role: "menuitem",
        disabled: item.disabled,
        title: item.title || "",
      },
      h("span", { class: "menu-icon", text: item.icon || "" }),
      item.detail
        ? h(
            "span",
            { class: "menu-text" },
            h("span", { class: "menu-label", text: item.label }),
            h("span", { class: "menu-detail", text: item.detail }),
          )
        : h("span", { class: "menu-label", text: item.label }),
      item.hint ? h("span", { class: "menu-hint", text: item.hint }) : null,
      item.submenu ? h("span", { class: "menu-arrow", text: "›" }) : null,
    );
    // An item with both onSelect and submenu runs onSelect on a click of the
    // row; its arrow still opens the submenu.
    const arrow = item.submenu && item.onSelect ? button.querySelector(":scope > .menu-arrow") : null;
    if (arrow) {
      arrow.addEventListener("click", (event) => {
        event.stopPropagation();
        openMenu(anchor, item.submenu, { align });
      });
    }
    button.addEventListener("click", () => {
      if (item.submenu && !item.onSelect) {
        openMenu(anchor, item.submenu, { align });
        return;
      }
      closeMenu();
      if (item.onSelect) item.onSelect();
    });
    if (item.draggable) {
      button.draggable = true;
      button.classList.add("draggable");
      button.addEventListener("dragstart", (event) => {
        event.dataTransfer.effectAllowed = "move";
        try {
          event.dataTransfer.setData("text/plain", item.dragKey || item.label);
        } catch {
          // Custom data may be refused; the closure below still has the key.
        }
        button.classList.add("dragging");
      });
      button.addEventListener("dragend", () => {
        button.classList.remove("dragging");
        panel
          .querySelectorAll(".pin-drop")
          .forEach((node) => node.classList.remove("pin-drop"));
      });
      button.addEventListener("dragover", (event) => {
        if (!draggingMenuKey || draggingMenuKey === item.dragKey) return;
        event.preventDefault();
        event.dataTransfer.dropEffect = "move";
        button.classList.add("pin-drop");
      });
      button.addEventListener("dragleave", () => button.classList.remove("pin-drop"));
      button.addEventListener("drop", (event) => {
        event.preventDefault();
        button.classList.remove("pin-drop");
        const from = draggingMenuKey;
        draggingMenuKey = null;
        if (from && from !== item.dragKey && item.onReorder) {
          closeMenu();
          item.onReorder(from, item.dragKey);
        }
      });
      button.addEventListener("dragstart", () => {
        draggingMenuKey = item.dragKey || item.label;
      });
    }
    panel.append(button);
  }
  root.append(panel);

  const rect = anchor.getBoundingClientRect();
  const width = panel.offsetWidth;
  const height = panel.offsetHeight;
  let left = align === "end" ? rect.right - width : rect.left;
  let top = rect.bottom + 4;
  if (left + width > window.innerWidth - 8) left = Math.max(8, window.innerWidth - width - 8);
  if (left < 8) left = 8;
  if (top + height > window.innerHeight - 8) {
    top = Math.max(8, rect.top - height - 4);
  }
  root.style.left = `${Math.round(left)}px`;
  root.style.top = `${Math.round(top)}px`;

  const onPointerDown = (event) => {
    if (!root.contains(event.target) && !anchor.contains(event.target)) closeMenu();
  };
  const onKeyDown = (event) => {
    if (event.key === "Escape") {
      closeMenu();
      anchor.focus();
    }
  };
  const onBlur = () => closeMenu();
  window.addEventListener("pointerdown", onPointerDown, true);
  window.addEventListener("keydown", onKeyDown, true);
  window.addEventListener("resize", onBlur);
  document.addEventListener("scroll", onBlur, true);
  closeCurrent = () => {
    window.removeEventListener("pointerdown", onPointerDown, true);
    window.removeEventListener("keydown", onKeyDown, true);
    window.removeEventListener("resize", onBlur);
    document.removeEventListener("scroll", onBlur, true);
  };

  const first = panel.querySelector("button:not([disabled])");
  if (first) first.focus();
}
