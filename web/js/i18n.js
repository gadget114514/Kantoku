import en from "../locales/en.js";
import ja from "../locales/ja.js";
import es from "../locales/es.js";

const LOCALES = { en, ja, es };
const STORAGE_KEY = "kantoku.locale.v1";
// In-memory locale chosen by setLocale(). Lets tests and non-DOM hosts force a
// locale even when persistent storage is unavailable.
let activeLocale = null;

function detectDefaultLocale() {
  const nav =
    typeof navigator !== "undefined"
      ? String(navigator.language || "").toLowerCase()
      : "";
  if (nav.startsWith("ja")) return "ja";
  if (nav.startsWith("es")) return "es";
  return "en";
}

export function getLocale() {
  if (activeLocale && LOCALES[activeLocale]) {
    return activeLocale;
  }
  try {
    const saved = localStorage.getItem(STORAGE_KEY);
    if (saved && LOCALES[saved]) return saved;
  } catch {
    // Storage unavailable.
  }
  return detectDefaultLocale();
}

export function hasSavedLocale() {
  try {
    return Boolean(localStorage.getItem(STORAGE_KEY));
  } catch {
    return false;
  }
}

export function setLocale(lang, { persist = true } = {}) {
  const next = LOCALES[lang] ? lang : "en";
  activeLocale = next;
  if (persist) {
    try {
      localStorage.setItem(STORAGE_KEY, next);
    } catch {
      // Storage unavailable.
    }
  }
  applyTranslations();
  return next;
}

export function t(key, fallback = "") {
  const lang = getLocale();
  return LOCALES[lang]?.[key] ?? LOCALES.en?.[key] ?? fallback ?? key;
}

export function applyTranslations(
  root = typeof document !== "undefined" ? document : null,
) {
  if (!root) return;
  if (typeof document !== "undefined" && document.documentElement) {
    document.documentElement.lang = getLocale();
  }
  for (const el of root.querySelectorAll("[data-i18n]")) {
    const key = el.getAttribute("data-i18n");
    if (key) el.textContent = t(key, el.textContent);
  }
  for (const el of root.querySelectorAll("[data-i18n-title]")) {
    const key = el.getAttribute("data-i18n-title");
    if (key) el.setAttribute("title", t(key, el.getAttribute("title") || ""));
  }
  for (const el of root.querySelectorAll("[data-i18n-aria-label]")) {
    const key = el.getAttribute("data-i18n-aria-label");
    if (key) {
      el.setAttribute("aria-label", t(key, el.getAttribute("aria-label") || ""));
    }
  }
  for (const el of root.querySelectorAll("[data-i18n-placeholder]")) {
    const key = el.getAttribute("data-i18n-placeholder");
    if (key) el.setAttribute("placeholder", t(key, el.getAttribute("placeholder") || ""));
  }
}
