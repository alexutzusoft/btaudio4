/* Freestanding TLS 1.2 server implementation.
 * Cipher: TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256 (0xCCA9)
 * KEX:    X25519 (0x001D)
 * Auth:   ecdsa_secp256r1_sha256 (0x0403)
 * Zero heap, zero libc, zero relocations. */
#include "tls_mini.h"
#include "tls_cert.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;
typedef long s64;
typedef unsigned __int128 u128;

static void tm_zero(void *p, u64 n) {
    volatile u8 *b = (volatile u8 *)p;
    for (u64 i = 0; i < n; i++) b[i] = 0;
}

static void tm_copy(void *dst, const void *src, u64 n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    for (u64 i = 0; i < n; i++) d[i] = s[i];
}

static void tm_move(void *dst, const void *src, u64 n) {
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    if (d < s) {
        for (u64 i = 0; i < n; i++) d[i] = s[i];
    } else if (d > s) {
        for (u64 i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
}

static int tm_ct_eq(const u8 *a, const u8 *b, u32 n) {
    u8 diff = 0;
    for (u32 i = 0; i < n; i++) diff |= (u8)(a[i] ^ b[i]);
    return diff == 0;
}

static inline u16 rd_be16(const u8 *p) { return (u16)(((u16)p[0] << 8) | p[1]); }
static inline u32 rd_be24(const u8 *p) { return ((u32)p[0] << 16) | ((u32)p[1] << 8) | p[2]; }
static inline u32 rd_le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static inline void wr_be16(u8 *p, u16 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static inline void wr_be24(u8 *p, u32 v) { p[0] = (u8)(v >> 16); p[1] = (u8)(v >> 8); p[2] = (u8)v; }
static inline void wr_be32(u8 *p, u32 v) {
    p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v;
}
static inline void wr_be64(u8 *p, u64 v) {
    for (int i = 0; i < 8; i++) p[7 - i] = (u8)(v >> (i * 8));
}
static inline void wr_le32(u8 *p, u32 v) {
    p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}
static inline u32 rotr32(u32 v, u32 n) { return (v >> n) | (v << (32U - n)); }
static inline u32 rotl32(u32 v, u32 n) { return (v << n) | (v >> (32U - n)); }

/* =========================================================================
 * SHA-256 + HMAC-SHA256 + TLS 1.2 PRF (P_SHA256)
 * ========================================================================= */
static void sha256_block(struct bta_tls_sha256 *s, const u8 blk[64]) {
    static const u32 K[64] = {
        0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
        0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
        0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
        0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
        0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
        0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
        0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
        0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
    };
    u32 w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((u32)blk[i * 4] << 24) | ((u32)blk[i * 4 + 1] << 16) |
               ((u32)blk[i * 4 + 2] << 8) | blk[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        u32 s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u32 a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    u32 e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        u32 S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        u32 ch = (e & f) ^ ((~e) & g);
        u32 t1 = h + S1 + ch + K[i] + w[i];
        u32 S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        u32 maj = (a & b) ^ (a & c) ^ (b & c);
        u32 t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha256_init(struct bta_tls_sha256 *s) {
    s->h[0] = 0x6a09e667U; s->h[1] = 0xbb67ae85U; s->h[2] = 0x3c6ef372U; s->h[3] = 0xa54ff53aU;
    s->h[4] = 0x510e527fU; s->h[5] = 0x9b05688cU; s->h[6] = 0x1f83d9abU; s->h[7] = 0x5be0cd19U;
    s->bits = 0;
    s->used = 0;
}

static void sha256_update(struct bta_tls_sha256 *s, const u8 *data, u32 len) {
    s->bits += (unsigned long long)len * 8ULL;
    while (len > 0) {
        u32 room = 64U - s->used;
        u32 take = len < room ? len : room;
        tm_copy(s->buf + s->used, data, take);
        s->used += take;
        data += take;
        len -= take;
        if (s->used == 64U) {
            sha256_block(s, s->buf);
            s->used = 0;
        }
    }
}

static void sha256_final(struct bta_tls_sha256 *s, u8 out[32]) {
    struct bta_tls_sha256 c = *s;
    c.buf[c.used++] = 0x80;
    if (c.used > 56U) {
        tm_zero(c.buf + c.used, 64U - c.used);
        sha256_block(&c, c.buf);
        c.used = 0;
    }
    tm_zero(c.buf + c.used, 56U - c.used);
    wr_be64(c.buf + 56, (u64)c.bits);
    sha256_block(&c, c.buf);
    for (int i = 0; i < 8; i++) wr_be32(out + i * 4, c.h[i]);
}

static void sha256_one(const u8 *data, u32 len, u8 out[32]) {
    struct bta_tls_sha256 s;
    sha256_init(&s);
    sha256_update(&s, data, len);
    sha256_final(&s, out);
}

static void hmac_sha256(const u8 *key, u32 klen, const u8 *msg, u32 mlen, u8 out[32]) {
    u8 kpad[64];
    tm_zero(kpad, 64);
    if (klen > 64) sha256_one(key, klen, kpad);
    else tm_copy(kpad, key, klen);

    u8 ipad[64], opad[64];
    for (int i = 0; i < 64; i++) {
        ipad[i] = (u8)(kpad[i] ^ 0x36U);
        opad[i] = (u8)(kpad[i] ^ 0x5cU);
    }
    struct bta_tls_sha256 s;
    u8 inner[32];
    sha256_init(&s);
    sha256_update(&s, ipad, 64);
    sha256_update(&s, msg, mlen);
    sha256_final(&s, inner);

    sha256_init(&s);
    sha256_update(&s, opad, 64);
    sha256_update(&s, inner, 32);
    sha256_final(&s, out);
}

static void tls_prf(const u8 *secret, u32 slen, const char *label,
                    const u8 *seed, u32 seed_len, u8 *out, u32 out_len) {
    u8 lseed[128];
    u32 llen = 0;
    while (label[llen]) { lseed[llen] = (u8)label[llen]; llen++; }
    tm_copy(lseed + llen, seed, seed_len);
    u32 total_seed = llen + seed_len;

    u8 A[32];
    hmac_sha256(secret, slen, lseed, total_seed, A);

    u32 pos = 0;
    u8 cat[32 + 128];
    u8 blk[32];
    while (pos < out_len) {
        tm_copy(cat, A, 32);
        tm_copy(cat + 32, lseed, total_seed);
        hmac_sha256(secret, slen, cat, 32 + total_seed, blk);
        u32 take = out_len - pos;
        if (take > 32) take = 32;
        tm_copy(out + pos, blk, take);
        pos += take;
        if (pos < out_len) {
            u8 nextA[32];
            hmac_sha256(secret, slen, A, 32, nextA);
            tm_copy(A, nextA, 32);
        }
    }
}

/* =========================================================================
 * ChaCha20-Poly1305 AEAD (RFC 8439 + RFC 7905)
 * ========================================================================= */
#define CC_QR(a, b, c, d) do { \
    a += b; d ^= a; d = rotl32(d, 16); \
    c += d; b ^= c; b = rotl32(b, 12); \
    a += b; d ^= a; d = rotl32(d, 8);  \
    c += d; b ^= c; b = rotl32(b, 7);  \
} while (0)

static void chacha20_block(const u8 key[32], u32 counter, const u8 nonce[12], u8 out[64]) {
    u32 st[16], x[16];
    st[0] = 0x61707865U; st[1] = 0x3320646eU; st[2] = 0x79622d32U; st[3] = 0x6b206574U;
    for (int i = 0; i < 8; i++) st[4 + i] = rd_le32(key + i * 4);
    st[12] = counter;
    st[13] = rd_le32(nonce);
    st[14] = rd_le32(nonce + 4);
    st[15] = rd_le32(nonce + 8);
    for (int i = 0; i < 16; i++) x[i] = st[i];
    for (int r = 0; r < 10; r++) {
        CC_QR(x[0], x[4], x[8],  x[12]);
        CC_QR(x[1], x[5], x[9],  x[13]);
        CC_QR(x[2], x[6], x[10], x[14]);
        CC_QR(x[3], x[7], x[11], x[15]);
        CC_QR(x[0], x[5], x[10], x[15]);
        CC_QR(x[1], x[6], x[11], x[12]);
        CC_QR(x[2], x[7], x[8],  x[13]);
        CC_QR(x[3], x[4], x[9],  x[14]);
    }
    for (int i = 0; i < 16; i++) wr_le32(out + i * 4, x[i] + st[i]);
}

static void chacha20_xor(const u8 key[32], const u8 nonce[12], u32 counter,
                         const u8 *in, u8 *out, u32 len) {
    u8 ks[64];
    u32 off = 0;
    while (off < len) {
        chacha20_block(key, counter++, nonce, ks);
        u32 take = len - off;
        if (take > 64) take = 64;
        for (u32 i = 0; i < take; i++) out[off + i] = (u8)(in[off + i] ^ ks[i]);
        off += take;
    }
}

struct poly1305_ctx {
    u32 r[5];
    u32 h[5];
    u32 pad[4];
    u8 buf[16];
    u32 used;
};

static void poly1305_init(struct poly1305_ctx *p, const u8 key[32]) {
    p->r[0] = (rd_le32(key + 0)) & 0x3ffffffU;
    p->r[1] = (rd_le32(key + 3) >> 2) & 0x3ffff03U;
    p->r[2] = (rd_le32(key + 6) >> 4) & 0x3ffc0ffU;
    p->r[3] = (rd_le32(key + 9) >> 6) & 0x3f03fffU;
    p->r[4] = (rd_le32(key + 12) >> 8) & 0x00fffffU;
    for (int i = 0; i < 5; i++) p->h[i] = 0;
    for (int i = 0; i < 4; i++) p->pad[i] = rd_le32(key + 16 + i * 4);
    p->used = 0;
}

static void poly1305_block(struct poly1305_ctx *p, const u8 m[16], int final) {
    u32 hibit = final ? 0U : (1U << 24);
    u32 h0 = p->h[0] + (rd_le32(m + 0) & 0x3ffffffU);
    u32 h1 = p->h[1] + ((rd_le32(m + 3) >> 2) & 0x3ffffffU);
    u32 h2 = p->h[2] + ((rd_le32(m + 6) >> 4) & 0x3ffffffU);
    u32 h3 = p->h[3] + ((rd_le32(m + 9) >> 6) & 0x3ffffffU);
    u32 h4 = p->h[4] + ((rd_le32(m + 12) >> 8) | hibit);

    u32 r0 = p->r[0], r1 = p->r[1], r2 = p->r[2], r3 = p->r[3], r4 = p->r[4];
    u32 s1 = r1 * 5U, s2 = r2 * 5U, s3 = r3 * 5U, s4 = r4 * 5U;

    u64 d0 = (u64)h0 * r0 + (u64)h1 * s4 + (u64)h2 * s3 + (u64)h3 * s2 + (u64)h4 * s1;
    u64 d1 = (u64)h0 * r1 + (u64)h1 * r0 + (u64)h2 * s4 + (u64)h3 * s3 + (u64)h4 * s2;
    u64 d2 = (u64)h0 * r2 + (u64)h1 * r1 + (u64)h2 * r0 + (u64)h3 * s4 + (u64)h4 * s3;
    u64 d3 = (u64)h0 * r3 + (u64)h1 * r2 + (u64)h2 * r1 + (u64)h3 * r0 + (u64)h4 * s4;
    u64 d4 = (u64)h0 * r4 + (u64)h1 * r3 + (u64)h2 * r2 + (u64)h3 * r1 + (u64)h4 * r0;

    u64 c;
    c = d0 >> 26; h0 = (u32)d0 & 0x3ffffffU; d1 += c;
    c = d1 >> 26; h1 = (u32)d1 & 0x3ffffffU; d2 += c;
    c = d2 >> 26; h2 = (u32)d2 & 0x3ffffffU; d3 += c;
    c = d3 >> 26; h3 = (u32)d3 & 0x3ffffffU; d4 += c;
    c = d4 >> 26; h4 = (u32)d4 & 0x3ffffffU; h0 += (u32)(c * 5U);
    c = h0 >> 26; h0 &= 0x3ffffffU; h1 += (u32)c;

    p->h[0] = h0; p->h[1] = h1; p->h[2] = h2; p->h[3] = h3; p->h[4] = h4;
}

static void poly1305_update(struct poly1305_ctx *p, const u8 *m, u32 len) {
    while (len > 0) {
        u32 room = 16U - p->used;
        u32 take = len < room ? len : room;
        tm_copy(p->buf + p->used, m, take);
        p->used += take;
        m += take;
        len -= take;
        if (p->used == 16U) {
            poly1305_block(p, p->buf, 0);
            p->used = 0;
        }
    }
}

static void poly1305_pad16(struct poly1305_ctx *p, u32 len) {
    u32 rem = len & 15U;
    if (rem) {
        u8 z[16];
        tm_zero(z, 16);
        poly1305_update(p, z, 16U - rem);
    }
}

static void poly1305_final(struct poly1305_ctx *p, u8 tag[16]) {
    if (p->used > 0) {
        p->buf[p->used++] = 1;
        while (p->used < 16U) p->buf[p->used++] = 0;
        poly1305_block(p, p->buf, 1);
    }
    u32 h0 = p->h[0], h1 = p->h[1], h2 = p->h[2], h3 = p->h[3], h4 = p->h[4];
    u32 c;
    c = h1 >> 26; h1 &= 0x3ffffffU; h2 += c;
    c = h2 >> 26; h2 &= 0x3ffffffU; h3 += c;
    c = h3 >> 26; h3 &= 0x3ffffffU; h4 += c;
    c = h4 >> 26; h4 &= 0x3ffffffU; h0 += c * 5U;
    c = h0 >> 26; h0 &= 0x3ffffffU; h1 += c;

    u32 g0 = h0 + 5U; c = g0 >> 26; g0 &= 0x3ffffffU;
    u32 g1 = h1 + c;  c = g1 >> 26; g1 &= 0x3ffffffU;
    u32 g2 = h2 + c;  c = g2 >> 26; g2 &= 0x3ffffffU;
    u32 g3 = h3 + c;  c = g3 >> 26; g3 &= 0x3ffffffU;
    u32 g4 = h4 + c - (1U << 26);

    u32 mask = (g4 >> 31) - 1U;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;

    h0 = (h0 | (h1 << 26)) & 0xffffffffU;
    h1 = ((h1 >> 6) | (h2 << 20)) & 0xffffffffU;
    h2 = ((h2 >> 12) | (h3 << 14)) & 0xffffffffU;
    h3 = ((h3 >> 18) | (h4 << 8)) & 0xffffffffU;

    u64 f;
    f = (u64)h0 + p->pad[0]; h0 = (u32)f;
    f = (u64)h1 + p->pad[1] + (f >> 32); h1 = (u32)f;
    f = (u64)h2 + p->pad[2] + (f >> 32); h2 = (u32)f;
    f = (u64)h3 + p->pad[3] + (f >> 32); h3 = (u32)f;

    wr_le32(tag + 0, h0);
    wr_le32(tag + 4, h1);
    wr_le32(tag + 8, h2);
    wr_le32(tag + 12, h3);
}

static void aead_poly_tag(const u8 otk[32], const u8 aad[13],
                          const u8 *ct, u32 ct_len, u8 tag[16]) {
    struct poly1305_ctx p;
    poly1305_init(&p, otk);
    poly1305_update(&p, aad, 13);
    poly1305_pad16(&p, 13);
    poly1305_update(&p, ct, ct_len);
    poly1305_pad16(&p, ct_len);
    u8 lens[16];
    u64 a = 13ULL, c = (u64)ct_len;
    for (int i = 0; i < 8; i++) {
        lens[i] = (u8)(a >> (i * 8));
        lens[8 + i] = (u8)(c >> (i * 8));
    }
    poly1305_update(&p, lens, 16);
    poly1305_final(&p, tag);
}

static void tls_make_nonce(const u8 iv[12], u64 seq, u8 nonce[12]) {
    u8 sb[8];
    wr_be64(sb, seq);
    for (int i = 0; i < 4; i++) nonce[i] = iv[i];
    for (int i = 0; i < 8; i++) nonce[4 + i] = (u8)(iv[4 + i] ^ sb[i]);
}

static void aead_seal(const u8 key[32], const u8 iv[12], u64 seq, u8 rtype,
                      const u8 *pt, u32 pt_len, u8 *ct_and_tag) {
    u8 nonce[12], otk[64], aad[13];
    tls_make_nonce(iv, seq, nonce);
    chacha20_block(key, 0, nonce, otk);
    chacha20_xor(key, nonce, 1, pt, ct_and_tag, pt_len);
    wr_be64(aad, seq);
    aad[8] = rtype; aad[9] = 0x03; aad[10] = 0x03;
    wr_be16(aad + 11, (u16)pt_len);
    aead_poly_tag(otk, aad, ct_and_tag, pt_len, ct_and_tag + pt_len);
}

static int aead_open(const u8 key[32], const u8 iv[12], u64 seq, u8 rtype,
                     const u8 *ct_and_tag, u32 ct_len, u8 *pt) {
    u8 nonce[12], otk[64], aad[13], tag[16];
    tls_make_nonce(iv, seq, nonce);
    chacha20_block(key, 0, nonce, otk);
    wr_be64(aad, seq);
    aad[8] = rtype; aad[9] = 0x03; aad[10] = 0x03;
    wr_be16(aad + 11, (u16)ct_len);
    aead_poly_tag(otk, aad, ct_and_tag, ct_len, tag);
    if (!tm_ct_eq(tag, ct_and_tag + ct_len, 16)) return -1;
    chacha20_xor(key, nonce, 1, ct_and_tag, pt, ct_len);
    return 0;
}

/* =========================================================================
 * X25519 (RFC 7748, TweetNaCl 16-limb field arithmetic)
 * ========================================================================= */
typedef s64 gf[16];

static void gf_set0(gf o) { for (int i = 0; i < 16; i++) o[i] = 0; }
static void gf_car(gf o) {
    for (int i = 0; i < 16; i++) {
        o[i] += (1LL << 16);
        s64 c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c << 16;
    }
}
static void gf_sel(gf p, gf q, int b) {
    s64 c = ~(b - 1);
    for (int i = 0; i < 16; i++) {
        s64 t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}
static void gf_pack(u8 o[32], const gf n) {
    gf m, t;
    for (int i = 0; i < 16; i++) t[i] = n[i];
    gf_car(t); gf_car(t); gf_car(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        gf_sel(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) {
        o[2 * i] = (u8)(t[i] & 0xff);
        o[2 * i + 1] = (u8)(t[i] >> 8);
    }
}
static void gf_unpack(gf o, const u8 n[32]) {
    for (int i = 0; i < 16; i++) o[i] = (s64)n[2 * i] + ((s64)n[2 * i + 1] << 8);
    o[15] &= 0x7fff;
}
static void gf_add(gf o, const gf a, const gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] + b[i]; }
static void gf_sub(gf o, const gf a, const gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] - b[i]; }
static void gf_mul(gf o, const gf a, const gf b) {
    s64 t[31];
    for (int i = 0; i < 31; i++) t[i] = 0;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++)
            t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; i++) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; i++) o[i] = t[i];
    gf_car(o); gf_car(o);
}
static void gf_sqr(gf o, const gf a) { gf_mul(o, a, a); }
static void gf_inv(gf o, const gf i) {
    gf c;
    for (int a = 0; a < 16; a++) c[a] = i[a];
    for (int a = 253; a >= 0; a--) {
        gf_sqr(c, c);
        if (a != 2 && a != 4) gf_mul(c, c, i);
    }
    for (int a = 0; a < 16; a++) o[a] = c[a];
}

static void x25519_scalarmult(u8 q[32], const u8 n[32], const u8 p[32]) {
    u8 z[32];
    gf x, a, b, c, d, e, f;
    gf_set0(a); gf_set0(b); gf_set0(c); gf_set0(d); gf_set0(e); gf_set0(f);
    for (int i = 0; i < 31; i++) z[i] = n[i];
    z[31] = (u8)((n[31] & 127) | 64);
    z[0] &= 248;
    gf_unpack(x, p);
    for (int i = 0; i < 16; i++) { b[i] = x[i]; d[i] = a[i] = c[i] = 0; }
    a[0] = d[0] = 1;
    for (int i = 254; i >= 0; i--) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        gf_sel(a, b, r);
        gf_sel(c, d, r);
        gf_add(e, a, c);
        gf_sub(a, a, c);
        gf_add(c, b, d);
        gf_sub(b, b, d);
        gf_sqr(d, e);
        gf_sqr(f, a);
        gf_mul(a, c, a);
        gf_mul(c, b, e);
        gf_add(e, a, c);
        gf_sub(a, a, c);
        gf_sqr(b, a);
        gf_sub(c, d, f);
        gf_set0(a);
        a[0] = 0xdb41; a[1] = 1;
        gf_mul(a, c, a);
        gf_add(a, a, d);
        gf_mul(c, c, a);
        gf_mul(a, d, f);
        gf_mul(d, b, x);
        gf_sqr(b, e);
        gf_sel(a, b, r);
        gf_sel(c, d, r);
    }
    gf_inv(c, c);
    gf_mul(a, a, c);
    gf_pack(q, a);
}

static void x25519_pubkey(u8 pub[32], const u8 priv[32]) {
    u8 base[32];
    tm_zero(base, 32);
    base[0] = 9;
    x25519_scalarmult(pub, priv, base);
}

/* =========================================================================
 * ECDSA P-256 (secp256r1) Sign (4x64-bit little-endian limbs + __uint128_t)
 * ========================================================================= */
typedef struct { u64 v[4]; } fe256;

static int fe_is_zero(const fe256 *a) {
    return (a->v[0] | a->v[1] | a->v[2] | a->v[3]) == 0;
}

static int fe_cmp(const fe256 *a, const fe256 *b) {
    for (int i = 3; i >= 0; i--) {
        if (a->v[i] < b->v[i]) return -1;
        if (a->v[i] > b->v[i]) return 1;
    }
    return 0;
}

static void fe_from_be(fe256 *o, const u8 b[32]) {
    for (int i = 0; i < 4; i++) {
        u64 w = 0;
        for (int j = 0; j < 8; j++) w = (w << 8) | b[(3 - i) * 8 + j];
        o->v[i] = w;
    }
}

static void fe_to_be(u8 b[32], const fe256 *a) {
    for (int i = 0; i < 4; i++) {
        u64 w = a->v[i];
        for (int j = 0; j < 8; j++) b[(3 - i) * 8 + (7 - j)] = (u8)(w >> (j * 8));
    }
}

static void fe_add_mod(fe256 *r, const fe256 *a, const fe256 *b, const fe256 *m) {
    u128 s = 0;
    fe256 t;
    for (int i = 0; i < 4; i++) {
        s = (s >> 64) + a->v[i] + b->v[i];
        t.v[i] = (u64)s;
    }
    u64 carry = (u64)(s >> 64);
    if (carry || fe_cmp(&t, m) >= 0) {
        u64 bw = 0;
        for (int i = 0; i < 4; i++) {
            u128 diff = (u128)t.v[i] - m->v[i] - bw;
            r->v[i] = (u64)diff;
            bw = (u64)((diff >> 127) & 1);
        }
    } else {
        *r = t;
    }
}

static void fe_sub_mod(fe256 *r, const fe256 *a, const fe256 *b, const fe256 *m) {
    u64 bw = 0;
    fe256 t;
    for (int i = 0; i < 4; i++) {
        u128 diff = (u128)a->v[i] - b->v[i] - bw;
        t.v[i] = (u64)diff;
        bw = (u64)((diff >> 127) & 1);
    }
    if (bw) {
        u128 s = 0;
        for (int i = 0; i < 4; i++) {
            s = (s >> 64) + t.v[i] + m->v[i];
            r->v[i] = (u64)s;
        }
    } else {
        *r = t;
    }
}

/* General 512-bit -> 256-bit reduction mod m (shift-and-subtract; 256 iterations,
 * rock-solid and fast enough for a single TLS handshake signature). */
static void fe_mul_mod(fe256 *r, const fe256 *a, const fe256 *b, const fe256 *m) {
    u64 prod[8];
    for (int i = 0; i < 8; i++) prod[i] = 0;
    for (int i = 0; i < 4; i++) {
        u128 c = 0;
        for (int j = 0; j < 4; j++) {
            u128 cur = (u128)a->v[i] * b->v[j] + prod[i + j] + c;
            prod[i + j] = (u64)cur;
            c = cur >> 64;
        }
        prod[i + 4] = (u64)c;
    }
    fe256 rem = {{0, 0, 0, 0}};
    for (int bit = 511; bit >= 0; bit--) {
        u64 bval = (prod[bit >> 6] >> (bit & 63)) & 1ULL;
        u64 carry = (rem.v[3] >> 63) & 1ULL;
        rem.v[3] = (rem.v[3] << 1) | (rem.v[2] >> 63);
        rem.v[2] = (rem.v[2] << 1) | (rem.v[1] >> 63);
        rem.v[1] = (rem.v[1] << 1) | (rem.v[0] >> 63);
        rem.v[0] = (rem.v[0] << 1) | bval;
        if (carry || fe_cmp(&rem, m) >= 0) {
            u64 bw = 0;
            for (int i = 0; i < 4; i++) {
                u128 diff = (u128)rem.v[i] - m->v[i] - bw;
                rem.v[i] = (u64)diff;
                bw = (u64)((diff >> 127) & 1);
            }
        }
    }
    *r = rem;
}

static void fe_inv_mod(fe256 *r, const fe256 *a, const fe256 *m) {
    /* m - 2 */
    fe256 exp = *m;
    u64 bw = 2;
    for (int i = 0; i < 4; i++) {
        u128 diff = (u128)exp.v[i] - bw;
        exp.v[i] = (u64)diff;
        bw = (u64)((diff >> 127) & 1);
    }
    fe256 res = {{1, 0, 0, 0}};
    fe256 base = *a;
    for (int i = 0; i < 256; i++) {
        if ((exp.v[i >> 6] >> (i & 63)) & 1ULL) fe_mul_mod(&res, &res, &base, m);
        fe_mul_mod(&base, &base, &base, m);
    }
    *r = res;
}

static void p256_get_p(fe256 *p) {
    p->v[0] = 0xffffffffffffffffULL;
    p->v[1] = 0x00000000ffffffffULL;
    p->v[2] = 0x0000000000000000ULL;
    p->v[3] = 0xffffffff00000001ULL;
}

static void p256_get_n(fe256 *n) {
    n->v[0] = 0xf3b9cac2fc632551ULL;
    n->v[1] = 0xbce6faada7179e84ULL;
    n->v[2] = 0xffffffffffffffffULL;
    n->v[3] = 0xffffffff00000000ULL;
}

struct p256_jac { fe256 x, y, z; int inf; };

static void p256_double(struct p256_jac *R, const struct p256_jac *P, const fe256 *p) {
    if (P->inf || fe_is_zero(&P->y)) { R->inf = 1; return; }
    fe256 S, M, T, z2, xpz2, xmz2, y2, y4, two = {{2,0,0,0}}, three = {{3,0,0,0}}, eight = {{8,0,0,0}};
    fe_mul_mod(&z2, &P->z, &P->z, p);
    fe_add_mod(&xpz2, &P->x, &z2, p);
    fe_sub_mod(&xmz2, &P->x, &z2, p);
    fe_mul_mod(&M, &xpz2, &xmz2, p);
    fe_mul_mod(&M, &M, &three, p); /* a = -3 */

    fe_mul_mod(&y2, &P->y, &P->y, p);
    fe_mul_mod(&S, &P->x, &y2, p);
    fe_add_mod(&S, &S, &S, p);
    fe_add_mod(&S, &S, &S, p); /* 4 * x * y^2 */

    struct p256_jac out;
    fe_mul_mod(&T, &P->y, &P->z, p);
    fe_mul_mod(&out.z, &T, &two, p);
    fe_mul_mod(&T, &M, &M, p);
    fe_sub_mod(&T, &T, &S, p);
    fe_sub_mod(&out.x, &T, &S, p);
    fe_mul_mod(&y4, &y2, &y2, p);
    fe_mul_mod(&y4, &y4, &eight, p);
    fe_sub_mod(&T, &S, &out.x, p);
    fe_mul_mod(&T, &M, &T, p);
    fe_sub_mod(&out.y, &T, &y4, p);
    out.inf = 0;
    *R = out;
}

static void p256_add_aff(struct p256_jac *R, const struct p256_jac *P,
                         const fe256 *qx, const fe256 *qy, const fe256 *p) {
    if (P->inf) {
        R->x = *qx; R->y = *qy;
        R->z.v[0] = 1; R->z.v[1] = R->z.v[2] = R->z.v[3] = 0;
        R->inf = 0;
        return;
    }
    fe256 z2, z3, u2, s2, h, r, h2, h3, u1h2, t;
    fe_mul_mod(&z2, &P->z, &P->z, p);
    fe_mul_mod(&z3, &z2, &P->z, p);
    fe_mul_mod(&u2, qx, &z2, p);
    fe_mul_mod(&s2, qy, &z3, p);
    fe_sub_mod(&h, &u2, &P->x, p);
    fe_sub_mod(&r, &s2, &P->y, p);
    if (fe_is_zero(&h)) {
        if (fe_is_zero(&r)) p256_double(R, P, p);
        else R->inf = 1;
        return;
    }
    struct p256_jac out;
    fe_mul_mod(&h2, &h, &h, p);
    fe_mul_mod(&h3, &h2, &h, p);
    fe_mul_mod(&u1h2, &P->x, &h2, p);
    fe_mul_mod(&t, &r, &r, p);
    fe_sub_mod(&t, &t, &h3, p);
    fe_sub_mod(&t, &t, &u1h2, p);
    fe_sub_mod(&out.x, &t, &u1h2, p);
    fe_sub_mod(&t, &u1h2, &out.x, p);
    fe_mul_mod(&t, &r, &t, p);
    fe_mul_mod(&h3, &P->y, &h3, p);
    fe_sub_mod(&out.y, &t, &h3, p);
    fe_mul_mod(&out.z, &P->z, &h, p);
    out.inf = 0;
    *R = out;
}

/* Sign digest[32] using private scalar d_be[32]. Returns ASN.1 DER length or -1. */
static int p256_ecdsa_sign_der(const u8 priv_be[32], const u8 digest[32],
                               bta_tls_rng_fn rng, u8 *der_out) {
    fe256 p, n, d, z, k, r, s, kinv, t;
    p256_get_p(&p);
    p256_get_n(&n);
    fe_from_be(&d, priv_be);
    fe_from_be(&z, digest);
    if (fe_cmp(&z, &n) >= 0) fe_sub_mod(&z, &z, &n, &n);

    fe256 gx = {{0xf4a13945d898c296ULL, 0x77037d812deb33a0ULL, 0xf8bce6e563a440f2ULL, 0x6b17d1f2e12c4247ULL}};
    fe256 gy = {{0xcbb6406837bf51f5ULL, 0x2bce33576b315eceULL, 0x8ee7eb4a7c0f9e16ULL, 0x4fe342e2fe1a7f9bULL}};
    fe256 half_n = {{0x79dce5617e3192a8ULL, 0xde737d56d38bcf42ULL, 0x7fffffffffffffffULL, 0x7fffffff80000000ULL}};

    for (int attempt = 0; attempt < 16; attempt++) {
        u8 kb[32];
        rng(kb, 32);
        fe_from_be(&k, kb);
        while (fe_cmp(&k, &n) >= 0) fe_sub_mod(&k, &k, &n, &n);
        if (fe_is_zero(&k)) continue;

        struct p256_jac Q;
        Q.inf = 1;
        for (int bit = 255; bit >= 0; bit--) {
            p256_double(&Q, &Q, &p);
            if ((k.v[bit >> 6] >> (bit & 63)) & 1ULL) p256_add_aff(&Q, &Q, &gx, &gy, &p);
        }
        if (Q.inf) continue;

        fe256 zi, zi2, px;
        fe_inv_mod(&zi, &Q.z, &p);
        fe_mul_mod(&zi2, &zi, &zi, &p);
        fe_mul_mod(&px, &Q.x, &zi2, &p);
        r = px;
        while (fe_cmp(&r, &n) >= 0) fe_sub_mod(&r, &r, &n, &n);
        if (fe_is_zero(&r)) continue;

        fe_inv_mod(&kinv, &k, &n);
        fe_mul_mod(&t, &r, &d, &n);
        fe_add_mod(&t, &z, &t, &n);
        fe_mul_mod(&s, &kinv, &t, &n);
        if (fe_is_zero(&s)) continue;
        if (fe_cmp(&s, &half_n) > 0) fe_sub_mod(&s, &n, &s, &n);

        /* DER encode SEQUENCE { INTEGER r, INTEGER s } */
        u8 rb[32], sb[32];
        fe_to_be(rb, &r);
        fe_to_be(sb, &s);
        int ri = 0, si = 0;
        while (ri < 31 && rb[ri] == 0) ri++;
        while (si < 31 && sb[si] == 0) si++;
        int rpad = (rb[ri] & 0x80) ? 1 : 0;
        int spad = (sb[si] & 0x80) ? 1 : 0;
        int rlen = (32 - ri) + rpad;
        int slen = (32 - si) + spad;
        int seq_len = 2 + rlen + 2 + slen;
        int pos = 0;
        der_out[pos++] = 0x30;
        der_out[pos++] = (u8)seq_len;
        der_out[pos++] = 0x02;
        der_out[pos++] = (u8)rlen;
        if (rpad) der_out[pos++] = 0x00;
        tm_copy(der_out + pos, rb + ri, (u64)(32 - ri));
        pos += 32 - ri;
        der_out[pos++] = 0x02;
        der_out[pos++] = (u8)slen;
        if (spad) der_out[pos++] = 0x00;
        tm_copy(der_out + pos, sb + si, (u64)(32 - si));
        pos += 32 - si;
        return pos;
    }
    return -1;
}

/* =========================================================================
 * TLS 1.2 Record Layer & Handshake
 * ========================================================================= */
static int io_write_all(struct bta_tls *t, const u8 *buf, u32 len) {
    u32 off = 0;
    while (off < len) {
        long w = t->io_write(t->fd, buf + off, len - off);
        if (w <= 0) return -1;
        off += (u32)w;
    }
    return 0;
}

static int io_read_exact(struct bta_tls *t, u8 *buf, u32 len) {
    u32 off = 0;
    while (off < len) {
        long r = t->io_read(t->fd, buf + off, len - off);
        if (r <= 0) return -1;
        off += (u32)r;
    }
    return 0;
}

static int send_record_plain(struct bta_tls *t, u8 rtype, const u8 *payload, u32 len) {
    u8 hdr[5];
    hdr[0] = rtype; hdr[1] = 0x03; hdr[2] = 0x03;
    wr_be16(hdr + 3, (u16)len);
    if (io_write_all(t, hdr, 5)) return -1;
    if (len && io_write_all(t, payload, len)) return -1;
    return 0;
}

static int send_record_enc(struct bta_tls *t, u8 rtype, const u8 *pt, u32 pt_len) {
    u32 ct_total = pt_len + 16U;
    t->tx_buf[0] = rtype; t->tx_buf[1] = 0x03; t->tx_buf[2] = 0x03;
    wr_be16(t->tx_buf + 3, (u16)ct_total);
    aead_seal(t->s_key, t->s_iv, t->s_seq++, rtype, pt, pt_len, t->tx_buf + 5);
    return io_write_all(t, t->tx_buf, 5U + ct_total);
}

static int read_hs_msg(struct bta_tls *t, u8 *out_type, u8 **out_body, u32 *out_len) {
    u8 hdr[5];
    if (io_read_exact(t, hdr, 5)) return -1;
    if (hdr[0] != 22) return -1;
    u16 rlen = rd_be16(hdr + 3);
    if (rlen < 4 || rlen > BTA_TLS_MAX_REC) return -1;
    if (io_read_exact(t, t->rx_buf, rlen)) return -1;
    *out_type = t->rx_buf[0];
    u32 mlen = rd_be24(t->rx_buf + 1);
    if (4U + mlen > rlen) return -1;
    *out_body = t->rx_buf + 4;
    *out_len = mlen;
    sha256_update(&t->hs_hash, t->rx_buf, 4U + mlen);
    return 0;
}

static int parse_client_hello(struct bta_tls *t, const u8 *b, u32 len) {
    if (len < 38) return -1;
    u32 pos = 0;
    if (b[0] != 0x03 || b[1] < 0x03) return -1;
    pos += 2;
    tm_copy(t->c_rand, b + pos, 32);
    pos += 32;
    u8 sid_len = b[pos++];
    if (pos + sid_len + 2 > len) return -1;
    pos += sid_len;
    u16 cs_len = rd_be16(b + pos);
    pos += 2;
    if (pos + cs_len + 1 > len || (cs_len & 1)) return -1;
    int has_cca9 = 0;
    for (u32 i = 0; i < cs_len; i += 2) {
        u16 cs = rd_be16(b + pos + i);
        if (cs == 0xcca9U) has_cca9 = 1;
    }
    if (!has_cca9) return -1;
    pos += cs_len;
    u8 comp_len = b[pos++];
    if (pos + comp_len > len) return -1;
    pos += comp_len;
    if (pos + 2 <= len) {
        u16 ext_len = rd_be16(b + pos);
        pos += 2;
        if (pos + ext_len > len) return -1;
        u32 end = pos + ext_len;
        while (pos + 4 <= end) {
            u16 et = rd_be16(b + pos);
            u16 el = rd_be16(b + pos + 2);
            pos += 4;
            if (pos + el > end) return -1;
            if (et == 0x0017U && el == 0) t->use_ems = 1;
            else if (et == 0xff01U && el == 1 && b[pos] == 0) t->got_reneg = 1;
            else if (et == 0x000bU) t->got_ecpf = 1;
            pos += el;
        }
    }
    return 0;
}

static int send_hs(struct bta_tls *t, u8 hs_type, const u8 *body, u32 body_len) {
    u8 *p = t->tx_buf + 5;
    p[0] = hs_type;
    wr_be24(p + 1, body_len);
    if (body_len && body != p + 4) tm_copy(p + 4, body, body_len);
    u32 total = 4U + body_len;
    sha256_update(&t->hs_hash, p, total);
    return send_record_plain(t, 22, p, total);
}

int bta_tls_accept(struct bta_tls *t, long fd,
                   bta_tls_io_fn io_read, bta_tls_wr_fn io_write, bta_tls_rng_fn rng,
                   unsigned char *rx_buf, unsigned char *tx_buf, unsigned char *pt_buf) {
    tm_zero(t, sizeof(*t));
    t->fd = fd;
    t->io_read = io_read;
    t->io_write = io_write;
    t->rng = rng;
    t->rx_buf = rx_buf;
    t->tx_buf = tx_buf;
    t->pt_buf = pt_buf;
    sha256_init(&t->hs_hash);

    /* 1. ClientHello */
    u8 ht = 0; u8 *hb = 0; u32 hl = 0;
    if (read_hs_msg(t, &ht, &hb, &hl) || ht != 1) return -1;
    if (parse_client_hello(t, hb, hl)) return -2;

    /* 2. ServerHello */
    rng(t->s_rand, 32);
    u8 sh[96];
    u32 sp = 0;
    sh[sp++] = 0x03; sh[sp++] = 0x03;
    tm_copy(sh + sp, t->s_rand, 32); sp += 32;
    sh[sp++] = 0; /* session_id len */
    wr_be16(sh + sp, 0xcca9U); sp += 2;
    sh[sp++] = 0; /* compression null */
    u32 ext_len_pos = sp; sp += 2;
    if (t->use_ems) { wr_be16(sh + sp, 0x0017U); wr_be16(sh + sp + 2, 0); sp += 4; }
    if (t->got_reneg) { wr_be16(sh + sp, 0xff01U); wr_be16(sh + sp + 2, 1); sh[sp + 4] = 0; sp += 5; }
    if (t->got_ecpf) { wr_be16(sh + sp, 0x000bU); wr_be16(sh + sp + 2, 2); sh[sp + 4] = 1; sh[sp + 5] = 0; sp += 6; }
    u32 elen = sp - (ext_len_pos + 2);
    if (elen == 0) sp = ext_len_pos;
    else wr_be16(sh + ext_len_pos, (u16)elen);
    if (send_hs(t, 2, sh, sp)) return -3;

    /* 3. Certificate */
    u32 cert_len = (u32)sizeof(BTA_TLS_CERT_DER);
    u8 *cb = t->tx_buf + 9;
    wr_be24(cb, cert_len + 3U);
    wr_be24(cb + 3, cert_len);
    tm_copy(cb + 6, BTA_TLS_CERT_DER, cert_len);
    if (send_hs(t, 11, cb, cert_len + 6U)) return -4;

    /* 4. ServerKeyExchange (X25519 + ecdsa_secp256r1_sha256) */
    u8 eph_priv[32], eph_pub[32];
    rng(eph_priv, 32);
    x25519_pubkey(eph_pub, eph_priv);
    u8 params[36];
    params[0] = 3; /* named_curve */
    wr_be16(params + 1, 0x001dU); /* x25519 */
    params[3] = 32;
    tm_copy(params + 4, eph_pub, 32);

    u8 sig_in[32 + 32 + 36];
    tm_copy(sig_in, t->c_rand, 32);
    tm_copy(sig_in + 32, t->s_rand, 32);
    tm_copy(sig_in + 64, params, 36);
    u8 digest[32];
    sha256_one(sig_in, sizeof(sig_in), digest);

    u8 der[80];
    int der_len = p256_ecdsa_sign_der(BTA_TLS_PRIV_KEY, digest, rng, der);
    if (der_len <= 0) return -5;

    u8 ske[128];
    tm_copy(ske, params, 36);
    wr_be16(ske + 36, 0x0403U); /* ecdsa_secp256r1_sha256 */
    wr_be16(ske + 38, (u16)der_len);
    tm_copy(ske + 40, der, (u32)der_len);
    if (send_hs(t, 12, ske, 40U + (u32)der_len)) return -6;

    /* 5. ServerHelloDone */
    if (send_hs(t, 14, 0, 0)) return -7;

    /* 6. ClientKeyExchange */
    if (read_hs_msg(t, &ht, &hb, &hl) || ht != 16 || hl != 33 || hb[0] != 32) return -8;
    u8 shared[32];
    x25519_scalarmult(shared, eph_priv, hb + 1);
    tm_zero(eph_priv, 32);
    u8 zcheck = 0;
    for (int i = 0; i < 32; i++) zcheck |= shared[i];
    if (zcheck == 0) return -9;

    /* Derive master_secret + key block */
    if (t->use_ems) {
        u8 shash[32];
        sha256_final(&t->hs_hash, shash);
        tls_prf(shared, 32, "extended master secret", shash, 32, t->master, 48);
    } else {
        u8 rseed[64];
        tm_copy(rseed, t->c_rand, 32);
        tm_copy(rseed + 32, t->s_rand, 32);
        tls_prf(shared, 32, "master secret", rseed, 64, t->master, 48);
    }
    tm_zero(shared, 32);

    u8 kseed[64], kb[88];
    tm_copy(kseed, t->s_rand, 32);
    tm_copy(kseed + 32, t->c_rand, 32);
    tls_prf(t->master, 48, "key expansion", kseed, 64, kb, sizeof(kb));
    tm_copy(t->c_key, kb + 0, 32);
    tm_copy(t->s_key, kb + 32, 32);
    tm_copy(t->c_iv,  kb + 64, 12);
    tm_copy(t->s_iv,  kb + 76, 12);

    /* 7. ChangeCipherSpec */
    u8 hdr[5];
    if (io_read_exact(t, hdr, 5) || hdr[0] != 20) return -10;
    u16 ccs_len = rd_be16(hdr + 3);
    if (ccs_len != 1) return -10;
    u8 ccs_b = 0;
    if (io_read_exact(t, &ccs_b, 1) || ccs_b != 1) return -10;

    /* 8. Client Finished (encrypted) */
    if (io_read_exact(t, hdr, 5) || hdr[0] != 22) return -11;
    u16 fin_rlen = rd_be16(hdr + 3);
    if (fin_rlen < 32 || fin_rlen > BTA_TLS_MAX_REC) return -11;
    if (io_read_exact(t, t->rx_buf, fin_rlen)) return -11;
    u8 cfin[32];
    if (fin_rlen - 16 != 16) return -11;
    if (aead_open(t->c_key, t->c_iv, t->c_seq++, 22, t->rx_buf, 16, cfin)) return -12;
    if (cfin[0] != 20 || rd_be24(cfin + 1) != 12) return -12;

    u8 chash[32], exp_cfin[12];
    sha256_final(&t->hs_hash, chash);
    tls_prf(t->master, 48, "client finished", chash, 32, exp_cfin, 12);
    if (!tm_ct_eq(cfin + 4, exp_cfin, 12)) return -13;
    sha256_update(&t->hs_hash, cfin, 16);

    /* 9. Server ChangeCipherSpec + Finished */
    u8 one = 1;
    if (send_record_plain(t, 20, &one, 1)) return -14;
    u8 shash2[32], sfin[16];
    sha256_final(&t->hs_hash, shash2);
    sfin[0] = 20;
    wr_be24(sfin + 1, 12);
    tls_prf(t->master, 48, "server finished", shash2, 32, sfin + 4, 12);
    if (send_record_enc(t, 22, sfin, 16)) return -15;

    t->established = 1;
    return 0;
}

long bta_tls_read(struct bta_tls *t, unsigned char *out, unsigned int cap) {
    if (!t || !t->established || t->closed) return 0;
    if (t->pt_off < t->pt_len) {
        u32 avail = t->pt_len - t->pt_off;
        u32 take = avail < cap ? avail : cap;
        tm_copy(out, t->pt_buf + t->pt_off, take);
        t->pt_off += take;
        if (t->pt_off == t->pt_len) t->pt_off = t->pt_len = 0;
        return (long)take;
    }

    for (;;) {
        u32 need = 5U;
        if (t->rx_used < 5U) {
            long r = t->io_read(t->fd, t->rx_buf + t->rx_used, 5U - t->rx_used);
            if (r == 0) { t->closed = 1; return 0; }
            if (r < 0) return r;
            t->rx_used += (u32)r;
            if (t->rx_used < 5U) return BTA_TLS_ERR_AGAIN;
        }
        u8 rtype = t->rx_buf[0];
        u16 rlen = rd_be16(t->rx_buf + 3);
        if (rlen < 16 || rlen > 16384U + 256U) { t->closed = 1; return -1; }
        need = 5U + rlen;
        if (t->rx_used < need) {
            long r = t->io_read(t->fd, t->rx_buf + t->rx_used, need - t->rx_used);
            if (r == 0) { t->closed = 1; return 0; }
            if (r < 0) return r;
            t->rx_used += (u32)r;
            if (t->rx_used < need) return BTA_TLS_ERR_AGAIN;
        }

        u32 ct_len = rlen - 16U;
        int rc = aead_open(t->c_key, t->c_iv, t->c_seq++, rtype, t->rx_buf + 5, ct_len, t->pt_buf);
        u32 leftover = t->rx_used - need;
        if (leftover) tm_move(t->rx_buf, t->rx_buf + need, leftover);
        t->rx_used = leftover;
        if (rc) { t->closed = 1; return -2; }

        if (rtype == 21) { /* Alert */
            t->closed = 1;
            return 0;
        }
        if (rtype == 23 && ct_len > 0) { /* Application data */
            t->pt_off = 0;
            t->pt_len = ct_len;
            u32 take = ct_len < cap ? ct_len : cap;
            tm_copy(out, t->pt_buf, take);
            t->pt_off = take;
            if (t->pt_off == t->pt_len) t->pt_off = t->pt_len = 0;
            return (long)take;
        }
    }
}

long bta_tls_write(struct bta_tls *t, const unsigned char *in, unsigned int len) {
    if (!t || !t->established || t->closed) return -1;
    u32 off = 0;
    while (off < len) {
        u32 take = len - off;
        if (take > 16384U) take = 16384U;
        if (send_record_enc(t, 23, in + off, take)) {
            t->closed = 1;
            return -1;
        }
        off += take;
    }
    return (long)len;
}

void bta_tls_close(struct bta_tls *t) {
    if (!t || !t->established || t->closed) return;
    u8 alert[2] = { 1, 0 }; /* warning, close_notify */
    (void)send_record_enc(t, 21, alert, 2);
    t->closed = 1;
}
