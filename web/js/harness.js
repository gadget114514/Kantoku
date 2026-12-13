// Pure harness helpers shared by the GUI and the Node tests.

export const DEFAULT_HARNESS = "coding";

function normalizeId(id) {
  return String(id || "").trim().toLowerCase();
}

export function sortedHarnesses(harnesses) {
  return [...(harnesses || [])].sort((a, b) => {
    const aOrder = Number(a?.ui?.order ?? 100);
    const bOrder = Number(b?.ui?.order ?? 100);
    if (aOrder !== bOrder) return aOrder - bOrder;
    return String(a?.id || "").localeCompare(String(b?.id || ""));
  });
}

export function harnessById(harnesses, id) {
  const key = normalizeId(id);
  if (!key) return null;
  return (harnesses || []).find((item) => normalizeId(item?.id) === key) || null;
}

export function harnessLabel(harnesses, id) {
  const definition = harnessById(harnesses, id);
  if (definition?.label) return String(definition.label);
  const key = normalizeId(id);
  if (!key) return "Default";
  return key.charAt(0).toUpperCase() + key.slice(1);
}

export function harnessColor(harnesses, id) {
  return String(harnessById(harnesses, id)?.ui?.color || "");
}

export function harnessOptions(harnesses) {
  const list = sortedHarnesses(harnesses);
  if (list.length === 0) {
    return [
      { value: "coding", label: "Coding" },
      { value: "design", label: "Design" },
      { value: "supervisor", label: "Supervisor" },
    ];
  }
  return list.map((item) => ({
    value: String(item.id),
    label: String(item.label || item.id),
  }));
}

export function cycleHarnessId(harnesses, current) {
  const ids = sortedHarnesses(harnesses).map((item) => String(item.id));
  if (ids.length === 0) return DEFAULT_HARNESS;
  const index = ids.indexOf(normalizeId(current));
  return ids[(index + 1) % ids.length];
}

// Build/Plan/Readonly mode is independent from the harness. Keep an existing
// `mode`, normalize it, and only default the harness when it is missing.
export function migrateSessionPref(pref) {
  if (!pref || typeof pref !== "object") {
    return { pref: pref || {}, changed: false };
  }
  const next = { ...pref };
  let changed = false;
  if (next.mode != null) {
    const mode = String(next.mode).toLowerCase();
    const normalized = ["build", "plan", "readonly"].includes(mode)
      ? mode
      : "build";
    if (next.mode !== normalized) {
      next.mode = normalized;
      changed = true;
    }
  }
  if (!next.harness) {
    next.harness = "coding";
    changed = true;
  }
  return { pref: next, changed };
}

export function migrateSessionPrefs(prefs) {
  const source = prefs && typeof prefs === "object" ? prefs : {};
  const next = {};
  let changed = false;
  for (const [id, pref] of Object.entries(source)) {
    const migrated = migrateSessionPref(pref);
    next[id] = migrated.pref;
    changed = changed || migrated.changed;
  }
  return { prefs: next, changed };
}

export function formatHarnessChange(previous, harness, labelFor) {
  const label =
    typeof labelFor === "function"
      ? labelFor
      : (id) => harnessLabel([], id);
  return `— ${label(previous)} → ${label(harness)} —`;
}
