// Sign-in, token refresh and API calls, shared by the rider and driver apps.
//
// Development login: POST /v1/auth/dev-token returns an access token (15 min) and a
// refresh token. Both are kept in this tab's sessionStorage, so a reload keeps you
// signed in and a rider tab and a driver tab can be two different people. The access
// token is refreshed a minute before it expires.
//
// React components read the session through useSession(), which is built on
// useSyncExternalStore: every component re-renders when the token changes, and the
// WebSocket effects (which depend on the token) reconnect with the new one.
import { useSyncExternalStore } from "react";

export type Role = "rider" | "driver";

export interface Session {
  role?: Role;
  id?: number;
  token?: string;
  refresh?: string;
  expiresAt?: number;
}

export class ApiError extends Error {
  constructor(message: string, readonly status: number, readonly code?: string) {
    super(message);
  }
}

const MESSAGES: Record<string, string> = {
  outside_service_area: "That pickup is outside the area we serve. Pick a point inside the city.",
  rider_has_active_trip: "This rider already has a ride in progress. Sign in with another rider ID.",
  quote_expired: "That price expired. Get a new price.",
  wrong_node: "That area belongs to another server.",
  token_revoked: "You were signed out. Sign in again.",
};

interface TokenReply {
  id: number;
  access_token: string;
  refresh_token: string;
  expires_in_s: number;
}

export class Auth {
  private session: Session;
  private readonly key: string;
  private timer: ReturnType<typeof setTimeout> | undefined;
  private readonly listeners = new Set<() => void>();
  private refreshing: Promise<boolean> | null = null;

  constructor(readonly app: Role) {
    this.key = `ul-react-session-${app}`;
    this.session = JSON.parse(sessionStorage.getItem(this.key) ?? "{}") as Session;
    if (this.session.token) this.armRefresh();
  }

  // ---- store interface for useSyncExternalStore (the snapshot object is replaced on
  // every change, never mutated, so React can compare it by reference)
  subscribe = (fn: () => void) => {
    this.listeners.add(fn);
    return () => this.listeners.delete(fn);
  };
  get = (): Session => this.session;

  private set(next: Session) {
    this.session = next;
    if (next.token) sessionStorage.setItem(this.key, JSON.stringify(next));
    else sessionStorage.removeItem(this.key);
    this.armRefresh();
    this.listeners.forEach((fn) => fn());
  }

  private armRefresh() {
    clearTimeout(this.timer);
    if (!this.session.token || !this.session.expiresAt) return;
    const msLeft = this.session.expiresAt - Date.now() - 60_000;
    this.timer = setTimeout(() => void this.refresh(), Math.max(5_000, msLeft));
  }

  private fromReply(j: TokenReply): Session {
    return { token: j.access_token, refresh: j.refresh_token, expiresAt: Date.now() + j.expires_in_s * 1000 };
  }

  async signIn(id: number) {
    const r = await fetch("/v1/auth/dev-token", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ role: this.app, id }),
    });
    const j = await r.json();
    if (!r.ok) throw new ApiError(j.message ?? j.error ?? "Sign-in failed", r.status, j.error);
    this.set({ role: this.app, id: j.id, ...this.fromReply(j) });
  }

  // Refresh tokens work once (the server rotates them, and a reused one ends the
  // session), so concurrent callers share one refresh request.
  refresh(): Promise<boolean> {
    if (!this.session.refresh) return Promise.resolve(false);
    this.refreshing ??= (async () => {
      try {
        const r = await fetch("/v1/auth/refresh", {
          method: "POST",
          headers: { "content-type": "application/json" },
          body: JSON.stringify({ refresh_token: this.session.refresh }),
        });
        if (!r.ok) {
          this.signOut();
          return false;
        }
        this.set({ ...this.session, ...this.fromReply(await r.json()) });
        return true;
      } finally {
        this.refreshing = null;
      }
    })();
    return this.refreshing;
  }

  signOut() {
    const { token, refresh } = this.session;
    if (token) {
      fetch("/v1/auth/logout", {
        method: "POST",
        headers: { "content-type": "application/json", authorization: `Bearer ${token}` },
        body: JSON.stringify({ refresh_token: refresh }),
      }).catch(() => {});
    }
    this.set({});
  }

  async api<T>(path: string, opts: { method?: string; body?: unknown; headers?: Record<string, string> } = {}, retried = false): Promise<T> {
    const r = await fetch(path, {
      method: opts.method ?? "GET",
      headers: { "content-type": "application/json", authorization: `Bearer ${this.session.token}`, ...opts.headers },
      body: opts.body === undefined ? undefined : JSON.stringify(opts.body),
    });
    if (r.status === 401 && !retried && (await this.refresh())) return this.api<T>(path, opts, true);
    let j: Record<string, unknown> = {};
    try {
      j = await r.json();
    } catch {
      /* empty body */
    }
    if (!r.ok) {
      const code = typeof j.error === "string" ? j.error : undefined;
      const text = (code && MESSAGES[code]) || (typeof j.message === "string" ? j.message : `Request failed (${r.status})`);
      throw new ApiError(text, r.status, code);
    }
    return j as T;
  }

  // Browsers can't set headers on a WebSocket handshake, so the token goes in the URL.
  wsUrl(path: string) {
    const proto = location.protocol === "https:" ? "wss:" : "ws:";
    return `${proto}//${location.host}${path}?token=${encodeURIComponent(this.session.token ?? "")}`;
  }
}

export function useSession(auth: Auth): Session {
  return useSyncExternalStore(auth.subscribe, auth.get);
}
