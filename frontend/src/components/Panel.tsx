import { useRef, useState, type ReactNode } from "react";
import { ApiError, type Auth, type Session } from "../lib/auth";
import { randomId } from "../lib/geo";

/** The floating panel over the map (a bottom sheet on phones). */
export function Panel({ title, who, children }: { title: string; who: ReactNode; children: ReactNode }) {
  return (
    <section className="panel" aria-live="polite">
      <h1>{title}</h1>
      <p className="who">{who}</p>
      <div id="view">{children}</div>
    </section>
  );
}

export function Who({ session, label, blurb, extra, onSignOut }: { session: Session; label: string; blurb: string; extra?: string; onSignOut: () => void }) {
  if (!session.token) return <>{blurb}</>;
  return (
    <>
      {label} #{session.id}
      {extra ? ` · ${extra}` : ""} ·{" "}
      <a
        href="#"
        onClick={(e) => {
          e.preventDefault();
          onSignOut();
        }}
      >
        Sign out
      </a>
    </>
  );
}

/** Development sign-in: any numeric ID. The input is uncontrolled (read on submit). */
export function SignIn({ auth, inputId, label, hint }: { auth: Auth; inputId: string; label: string; hint: string }) {
  const input = useRef<HTMLInputElement>(null);
  const [error, setError] = useState("");
  const [busy, setBusy] = useState(false);
  return (
    <>
      <p className="step-title">Sign in</p>
      <p className="hint">{hint}</p>
      <label htmlFor={inputId}>{label} ID</label>
      <input id={inputId} ref={input} type="number" min={1} max={100000} defaultValue={randomId()} />
      <button
        id="go"
        disabled={busy}
        onClick={async () => {
          setBusy(true);
          setError("");
          try {
            await auth.signIn(Number(input.current?.value));
          } catch (e) {
            setError(e instanceof ApiError ? e.message : "Couldn't reach the server.");
          } finally {
            setBusy(false);
          }
        }}
      >
        Sign in as {label.toLowerCase()}
      </button>
      {error && <p className="msg error">{error}</p>}
    </>
  );
}

export function SpeedPicker({ speed, onChange }: { speed: number; onChange: (x: number) => void }) {
  return (
    <div className="seg" role="group" aria-label="Driving speed">
      {[1, 4, 10].map((x) => (
        <button key={x} aria-pressed={speed === x} data-speed={x} onClick={() => onChange(x)}>
          {x}× speed
        </button>
      ))}
    </div>
  );
}
