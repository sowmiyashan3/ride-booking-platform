// JSON Web Tokens (HS256) for authenticating riders, drivers and admins.
//
// A token is three base64url parts:  header.payload.signature
//   header    {"alg":"HS256","typ":"JWT"}
//   payload   {"sub":"42","role":"driver","iat":...,"exp":...,"iss":"uber-lite","jti":"<random>"}
//   signature HMAC-SHA256(secret, header + "." + payload)
//
// The server never stores sessions: whoever holds a token signed with the
// server's secret is who the token says. So verify() is strict:
//   * the signature is checked FIRST, with a constant-time comparison (a normal
//     memcmp would leak how many bytes matched through its timing);
//   * only "HS256" is accepted: a token claiming "alg":"none" (unsigned) or any
//     other algorithm is rejected, a classic JWT attack;
//   * expiry, issuer and role are checked only after the signature is valid.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ul::auth {

enum class Role : uint8_t { Rider, Driver, Admin };

struct Claims {
    int64_t sub = 0;  // rider id, driver id, or 0 for admin
    Role role = Role::Rider;
    int64_t iat = 0;  // issued at (unix seconds)
    int64_t exp = 0;  // expires at (unix seconds)
    std::string jti;  // unique token id (random, filled in by sign()); what revocation refers to
};

enum class VerifyError : uint8_t { None, Malformed, BadAlgorithm, BadSignature, Expired, BadClaims };

struct VerifyResult {
    std::optional<Claims> claims;
    VerifyError error = VerifyError::None;
};

std::string base64url_encode(std::string_view data);
std::optional<std::string> base64url_decode(std::string_view data);

// Signs claims with HMAC-SHA256. An empty c.jti gets a fresh random id.
std::string sign(const Claims& c, std::string_view secret);

// Verifies a token. `leeway_s` tolerates small clock differences.
VerifyResult verify(std::string_view token, std::string_view secret, int64_t now_s, int64_t leeway_s = 30);

// Cryptographic helpers (OpenSSL), also used for refresh tokens.
std::string random_token(std::size_t bytes);  // base64url of `bytes` random bytes (RAND_bytes)
std::string sha256_hex(std::string_view data);

std::string_view to_string(Role r);
std::optional<Role> role_from(std::string_view s);
std::string_view to_string(VerifyError e);

}  // namespace ul::auth
