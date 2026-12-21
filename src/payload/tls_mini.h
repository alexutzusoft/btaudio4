#ifndef BTA_TLS_MINI_H
#define BTA_TLS_MINI_H

/* Freestanding TLS 1.2 server: TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256
 * with X25519 ECDHE and ECDSA P-256 (secp256r1) SHA-256 signatures.
 * Zero heap, zero libc, zero relocations. */

#define BTA_TLS_MAX_REC   16640U
#define BTA_TLS_ERR_AGAIN (-35)

typedef long (*bta_tls_io_fn)(long fd, void *buf, unsigned long len);
typedef long (*bta_tls_wr_fn)(long fd, const void *buf, unsigned long len);
typedef void (*bta_tls_rng_fn)(unsigned char *out, unsigned len);

struct bta_tls_sha256 {
    unsigned int h[8];
    unsigned long long bits;
    unsigned char buf[64];
    unsigned int used;
};

struct bta_tls {
    long fd;
    bta_tls_io_fn io_read;
    bta_tls_wr_fn io_write;
    bta_tls_rng_fn rng;
    unsigned char *rx_buf;   /* caller buffer >= BTA_TLS_MAX_REC */
    unsigned char *tx_buf;   /* caller buffer >= BTA_TLS_MAX_REC */
    unsigned char *pt_buf;   /* caller buffer >= 16384 */
    unsigned int rx_used;
    unsigned int pt_off;
    unsigned int pt_len;
    unsigned char c_key[32];
    unsigned char s_key[32];
    unsigned char c_iv[12];
    unsigned char s_iv[12];
    unsigned long long c_seq;
    unsigned long long s_seq;
    unsigned char master[48];
    unsigned char c_rand[32];
    unsigned char s_rand[32];
    int use_ems;
    int got_reneg;
    int got_ecpf;
    int established;
    int closed;
    struct bta_tls_sha256 hs_hash;
};

int bta_tls_accept(struct bta_tls *t, long fd,
                   bta_tls_io_fn io_read, bta_tls_wr_fn io_write, bta_tls_rng_fn rng,
                   unsigned char *rx_buf, unsigned char *tx_buf, unsigned char *pt_buf);
long bta_tls_read(struct bta_tls *t, unsigned char *out, unsigned int cap);
long bta_tls_write(struct bta_tls *t, const unsigned char *in, unsigned int len);
void bta_tls_close(struct bta_tls *t);

#endif
