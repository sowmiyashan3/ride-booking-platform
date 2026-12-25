// Token revocation: "this token (or every token of this user) is no longer valid,
// even though its signature is fine and it hasn't expired yet."
//
// JWTs are stateless, which is why they're fast: verifying one needs no database.
// The price is that you can't "log out" a token. This list is the standard fix,
// kept small on purpose:
//
//   * revoke one token        by its jti (random token id), until the token's exp.
//     After exp the entry is useless (the token is expired anyway) and is pruned,
//     so the list never grows without bound.
//   * revoke a whole user     "tokens of rider 42 issued before time T are void"
//     (password change, account banned, stolen refresh token).
//
// Readers (every request and WebSocket handshake) must not lock or touch the network.
// So the list is an immutable snapshot behind std::atomic<std::shared_ptr>:
// writers copy, modify, and swap; readers load the pointer and look up. Revocations
// are rare, checks are constant: copy-on-write is the right trade.
//
// Across several servers, the snapshot is synchronised from Redis about once a
// second (server/revocation_sync.cpp), so a revocation takes effect everywhere in
// ~1 s, and immediately on the server that issued it.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/auth/jwt.h"

namespace ul::auth {

class RevocationList {
public:
    struct Snapshot {
        std::unordered_map<std::string, int64_t> jti_until;      // jti -> token exp (unix s)
        std::unordered_map<std::string, int64_t> subject_after;  // "role:id" -> tokens with iat < this are void
    };

    RevocationList() : snap_(std::make_shared<const Snapshot>()) {}

    static std::string subject_key(Role role, int64_t id);

    // Lock-free check, safe from any thread.
    bool is_revoked(const Claims& c) const;

    // Local changes (copy-on-write). Return true if the list changed.
    bool revoke_token(const std::string& jti, int64_t exp_s);
    bool revoke_subject(Role role, int64_t id, int64_t after_s);

    // Replace everything (sync from the shared store), dropping entries whose
    // token has expired.
    void replace(Snapshot s, int64_t now_s);

    std::shared_ptr<const Snapshot> snapshot() const { return snap_.load(std::memory_order_acquire); }
    std::size_t size() const;

private:
    std::atomic<std::shared_ptr<const Snapshot>> snap_;
    std::mutex write_mu_;  // serialises writers only
};

}  // namespace ul::auth
