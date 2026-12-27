// JSON-RPC 2.0 client over the WebView2 in-process bridge (design 7.1).
// The message schema is the same one `kantoku-cli --mode rpc` speaks.

export class RpcError extends Error {
  constructor(message, code = 0, data = null) {
    super(message);
    this.name = "RpcError";
    this.code = code;
    this.data = data;
  }
}

export const RPC_ERROR_CODES = {
  PARSE_ERROR: -32700,
  INVALID_REQUEST: -32600,
  METHOD_NOT_FOUND: -32601,
  INVALID_PARAMS: -32602,
  INTERNAL_ERROR: -32603,
  APPLICATION_ERROR: -32000,
  NOT_FOUND: -32001,
  CONFLICT: -32002,
  UNSUPPORTED: -32003,
  APPROVAL_REQUIRED: -32004,
  BUSY: -32005,
  TIMEOUT: -32006,
};

export class RpcClient {
  constructor({ defaultTimeoutMs = 30000 } = {}) {
    const webview =
      typeof window !== "undefined" && window.chrome && window.chrome.webview
        ? window.chrome.webview
        : null;
    this.webview = webview;
    this.defaultTimeoutMs = defaultTimeoutMs;
    this.pending = new Map();
    this.listeners = new Map();
    this.anyListeners = new Set();
    this.nextId = 1;
    if (webview) {
      webview.addEventListener("message", (event) => this.handleMessage(event.data));
    }
  }

  get available() {
    return Boolean(this.webview);
  }

  request(method, params = {}, options = {}) {
    if (!this.webview) {
      return Promise.reject(
        new RpcError("Native bridge is not available", RPC_ERROR_CODES.UNSUPPORTED),
      );
    }
    const id = this.nextId;
    this.nextId += 1;
    const timeoutMs =
      options.timeoutMs === undefined ? this.defaultTimeoutMs : options.timeoutMs;
    return new Promise((resolve, reject) => {
      let timer = 0;
      if (timeoutMs > 0) {
        timer = window.setTimeout(() => {
          this.pending.delete(id);
          reject(new RpcError(`${method} timed out`, RPC_ERROR_CODES.TIMEOUT));
        }, timeoutMs);
      }
      this.pending.set(id, { resolve, reject, timer, method });
      try {
        this.webview.postMessage({ jsonrpc: "2.0", id, method, params });
      } catch (error) {
        window.clearTimeout(timer);
        this.pending.delete(id);
        reject(error);
      }
    });
  }

  // Fails every in-flight request, e.g. when the workspace changes and their
  // answers must not land in the new workspace's state.
  cancelPending(reason) {
    const entries = [...this.pending.values()];
    this.pending.clear();
    for (const entry of entries) {
      if (entry.timer) window.clearTimeout(entry.timer);
      entry.reject(new RpcError(reason, RPC_ERROR_CODES.CONFLICT));
    }
  }

  // Listen to one event type ("agent.text_delta"), a family ("agent.*") or
  // every event ("*").  Returns an unsubscribe function.
  on(type, listener) {
    const key = String(type);
    if (!this.listeners.has(key)) this.listeners.set(key, new Set());
    this.listeners.get(key).add(listener);
    return () => this.listeners.get(key)?.delete(listener);
  }

  onAny(listener) {
    this.anyListeners.add(listener);
    return () => this.anyListeners.delete(listener);
  }

  handleMessage(message) {
    if (!message || typeof message !== "object") return;
    if (message.method === "event") {
      this.emitEvent(message.params || {});
      return;
    }
    if (!Object.prototype.hasOwnProperty.call(message, "id")) return;
    const entry = this.pending.get(message.id);
    if (!entry) return;
    this.pending.delete(message.id);
    if (entry.timer) window.clearTimeout(entry.timer);
    if (message.error) {
      entry.reject(
        new RpcError(
          message.error.message || `${entry.method} failed`,
          Number(message.error.code) || 0,
          message.error.data ?? null,
        ),
      );
    } else {
      entry.resolve(message.result);
    }
  }

  emitEvent(params) {
    const type = String(params.type || "");
    const family = `${type.split(".")[0]}.*`;
    for (const key of [type, family, "*"]) {
      const listeners = this.listeners.get(key);
      if (!listeners) continue;
      for (const listener of [...listeners]) {
        try {
          listener(params);
        } catch (error) {
          console.error("event listener failed", error);
        }
      }
    }
  }
}
