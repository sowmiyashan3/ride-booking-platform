import { useEffect, useLayoutEffect, useRef } from "react";

/** ref that always holds the latest value, so socket handlers don't see stale state */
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
