// Pure list ordering helpers used by pinned-group drag & drop.

// Moves fromId to the position of toId.  Unknown ids leave the list intact.
export function reorderIds(ids, fromId, toId) {
  const list = [...(ids || [])];
  const from = list.indexOf(fromId);
  const to = list.indexOf(toId);
  if (from < 0 || to < 0 || from === to) return list;
  const [moved] = list.splice(from, 1);
  list.splice(to, 0, moved);
  return list;
}
