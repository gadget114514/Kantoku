// Pure helpers for the settings "Catalog" provider onboarding list.
// Everything here is DOM-free so it can be unit-tested with node --test.

// Key status of one catalog.providers entry:
// "not-needed" (anonymous), "saved" (credential store), "env" (environment
// variable detected) or "missing".
export function providerKeyStatus(provider) {
  if (!provider || typeof provider !== "object") return "missing";
  if (
    provider.auth?.anonymous ||
    provider.auth?.kind === "opencode" ||
    String(provider.apiKeySpec || "").startsWith("opencode:")
  ) {
    return "not-needed";
  }
  if (provider.hasKey) return "saved";
  if (provider.envDetected) return "env";
  return "missing";
}

export function providerNeedsKey(provider) {
  return !provider?.auth?.anonymous;
}

export function providerEndpointType(provider) {
  const openai = Boolean(provider?.endpoints?.openai);
  const anthropic = Boolean(provider?.endpoints?.anthropic);
  if (openai && anthropic) return "openai+anthropic";
  if (anthropic) return "anthropic";
  if (openai) return "openai";
  return "none";
}

export function providerSupportsTools(provider) {
  return (
    Array.isArray(provider?.models) &&
    provider.models.some((model) => Boolean(model?.tools))
  );
}

// One-line summary of the free limits; falls back to the raw provider text.
export function freeLimitsSummary(limits) {
  if (!limits || typeof limits !== "object") return "";
  const parts = [];
  if (limits.rpm != null) parts.push(`${limits.rpm} RPM`);
  if (limits.rpd != null) parts.push(`${limits.rpd} RPD`);
  if (limits.tpd != null) parts.push(`${limits.tpd} TPD`);
  if (parts.length === 0 && limits.raw) return String(limits.raw);
  return parts.join(" · ");
}

// Client-side mirror of the catalog.providers filter object.
export function filterProviders(providers, filter = {}) {
  const list = Array.isArray(providers) ? providers : [];
  const text = String(filter.text || "")
    .trim()
    .toLowerCase();
  return list.filter((provider) => {
    if (filter.openaiOnly && !provider?.endpoints?.openai) return false;
    if (filter.noKeyNeeded && !provider?.auth?.anonymous) return false;
    if (
      filter.hasKey &&
      !(provider?.hasKey || provider?.envDetected)
    ) {
      return false;
    }
    if (filter.tools && !providerSupportsTools(provider)) return false;
    if (filter.freeOnly && provider?.free !== "full") return false;
    if (text) {
      const haystack = [
        provider?.id,
        provider?.name,
        provider?.source,
        ...(Array.isArray(provider?.models)
          ? provider.models.map((model) => model?.id)
          : []),
      ].map((value) => String(value || "").toLowerCase());
      if (!haystack.some((value) => value.includes(text))) return false;
    }
    return true;
  });
}

// Aggregates the cached probe checks into badge entries. A check is shown as
// passing when at least one probed model passed it.
export function capabilityBadges(provider) {
  const models = provider?.capability?.models;
  if (!models || typeof models !== "object") return [];
  const badges = [];
  for (const name of ["models", "chat", "tools", "streaming"]) {
    let seen = false;
    let ok = false;
    for (const entry of Object.values(models)) {
      const check = entry?.checks?.[name];
      if (!check) continue;
      seen = true;
      if (check.ok) {
        ok = true;
        break;
      }
    }
    if (seen) badges.push({ name, ok });
  }
  return badges;
}

// Normalizes a catalog.probe result into [{name, ok, error}] for rendering.
export function probeChecks(result) {
  const checks = result?.checks;
  if (!checks || typeof checks !== "object") return [];
  return Object.entries(checks).map(([name, check]) => ({
    name,
    ok: Boolean(check?.ok),
    error: String(check?.error || ""),
  }));
}

// --- provider.list (New Session dialog) -----------------------------------

// "full" | "trial" | "limited" | "unknown"; unknown/absent becomes "" so the
// UI only shows a badge when there is something to say.
export function providerFreeLevel(entry) {
  const value = String(entry?.free || "");
  return ["full", "trial", "limited", "unknown"].includes(value) ? value : "";
}

export function providerIsFullyFree(entry) {
  return providerFreeLevel(entry) === "full";
}

export function providerIsUsable(entry) {
  return Boolean(entry?.usable);
}

// New Session filter: usable providers by default; "show all" also returns the
// unusable ones (the caller renders them disabled with their reason).
export function visibleProviderEntries(entries, { showAll = false } = {}) {
  // Entries the user removed from the list (provider.hide) never show.
  const list = (Array.isArray(entries) ? entries : []).filter(
    (entry) => !entry?.hidden,
  );
  return showAll ? list : list.filter(providerIsUsable);
}

// Groups entries for the provider select: built-ins first, then imported
// catalog providers ("Free (catalog)").
export function groupProviderEntries(entries) {
  const list = Array.isArray(entries) ? entries : [];
  const builtin = list.filter(
    (entry) => String(entry?.origin || "") === "builtin",
  );
  const catalog = list.filter(
    (entry) => String(entry?.origin || "").startsWith("catalog:"),
  );
  const groups = [];
  if (builtin.length > 0) groups.push({ key: "builtin", entries: builtin });
  if (catalog.length > 0) groups.push({ key: "catalog", entries: catalog });
  return groups;
}

// Model ids of one provider entry, probe-verified models first when the
// capability cache knows them.
export function providerModelIds(entry) {
  const models = Array.isArray(entry?.models) ? entry.models : [];
  const verified = new Set();
  const capabilityModels = entry?.capability?.models;
  if (capabilityModels && typeof capabilityModels === "object") {
    for (const [id, value] of Object.entries(capabilityModels)) {
      if (value?.ok) verified.add(id);
    }
  }
  const ids = models
    .map((model) => String(model?.id || ""))
    .filter(Boolean);
  return [...ids].sort((a, b) => {
    const va = verified.has(a) ? 0 : 1;
    const vb = verified.has(b) ? 0 : 1;
    return va - vb;
  });
}

// Reason text for the disabled option, e.g. "API key needed".
export function providerUnusableReason(entry) {
  if (providerIsUsable(entry)) return "";
  return String(entry?.unusableReason || "API key needed");
}
