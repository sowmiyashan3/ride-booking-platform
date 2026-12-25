#include "core/auth/revocation.h"

namespace ul::auth {

std::string RevocationList::subject_key(Role role, int64_t id) {
    return std::string(to_string(role)) + ":" + std::to_string(id);
}

bool RevocationList::is_revoked(const Claims& c) const {
    auto s = snap_.load(std::memory_order_acquire);
    if (!c.jti.empty() && !s->jti_until.empty() && s->jti_until.count(c.jti)) return true;
    if (s->subject_after.empty()) return false;
    auto it = s->subject_after.find(subject_key(c.role, c.sub));
    return it != s->subject_after.end() && c.iat < it->second;
}

bool RevocationList::revoke_token(const std::string& jti, int64_t exp_s) {
    if (jti.empty()) return false;
    std::lock_guard<std::mutex> lk(write_mu_);
    auto cur = snap_.load(std::memory_order_acquire);
    if (cur->jti_until.count(jti)) return false;
    auto next = std::make_shared<Snapshot>(*cur);
    next->jti_until[jti] = exp_s;
    snap_.store(std::move(next), std::memory_order_release);
    return true;
}

bool RevocationList::revoke_subject(Role role, int64_t id, int64_t after_s) {
    std::lock_guard<std::mutex> lk(write_mu_);
    auto cur = snap_.load(std::memory_order_acquire);
    std::string key = subject_key(role, id);
    auto it = cur->subject_after.find(key);
    if (it != cur->subject_after.end() && it->second >= after_s) return false;
    auto next = std::make_shared<Snapshot>(*cur);
    next->subject_after[key] = after_s;
    snap_.store(std::move(next), std::memory_order_release);
    return true;
}

void RevocationList::replace(Snapshot s, int64_t now_s) {
    for (auto it = s.jti_until.begin(); it != s.jti_until.end();)
        it = it->second < now_s ? s.jti_until.erase(it) : std::next(it);
    std::lock_guard<std::mutex> lk(write_mu_);
    snap_.store(std::make_shared<const Snapshot>(std::move(s)), std::memory_order_release);
}

std::size_t RevocationList::size() const {
    auto s = snap_.load(std::memory_order_acquire);
    return s->jti_until.size() + s->subject_after.size();
}

}  // namespace ul::auth
