// Small keyboard shortcut registry.  Combos are strings such as
// "Ctrl+Shift+P", "Ctrl+Enter", "?" or "Escape".  Plain-key shortcuts are
// suppressed while the user is typing in an input, textarea, select or
// contenteditable element; combos with a modifier still fire.

const TEXT_ENTRY = new Set(["INPUT", "TEXTAREA", "SELECT"]);

function isTextEntry(event) {
  const target = event.target;
  if (!(target instanceof HTMLElement)) return false;
  return TEXT_ENTRY.has(target.tagName) || target.isContentEditable;
}

export function parseCombo(combo) {
  const parts = String(combo).split("+");
  const key = parts.pop() || "";
  const modifiers = new Set(parts.map((part) => part.toLowerCase()));
  return {
    key: key.toLowerCase(),
    ctrl: modifiers.has("ctrl") || modifiers.has("control"),
    alt: modifiers.has("alt"),
    shift: modifiers.has("shift"),
    meta: modifiers.has("meta") || modifiers.has("cmd"),
    hasModifier: modifiers.size > 0,
    label: combo,
  };
}

export function eventMatches(event, combo) {
  const parsed = parseCombo(combo);
  const key = String(event.key || "").toLowerCase();
  const keyMatches =
    key === parsed.key ||
    (parsed.key === "space" && key === " ") ||
    (parsed.key === "esc" && key === "escape");
  if (!keyMatches) return false;
  if (Boolean(event.ctrlKey) !== parsed.ctrl) return false;
  if (Boolean(event.altKey) !== parsed.alt) return false;
  if (Boolean(event.metaKey) !== parsed.meta) return false;
  // Shift is implied by punctuation keys ("?" is Shift+/ on most layouts), so
  // only compare it for letters, digits and named keys.
  const shiftMeaningful =
    /^[a-z0-9]$/.test(parsed.key) ||
    ["enter", "tab", "escape", "arrowup", "arrowdown", "arrowleft", "arrowright", "space"].includes(
      parsed.key,
    );
  if (shiftMeaningful && Boolean(event.shiftKey) !== parsed.shift) return false;
  return true;
}

export class ShortcutRegistry {
  constructor() {
    this.bindings = [];
    this.installed = false;
    this.handler = (event) => this.dispatch(event);
  }

  add(combo, description, run, { allowInInput = true } = {}) {
    this.bindings.push({ combo, description, run, allowInInput });
    return this;
  }

  remove(run) {
    this.bindings = this.bindings.filter((binding) => binding.run !== run);
  }

  list() {
    return this.bindings.map(({ combo, description }) => ({ combo, description }));
  }

  dispatch(event) {
    if (event.defaultPrevented) return false;
    for (const binding of this.bindings) {
      if (!eventMatches(event, binding.combo)) continue;
      if (!binding.allowInInput && isTextEntry(event)) continue;
      event.preventDefault();
      try {
        binding.run(event);
      } catch (error) {
        console.error("shortcut failed", binding.combo, error);
      }
      return true;
    }
    return false;
  }

  install(target = document) {
    if (this.installed) return this;
    target.addEventListener("keydown", this.handler);
    this.installed = true;
    return this;
  }

  uninstall(target = document) {
    if (!this.installed) return this;
    target.removeEventListener("keydown", this.handler);
    this.installed = false;
    return this;
  }
}
