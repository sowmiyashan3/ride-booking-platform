#include <gtest/gtest.h>

#include <atomic>
#include <random>
#include <thread>
#include <vector>

#include "core/auth/jwt.h"

using namespace ul::auth;

namespace {
const std::string kSecret = "test-secret-that-is-at-least-32-bytes-long";
constexpr int64_t kNow = 1'800'000'000;

Claims claims(int64_t sub, Role role, int64_t ttl = 3600) { return {sub, role, kNow, kNow + ttl, ""}; }

// Replace one part (0 header, 1 payload, 2 signature) of a token.
std::string with_part(const std::string& tok, int part, const std::string& value) {
    auto d1 = tok.find('.'), d2 = tok.find('.', d1 + 1);
    std::string parts[3] = {tok.substr(0, d1), tok.substr(d1 + 1, d2 - d1 - 1), tok.substr(d2 + 1)};
    parts[part] = value;
    return parts[0] + "." + parts[1] + "." + parts[2];
}
}  // namespace

TEST(Base64Url, RoundTripAllLengths) {
    std::mt19937 rng(3);
    for (int len = 0; len < 70; ++len) {
        std::string s(static_cast<size_t>(len), '\0');
        for (auto& c : s) c = static_cast<char>(rng() & 0xFF);
        auto enc = base64url_encode(s);
        EXPECT_EQ(enc.find_first_of("+/="), std::string::npos);  // URL-safe, no padding
        auto dec = base64url_decode(enc);
        ASSERT_TRUE(dec.has_value()) << len;
        EXPECT_EQ(*dec, s);
    }
    EXPECT_EQ(base64url_encode("hello"), "aGVsbG8");
    EXPECT_FALSE(base64url_decode("aGVsbG8=").has_value());  // padding is not base64url
    EXPECT_FALSE(base64url_decode("a").has_value());         // impossible length
    EXPECT_FALSE(base64url_decode("a+b/").has_value());      // standard-base64 characters
}

TEST(Jwt, SignVerifyRoundTrip) {
    for (Role r : {Role::Rider, Role::Driver, Role::Admin}) {
        auto tok = sign(claims(r == Role::Admin ? 0 : 42, r), kSecret);
        auto res = verify(tok, kSecret, kNow + 10);
        ASSERT_TRUE(res.claims.has_value()) << to_string(res.error);
        EXPECT_EQ(res.claims->role, r);
        EXPECT_EQ(res.claims->sub, r == Role::Admin ? 0 : 42);
    }
}

TEST(Jwt, WrongSecretRejected) {
    auto tok = sign(claims(42, Role::Driver), kSecret);
    EXPECT_EQ(verify(tok, "another-secret-that-is-32-bytes-long!!", kNow).error, VerifyError::BadSignature);
}

TEST(Jwt, TamperedPayloadRejected) {
    // An attacker turns themselves from rider 42 into an admin by editing the payload.
    auto tok = sign(claims(42, Role::Rider), kSecret);
    std::string evil = R"({"sub":"0","role":"admin","iat":1800000000,"exp":1900000000,"iss":"uber-lite"})";
    EXPECT_EQ(verify(with_part(tok, 1, base64url_encode(evil)), kSecret, kNow).error, VerifyError::BadSignature);
}

TEST(Jwt, AlgNoneRejected) {
    // Classic attack: "alg":"none" with an empty signature.
    auto tok = sign(claims(42, Role::Rider), kSecret);
    std::string none = base64url_encode(R"({"alg":"none","typ":"JWT"})");
    EXPECT_EQ(verify(with_part(with_part(tok, 0, none), 2, ""), kSecret, kNow).error, VerifyError::BadAlgorithm);
    std::string hs512 = base64url_encode(R"({"alg":"HS512","typ":"JWT"})");
    EXPECT_EQ(verify(with_part(tok, 0, hs512), kSecret, kNow).error, VerifyError::BadAlgorithm);
}

TEST(Jwt, FlippedSignatureBitRejected) {
    auto tok = sign(claims(42, Role::Driver), kSecret);
    std::string bad = tok;
    bad.back() = bad.back() == 'A' ? 'B' : 'A';
    EXPECT_NE(verify(bad, kSecret, kNow).error, VerifyError::None);
}

TEST(Jwt, ExpiryWithLeeway) {
    auto tok = sign(claims(7, Role::Rider, 60), kSecret);
    EXPECT_TRUE(verify(tok, kSecret, kNow + 60).claims.has_value());
    EXPECT_TRUE(verify(tok, kSecret, kNow + 60 + 30).claims.has_value());  // within 30 s leeway
    EXPECT_EQ(verify(tok, kSecret, kNow + 60 + 31).error, VerifyError::Expired);
    EXPECT_EQ(verify(tok, kSecret, kNow - 3600).error, VerifyError::BadClaims);  // issued in the future
}

TEST(Jwt, MalformedInputsRejected) {
    for (const std::string& bad : std::vector<std::string>{"", "abc", "a.b", "a.b.c.d", "...", "!!!.???.###", std::string(5000, 'a')})
        EXPECT_FALSE(verify(bad, kSecret, kNow).claims.has_value()) << bad.substr(0, 20);
}

TEST(Jwt, BadClaimsRejectedEvenWhenSigned) {
    // Correctly signed tokens with nonsense claims must still be refused.
    Claims c = claims(42, Role::Rider);
    c.sub = 0;  // a rider must have a real id
    EXPECT_EQ(verify(sign(c, kSecret), kSecret, kNow).error, VerifyError::BadClaims);
    c.sub = -5;
    EXPECT_EQ(verify(sign(c, kSecret), kSecret, kNow).error, VerifyError::BadClaims);
}

#include <openssl/evp.h>
#include <openssl/hmac.h>

namespace {
// Builds a correctly signed token around an arbitrary payload.
std::string sign_raw(const std::string& payload_json) {
    std::string in = base64url_encode(R"({"alg":"HS256","typ":"JWT"})") + "." + base64url_encode(payload_json);
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    HMAC(EVP_sha256(), kSecret.data(), static_cast<int>(kSecret.size()),
         reinterpret_cast<const unsigned char*>(in.data()), in.size(), out, &len);
    return in + "." + base64url_encode(std::string(reinterpret_cast<char*>(out), len));
}
}  // namespace

TEST(Jwt, SignedButInvalidClaims) {
    // Sanity check: a hand-built valid token passes.
    EXPECT_TRUE(verify(sign_raw(R"({"sub":"9","role":"rider","iat":1800000000,"exp":1800003600,"iss":"uber-lite"})"),
                       kSecret, kNow).claims.has_value());
    // wrong issuer, unknown role, missing exp, non-numeric sub, numeric sub type
    for (const char* p : {R"({"sub":"9","role":"rider","iat":1800000000,"exp":1800003600,"iss":"evil"})",
                          R"({"sub":"9","role":"superuser","iat":1800000000,"exp":1800003600,"iss":"uber-lite"})",
                          R"({"sub":"9","role":"rider","iat":1800000000,"iss":"uber-lite"})",
                          R"({"sub":"9x","role":"rider","iat":1800000000,"exp":1800003600,"iss":"uber-lite"})",
                          R"({"sub":9,"role":"rider","iat":1800000000,"exp":1800003600,"iss":"uber-lite"})"})
        EXPECT_EQ(verify(sign_raw(p), kSecret, kNow).error, VerifyError::BadClaims) << p;
    // duplicate keys: which "role" wins would be ambiguous, so the whole token is refused
    EXPECT_EQ(verify(sign_raw(R"({"sub":"9","role":"rider","role":"admin","iat":1800000000,"exp":1800003600,"iss":"uber-lite"})"),
                     kSecret, kNow).error, VerifyError::Malformed);
}

// ---- jti and revocation ------------------------------------------------------

#include "core/auth/revocation.h"

TEST(Auth, EveryTokenGetsAUniqueJti) {
    using namespace ul::auth;
    Claims c{42, Role::Rider, 1000, 2000, ""};
    auto a = verify(sign(c, "k"), "k", 1500), b = verify(sign(c, "k"), "k", 1500);
    ASSERT_TRUE(a.claims && b.claims);
    EXPECT_FALSE(a.claims->jti.empty());
    EXPECT_NE(a.claims->jti, b.claims->jti);
    c.jti = "fixed-id";
    EXPECT_EQ(verify(sign(c, "k"), "k", 1500).claims->jti, "fixed-id");
}

TEST(Auth, RevokeOneTokenOrAWholeUser) {
    using namespace ul::auth;
    RevocationList rl;
    Claims t1{42, Role::Rider, 1000, 2000, "aaa"}, t2{42, Role::Rider, 1000, 2000, "bbb"};
    Claims other{43, Role::Rider, 1000, 2000, "ccc"}, driver42{42, Role::Driver, 1000, 2000, "ddd"};
    EXPECT_FALSE(rl.is_revoked(t1));
    EXPECT_TRUE(rl.revoke_token("aaa", 2000));
    EXPECT_FALSE(rl.revoke_token("aaa", 2000));  // already there
    EXPECT_TRUE(rl.is_revoked(t1));
    EXPECT_FALSE(rl.is_revoked(t2));
    // Every rider-42 token issued before t=1500 is void; later ones and other users aren't.
    rl.revoke_subject(Role::Rider, 42, 1500);
    EXPECT_TRUE(rl.is_revoked(t2));
    EXPECT_FALSE(rl.is_revoked(other));
    EXPECT_FALSE(rl.is_revoked(driver42));  // same id, different role
    Claims fresh{42, Role::Rider, 1600, 2600, "eee"};
    EXPECT_FALSE(rl.is_revoked(fresh));
}

TEST(Auth, RevocationReplacePrunesExpiredEntries) {
    using namespace ul::auth;
    RevocationList rl;
    RevocationList::Snapshot s;
    s.jti_until["old"] = 100;   // token already expired: nothing left to revoke
    s.jti_until["live"] = 900;
    s.subject_after["rider:7"] = 50;
    rl.replace(std::move(s), 500);
    EXPECT_EQ(rl.snapshot()->jti_until.count("old"), 0u);
    EXPECT_EQ(rl.snapshot()->jti_until.count("live"), 1u);
    EXPECT_EQ(rl.size(), 2u);
}

TEST(Auth, RevocationReadersSeeConsistentSnapshotsUnderChurn) {
    using namespace ul::auth;
    RevocationList rl;
    std::atomic<bool> stop{false};
    std::atomic<long> checks{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r)
        readers.emplace_back([&] {
            Claims c{1, Role::Driver, 10, 1 << 30, "x"};
            while (!stop.load()) {
                rl.is_revoked(c);
                checks.fetch_add(1);
            }
        });
    for (int i = 0; i < 2000; ++i) rl.revoke_token("t" + std::to_string(i), 1 << 30);
    stop = true;
    for (auto& t : readers) t.join();
    EXPECT_EQ(rl.size(), 2000u);
    EXPECT_GT(checks.load(), 0);
}

TEST(Auth, RandomTokensAndHashes) {
    using namespace ul::auth;
    auto a = random_token(32), b = random_token(32);
    EXPECT_EQ(a.size(), 43u);  // 32 bytes -> 43 base64url chars
    EXPECT_NE(a, b);
    EXPECT_EQ(sha256_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}
