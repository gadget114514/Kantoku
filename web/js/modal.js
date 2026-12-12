// Stackable modal dialogs rendered into #modal-root.  Used for task
// creation/import, labels, approval review and destructive confirmations.
// All user supplied strings are inserted with textContent (never innerHTML).

import { h } from "./dom.js";

const stack = [];
let keydownInstalled = false;

function modalRoot() {
  return document.getElementById("modal-root");
}

function installKeydown() {
  if (keydownInstalled) return;
  document.addEventListener("keydown", onDocumentKeydown, true);
  keydownInstalled = true;
}

function uninstallKeydown() {
  if (!keydownInstalled || stack.length > 0) return;
  document.removeEventListener("keydown", onDocumentKeydown, true);
  keydownInstalled = false;
}

function focusables(card) {
  return [
    ...card.querySelectorAll(
      'button:not([disabled]), input:not([disabled]), textarea:not([disabled]), select:not([disabled]), [tabindex]:not([tabindex="-1"])',
    ),
  ];
}

function onDocumentKeydown(event) {
  const top = stack[stack.length - 1];
  if (!top) return;
  if (event.key === "Escape") {
    if (top.dismissible) {
      event.preventDefault();
      event.stopImmediatePropagation();
      top.close("dismiss");
    }
    return;
  }
  if (event.key !== "Tab") return;
  const items = focusables(top.card);
  if (items.length === 0) return;
  const first = items[0];
  const last = items[items.length - 1];
  if (event.shiftKey && document.activeElement === first) {
    event.preventDefault();
    last.focus();
  } else if (!event.shiftKey && document.activeElement === last) {
    event.preventDefault();
    first.focus();
  }
}

// Opens one modal.  Returns { close, card, body } where close(result) removes
// the dialog and resolves the optional onClose callback.
export function openModal({
  title = "",
  subtitle = "",
  body = null,
  actions = [],
  dismissible = true,
  className = "",
  width = "",
  onClose = null,
} = {}) {
  const root = modalRoot();
  if (!root) throw new Error("modal root is missing");
  const previousFocus =
    document.activeElement instanceof HTMLElement ? document.activeElement : null;

  const heading = h("div", { class: "modal-head" },
    h("div", { class: "modal-titles" },
      h("div", { class: "modal-title", text: title }),
      subtitle ? h("div", { class: "modal-subtitle", text: subtitle }) : null,
    ),
    dismissible
      ? h("button", {
          type: "button",
          class: "icon-button modal-close",
          title: "Close",
          "aria-label": "Close",
          text: "×",
        })
      : null,
  );

  const bodyNode = h("div", { class: "modal-body" });
  if (body != null) bodyNode.append(body instanceof Node ? body : document.createTextNode(String(body)));

  const footer = h("div", { class: "modal-actions" });
  const layer = h("div", { class: "modal-layer" });
  const card = h(
    "div",
    {
      class: `modal-card ${className}`.trim(),
      role: "dialog",
      "aria-modal": "true",
      "aria-label": title || "Dialog",
      tabindex: "-1",
    },
    heading,
    bodyNode,
    footer,
  );
  if (width) card.style.setProperty("--modal-width", width);

  let closed = false;
  const modal = {
    card,
    body: bodyNode,
    dismissible,
    close(result) {
      if (closed) return;
      closed = true;
      const index = stack.indexOf(modal);
      if (index >= 0) stack.splice(index, 1);
      layer.remove();
      uninstallKeydown();
      if (previousFocus && document.contains(previousFocus)) previousFocus.focus();
      if (onClose) onClose(result);
    },
  };

  const closeButton = heading.querySelector(".modal-close");
  if (closeButton) closeButton.addEventListener("click", () => modal.close("dismiss"));

  for (const action of actions) {
    if (!action) continue;
    const button = h("button", {
      type: "button",
      class: action.className || "ghost small",
      text: action.label || "OK",
      title: action.title || "",
    });
    if (action.disabled) button.disabled = true;
    if (action.autofocus) button.setAttribute("autofocus", "");
    button.addEventListener("click", async () => {
      if (action.onSelect) {
        try {
          await action.onSelect(modal);
        } catch (error) {
          const box = card.querySelector(".modal-error");
          if (box) {
            box.hidden = false;
            box.textContent = error?.message || String(error);
          }
        }
      } else {
        modal.close(action.value);
      }
    });
    footer.append(button);
    if (action.autofocus) window.setTimeout(() => button.focus(), 0);
  }
  if (actions.length === 0) footer.remove();
  footer.append(h("div", { class: "modal-error", hidden: true }));

  layer.append(card);
  layer.addEventListener("pointerdown", (event) => {
    if (event.target === layer && dismissible) modal.close("dismiss");
  });
  root.append(layer);
  stack.push(modal);
  installKeydown();

  const first =
    card.querySelector("[autofocus]") ||
    card.querySelector(
      "input:not([disabled]):not([type=hidden]), textarea:not([disabled]), select:not([disabled])",
    ) ||
    focusables(card)[0] ||
    card;
  if (first !== card) window.setTimeout(() => first.focus(), 0);
  else card.focus();

  return modal;
}

// Promise based yes/no dialog used before destructive operations.
export function confirmDialog({
  title = "Are you sure?",
  message = "",
  confirmLabel = "Confirm",
  cancelLabel = "Cancel",
  danger = false,
  details = null,
} = {}) {
  return new Promise((resolve) => {
    let settled = false;
    const finish = (value) => {
      if (settled) return;
      settled = true;
      resolve(value);
    };
    const body = h("div", { class: "modal-message" });
    if (message) body.append(h("div", { class: "modal-message-text", text: message }));
    if (details) body.append(h("div", { class: "modal-details", text: details }));
    const modal = openModal({
      title,
      body,
      className: danger ? "danger" : "",
      onClose: () => finish(false),
      actions: [
        {
          label: cancelLabel,
          className: "ghost small",
          onSelect: () => {
            finish(false);
            modal.close("cancel");
          },
        },
        {
          label: confirmLabel,
          className: danger ? "small danger solid" : "primary small",
          autofocus: true,
          onSelect: () => {
            finish(true);
            modal.close("confirm");
          },
        },
      ],
    });
  });
}

function fieldNode(field, register) {
  const id = `modal-field-${Math.random().toString(36).slice(2, 8)}`;
  const label = h("label", { class: "field-label", for: id, text: field.label || field.name });
  let input;
  if (field.type === "textarea") {
    input = h("textarea", {
      id,
      class: "text-input",
      rows: field.rows || 5,
      placeholder: field.placeholder || "",
      text: field.value || "",
    });
  } else if (field.type === "select") {
    // Options may name a group; consecutive options with the same group are
    // collected under one <optgroup>.
    const nodes = [];
    const groups = new Map();
    for (const option of field.options || []) {
      const node = h("option", {
        value: option.value,
        text: option.label ?? option.value,
        selected: String(option.value) === String(field.value ?? ""),
        disabled: option.disabled ? true : null,
        title: option.title || null,
      });
      if (!option.group) {
        nodes.push(node);
        continue;
      }
      if (!groups.has(option.group)) {
        const group = h("optgroup", { label: option.group });
        groups.set(option.group, group);
        nodes.push(group);
      }
      groups.get(option.group).append(node);
    }
    input = h("select", { id, class: "select" }, nodes);
  } else if (field.type === "checkbox") {
    input = h("input", { id, type: "checkbox", checked: Boolean(field.value) });
  } else if (field.type === "folders") {
    const folders = [
      ...new Set(
        (Array.isArray(field.value)
          ? field.value
          : field.value
            ? [field.value]
            : []
        )
          .map((item) => String(item || "").trim())
          .filter(Boolean),
      ),
    ];
    const chips = h("div", { class: "folder-chips" });
    input = h("input", {
      id,
      type: "text",
      class: "text-input",
      placeholder: field.placeholder || "Add folder path…",
      value: "",
    });
    const renderChips = () => {
      chips.replaceChildren(
        ...folders.map((folder, index) =>
          h(
            "span",
            { class: "folder-chip", title: folder },
            h("span", { class: "folder-chip-name", text: folder }),
            h("button", {
              type: "button",
              class: "folder-chip-remove",
              title: "Remove folder",
              "aria-label": `Remove ${folder}`,
              text: "×",
              onClick: () => {
                folders.splice(index, 1);
                renderChips();
              },
            }),
          ),
        ),
      );
    };
    const addFolder = (dir) => {
      const cleaned = String(dir || "").trim();
      if (!cleaned || folders.includes(cleaned)) return;
      folders.push(cleaned);
      renderChips();
    };
    const addBtn = h("button", {
      type: "button",
      class: "ghost small",
      text: "Add",
      onClick: () => {
        addFolder(input.value);
        input.value = "";
        input.focus();
      },
    });
    const browse = h("button", {
      type: "button",
      class: "ghost small",
      text: field.browseLabel || "Browse…",
    });
    browse.addEventListener("click", async () => {
      if (typeof field.onBrowse === "function") {
        browse.disabled = true;
        try {
          const picked = await field.onBrowse(
            folders[folders.length - 1] || input.value.trim(),
          );
          if (picked) addFolder(picked);
        } finally {
          browse.disabled = false;
        }
      }
    });
    renderChips();
    register(field.name, input, {
      ...field,
      getValue: () => {
        const pending = input.value.trim();
        if (pending && !folders.includes(pending)) {
          return [...folders, pending];
        }
        return [...folders];
      },
    });
    return h(
      "div",
      { class: "field" },
      label,
      h(
        "div",
        { class: "folder-list" },
        chips,
        h("div", { class: "field-row" }, input, addBtn, browse),
      ),
      field.hint ? h("div", { class: "field-hint", text: field.hint }) : null,
    );
  } else if (field.type === "folder") {
    input = h("input", {
      id,
      type: "text",
      class: "text-input",
      placeholder: field.placeholder || "",
      value: field.value ?? "",
    });
    const browse = h("button", {
      type: "button",
      class: "ghost small",
      text: field.browseLabel || "Browse…",
    });
    browse.addEventListener("click", async () => {
      if (typeof field.onBrowse === "function") {
        browse.disabled = true;
        try {
          await field.onBrowse(input);
        } finally {
          browse.disabled = false;
        }
      }
    });
    register(field.name, input, field);
    return h(
      "div",
      { class: "field" },
      label,
      h("div", { class: "field-row" }, input, browse),
      field.hint ? h("div", { class: "field-hint", text: field.hint }) : null,
    );
  } else {
    const listId =
      Array.isArray(field.suggestions) && field.suggestions.length > 0
        ? `${id}-list`
        : "";
    input = h("input", {
      id,
      type: field.type || "text",
      class: "text-input",
      placeholder: field.placeholder || "",
      value: field.value ?? "",
      list: listId || undefined,
      min: field.min,
      max: field.max,
      step: field.step,
    });
    if (listId) {
      const datalist = h(
        "datalist",
        { id: listId },
        field.suggestions.map((item) => h("option", { value: String(item) })),
      );
      register(field.name, input, field);
      return h(
        "div",
        { class: "field" },
        label,
        input,
        datalist,
        field.hint ? h("div", { class: "field-hint", text: field.hint }) : null,
      );
    }
  }
  register(field.name, input, field);
  const wrapper = h(
    "div",
    { class: `field${field.type === "checkbox" ? " field-inline" : ""}` },
    field.type === "checkbox" ? input : label,
    field.type === "checkbox" ? h("span", { class: "field-label-inline", text: field.label || field.name }) : null,
    field.type === "checkbox" ? null : input,
    field.hint ? h("div", { class: "field-hint", text: field.hint }) : null,
  );
  return wrapper;
}

// Form modal.  fields: [{name,label,type,value,placeholder,options,hint,required}]
// onSubmit(values) may return a promise; a rejection keeps the dialog open and
// shows the error message.
export function formModal({
  title,
  subtitle = "",
  fields = [],
  submitLabel = "Save",
  cancelLabel = "Cancel",
  width = "",
  onSubmit = null,
} = {}) {
  const controls = new Map();
  const wrappers = new Map();
  const register = (name, input, field) => controls.set(name, { input, field });
  const form = h("form", { class: "modal-form" },
    fields.map((field) => {
      const node = fieldNode(field, register);
      wrappers.set(field.name, node);
      return node;
    }),
    h("button", { type: "submit", hidden: true }),
  );
  const readValues = () => {
    const values = {};
    for (const [name, { input, field }] of controls) {
      if (typeof field.getValue === "function") values[name] = field.getValue();
      else if (field.type === "checkbox") values[name] = Boolean(input.checked);
      else if (field.type === "number") values[name] = input.value === "" ? null : Number(input.value);
      else values[name] = input.value;
    }
    return values;
  };
  const syncVisibility = () => {
    const values = readValues();
    for (const [name, { field }] of controls) {
      const wrapper = wrappers.get(name);
      if (!wrapper || typeof field.visibleWhen !== "function") continue;
      wrapper.hidden = !field.visibleWhen(values);
    }
  };
  for (const [, { input }] of controls) {
    input.addEventListener("change", syncVisibility);
    input.addEventListener("input", syncVisibility);
  }
  syncVisibility();
  const submit = async (modal) => {
    const values = readValues();
    for (const [name, { input, field }] of controls) {
      const wrapper = wrappers.get(name);
      if (wrapper?.hidden) continue;
      const isEmpty = Array.isArray(values[name])
        ? values[name].length === 0
        : !String(values[name] ?? "").trim();
      if (field.required && isEmpty) {
        input.focus();
        const box = modal.card.querySelector(".modal-error");
        box.hidden = false;
        box.textContent = `${field.label || name} is required`;
        return;
      }
    }
    const button = modal.card.querySelector(".modal-actions button:last-of-type");
    if (button) button.disabled = true;
    try {
      if (onSubmit) await onSubmit(values, modal);
      modal.close("submit");
    } catch (error) {
      const box = modal.card.querySelector(".modal-error");
      box.hidden = false;
      box.textContent = error?.message || String(error);
      if (button) button.disabled = false;
    }
  };
  const modal = openModal({
    title,
    subtitle,
    body: form,
    width,
    actions: [
      { label: cancelLabel, className: "ghost small", onSelect: () => modal.close("cancel") },
      { label: submitLabel, className: "primary small", onSelect: () => submit(modal) },
    ],
  });
  form.addEventListener("submit", (event) => {
    event.preventDefault();
    submit(modal);
  });
  // Lets callers wire dynamic fields (for example a provider select that
  // updates the model suggestions) after the form is built.
  modal.controls = controls;
  return modal;
}
