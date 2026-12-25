-- Refresh tokens (see src/server/auth_api.cpp).
-- Only the SHA-256 hash of each token is stored: a leaked table can't be used to log in.
-- family = every token descended from one login. Reusing an already-used token
-- revokes the whole family (it means the token was copied).
CREATE TABLE IF NOT EXISTS refresh_tokens (
    token_hash  TEXT PRIMARY KEY,
    family      TEXT NOT NULL,
    role        TEXT NOT NULL CHECK (role IN ('rider', 'driver', 'admin')),
    sub         BIGINT NOT NULL,
    issued_at   TIMESTAMPTZ NOT NULL DEFAULT now(),
    expires_at  TIMESTAMPTZ NOT NULL,
    used_at     TIMESTAMPTZ,
    revoked_at  TIMESTAMPTZ
);
CREATE INDEX IF NOT EXISTS refresh_tokens_family ON refresh_tokens (family);
CREATE INDEX IF NOT EXISTS refresh_tokens_subject ON refresh_tokens (role, sub);
