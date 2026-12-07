#pragma once
// Ed25519 signature verification (RFC 8032), portable and self-contained: SHA-512 and the curve arithmetic follow
// TweetNaCl (public domain). Verification only; it handles public data, so it needs no constant-time care.
// ed25519::verify(signature[64], message, public_key[32]) -> true when the signature is valid.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace ed25519 {
namespace detail {

// ---- SHA-512 ----
inline constexpr uint64_t kK[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull,
    0x3956c25bf348b538ull, 0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull,
    0xd807aa98a3030242ull, 0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
    0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull, 0xc19bf174cf692694ull,
    0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
    0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull,
    0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull, 0x06ca6351e003826full, 0x142929670a0e6e70ull,
    0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
    0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
    0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull,
    0xd192e819d6ef5218ull, 0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
    0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull,
    0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull,
    0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull,
    0xca273eceea26619cull, 0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull,
    0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
    0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull, 0x431d67c49c100d4cull,
    0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull};

inline uint64_t rotr(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }

class Sha512 {
public:
    void update(const uint8_t* p, size_t n)
    {
        total_ += n;
        while (n) {
            size_t take = 128 - used_ < n ? 128 - used_ : n;
            memcpy(buf_ + used_, p, take);
            used_ += take;
            p += take;
            n -= take;
            if (used_ == 128) {
                block(buf_);
                used_ = 0;
            }
        }
    }
    void finish(uint8_t out[64])
    {
        const uint64_t bits = total_ * 8;
        uint8_t pad = 0x80;
        update(&pad, 1);
        pad = 0;
        while (used_ != 112) update(&pad, 1);
        uint8_t len[16] = {};
        for (int i = 0; i < 8; ++i) len[15 - i] = uint8_t(bits >> (8 * i));
        update(len, 16);
        for (int i = 0; i < 8; ++i)
            for (int j = 0; j < 8; ++j) out[8 * i + j] = uint8_t(h_[i] >> (56 - 8 * j));
    }

private:
    void block(const uint8_t* p)
    {
        uint64_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = 0;
            for (int j = 0; j < 8; ++j) w[i] = (w[i] << 8) | p[8 * i + j];
        }
        for (int i = 16; i < 80; ++i) {
            const uint64_t s0 = rotr(w[i - 15], 1) ^ rotr(w[i - 15], 8) ^ (w[i - 15] >> 7);
            const uint64_t s1 = rotr(w[i - 2], 19) ^ rotr(w[i - 2], 61) ^ (w[i - 2] >> 6);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint64_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
        for (int i = 0; i < 80; ++i) {
            const uint64_t t1 = h + (rotr(e, 14) ^ rotr(e, 18) ^ rotr(e, 41)) + ((e & f) ^ (~e & g)) + kK[i] + w[i];
            const uint64_t t2 = (rotr(a, 28) ^ rotr(a, 34) ^ rotr(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
    }
    uint64_t h_[8] = {0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
                      0x510e527fade682d1ull, 0x9b05688c2b3e6c1full, 0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull};
    uint8_t buf_[128] = {};
    size_t used_ = 0;
    uint64_t total_ = 0;
};

// ---- GF(2^255 - 19), 16 limbs of 16 bits ----
using gf = int64_t[16];
inline constexpr int64_t kGf0[16] = {};
inline constexpr int64_t kGf1[16] = {1};
inline constexpr int64_t kD[16] = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
                                   0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203};
inline constexpr int64_t kD2[16] = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
                                    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406};
inline constexpr int64_t kX[16] = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
                                   0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169};
inline constexpr int64_t kY[16] = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                                   0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666};
inline constexpr int64_t kI[16] = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
                                   0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};
// the group order L, little endian
inline constexpr int64_t kL[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                                   0xa2, 0xde, 0xf9, 0xde, 0x14, 0,    0,    0,    0,    0,    0,
                                   0,    0,    0,    0,    0,    0,    0,    0,    0,    0x10};

inline void set(gf r, const int64_t* a) { for (int i = 0; i < 16; ++i) r[i] = a[i]; }
inline void car(gf o)
{
    for (int i = 0; i < 16; ++i) {
        o[i] += int64_t(1) << 16;
        const int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c * 65536;
    }
}
inline void sel(gf p, gf q, int b)
{
    const int64_t c = ~(int64_t(b) - 1);
    for (int i = 0; i < 16; ++i) {
        const int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}
inline void pack25519(uint8_t* o, const int64_t* n)
{
    gf m, t;
    set(t, n);
    car(t);
    car(t);
    car(t);
    for (int j = 0; j < 2; ++j) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        const int b = int((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel(t, m, 1 - b);
    }
    for (int i = 0; i < 16; ++i) {
        o[2 * i] = uint8_t(t[i] & 0xff);
        o[2 * i + 1] = uint8_t(t[i] >> 8);
    }
}
inline bool neq(const int64_t* a, const int64_t* b)
{
    uint8_t c[32], d[32];
    pack25519(c, a);
    pack25519(d, b);
    return memcmp(c, d, 32) != 0;
}
inline uint8_t parity(const int64_t* a)
{
    uint8_t d[32];
    pack25519(d, a);
    return d[0] & 1;
}
inline void unpack25519(gf o, const uint8_t* n)
{
    for (int i = 0; i < 16; ++i) o[i] = n[2 * i] + (int64_t(n[2 * i + 1]) << 8);
    o[15] &= 0x7fff;
}
inline void add_gf(gf o, const int64_t* a, const int64_t* b) { for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i]; }
inline void sub_gf(gf o, const int64_t* a, const int64_t* b) { for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i]; }
inline void mul(gf o, const int64_t* a, const int64_t* b)
{
    int64_t t[31] = {};
    for (int i = 0; i < 16; ++i)
        for (int j = 0; j < 16; ++j) t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; ++i) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; ++i) o[i] = t[i];
    car(o);
    car(o);
}
inline void sq(gf o, const int64_t* a) { mul(o, a, a); }
inline void inv25519(gf o, const int64_t* in)
{
    gf c;
    set(c, in);
    for (int a = 253; a >= 0; --a) {
        sq(c, c);
        if (a != 2 && a != 4) mul(c, c, in);
    }
    set(o, c);
}
inline void pow2523(gf o, const int64_t* in)
{
    gf c;
    set(c, in);
    for (int a = 250; a >= 0; --a) {
        sq(c, c);
        if (a != 1) mul(c, c, in);
    }
    set(o, c);
}

// ---- points in extended coordinates (X, Y, Z, T) ----
struct Point {
    gf v[4];
};
inline void add_point(Point& p, const Point& q)
{
    gf a, b, c, d, t, e, f, g, h;
    sub_gf(a, p.v[1], p.v[0]);
    sub_gf(t, q.v[1], q.v[0]);
    mul(a, a, t);
    add_gf(b, p.v[0], p.v[1]);
    add_gf(t, q.v[0], q.v[1]);
    mul(b, b, t);
    mul(c, p.v[3], q.v[3]);
    mul(c, c, kD2);
    mul(d, p.v[2], q.v[2]);
    add_gf(d, d, d);
    sub_gf(e, b, a);
    sub_gf(f, d, c);
    add_gf(g, d, c);
    add_gf(h, b, a);
    mul(p.v[0], e, f);
    mul(p.v[1], h, g);
    mul(p.v[2], g, f);
    mul(p.v[3], e, h);
}
inline void cswap(Point& p, Point& q, uint8_t b) { for (int i = 0; i < 4; ++i) sel(p.v[i], q.v[i], b); }
inline void pack(uint8_t* r, const Point& p)
{
    gf tx, ty, zi;
    inv25519(zi, p.v[2]);
    mul(tx, p.v[0], zi);
    mul(ty, p.v[1], zi);
    pack25519(r, ty);
    r[31] ^= uint8_t(parity(tx) << 7);
}
inline void scalarmult(Point& p, Point q, const uint8_t* s)
{
    set(p.v[0], kGf0);
    set(p.v[1], kGf1);
    set(p.v[2], kGf1);
    set(p.v[3], kGf0);
    for (int i = 255; i >= 0; --i) {
        const uint8_t b = (s[i / 8] >> (i & 7)) & 1;
        cswap(p, q, b);
        add_point(q, p);
        Point twice = p;
        add_point(p, twice);
        cswap(p, q, b);
    }
}
inline void scalarbase(Point& p, const uint8_t* s)
{
    Point q{}; // every field is set below; zeroed so static checkers can see it
    set(q.v[0], kX);
    set(q.v[1], kY);
    set(q.v[2], kGf1);
    mul(q.v[3], kX, kY);
    scalarmult(p, q, s);
}
inline void mod_l(uint8_t* r, int64_t x[64])
{
    int64_t carry;
    for (int i = 63; i >= 32; --i) {
        carry = 0;
        int j;
        for (j = i - 32; j < i - 12; ++j) {
            x[j] += carry - 16 * x[i] * kL[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256;
        }
        x[j] += carry;
        x[i] = 0;
    }
    carry = 0;
    for (int j = 0; j < 32; ++j) {
        x[j] += carry - (x[31] >> 4) * kL[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (int j = 0; j < 32; ++j) x[j] -= carry * kL[j];
    for (int i = 0; i < 32; ++i) {
        x[i + 1] += x[i] >> 8;
        r[i] = uint8_t(x[i] & 255);
    }
}
inline void reduce(uint8_t r[64])
{
    int64_t x[64];
    for (int i = 0; i < 64; ++i) x[i] = r[i];
    memset(r, 0, 64);
    mod_l(r, x);
}
// -A from its encoding; false when it isn't a point
inline bool unpack_neg(Point& r, const uint8_t p[32])
{
    gf t, chk, num, den, den2, den4, den6;
    set(r.v[2], kGf1);
    unpack25519(r.v[1], p);
    sq(num, r.v[1]);
    mul(den, num, kD);
    sub_gf(num, num, r.v[2]);
    add_gf(den, r.v[2], den);
    sq(den2, den);
    sq(den4, den2);
    mul(den6, den4, den2);
    mul(t, den6, num);
    mul(t, t, den);
    pow2523(t, t);
    mul(t, t, num);
    mul(t, t, den);
    mul(t, t, den);
    mul(r.v[0], t, den);
    sq(chk, r.v[0]);
    mul(chk, chk, den);
    if (neq(chk, num)) mul(r.v[0], r.v[0], kI);
    sq(chk, r.v[0]);
    mul(chk, chk, den);
    if (neq(chk, num)) return false;
    if (parity(r.v[0]) == (p[31] >> 7)) sub_gf(r.v[0], kGf0, r.v[0]);
    mul(r.v[3], r.v[0], r.v[1]);
    return true;
}
inline bool scalar_canonical(const uint8_t s[32])
{
    for (int i = 31; i >= 0; --i) {
        if (s[i] < kL[i]) return true;
        if (s[i] > kL[i]) return false;
    }
    return false;
}

} // namespace detail

inline void sha512(const void* data, size_t size, uint8_t out[64])
{
    detail::Sha512 h;
    h.update(static_cast<const uint8_t*>(data), size);
    h.finish(out);
}

inline bool verify(const uint8_t signature[64], std::string_view message, const uint8_t public_key[32])
{
    using namespace detail;
    if (!scalar_canonical(signature + 32)) return false;
    Point a;
    if (!unpack_neg(a, public_key)) return false;
    uint8_t h[64];
    Sha512 hash;
    hash.update(signature, 32);
    hash.update(public_key, 32);
    hash.update(reinterpret_cast<const uint8_t*>(message.data()), message.size());
    hash.finish(h);
    reduce(h);
    Point p, q;
    scalarmult(p, a, h);           // h * (-A)
    scalarbase(q, signature + 32); // S * B
    add_point(p, q);
    uint8_t r[32];
    pack(r, p);
    return memcmp(r, signature, 32) == 0;
}

} // namespace ed25519
