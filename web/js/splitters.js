// Resizable / collapsible three-pane layout.  Widths live in CSS custom
// properties on the workspace element so no inline style attributes are
// needed in markup (CSP style-src 'self').

function clamp(value, minimum, maximum) {
  return Math.min(maximum, Math.max(minimum, value));
}

export function createPaneController({ workspace, pane, handle, side, storageKey, initial, minimum = 180, maximum = 640 }) {
  const variable = side === "left" ? "--left-width" : "--right-width";
  let width = initial;
  let collapsed = false;
  let previousWidth = initial;

  const maximumForWindow = () =>
    Math.min(maximum, Math.max(minimum, Math.round(window.innerWidth * 0.55)));

  const apply = () => {
    workspace.style.setProperty(variable, `${collapsed ? 30 : Math.round(width)}px`);
  };

  const persist = () => {
    try {
      if (storageKey) {
        localStorage.setItem(
          storageKey,
          JSON.stringify({ width: previousWidth, collapsed }),
        );
      }
    } catch {
      // Storage may be unavailable; layout still works for this run.
    }
  };

  const setWidth = (next, { save = true } = {}) => {
    width = clamp(next, minimum, maximumForWindow());
    previousWidth = width;
    if (save) persist();
    apply();
  };

  const setCollapsed = (next, { save = true } = {}) => {
    if (collapsed === next) return;
    if (!next && previousWidth < minimum) previousWidth = initial;
    collapsed = next;
    if (save) persist();
    apply();
    pane.classList.toggle("collapsed", collapsed);
    handle.setAttribute("aria-expanded", String(!collapsed));
  };

  try {
    const stored = storageKey ? JSON.parse(localStorage.getItem(storageKey) || "null") : null;
    if (stored && typeof stored.width === "number") {
      previousWidth = clamp(stored.width, minimum, maximum);
      width = previousWidth;
      collapsed = Boolean(stored.collapsed);
    }
  } catch {
    // Ignore corrupt storage.
  }
  pane.classList.toggle("collapsed", collapsed);
  handle.setAttribute("aria-expanded", String(!collapsed));
  apply();

  let drag = null;
  handle.addEventListener("pointerdown", (event) => {
    if (event.button !== 0 || collapsed) return;
    event.preventDefault();
    handle.setPointerCapture(event.pointerId);
    drag = {
      pointerId: event.pointerId,
      startX: event.clientX,
      startWidth: pane.getBoundingClientRect().width,
    };
    document.body.classList.add("resizing");
    handle.classList.add("dragging");
  });
  handle.addEventListener("pointermove", (event) => {
    if (!drag || event.pointerId !== drag.pointerId) return;
    const delta = side === "left" ? event.clientX - drag.startX : drag.startX - event.clientX;
    setWidth(drag.startWidth + delta);
  });
  const endDrag = (event) => {
    if (!drag || (event && event.pointerId !== drag.pointerId)) return;
    drag = null;
    document.body.classList.remove("resizing");
    handle.classList.remove("dragging");
    persist();
  };
  handle.addEventListener("pointerup", endDrag);
  handle.addEventListener("pointercancel", endDrag);
  handle.addEventListener("lostpointercapture", endDrag);

  handle.addEventListener("keydown", (event) => {
    const step = event.shiftKey ? 48 : 16;
    if (event.key === "ArrowLeft" || event.key === "ArrowRight") {
      event.preventDefault();
      if (collapsed) setCollapsed(false);
      const direction = event.key === "ArrowLeft" ? -1 : 1;
      setWidth(width + direction * step * (side === "left" ? 1 : -1));
    } else if (event.key === "Enter" || event.key === " ") {
      event.preventDefault();
      setCollapsed(!collapsed);
    } else if (event.key === "Home") {
      event.preventDefault();
      setWidth(minimum);
    } else if (event.key === "End") {
      event.preventDefault();
      setWidth(maximumForWindow());
    }
  });
  handle.addEventListener("dblclick", () => setCollapsed(!collapsed));

  window.addEventListener("resize", () => {
    if (!collapsed) setWidth(width, { save: false });
  });

  return {
    setCollapsed,
    toggle: () => setCollapsed(!collapsed),
    isCollapsed: () => collapsed,
    width: () => width,
  };
}
