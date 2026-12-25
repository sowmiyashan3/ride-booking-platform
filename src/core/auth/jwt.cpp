#include "core/auth/jwt.h"

#include <json/json.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <stdexcept>

#include <array>
#include <memory>

namespace ul::auth {

namespace {

constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
constexpr std::string_view kIssuer = "uber-lite";

std::array<int8_t, 256> make_decode_table() {
    std::array<int8_t, 256> t{};
    t.fill(-1);
    for (int i = 0; i < 64; ++i) t[static_cast<unsigned char>(kAlphabet[i])] = static_cast<int8_t>(i);
    return t;
}
const std::array<int8_t, 256> kDecode = make_decode_table();

std::string hmac_sha256(std::string_view key, std::string_view data) {
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), reinterpret_cast<const unsigned char*>(data.data()),
         data.size(), out, &len);
    return std::string(reinterpret_cast<char*>(out), len);
}

std::string compact_json(const Json::Value& v) {
    Json::StreamWriterBuilder b;
    b["indentation"] = "";
    return Json::writeString(b, v);
}

std::optional<Json::Value> parse_json_object(std::string_view s) {
    Json::CharReaderBuilder rb;
    rb["strictRoot"] = true;
    rb["rejectDupKeys"] = true;  // {"role":"rider","role":"admin"} must not be ambiguous
    std::unique_ptr<Json::CharReader> r(rb.newCharReader());
    Json::Value v;
    std::string errs;
    if (!r->parse(s.data(), s.data() + s.size(), &v, &errs) || !v.isObject()) return std::nullopt;
    return v;
}

}  // namespace

std::string base64url_encode(std::string_view in) {
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t i = 0;
    auto byte = [&](std::size_t k) { return static_cast<uint32_t>(static_cast<unsigned char>(in[k])); };
    for (; i + 2 < in.size(); i += 3) {
        uint32_t n = (byte(i) << 16) | (byte(i + 1) << 8) | byte(i + 2);
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += kAlphabet[(n >> 6) & 63];
        out += kAlphabet[n & 63];
    }
    if (i + 1 == in.size()) {  // 1 byte left -> 2 chars, no padding (base64url)
        uint32_t n = byte(i) << 16;
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
    } else if (i + 2 == in.size()) {  // 2 bytes left -> 3 chars
        uint32_t n = (byte(i) << 16) | (byte(i + 1) << 8);
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += kAlphabet[(n >> 6) & 63];
    }
    return out;
}

std::optional<std::string> base64url_decode(std::string_view in) {
    if (in.size() % 4 == 1) return std::nullopt;  // impossible length
    std::string out;
    out.reserve(in.size() * 3 / 4);
    uint32_t buf = 0;
    int bits = 0;
    for (char ch : in) {
        int8_t v = kDecode[static_cast<unsigned char>(ch)];
        if (v < 0) return std::nullopt;  // '=' padding, '+', '/' or junk: not base64url
        buf = (buf << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((buf >> bits) & 0xFF);
        }
    }
    if (bits > 0 && (buf & ((1u << bits) - 1)) != 0) return std::nullopt;  // non-canonical trailing bits
    return out;
}

std::string_view to_string(Role r) {
    switch (r) {
        case Role::Rider: return "rider";
        case Role::Driver: return "driver";
        case Role::Admin: return "admin";
    }
    return "?";
}

std::optional<Role> role_from(std::string_view s) {
    if (s == "rider") return Role::Rider;
    if (s == "driver") return Role::Driver;
    if (s == "admin") return Role::Admin;
    return std::nullopt;
}

std::string_view to_string(VerifyError e) {
    switch (e) {
        case VerifyError::None: return "ok";
        case VerifyError::Malformed: return "malformed_token";
        case VerifyError::BadAlgorithm: return "unsupported_algorithm";
        case VerifyError::BadSignature: return "bad_signature";
        case VerifyError::Expired: return "token_expired";
        case VerifyError::BadClaims: return "bad_claims";
    }
    return "?";
}

std::string random_token(std::size_t bytes) {
    std::string raw(bytes, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char*>(raw.data()), static_cast<int>(bytes)) != 1)
        throw std::runtime_error("RAND_bytes failed");
    return base64url_encode(raw);
}

std::string sha256_hex(std::string_view data) {
    unsigned char md[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), md);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out(2 * SHA256_DIGEST_LENGTH, '0');
    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        out[2 * static_cast<std::size_t>(i)] = hex[md[i] >> 4];
        out[2 * static_cast<std::size_t>(i) + 1] = hex[md[i] & 15];
    }
    return out;
}

std::string sign(const Claims& c, std::string_view secret) {
    Json::Value h;
    h["alg"] = "HS256";
    h["typ"] = "JWT";
    Json::Value p;
    p["sub"] = std::to_string(c.sub);
    p["role"] = std::string(to_string(c.role));
    p["iat"] = static_cast<Json::Int64>(c.iat);
    p["exp"] = static_cast<Json::Int64>(c.exp);
    p["iss"] = std::string(kIssuer);
    p["jti"] = c.jti.empty() ? random_token(16) : c.jti;
    std::string signing_input = base64url_encode(compact_json(h)) + "." + base64url_encode(compact_json(p));
    return signing_input + "." + base64url_encode(hmac_sha256(secret, signing_input));
}

VerifyResult verify(std::string_view token, std::string_view secret, int64_t now_s, int64_t leeway_s) {
    auto fail = [](VerifyError e) { return VerifyResult{std::nullopt, e}; };
    if (token.size() > 4096) return fail(VerifyError::Malformed);
    auto d1 = token.find('.');
    if (d1 == std::string_view::npos) return fail(VerifyError::Malformed);
    auto d2 = token.find('.', d1 + 1);
    if (d2 == std::string_view::npos || token.find('.', d2 + 1) != std::string_view::npos)
        return fail(VerifyError::Malformed);
    std::string_view h64 = token.substr(0, d1), p64 = token.substr(d1 + 1, d2 - d1 - 1), s64 = token.substr(d2 + 1);

    // 1. Header: only HS256. ("alg":"none" would mean "trust me, unsigned".)
    auto hraw = base64url_decode(h64);
    if (!hraw) return fail(VerifyError::Malformed);
    auto hdr = parse_json_object(*hraw);
    if (!hdr) return fail(VerifyError::Malformed);
    if (!(*hdr)["alg"].isString() || (*hdr)["alg"].asString() != "HS256") return fail(VerifyError::BadAlgorithm);

    // 2. Signature, compared in constant time, BEFORE we look at the claims.
    auto sig = base64url_decode(s64);
    if (!sig) return fail(VerifyError::Malformed);
    std::string expected = hmac_sha256(secret, token.substr(0, d2));
    if (sig->size() != expected.size() || CRYPTO_memcmp(sig->data(), expected.data(), expected.size()) != 0)
        return fail(VerifyError::BadSignature);

    // 3. Claims (now trustworthy: they were signed with our secret).
    auto praw = base64url_decode(p64);
    if (!praw) return fail(VerifyError::Malformed);
    auto pl = parse_json_object(*praw);
    if (!pl) return fail(VerifyError::Malformed);
    const Json::Value& p = *pl;
    if (!p["iss"].isString() || p["iss"].asString() != kIssuer) return fail(VerifyError::BadClaims);
    if (!p["sub"].isString() || !p["role"].isString() || !p["exp"].isIntegral() || !p["iat"].isIntegral())
        return fail(VerifyError::BadClaims);
    auto role = role_from(p["role"].asString());
    if (!role) return fail(VerifyError::BadClaims);
    Claims c;
    c.role = *role;
    try {
        std::size_t used = 0;
        std::string sub = p["sub"].asString();
        c.sub = std::stoll(sub, &used);
        if (used != sub.size() || c.sub < 0) return fail(VerifyError::BadClaims);
    } catch (...) {
        return fail(VerifyError::BadClaims);
    }
    if (c.role != Role::Admin && c.sub == 0) return fail(VerifyError::BadClaims);
    c.iat = p["iat"].asInt64();
    c.exp = p["exp"].asInt64();
    if (p.isMember("jti")) {
        if (!p["jti"].isString() || p["jti"].asString().empty() || p["jti"].asString().size() > 64)
            return fail(VerifyError::BadClaims);
        c.jti = p["jti"].asString();
    }
    if (c.iat > now_s + leeway_s) return fail(VerifyError::BadClaims);  // issued in the future
    if (now_s > c.exp + leeway_s) return fail(VerifyError::Expired);
    return VerifyResult{std::move(c), VerifyError::None};
}

}  // namespace ul::auth
