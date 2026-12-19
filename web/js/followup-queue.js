// Composer follow-up queue state.
//
// Each session owns an ordered list of entries:
//   { id, text, displayText, state: "queued" | "cancelled", cancelling }
// Cancelled entries stay in the list so the queue is not silently erased when
// the user cancels a single entry or interrupts the active run.

function sessionKey(sessionId) {
  return String(sessionId || "");
}

export function getFollowUpQueue(queueBySession, sessionId) {
  const key = sessionKey(sessionId);
  if (!key) return [];
  return queueBySession.get(key) || [];
}

export function enqueueFollowUp(queueBySession, sessionId, entry = {}) {
  const key = sessionKey(sessionId);
  if (!key) return null;
  const list = queueBySession.get(key) || [];
  const id = Number(entry?.id) || 0;
  const text = String(entry?.text ?? "");
  if (id > 0) {
    const existing = list.find(
      (item) => item.id === id && item.state === "queued",
    );
    if (existing) return existing;
  } else if (text) {
    const existing = list.find(
      (item) => item.id === 0 && item.state === "queued" && item.text === text,
    );
    if (existing) return existing;
  }
  const item = {
    id,
    text,
    displayText: String(entry?.displayText ?? text),
    state: "queued",
    cancelling: false,
  };
  list.push(item);
  queueBySession.set(key, list);
  return item;
}

export function cancelFollowUp(queueBySession, sessionId, target) {
  const list = getFollowUpQueue(queueBySession, sessionId);
  let entry = null;
  if (target && typeof target === "object") {
    entry = list.find((item) => item === target) || null;
  }
  if (!entry) {
    const id =
      target && typeof target === "object"
        ? Number(target.id) || 0
        : Number(target) || 0;
    entry =
      list.find(
        (item) =>
          item.state === "queued" && id > 0 && item.id === id,
      ) || null;
  }
  if (!entry || entry.state !== "queued") return null;
  entry.state = "cancelled";
  entry.cancelling = false;
  return entry;
}

export function cancelAllFollowUps(queueBySession, sessionId) {
  let changed = 0;
  for (const entry of getFollowUpQueue(queueBySession, sessionId)) {
    if (entry.state !== "queued") continue;
    entry.state = "cancelled";
    entry.cancelling = false;
    changed += 1;
  }
  return changed;
}

export function markFollowUpSent(queueBySession, sessionId, target = {}) {
  const key = sessionKey(sessionId);
  if (!key) return null;
  const list = queueBySession.get(key);
  if (!list || list.length === 0) return null;
  const id = Number(target?.id) || 0;
  const text = String(target?.text ?? "");
  let index = -1;
  if (id > 0) {
    index = list.findIndex(
      (item) => item.state === "queued" && item.id === id,
    );
  }
  if (index < 0 && text) {
    index = list.findIndex(
      (item) =>
        item.state === "queued" &&
        id <= 0 &&
        (item.text === text || item.displayText === text),
    );
  }
  if (index < 0 && text) {
    index = list.findIndex(
      (item) => item.state === "queued" && item.text === text,
    );
  }
  if (index < 0) return null;
  const [removed] = list.splice(index, 1);
  return removed || null;
}

export function dismissFollowUp(queueBySession, sessionId, target) {
  const list = getFollowUpQueue(queueBySession, sessionId);
  if (list.length === 0) return false;
  let index = -1;
  if (target && typeof target === "object") {
    index = list.findIndex((item) => item === target);
  }
  if (index < 0) {
    const id =
      target && typeof target === "object"
        ? Number(target.id) || 0
        : Number(target) || 0;
    if (id > 0) {
      index = list.findIndex(
        (item) => item.state === "cancelled" && item.id === id,
      );
    }
  }
  if (index < 0) return false;
  list.splice(index, 1);
  return true;
}

// Seeds pending entries reported by agent.status so an already-queued
// follow-up still appears after a page reload or session switch.
export function syncFollowUpQueueFromStatus(queueBySession, status) {
  const runs = Array.isArray(status?.activeRuns) ? status.activeRuns : [];
  let changed = false;
  for (const run of runs) {
    const sessionId = sessionKey(run?.sessionId);
    if (!sessionId) continue;
    const followUps = Array.isArray(run?.followUps) ? run.followUps : [];
    for (const item of followUps) {
      const id = Number(item?.id) || 0;
      const text = String(item?.text ?? "");
      if (id <= 0 && !text) continue;
      const existing = getFollowUpQueue(queueBySession, sessionId).find(
        (entry) =>
          (id > 0 && entry.id === id) ||
          (entry.state === "queued" &&
            entry.id === 0 &&
            text &&
            entry.text === text),
      );
      if (existing) continue;
      enqueueFollowUp(queueBySession, sessionId, {
        id,
        text,
        displayText: text,
      });
      changed = true;
    }
  }
  return changed;
}
