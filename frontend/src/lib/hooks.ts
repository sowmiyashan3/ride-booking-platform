import { useEffect, useLayoutEffect, useRef } from "react";

/** Keeps a ref pointing at the latest value. WebSocket handlers and timers are set up
 *  once, but must see the current state; reading it through this ref avoids stale
 *  closures without tearing the socket down on every render. */
export function useLatest<T>(value: T) {
  const ref = useRef(value);
  useLayoutEffect(() => {
    ref.current = value;
  });
  return ref;
}

/** setInterval that always calls the latest callback. */
export function useInterval(fn: () => void, ms: number | null) {
  const latest = useLatest(fn);
  useEffect(() => {
    if (ms === null) return;
    const t = setInterval(() => latest.current(), ms);
    return () => clearInterval(t);
  }, [ms, latest]);
}
