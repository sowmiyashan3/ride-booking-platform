// revoked tokens and users, an immutable snapshot readers check without locks, synced from Redis every second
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

    // replace everything from the shared store and drop expired entries
    void replace(Snapshot s, int64_t now_s);

    std::shared_ptr<const Snapshot> snapshot() const { return snap_.load(std::memory_order_acquire); }
    std::size_t size() const;

private:
    std::atomic<std::shared_ptr<const Snapshot>> snap_;
    std::mutex write_mu_;  // serialises writers only
};

}  // namespace ul::auth
