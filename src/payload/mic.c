/* Live Wi-Fi Microphone engine for BTAudio4.
 * Receives 16 kHz mono Int16 PCM (or pre-encoded 2x64B SBC) over LAN UDP 8098
 * or RFC 6455 WebSocket 8099, encodes to DS4 SBC format, and feeds bt_mic.c
 * every 16 ms without touching the 48 kHz stereo A2DP output path. */
#include "mic.h"
#include "sbc_mic.h"
#include "tls_mini.h"

#define PCM_RING_CAP  4096U
#define PCM_RING_MASK (PCM_RING_CAP - 1U)
#define SBC_RING_CAP  16U
#define SBC_RING_MASK (SBC_RING_CAP - 1U)
#define WS_RX_CAP     4096U

struct bta_mic_buf {
    short pcm_ring[PCM_RING_CAP];
    short wss_ring[PCM_RING_CAP];
    u32 wss_head;
    u32 wss_tail;
    u64 wss_last_at;
    u64 wss_rx_pkts;
    u8 sbc_ring[SBC_RING_CAP][128];
    struct sbc_mic_enc enc;
    u8 silence_sbc[64];
    u8 udp_rx[2048];
    u8 ws_rx[WS_RX_CAP];
    u8 ws_tx[256];
    u8 hdr_copy[1024];
    short work_pcm[256];
    u8 pkt[135];
};

struct bta_https_buf {
    struct bta_tls req_tls;
    u8 req_rx[BTA_TLS_MAX_REC];
    u8 req_tx[BTA_TLS_MAX_REC];
    u8 req_pt[16384];
    struct bta_tls wss_tls;
    u8 wss_rx[BTA_TLS_MAX_REC];
    u8 wss_tx[BTA_TLS_MAX_REC];
    u8 wss_pt[16384];
    u8 ws_buf[WS_RX_CAP];
    u8 ws_tx[512];
    char http_in[2048];
    char http_out[8192];
};

static inline u16 m_htons(u16 v) {
    return (u16)((v >> 8) | (v << 8));
}

static inline u32 m_rol32(u32 v, u32 n) {
    return (v << n) | (v >> (32U - n));
}

/* Freestanding SHA-1 (RFC 3174) for WebSocket Sec-WebSocket-Accept. */
static void sha1_transform(u32 h[5], const u8 block[64]) {
    u32 w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((u32)block[i * 4] << 24) | ((u32)block[i * 4 + 1] << 16) |
               ((u32)block[i * 4 + 2] << 8) | (u32)block[i * 4 + 3];
    }
    for (int i = 16; i < 80; i++) {
        w[i] = m_rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        u32 f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5a827999U;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1U;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdcU;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6U;
        }
        u32 tmp = m_rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = m_rol32(b, 30);
        b = a;
        a = tmp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

static void sha1_digest(const u8 *data, u32 len, u8 out[20]) {
    u32 h[5] = { 0x67452301U, 0xefcdab89U, 0x98badcfeU, 0x10325476U, 0xc3d2e1f0U };
    u8 blk[64];
    u32 off = 0;
    while (off + 64 <= len) {
        sha1_transform(h, data + off);
        off += 64;
    }
    u32 rem = len - off;
    memset(blk, 0, sizeof(blk));
    if (rem) memcpy(blk, data + off, rem);
    blk[rem] = 0x80;
    if (rem >= 56) {
        sha1_transform(h, blk);
        memset(blk, 0, sizeof(blk));
    }
    u64 bits = (u64)len * 8ULL;
    for (int i = 0; i < 8; i++) blk[63 - i] = (u8)((bits >> (i * 8)) & 0xffU);
    sha1_transform(h, blk);
    for (int i = 0; i < 5; i++) {
        out[i * 4]     = (u8)(h[i] >> 24);
        out[i * 4 + 1] = (u8)(h[i] >> 16);
        out[i * 4 + 2] = (u8)(h[i] >> 8);
        out[i * 4 + 3] = (u8)(h[i]);
    }
}

static void b64_encode(const u8 *in, u32 len, char *out) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    u32 o = 0;
    for (u32 i = 0; i < len; i += 3) {
        u32 v = (u32)in[i] << 16;
        if (i + 1 < len) v |= (u32)in[i + 1] << 8;
        if (i + 2 < len) v |= (u32)in[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < len) ? tbl[v & 63] : '=';
    }
    out[o] = 0;
}

static char *ws_find_header(char *req, const char *name) {
    char *p = find(req, "\r\n");
    if (!p) return 0;
    p += 2;
    while (*p && *p != '\r') {
        char *q = p;
        const char *k = name;
        while (*k) {
            char c = *q;
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (c != *k) break;
            q++;
            k++;
        }
        if (!*k && *q == ':') {
            q++;
            while (*q == ' ' || *q == '\t') q++;
            return q;
        }
        p = find(p, "\r\n");
        if (!p) return 0;
        p += 2;
    }
    return 0;
}

static int ws_check_pin(const char *req, const char *expected) {
    if (!expected[0]) return 1;
    const char *q = find((char *)req, "pin=");
    if (!q) return 0;
    const char *nl = find((char *)req, "\r\n");
    if (nl && q > nl) return 0;
    q += 4;
    u32 i = 0;
    while (expected[i]) {
        if (q[i] != expected[i]) return 0;
        i++;
    }
    char end = q[i];
    return (end == ' ' || end == '&' || end == '\r' || end == '\n' || end == 0);
}

static int write_all(long fd, const void *buf, u32 len) {
    const u8 *p = (const u8 *)buf;
    u32 sent = 0;
    while (sent < len) {
        long w = sc3(4, fd, (long)(p + sent), (long)(len - sent));
        if (w <= 0) return -1;
        sent += (u32)w;
    }
    return 0;
}

static long open_udp_listener(u16 port) {
    long fd = sc3(97, 2, 2, 0);
    if (fd < 0) return -1;
    int one = 1;
    sc5(105, fd, 0xffff, 4, (long)&one, 4);
    struct sockaddr4 sa;
    memset(&sa, 0, sizeof(sa));
    sa.len = 16;
    sa.family = 2;
    sa.port = m_htons(port);
    if (sc3(104, fd, (long)&sa, 16) < 0 || nonblock(fd) < 0) {
        closefd(fd);
        return -1;
    }
    return fd;
}

static long open_tcp_listener(u16 port) {
    long fd = sc3(97, 2, 1, 0);
    if (fd < 0) return -1;
    int one = 1;
    sc5(105, fd, 0xffff, 4, (long)&one, 4);
    struct sockaddr4 sa;
    memset(&sa, 0, sizeof(sa));
    sa.len = 16;
    sa.family = 2;
    sa.port = m_htons(port);
    if (sc3(104, fd, (long)&sa, 16) < 0 || sc3(106, fd, 2, 0) < 0 || nonblock(fd) < 0) {
        closefd(fd);
        return -1;
    }
    return fd;
}

static short tone_sample(u32 idx) {
    /* 400 samples at 16 kHz = 11 exact cycles of 440 Hz (zero phase glitch). */
    float ph = (float)(idx % 400U) * (440.0f / 16000.0f);
    ph -= (float)(int)ph;
    float p = ph < 0.5f ? (ph * 2.0f) : (ph * 2.0f - 2.0f); /* [-1, 1] */
    float y = 4.0f * p * (1.0f - (p < 0.0f ? -p : p));
    float ay = y < 0.0f ? -y : y;
    y = 0.225f * (y * ay - y) + y;
    return (short)(y * 16000.0f);
}

static void pcm_push(struct bta_mic_buf *b, u32 *head, u32 *tail, const u8 *le_bytes, u32 nsamples) {
    for (u32 i = 0; i < nsamples; i++) {
        short s = (short)((u16)le_bytes[i * 2] | ((u16)le_bytes[i * 2 + 1] << 8));
        if ((*head - *tail) >= PCM_RING_CAP) (*tail)++;
        b->pcm_ring[(*head) & PCM_RING_MASK] = s;
        (*head)++;
    }
    /* Jitter cap: keep latency bounded if bursts arrive (>128 ms -> trim to 48 ms). */
    u32 avail = *head - *tail;
    if (avail > 2048U) *tail = *head - 768U;
}

static void sbc_push(struct bta_mic_buf *b, u32 *head, u32 *tail, const u8 data[128]) {
    if ((*head - *tail) >= SBC_RING_CAP) (*tail)++;
    memcpy(b->sbc_ring[(*head) & SBC_RING_MASK], data, 128);
    (*head)++;
}

static int ws_do_handshake(struct bta_mic *m, struct bta_mic_buf *b, long fd, int loopback, u32 rx_len) {
    if (rx_len >= sizeof(b->hdr_copy)) return -1;
    memcpy(b->hdr_copy, b->ws_rx, rx_len);
    b->hdr_copy[rx_len] = 0;
    char *req = (char *)b->hdr_copy;
    if (!starts(req, "GET ")) return -1;

    int sec_mode = __atomic_load_n(&m->sec_mode, __ATOMIC_RELAXED);
    if (!loopback && sec_mode == BTA_SEC_LOCAL_ONLY) return -1;
    if (!loopback && sec_mode == BTA_SEC_PIN) {
        char pin[12];
        for (int i = 0; i < 12; i++) pin[i] = m->sec_pin[i];
        pin[11] = 0;
        if (!ws_check_pin(req, pin)) {
            static const char unauth[] = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            (void)write_all(fd, unauth, sizeof(unauth) - 1);
            return -1;
        }
    }

    char *key = ws_find_header(req, "sec-websocket-key");
    if (!key) return -1;
    char *kend = find(key, "\r\n");
    if (!kend) return -1;
    u32 klen = (u32)(kend - key);
    while (klen > 0 && (key[klen - 1] == ' ' || key[klen - 1] == '\t')) klen--;
    if (klen == 0 || klen > 64) return -1;

    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    u8 cat[128];
    memcpy(cat, key, klen);
    memcpy(cat + klen, guid, 36);
    u8 digest[20];
    sha1_digest(cat, klen + 36, digest);
    char accept[32];
    b64_encode(digest, 20, accept);

    char *o = (char *)b->ws_tx;
    static const char p1[] =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: ";
    static const char p2[] = "\r\n\r\n";
    u32 pos = 0;
    memcpy(o + pos, p1, sizeof(p1) - 1); pos += sizeof(p1) - 1;
    u32 alen = (u32)length(accept);
    memcpy(o + pos, accept, alen); pos += alen;
    memcpy(o + pos, p2, sizeof(p2) - 1); pos += sizeof(p2) - 1;
    return write_all(fd, o, pos);
}

static void *mic_thread(void *arg) {
    struct bta_mic *m = (struct bta_mic *)arg;
    struct bta_mic_buf *b = m->buf;
    struct bt_mic_kstate kst;
    memset(&kst, 0, sizeof(kst));

    long udp_fd = open_udp_listener(BTA_MIC_UDP_PORT);
    long ws_listen = open_tcp_listener(BTA_MIC_WS_PORT);
    long ws_fd = -1;
    int ws_loopback = 0;
    int ws_upgraded = 0;
    u32 ws_used = 0;
    int ws_rx_ok = 0;

    u32 pcm_head = 0, pcm_tail = 0;
    u32 sbc_head = 0, sbc_tail = 0;
    int pcm_primed = 0;
    u32 tone_idx = 0;
    u16 seq = 0;
    u64 next_tick = m->clock() + 16000ULL;
    u64 next_retry = 0;
    u64 next_sniff = 0;
    u64 last_udp_at = 0;
    u64 last_ws_at = 0;
    u64 packets = 0;
    u64 rx_packets = 0;
    u64 underruns = 0;
    int prev_enabled = 0;
    int cur_meter = 0;

    while (__atomic_load_n(&m->run, __ATOMIC_ACQUIRE)) {
        u64 now = m->clock();
        int enabled = __atomic_load_n(&m->enabled, __ATOMIC_ACQUIRE);

        if (!enabled) {
            if (prev_enabled || kst.active) {
                (void)bt_mic_disable(&kst);
                __atomic_store_n(&m->active, 0, __ATOMIC_RELAXED);
                __atomic_store_n(&m->capturing, 0, __ATOMIC_RELAXED);
                __atomic_store_n(&m->meter, 0, __ATOMIC_RELAXED);
                __atomic_store_n(&m->source, BTA_MIC_SRC_NONE, __ATOMIC_RELAXED);
                pcm_head = pcm_tail = 0;
                sbc_head = sbc_tail = 0;
                pcm_primed = 0;
                cur_meter = 0;
                if (ws_fd >= 0) { closefd(ws_fd); ws_fd = -1; ws_upgraded = 0; ws_used = 0; }
                prev_enabled = 0;
            }
            m->sleep(20000U);
            next_tick = m->clock() + 16000ULL;
            continue;
        }

        if (!prev_enabled) {
            prev_enabled = 1;
            pcm_head = pcm_tail = 0;
            sbc_head = sbc_tail = 0;
            pcm_primed = 0;
            underruns = 0;
            __atomic_store_n(&m->underruns, 0, __ATOMIC_RELAXED);
            sbc_mic_init(&b->enc);
            next_retry = 0;
            next_tick = now + 16000ULL;
        }

        if (!kst.active && now >= next_retry) {
            int erc = bt_mic_enable(&kst);
            __atomic_store_n(&m->last_rc, erc, __ATOMIC_RELAXED);
            __atomic_store_n(&m->active, kst.active ? 1 : 0, __ATOMIC_RELAXED);
            next_retry = now + 2000000ULL;
        }

        /* Poll network sockets until next 16 ms tick. */
        struct { int fd; short events, revents; } fds[3];
        fds[0].fd = (int)udp_fd;    fds[0].events = 1; fds[0].revents = 0;
        fds[1].fd = (int)ws_listen; fds[1].events = 1; fds[1].revents = 0;
        fds[2].fd = (int)ws_fd;     fds[2].events = 1; fds[2].revents = 0;
        long wait_ms = (next_tick > now) ? (long)((next_tick - now) / 1000ULL) : 0;
        if (wait_ms > 16) wait_ms = 16;
        if (wait_ms > 0) {
            (void)sc3(209, (long)fds, 3, wait_ms);
        } else {
            (void)sc3(209, (long)fds, 3, 0);
        }

        now = m->clock();

        /* Drain UDP packets (8098). */
        if (udp_fd >= 0) {
            for (int iter = 0; iter < 8; iter++) {
                struct sockaddr4 peer;
                u32 plen = sizeof(peer);
                long n = sc6(29, udp_fd, (long)b->udp_rx, sizeof(b->udp_rx), 0, (long)&peer, (long)&plen);
                if (n <= 0) break;
                if (plen != 16 || !local_ip((const u8 *)&peer.addr)) continue;
                int sm = __atomic_load_n(&m->sec_mode, __ATOMIC_RELAXED);
                if (sm == BTA_SEC_LOCAL_ONLY && ((const u8 *)&peer.addr)[0] != 127) continue;
                if (n < 12) continue;
                const u8 *p = b->udp_rx;
                if (p[0] != 'B' || p[1] != 'M' || p[2] != 'I' || p[3] != 'C' || p[4] != 1) continue;
                u8 type = p[5];
                u16 pay_len = (u16)p[8] | ((u16)p[9] << 8);
                if (12U + pay_len > (u32)n) continue;
                rx_packets++;
                last_udp_at = now;
                if (type == 0 && pay_len >= 2 && (pay_len & 1U) == 0) {
                    pcm_push(b, &pcm_head, &pcm_tail, p + 12, pay_len / 2U);
                } else if (type == 1 && pay_len == 128U) {
                    sbc_push(b, &sbc_head, &sbc_tail, p + 12);
                }
            }
        }

        /* Accept WebSocket client (8099), replacing any previous client cleanly. */
        if (ws_listen >= 0) {
            struct sockaddr4 peer;
            u32 plen = sizeof(peer);
            long nfd = sc3(30, ws_listen, (long)&peer, (long)&plen);
            if (nfd >= 0) {
                int sm = __atomic_load_n(&m->sec_mode, __ATOMIC_RELAXED);
                int is_lb = (((const u8 *)&peer.addr)[0] == 127);
                if (plen != 16 || !local_ip((const u8 *)&peer.addr) ||
                    (sm == BTA_SEC_LOCAL_ONLY && !is_lb) || nonblock(nfd) < 0) {
                    closefd(nfd);
                } else {
                    int one = 1;
                    sc5(105, nfd, 0xffff, 0x800, (long)&one, 4);
                    if (ws_fd >= 0) closefd(ws_fd);
                    ws_fd = nfd;
                    ws_loopback = is_lb;
                    ws_upgraded = 0;
                    ws_used = 0;
                    ws_rx_ok = 0;
                }
            }
        }

        /* Read and parse WebSocket frames. */
        if (ws_fd >= 0) {
            for (int iter = 0; iter < 6; iter++) {
                if (ws_used >= WS_RX_CAP) { closefd(ws_fd); ws_fd = -1; ws_upgraded = 0; ws_used = 0; break; }
                long r = sc3(3, ws_fd, (long)(b->ws_rx + ws_used), (long)(WS_RX_CAP - ws_used));
                if (r == 0 || (r < 0 && r != -35)) {
                    closefd(ws_fd);
                    ws_fd = -1;
                    ws_upgraded = 0;
                    ws_used = 0;
                    break;
                }
                if (r < 0) break;
                ws_used += (u32)r;

                if (!ws_upgraded) {
                    u32 hdr_end = 0;
                    for (u32 i = 0; i + 3 < ws_used; i++) {
                        if (b->ws_rx[i] == '\r' && b->ws_rx[i + 1] == '\n' &&
                            b->ws_rx[i + 2] == '\r' && b->ws_rx[i + 3] == '\n') {
                            hdr_end = i + 4;
                            break;
                        }
                    }
                    if (!hdr_end) {
                        if (ws_used >= 1024) { closefd(ws_fd); ws_fd = -1; ws_used = 0; break; }
                        continue;
                    }
                    if (ws_do_handshake(m, b, ws_fd, ws_loopback, hdr_end)) {
                        closefd(ws_fd);
                        ws_fd = -1;
                        ws_used = 0;
                        break;
                    }
                    ws_upgraded = 1;
                    u32 rem = ws_used - hdr_end;
                    if (rem) {
                        for (u32 i = 0; i < rem; i++) b->ws_rx[i] = b->ws_rx[hdr_end + i];
                    }
                    ws_used = rem;
                }

                /* Parse RFC 6455 frames */
                u32 off = 0;
                int closed = 0;
                while (off + 2 <= ws_used) {
                    u8 op = b->ws_rx[off] & 0x0f;
                    u8 masked = (b->ws_rx[off + 1] >> 7) & 1;
                    u64 plen = (u64)(b->ws_rx[off + 1] & 0x7f);
                    u32 hlen = 2;
                    if (plen == 126) {
                        if (off + 4 > ws_used) break;
                        plen = ((u64)b->ws_rx[off + 2] << 8) | (u64)b->ws_rx[off + 3];
                        hlen = 4;
                    } else if (plen == 127) {
                        if (off + 10 > ws_used) break;
                        plen = 0;
                        for (int k = 0; k < 8; k++) plen = (plen << 8) | (u64)b->ws_rx[off + 2 + k];
                        hlen = 10;
                    }
                    if (plen > 2048U) { closed = 1; break; }
                    u32 moff = hlen;
                    if (masked) hlen += 4;
                    if (off + hlen + plen > ws_used) break;

                    u8 *payload = b->ws_rx + off + hlen;
                    if (masked) {
                        const u8 *mask = b->ws_rx + off + moff;
                        for (u32 i = 0; i < (u32)plen; i++) payload[i] ^= mask[i & 3];
                    }

                    if (op == 0x2 && plen >= 2 && (plen & 1U) == 0) {
                        pcm_push(b, &pcm_head, &pcm_tail, payload, (u32)plen / 2U);
                        rx_packets++;
                        last_ws_at = now;
                        ws_rx_ok = 1;
                    } else if (op == 0x9 && plen <= 125) {
                        b->ws_tx[0] = 0x8a; /* FIN + Pong */
                        b->ws_tx[1] = (u8)plen;
                        if (plen) memcpy(b->ws_tx + 2, payload, (u32)plen);
                        (void)write_all(ws_fd, b->ws_tx, 2U + (u32)plen);
                    } else if (op == 0x8) {
                        b->ws_tx[0] = 0x88;
                        b->ws_tx[1] = 0x00;
                        (void)write_all(ws_fd, b->ws_tx, 2);
                        closed = 1;
                        break;
                    }
                    off += hlen + (u32)plen;
                }
                if (closed) {
                    closefd(ws_fd);
                    ws_fd = -1;
                    ws_upgraded = 0;
                    ws_used = 0;
                    break;
                }
                if (off > 0) {
                    u32 rem = ws_used - off;
                    for (u32 i = 0; i < rem; i++) b->ws_rx[i] = b->ws_rx[off + i];
                    ws_used = rem;
                }
            }
        }

        /* Drain lock-free WSS PCM ring pushed by the HTTPS thread. */
        {
            u32 wh = __atomic_load_n(&b->wss_head, __ATOMIC_ACQUIRE);
            u32 wt = b->wss_tail;
            while (wt != wh) {
                short s = b->wss_ring[wt & PCM_RING_MASK];
                wt++;
                if ((pcm_head - pcm_tail) >= PCM_RING_CAP) pcm_tail++;
                b->pcm_ring[pcm_head & PCM_RING_MASK] = s;
                pcm_head++;
            }
            __atomic_store_n(&b->wss_tail, wt, __ATOMIC_RELEASE);
            if ((pcm_head - pcm_tail) > 2048U) pcm_tail = pcm_head - 768U;
            u64 wlast = __atomic_load_n(&b->wss_last_at, __ATOMIC_RELAXED);
            if (wlast > last_ws_at) { last_ws_at = wlast; ws_rx_ok = 1; }
        }

        __atomic_store_n(&m->rx_packets, rx_packets + __atomic_load_n(&b->wss_rx_pkts, __ATOMIC_RELAXED), __ATOMIC_RELAXED);

        /* Emit DS4 virtual mic report every 16 ms. */
        if (now >= next_tick) {
            next_tick += 16000ULL;
            if (next_tick + 32000ULL < now) next_tick = now + 16000ULL;

            int muted = __atomic_load_n(&m->muted, __ATOMIC_RELAXED);
            int gain = __atomic_load_n(&m->gain, __ATOMIC_RELAXED);
            u64 test_until = __atomic_load_n(&m->test_until, __ATOMIC_RELAXED);
            int src = BTA_MIC_SRC_NONE;
            int peak = 0;

            u8 *sbc0 = b->pkt + 7;
            u8 *sbc1 = b->pkt + 7 + 64;

            if (now < test_until) {
                for (int i = 0; i < 256; i++) {
                    int s = (int)tone_sample(tone_idx++);
                    s = (s * gain) / 100;
                    if (s > 32767) s = 32767;
                    if (s < -32768) s = -32768;
                    b->work_pcm[i] = (short)s;
                    int a = s < 0 ? -s : s;
                    if (a > peak) peak = a;
                }
                sbc_mic_encode_frame(&b->enc, b->work_pcm, sbc0);
                sbc_mic_encode_frame(&b->enc, b->work_pcm + 128, sbc1);
                src = BTA_MIC_SRC_TEST;
            } else if (muted) {
                memcpy(sbc0, b->silence_sbc, 64);
                memcpy(sbc1, b->silence_sbc, 64);
                src = (now < last_ws_at + 1000000ULL && ws_rx_ok) ? BTA_MIC_SRC_WS :
                      (now < last_udp_at + 1000000ULL) ? BTA_MIC_SRC_UDP : BTA_MIC_SRC_NONE;
            } else if (sbc_head != sbc_tail) {
                memset(b->work_pcm, 0, sizeof(b->work_pcm));
                memcpy(sbc0, b->sbc_ring[sbc_tail & SBC_RING_MASK], 64);
                memcpy(sbc1, b->sbc_ring[sbc_tail & SBC_RING_MASK] + 64, 64);
                sbc_tail++;
                src = BTA_MIC_SRC_UDP;
                peak = 8192;
            } else {
                u32 avail = pcm_head - pcm_tail;
                if (!pcm_primed && avail >= 512U) pcm_primed = 1;
                if (pcm_primed && avail >= 256U) {
                    for (int i = 0; i < 256; i++) {
                        int s = (int)b->pcm_ring[(pcm_tail++) & PCM_RING_MASK];
                        s = (s * gain) / 100;
                        if (s > 32767) s = 32767;
                        if (s < -32768) s = -32768;
                        b->work_pcm[i] = (short)s;
                        int a = s < 0 ? -s : s;
                        if (a > peak) peak = a;
                    }
                    sbc_mic_encode_frame(&b->enc, b->work_pcm, sbc0);
                    sbc_mic_encode_frame(&b->enc, b->work_pcm + 128, sbc1);
                    src = (now < last_ws_at + 1000000ULL) ? BTA_MIC_SRC_WS : BTA_MIC_SRC_UDP;
                } else if (pcm_primed) {
                    underruns++;
                    __atomic_store_n(&m->underruns, underruns, __ATOMIC_RELAXED);
                    for (u32 i = 0; i < avail; i++) {
                        int s = (int)b->pcm_ring[(pcm_tail++) & PCM_RING_MASK];
                        s = (s * gain) / 100;
                        s = (s * (int)(avail - i)) / (int)(avail + 1U);
                        if (s > 32767) s = 32767;
                        if (s < -32768) s = -32768;
                        b->work_pcm[i] = (short)s;
                        int a = s < 0 ? -s : s;
                        if (a > peak) peak = a;
                    }
                    for (u32 i = avail; i < 256U; i++) b->work_pcm[i] = 0;
                    pcm_primed = 0;
                    sbc_mic_encode_frame(&b->enc, b->work_pcm, sbc0);
                    sbc_mic_encode_frame(&b->enc, b->work_pcm + 128, sbc1);
                    src = (now < last_ws_at + 1000000ULL && ws_rx_ok) ? BTA_MIC_SRC_WS :
                          (now < last_udp_at + 1000000ULL) ? BTA_MIC_SRC_UDP : BTA_MIC_SRC_NONE;
                } else {
                    memset(b->work_pcm, 0, sizeof(b->work_pcm));
                    sbc_mic_encode_frame(&b->enc, b->work_pcm, sbc0);
                    sbc_mic_encode_frame(&b->enc, b->work_pcm + 128, sbc1);
                    src = (now < last_ws_at + 1000000ULL && ws_rx_ok) ? BTA_MIC_SRC_WS :
                          (now < last_udp_at + 1000000ULL) ? BTA_MIC_SRC_UDP : BTA_MIC_SRC_NONE;
                }
            }

            int m_lvl = (peak * 100) / 32767;
            if (m_lvl > 100) m_lvl = 100;
            if (m_lvl > cur_meter) cur_meter = m_lvl;
            else cur_meter = (cur_meter * 3) / 4;
            __atomic_store_n(&m->meter, cur_meter, __ATOMIC_RELAXED);
            __atomic_store_n(&m->source, src, __ATOMIC_RELAXED);

            if (kst.active) {
                b->pkt[0] = 0xa1;
                b->pkt[1] = 0x14;
                b->pkt[2] = 0x03;
                b->pkt[3] = 0x80;
                b->pkt[4] = (u8)(seq & 0xffU);
                b->pkt[5] = (u8)((seq >> 8) & 0xffU);
                b->pkt[6] = 0x01;
                seq = (u16)(seq + 2);

                int allow_sniff = (now >= next_sniff);
                if (allow_sniff) next_sniff = now + 2000000ULL;
                int frc = bt_mic_feed(&kst, b->pkt, sizeof(b->pkt), allow_sniff);
                __atomic_store_n(&m->last_rc, frc, __ATOMIC_RELAXED);
                if (frc == 0) {
                    packets++;
                    __atomic_store_n(&m->packets, packets, __ATOMIC_RELAXED);
                    __atomic_store_n(&m->capturing, kst.c_643 ? 1 : 0, __ATOMIC_RELAXED);
                } else {
                    __atomic_store_n(&m->active, kst.active ? 1 : 0, __ATOMIC_RELAXED);
                    __atomic_store_n(&m->capturing, 0, __ATOMIC_RELAXED);
                    if (frc == 2 || frc == -2) next_retry = now + 2000000ULL;
                }
            }
        }
    }

    if (kst.active) (void)bt_mic_disable(&kst);
    if (ws_fd >= 0) closefd(ws_fd);
    if (ws_listen >= 0) closefd(ws_listen);
    if (udp_fd >= 0) closefd(udp_fd);
    __atomic_store_n(&m->active, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&m->capturing, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&m->meter, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&m->source, BTA_MIC_SRC_NONE, __ATOMIC_RELAXED);
    __atomic_store_n(&m->exited, 1, __ATOMIC_RELEASE);
    return 0;
}

/* =========================================================================
 * Built-in HTTPS + WSS Mic Server (TLS 1.2 on port 8443)
 * Gives phone and PC browsers a Secure Context straight from the PS4 ELF.
 * ========================================================================= */
static const char https_mic_page[] =
    "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>BTAudio4 Mic</title><style>"
    "*{box-sizing:border-box}body{margin:0;background:#10151e;color:#f2f6fc;font:17px system-ui,sans-serif;padding:24px 16px}"
    ".card{max-width:440px;margin:0 auto;background:#1b2533;border:1px solid #334257;border-radius:18px;padding:22px}"
    "h1{margin:0 0 6px;font-size:26px}small{color:#aab8cc;font-size:13px}"
    ".row{display:flex;align-items:center;justify-content:space-between;gap:10px;flex-wrap:wrap}"
    ".pill{border-radius:99px;background:#334257;padding:6px 12px;font-size:13px;font-weight:600}"
    ".live{background:#154d40;color:#9af0cd}.warn{background:#5a4513;color:#ffd29a}.bad{background:#5a1f26;color:#ffb3bb}"
    ".meter{height:10px;background:#334257;border-radius:6px;margin:18px 0;overflow:hidden}"
    ".meter i{display:block;height:100%;width:0;background:#85e4c0;transition:width .08s}"
    "button{font:inherit;font-weight:600;border:1px solid #54687f;border-radius:12px;padding:13px 18px;background:#29384c;color:#fff;cursor:pointer;margin:4px 0}"
    "button.primary{background:#85e4c0;color:#0b3025;border-color:#85e4c0;width:100%;padding:15px}"
    "button.danger{background:#7d3944;border-color:#9e4b57;color:#ffc1c8;width:100%;padding:15px}"
    "input[type=range]{width:100%;margin:8px 0}.inp{font:inherit;padding:10px;border-radius:8px;border:1px solid #54687f;background:#10151e;color:#fff;width:100%;margin:8px 0}"
    ".chk{display:flex;align-items:center;gap:8px;color:#b9c7da;font-size:13px;margin:10px 0 6px;cursor:pointer}"
    "a{color:#85e4c0;font-weight:600;text-decoration:none}</style></head><body><div class=\"card\">"
    "<small>BTAUDIO4 · HTTPS MIC</small><div class=\"row\"><h1>PS4 Mic</h1>"
    "<span><span class=\"pill\" id=\"st\">Off</span> <span class=\"pill live\" id=\"cap\" style=\"display:none\">PS4 capturing</span></span></div>"
    "<p id=\"msg\" style=\"color:#b9c7da;margin:8px 0 4px\">Tap Start Mic to stream straight to your PS4 while keeping 48 kHz stereo Bluetooth audio.</p>"
    "<p style=\"color:#aab8cc;font-size:12px;margin:4px 0 0\">Important: in PS4 Settings → Devices → Audio Devices, uncheck Switch Output Device Automatically and set Output Device to TV or AV Amplifier so sound stays on your Bluetooth headphones instead of the controller speaker.</p>"
    "<div class=\"meter\"><i id=\"bar\"></i></div>"
    "<label class=\"chk\"><input id=\"raw\" type=\"checkbox\">Raw mic (disable phone echo/noise filter)</label>"
    "<div id=\"pinbox\" style=\"display:none\"><input id=\"pin\" class=\"inp\" type=\"password\" inputmode=\"numeric\" placeholder=\"LAN PIN\"><button onclick=\"savePin()\">Unlock</button></div>"
    "<button class=\"primary\" id=\"btn\" onclick=\"toggle()\">Start Mic</button>"
    "<div class=\"row\" style=\"margin-top:8px\"><button id=\"mbtn\" onclick=\"toggleMute()\" style=\"flex:1\">Mute</button>"
    "<button onclick=\"api('POST','/api/mic/test')\" style=\"flex:1\">Test tone (5s)</button></div>"
    "<div style=\"margin-top:14px\"><div class=\"row\"><label for=\"gain\">Mic gain</label><output id=\"gval\">100%</output></div>"
    "<input id=\"gain\" type=\"range\" min=\"0\" max=\"200\" step=\"5\" value=\"100\" oninput=\"gval.textContent=this.value+'%'\" onchange=\"api('POST','/api/mic/gain/'+this.value)\"></div>"
    "<p style=\"margin:16px 0 0;text-align:center\"><small><a id=\"back\" href=\"/\">Back to BTAudio4 Controls</a></small></p>"
    "</div><script>"
    "var active=false,ws=null,ctx=null,src=null,proc=null,stream=null,last=null,pin='',wurl='',tx=0,lastBar=0,ur=0;"
    "try{pin=sessionStorage.getItem('bta_pin')||'';}catch(e){}"
    "var qm=location.search.match(/[?&]pin=([0-9]+)/);if(qm){pin=qm[1];try{sessionStorage.setItem('bta_pin',pin);}catch(e){}}"
    "document.getElementById('back').href='http://'+location.hostname+':8097/';"
    "function $(i){return document.getElementById(i);}"
    "function savePin(){pin=$('pin').value.trim();try{sessionStorage.setItem('bta_pin',pin);}catch(e){}$('pinbox').style.display='none';poll();}"
    "function api(m,p,cb){var x=new XMLHttpRequest();x.open(m,p,true);x.timeout=4000;"
    "if(m==='POST')x.setRequestHeader('X-BTA-Control','1');if(pin)x.setRequestHeader('X-BTA-PIN',pin);"
    "x.onloadend=function(){if(x.status===401){$('pinbox').style.display='block';return;}"
    "if(x.status===200){try{var d=JSON.parse(x.responseText);render(d);if(cb)cb(d);}catch(e){}}};x.send(null);}"
    "function showBar(pk){var now=performance.now();if(now-lastBar<100)return;lastBar=now;$('bar').style.width=Math.min(100,Math.round(pk*120))+'%';}"
    "function updMsg(){if(active&&ctx)$('msg').textContent='Live '+ctx.sampleRate+' Hz → 16 kHz · tx '+tx+' · ur '+ur;}"
    "function render(s){last=s;ur=s.mic_underruns||0;var lbl=!s.mic_supported?'Unsupported':(!s.mic_enabled?'Off':(s.mic_source===3?'Test tone':(s.mic_source===2?'Live':(s.mic_active?'Ready':'Waiting for DS4'))));"
    "$('st').textContent=lbl;$('st').className='pill '+(!s.mic_supported?'bad':(s.mic_enabled&&(s.mic_source>0||s.mic_active)?'live':(s.mic_enabled?'warn':'')));"
    "$('cap').style.display=s.mic_capturing?'inline-block':'none';"
    "if(!active)$('bar').style.width=(s.mic_meter||0)+'%';"
    "else updMsg();"
    "$('mbtn').textContent=s.mic_muted?'Unmute':'Mute';"
    "if(document.activeElement!==$('gain')){$('gain').value=s.mic_gain;$('gval').textContent=s.mic_gain+'%';}}"
    "function poll(){if(!active)api('GET','/api/mic/status');}"
    "function toggleMute(){if(last)api('POST','/api/mic/mute/'+(last.mic_muted?0:1));}"
    "function stop(){active=false;try{if(proc)proc.disconnect();}catch(e){}try{if(src)src.disconnect();}catch(e){}"
    "try{if(stream)stream.getTracks().forEach(function(t){t.stop();});}catch(e){}try{if(ctx)ctx.close();}catch(e){}"
    "try{if(ws)ws.close();}catch(e){}if(wurl){try{URL.revokeObjectURL(wurl);}catch(e){}wurl='';}"
    "ws=ctx=src=proc=stream=null;"
    "$('btn').textContent='Start Mic';$('btn').className='primary';$('msg').textContent='Stopped.';api('POST','/api/mic/disable');}"
    "var wkCode='class P extends AudioWorkletProcessor{constructor(){super();this.r=sampleRate/16000;this.p=0;this.b=new Int16Array(256);this.n=0;this.k=0;}"
    "process(ins){var c=ins[0]&&ins[0][0];if(!c)return true;var l=c.length;"
    "while(this.p<l){var i=this.p|0,f=this.p-i,s0=c[i]||0,s1=c[i+1<l?i+1:l-1]||0;"
    "var v=s0+(s1-s0)*f;if(v>1)v=1;else if(v<-1)v=-1;var a=v<0?-v:v;if(a>this.k)this.k=a;"
    "this.b[this.n++]=v<0?v*32768:v*32767;"
    "if(this.n===256){var o=this.b;this.port.postMessage({pcm:o,pk:this.k},[o.buffer]);this.b=new Int16Array(256);this.n=0;this.k=0;}"
    "this.p+=this.r;}this.p-=l;return true;}}registerProcessor(\"bta-mic\",P);';"
    "function toggle(){if(active){stop();return;}"
    "if(!navigator.mediaDevices||!navigator.mediaDevices.getUserMedia){$('msg').textContent='Mic API unavailable in this browser.';return;}"
    "var AC=window.AudioContext||window.webkitAudioContext;"
    "try{ctx=new AC({sampleRate:16000});}catch(e){ctx=new AC();}"
    "if(ctx.resume)ctx.resume();tx=0;ur=0;lastBar=0;"
    "var raw=!!$('raw').checked;"
    "$('msg').textContent='Requesting microphone…';"
    "navigator.mediaDevices.getUserMedia({audio:{echoCancellation:!raw,noiseSuppression:!raw,autoGainControl:!raw}}).then(function(st){"
    "stream=st;var url='wss://'+location.host+'/ws'+(pin?'?pin='+encodeURIComponent(pin):'');"
    "ws=new WebSocket(url);ws.binaryType='arraybuffer';"
    "src=ctx.createMediaStreamSource(st);"
    "var mg=ctx.createGain();mg.gain.value=0;mg.connect(ctx.destination);"
    "function sendBuf(buf,pk){if(ws&&ws.readyState===1){ws.send(buf.buffer);tx++;}showBar(pk);}"
    "function attachFallback(){var ratio=ctx.sampleRate/16000,pos=0,fb=new Int16Array(256),fn=0,fk=0;"
    "proc=ctx.createScriptProcessor(2048,1,1);"
    "proc.onaudioprocess=function(ev){var inp=ev.inputBuffer.getChannelData(0),len=inp.length;"
    "while(pos<len){var i0=pos|0,f=pos-i0,s0=inp[i0]||0,s1=inp[i0+1<len?i0+1:len-1]||0;"
    "var v=s0+(s1-s0)*f;if(v>1)v=1;else if(v<-1)v=-1;var a=v<0?-v:v;if(a>fk)fk=a;"
    "fb[fn++]=v<0?v*32768:v*32767;"
    "if(fn===256){sendBuf(fb,fk);fb=new Int16Array(256);fn=0;fk=0;}pos+=ratio;}pos-=len;};"
    "src.connect(proc);proc.connect(mg);}"
    "ws.onopen=function(){updMsg();};"
    "ws.onmessage=function(ev){if(typeof ev.data==='string'){try{render(JSON.parse(ev.data));}catch(e){}}};"
    "ws.onerror=function(){$('msg').textContent='Connection error (check PIN).';stop();};"
    "ws.onclose=function(){if(active)stop();};"
    "active=true;$('btn').textContent='Stop Mic';$('btn').className='danger';"
    "if(ctx.audioWorklet&&window.AudioWorkletNode){"
    "wurl=URL.createObjectURL(new Blob([wkCode],{type:'application/javascript'}));"
    "ctx.audioWorklet.addModule(wurl).then(function(){if(!active)return;"
    "proc=new AudioWorkletNode(ctx,'bta-mic');"
    "proc.port.onmessage=function(e){sendBuf(e.data.pcm,e.data.pk);};"
    "src.connect(proc);proc.connect(mg);updMsg();"
    "}).catch(function(){if(active)attachFallback();});"
    "}else{attachFallback();}"
    "}).catch(function(e){try{if(ctx)ctx.close();}catch(x){}ctx=null;$('msg').textContent='Mic denied: '+(e&&e.message?e.message:e);});}"
    "poll();setInterval(poll,1000);</script></body></html>";

static long tls_io_read(long fd, void *buf, unsigned long len) {
    return sc3(3, fd, (long)buf, (long)len);
}

static long tls_io_write(long fd, const void *buf, unsigned long len) {
    return sc3(4, fd, (long)buf, (long)len);
}

static u64 g_rng_state = 0x9e3779b97f4a7c15ULL;
static void tls_ps4_rng(u8 *out, unsigned len) {
    u32 (*arc4)(void) = 0;
    int has_arc4 = (!resolve("arc4random", &arc4) && arc4);
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    u64 s = __atomic_load_n(&g_rng_state, __ATOMIC_RELAXED) ^ (((u64)hi << 32) | lo);
    for (unsigned i = 0; i < len; i++) {
        if ((i & 3U) == 0 && has_arc4) s ^= ((u64)arc4() << 16) ^ (u64)arc4();
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        out[i] = (u8)(s & 0xffU);
    }
    __atomic_store_n(&g_rng_state, s, __ATOMIC_RELAXED);
}

static void set_sock_timeout(long fd, long sec) {
    struct { long tv_sec, tv_usec; } tv = { sec, 0 };
    sc5(105, fd, 0xffff, 0x1006, (long)&tv, sizeof(tv)); /* SO_RCVTIMEO */
    sc5(105, fd, 0xffff, 0x1005, (long)&tv, sizeof(tv)); /* SO_SNDTIMEO */
}

static void wss_pcm_push(struct bta_mic_buf *b, const u8 *le_bytes, u32 nsamples, u64 now) {
    u32 h = __atomic_load_n(&b->wss_head, __ATOMIC_RELAXED);
    u32 t = __atomic_load_n(&b->wss_tail, __ATOMIC_ACQUIRE);
    for (u32 i = 0; i < nsamples; i++) {
        if ((h - t) >= PCM_RING_CAP) break;
        short s = (short)((u16)le_bytes[i * 2] | ((u16)le_bytes[i * 2 + 1] << 8));
        b->wss_ring[h & PCM_RING_MASK] = s;
        h++;
    }
    __atomic_store_n(&b->wss_head, h, __ATOMIC_RELEASE);
    __atomic_store_n(&b->wss_last_at, now, __ATOMIC_RELAXED);
    __atomic_fetch_add(&b->wss_rx_pkts, 1ULL, __ATOMIC_RELAXED);
}

static u32 fmt_u64(char *dst, u64 v) {
    char tmp[24];
    u32 i = 0;
    do { tmp[i++] = (char)('0' + (v % 10ULL)); v /= 10ULL; } while (v);
    for (u32 k = 0; k < i; k++) dst[k] = tmp[i - 1 - k];
    return i;
}

static u32 fmt_mic_status_json(struct bta_mic *m, char *out) {
    struct bta_mic_status ms;
    bta_mic_get_status(m, &ms);
    u32 p = 0;
    static const char k1[] = "{\"mic_supported\":";
    memcpy(out + p, k1, sizeof(k1) - 1); p += sizeof(k1) - 1;
    p += fmt_u64(out + p, (u64)(ms.supported ? 1 : 0));
    static const char k2[] = ",\"mic_enabled\":";
    memcpy(out + p, k2, sizeof(k2) - 1); p += sizeof(k2) - 1;
    p += fmt_u64(out + p, (u64)(ms.enabled ? 1 : 0));
    static const char k3[] = ",\"mic_active\":";
    memcpy(out + p, k3, sizeof(k3) - 1); p += sizeof(k3) - 1;
    p += fmt_u64(out + p, (u64)(ms.active ? 1 : 0));
    static const char k4[] = ",\"mic_capturing\":";
    memcpy(out + p, k4, sizeof(k4) - 1); p += sizeof(k4) - 1;
    p += fmt_u64(out + p, (u64)(ms.capturing ? 1 : 0));
    static const char k5[] = ",\"mic_muted\":";
    memcpy(out + p, k5, sizeof(k5) - 1); p += sizeof(k5) - 1;
    p += fmt_u64(out + p, (u64)(ms.muted ? 1 : 0));
    static const char k6[] = ",\"mic_gain\":";
    memcpy(out + p, k6, sizeof(k6) - 1); p += sizeof(k6) - 1;
    p += fmt_u64(out + p, (u64)(ms.gain < 0 ? 0 : ms.gain));
    static const char k7[] = ",\"mic_meter\":";
    memcpy(out + p, k7, sizeof(k7) - 1); p += sizeof(k7) - 1;
    p += fmt_u64(out + p, (u64)(ms.meter < 0 ? 0 : ms.meter));
    static const char k8[] = ",\"mic_source\":";
    memcpy(out + p, k8, sizeof(k8) - 1); p += sizeof(k8) - 1;
    p += fmt_u64(out + p, (u64)(ms.source < 0 ? 0 : ms.source));
    static const char k9[] = ",\"mic_packets\":";
    memcpy(out + p, k9, sizeof(k9) - 1); p += sizeof(k9) - 1;
    p += fmt_u64(out + p, ms.packets);
    static const char k10[] = ",\"mic_rx_packets\":";
    memcpy(out + p, k10, sizeof(k10) - 1); p += sizeof(k10) - 1;
    p += fmt_u64(out + p, ms.rx_packets);
    static const char k11[] = ",\"mic_underruns\":";
    memcpy(out + p, k11, sizeof(k11) - 1); p += sizeof(k11) - 1;
    p += fmt_u64(out + p, ms.underruns);
    static const char k12[] = ",\"mic_https_port\":8443}";
    memcpy(out + p, k12, sizeof(k12) - 1); p += sizeof(k12) - 1;
    out[p] = 0;
    return p;
}

static void https_send_resp(struct bta_tls *t, char *out, const char *status_line,
                            const char *ctype, const char *body, u32 blen) {
    u32 p = 0;
    static const char p0[] = "HTTP/1.1 ";
    memcpy(out + p, p0, sizeof(p0) - 1); p += sizeof(p0) - 1;
    u32 sl = (u32)length(status_line);
    memcpy(out + p, status_line, sl); p += sl;
    static const char p1[] = "\r\nContent-Type: ";
    memcpy(out + p, p1, sizeof(p1) - 1); p += sizeof(p1) - 1;
    u32 cl = (u32)length(ctype);
    memcpy(out + p, ctype, cl); p += cl;
    static const char p2[] = "\r\nContent-Length: ";
    memcpy(out + p, p2, sizeof(p2) - 1); p += sizeof(p2) - 1;
    p += fmt_u64(out + p, (u64)blen);
    static const char p3[] = "\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n";
    memcpy(out + p, p3, sizeof(p3) - 1); p += sizeof(p3) - 1;
    (void)bta_tls_write(t, (const u8 *)out, p);
    if (blen) (void)bta_tls_write(t, (const u8 *)body, blen);
}

static int https_check_pin_hdr(char *req, const char *expected) {
    if (!expected[0]) return 1;
    char *v = ws_find_header(req, "x-bta-pin");
    if (!v) return 0;
    u32 i = 0;
    while (expected[i]) {
        if (v[i] != expected[i]) return 0;
        i++;
    }
    return v[i] == '\r' || v[i] == '\n' || v[i] == 0;
}

static void *https_thread(void *arg) {
    struct bta_mic *m = (struct bta_mic *)arg;
    struct bta_https_buf *hb = m->hbuf;
    struct bta_mic_buf *mb = m->buf;
    long srv = open_tcp_listener(BTA_MIC_HTTPS_PORT);
    long wss_fd = -1;
    u32 ws_used = 0;
    u64 next_wss_stat = 0;

    while (__atomic_load_n(&m->run, __ATOMIC_ACQUIRE) && srv >= 0) {
        struct { int fd; short events, revents; } fds[2];
        fds[0].fd = (int)srv;    fds[0].events = 1; fds[0].revents = 0;
        fds[1].fd = (int)wss_fd; fds[1].events = 1; fds[1].revents = 0;
        (void)sc3(209, (long)fds, 2, 50);

        u64 now = m->clock();

        /* Service active non-blocking WSS stream. */
        if (wss_fd >= 0) {
            for (int iter = 0; iter < 6; iter++) {
                if (ws_used >= WS_RX_CAP) {
                    bta_tls_close(&hb->wss_tls);
                    closefd(wss_fd); wss_fd = -1; ws_used = 0;
                    break;
                }
                long r = bta_tls_read(&hb->wss_tls, hb->ws_buf + ws_used, WS_RX_CAP - ws_used);
                if (r == 0 || (r < 0 && r != BTA_TLS_ERR_AGAIN)) {
                    bta_tls_close(&hb->wss_tls);
                    closefd(wss_fd); wss_fd = -1; ws_used = 0;
                    break;
                }
                if (r < 0) break;
                ws_used += (u32)r;

                u32 off = 0;
                int closed = 0;
                while (off + 2 <= ws_used) {
                    u8 op = hb->ws_buf[off] & 0x0f;
                    u8 masked = (hb->ws_buf[off + 1] >> 7) & 1;
                    u64 plen = (u64)(hb->ws_buf[off + 1] & 0x7f);
                    u32 hlen = 2;
                    if (plen == 126) {
                        if (off + 4 > ws_used) break;
                        plen = ((u64)hb->ws_buf[off + 2] << 8) | (u64)hb->ws_buf[off + 3];
                        hlen = 4;
                    } else if (plen == 127) {
                        if (off + 10 > ws_used) break;
                        plen = 0;
                        for (int k = 0; k < 8; k++) plen = (plen << 8) | (u64)hb->ws_buf[off + 2 + k];
                        hlen = 10;
                    }
                    if (plen > 2048U) { closed = 1; break; }
                    u32 moff = hlen;
                    if (masked) hlen += 4;
                    if (off + hlen + plen > ws_used) break;

                    u8 *payload = hb->ws_buf + off + hlen;
                    if (masked) {
                        const u8 *mask = hb->ws_buf + off + moff;
                        for (u32 i = 0; i < (u32)plen; i++) payload[i] ^= mask[i & 3];
                    }
                    if (op == 0x2 && plen >= 2 && (plen & 1U) == 0) {
                        wss_pcm_push(mb, payload, (u32)plen / 2U, now);
                    } else if (op == 0x9 && plen <= 125) {
                        hb->ws_tx[0] = 0x8a;
                        hb->ws_tx[1] = (u8)plen;
                        if (plen) memcpy(hb->ws_tx + 2, payload, (u32)plen);
                        (void)bta_tls_write(&hb->wss_tls, hb->ws_tx, 2U + (u32)plen);
                    } else if (op == 0x8) {
                        hb->ws_tx[0] = 0x88; hb->ws_tx[1] = 0x00;
                        (void)bta_tls_write(&hb->wss_tls, hb->ws_tx, 2);
                        closed = 1;
                        break;
                    }
                    off += hlen + (u32)plen;
                }
                if (closed) {
                    bta_tls_close(&hb->wss_tls);
                    closefd(wss_fd); wss_fd = -1; ws_used = 0;
                    break;
                }
                if (off > 0) {
                    u32 rem = ws_used - off;
                    for (u32 i = 0; i < rem; i++) hb->ws_buf[i] = hb->ws_buf[off + i];
                    ws_used = rem;
                }
            }
            if (wss_fd >= 0 && now >= next_wss_stat) {
                next_wss_stat = now + 1000000ULL;
                char j[384];
                u32 jlen = fmt_mic_status_json(m, j);
                u32 hlen = 0;
                hb->ws_tx[0] = 0x81; /* FIN + text */
                if (jlen < 126) {
                    hb->ws_tx[1] = (u8)jlen;
                    hlen = 2;
                } else {
                    hb->ws_tx[1] = 126;
                    hb->ws_tx[2] = (u8)(jlen >> 8);
                    hb->ws_tx[3] = (u8)(jlen & 0xffU);
                    hlen = 4;
                }
                if (hlen + jlen <= sizeof(hb->ws_tx)) {
                    memcpy(hb->ws_tx + hlen, j, jlen);
                    (void)bta_tls_write(&hb->wss_tls, hb->ws_tx, hlen + jlen);
                }
            }
        }

        /* Accept new HTTPS or WSS client. */
        struct sockaddr4 peer;
        u32 plen = sizeof(peer);
        long cfd = sc3(30, srv, (long)&peer, (long)&plen);
        if (cfd < 0) continue;
        int is_lb = (((const u8 *)&peer.addr)[0] == 127);
        int sm = __atomic_load_n(&m->sec_mode, __ATOMIC_RELAXED);
        if (plen != 16 || !local_ip((const u8 *)&peer.addr) ||
            (sm == BTA_SEC_LOCAL_ONLY && !is_lb)) {
            closefd(cfd);
            continue;
        }
        int one = 1;
        int zero = 0;
        sc5(105, cfd, 0xffff, 0x800, (long)&one, 4); /* SO_NOSIGPIPE */
        sc3(54, cfd, 0x8004667e, (long)&zero);        /* FIONBIO=0 (FreeBSD inherits O_NONBLOCK) */
        set_sock_timeout(cfd, 3);

        if (bta_tls_accept(&hb->req_tls, cfd, tls_io_read, tls_io_write, tls_ps4_rng,
                           hb->req_rx, hb->req_tx, hb->req_pt) != 0) {
            closefd(cfd);
            continue;
        }

        u32 used = 0;
        u32 hdr_end = 0;
        while (used + 1 < sizeof(hb->http_in)) {
            long r = bta_tls_read(&hb->req_tls, (u8 *)hb->http_in + used, (u32)sizeof(hb->http_in) - 1U - used);
            if (r <= 0) break;
            used += (u32)r;
            hb->http_in[used] = 0;
            char *e = find(hb->http_in, "\r\n\r\n");
            if (e) { hdr_end = (u32)(e + 4 - hb->http_in); break; }
        }
        if (!hdr_end) { bta_tls_close(&hb->req_tls); closefd(cfd); continue; }

        char *req = hb->http_in;
        char pin[12];
        for (int i = 0; i < 12; i++) pin[i] = m->sec_pin[i];
        pin[11] = 0;
        int pin_req = (!is_lb && sm == BTA_SEC_PIN && pin[0]);

        if (starts(req, "GET /ws") && ws_find_header(req, "sec-websocket-key")) {
            if (pin_req && !ws_check_pin(req, pin)) {
                https_send_resp(&hb->req_tls, hb->http_out, "401 Unauthorized", "text/plain", "PIN required", 12);
                bta_tls_close(&hb->req_tls); closefd(cfd);
                continue;
            }
            char *key = ws_find_header(req, "sec-websocket-key");
            char *kend = key ? find(key, "\r\n") : 0;
            u32 klen = kend ? (u32)(kend - key) : 0;
            while (klen > 0 && (key[klen - 1] == ' ' || key[klen - 1] == '\t')) klen--;
            if (!klen || klen > 64) { bta_tls_close(&hb->req_tls); closefd(cfd); continue; }

            static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
            u8 cat[128], digest[20];
            memcpy(cat, key, klen);
            memcpy(cat + klen, guid, 36);
            sha1_digest(cat, klen + 36, digest);
            char accept[32];
            b64_encode(digest, 20, accept);

            u32 p = 0;
            static const char p1[] =
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                "Sec-WebSocket-Accept: ";
            memcpy(hb->http_out + p, p1, sizeof(p1) - 1); p += sizeof(p1) - 1;
            u32 alen = (u32)length(accept);
            memcpy(hb->http_out + p, accept, alen); p += alen;
            memcpy(hb->http_out + p, "\r\n\r\n", 4); p += 4;
            if (bta_tls_write(&hb->req_tls, (const u8 *)hb->http_out, p) <= 0) {
                bta_tls_close(&hb->req_tls); closefd(cfd);
                continue;
            }

            /* Promote req_tls -> wss_tls and switch socket to non-blocking. */
            if (wss_fd >= 0) { bta_tls_close(&hb->wss_tls); closefd(wss_fd); }
            hb->wss_tls = hb->req_tls;
            memcpy(hb->wss_rx, hb->req_rx, BTA_TLS_MAX_REC);
            memcpy(hb->wss_tx, hb->req_tx, BTA_TLS_MAX_REC);
            memcpy(hb->wss_pt, hb->req_pt, 16384);
            hb->wss_tls.rx_buf = hb->wss_rx;
            hb->wss_tls.tx_buf = hb->wss_tx;
            hb->wss_tls.pt_buf = hb->wss_pt;
            ws_used = 0;
            if (used > hdr_end) {
                u32 rem = used - hdr_end;
                if (rem <= WS_RX_CAP) {
                    memcpy(hb->ws_buf, req + hdr_end, rem);
                    ws_used = rem;
                }
            }
            (void)nonblock(cfd);
            wss_fd = cfd;
            next_wss_stat = now + 500000ULL;
            bta_mic_set_enabled(m, 1);
            continue;
        }

        if (starts(req, "GET /favicon.ico")) {
            https_send_resp(&hb->req_tls, hb->http_out, "204 No Content", "text/plain", "", 0);
        } else if (starts(req, "GET / HTTP/1.") || starts(req, "GET /?")) {
            https_send_resp(&hb->req_tls, hb->http_out, "200 OK", "text/html; charset=utf-8",
                            https_mic_page, (u32)(sizeof(https_mic_page) - 1));
        } else if (starts(req, "GET /api/mic/status HTTP/1.")) {
            if (pin_req && !https_check_pin_hdr(req, pin)) {
                https_send_resp(&hb->req_tls, hb->http_out, "401 Unauthorized", "text/plain", "PIN required", 12);
            } else {
                char j[384];
                u32 jlen = fmt_mic_status_json(m, j);
                https_send_resp(&hb->req_tls, hb->http_out, "200 OK", "application/json", j, jlen);
            }
        } else if (starts(req, "POST /api/mic/")) {
            char *ctrl = ws_find_header(req, "x-bta-control");
            if (!ctrl || !starts(ctrl, "1\r\n")) {
                https_send_resp(&hb->req_tls, hb->http_out, "403 Forbidden", "text/plain", "Control header required", 23);
            } else if (pin_req && !https_check_pin_hdr(req, pin)) {
                https_send_resp(&hb->req_tls, hb->http_out, "401 Unauthorized", "text/plain", "PIN required", 12);
            } else {
                int ok = 1;
                if (starts(req, "POST /api/mic/enable HTTP/1.")) bta_mic_set_enabled(m, 1);
                else if (starts(req, "POST /api/mic/disable HTTP/1.")) bta_mic_set_enabled(m, 0);
                else if (starts(req, "POST /api/mic/mute/0 HTTP/1.")) bta_mic_set_muted(m, 0);
                else if (starts(req, "POST /api/mic/mute/1 HTTP/1.")) bta_mic_set_muted(m, 1);
                else if (starts(req, "POST /api/mic/test HTTP/1.")) bta_mic_trigger_test(m, 5000000ULL);
                else if (starts(req, "POST /api/mic/gain/")) {
                    const char *gp = req + 19;
                    unsigned val = 0, n = 0;
                    while (gp[n] >= '0' && gp[n] <= '9' && n < 3) { val = val * 10 + (unsigned)(gp[n] - '0'); n++; }
                    if (n && val <= 200 && starts(gp + n, " HTTP/1.")) bta_mic_set_gain(m, (int)val);
                    else ok = 0;
                } else ok = 0;
                if (ok) {
                    char j[384];
                    u32 jlen = fmt_mic_status_json(m, j);
                    https_send_resp(&hb->req_tls, hb->http_out, "200 OK", "application/json", j, jlen);
                } else {
                    https_send_resp(&hb->req_tls, hb->http_out, "400 Bad Request", "text/plain", "Bad request", 11);
                }
            }
        } else {
            https_send_resp(&hb->req_tls, hb->http_out, "404 Not Found", "text/plain", "Not found", 9);
        }

        bta_tls_close(&hb->req_tls);
        closefd(cfd);
    }

    if (wss_fd >= 0) { bta_tls_close(&hb->wss_tls); closefd(wss_fd); }
    if (srv >= 0) closefd(srv);
    __atomic_store_n(&m->https_exited, 1, __ATOMIC_RELEASE);
    return 0;
}

void bta_mic_init(struct bta_mic *m,
                  int (*sleep_fn)(unsigned),
                  u64 (*clock_fn)(void),
                  void *(*map_fn)(void *, u64, int, int, int, u64),
                  int (*unmap_fn)(void *, u64)) {
    memset(m, 0, sizeof(*m));
    m->sleep = sleep_fn;
    m->clock = clock_fn;
    m->map = map_fn;
    m->unmap = unmap_fn;
    m->gain = 100;
    m->supported = bt_mic_supported();
    if (!m->supported || !map_fn || !unmap_fn) return;

    u64 alloc = (sizeof(struct bta_mic_buf) + 0x3fffULL) & ~0x3fffULL;
    struct bta_mic_buf *buf = map_fn(0, alloc, 3, 0x1002, -1, 0);
    if (!buf || buf == (void *)-1) return;
    memset(buf, 0, sizeof(*buf));
    sbc_mic_init(&buf->enc);
    short z[128];
    memset(z, 0, sizeof(z));
    sbc_mic_encode_frame(&buf->enc, z, buf->silence_sbc);
    sbc_mic_init(&buf->enc);

    m->buf = buf;
    m->buf_alloc = alloc;

    int (*create)(void **, void *, void *(*)(void *), void *, const char *) = 0;
    if (resolve("scePthreadCreate", &create) || resolve("scePthreadJoin", &m->join) || !create || !m->join) {
        unmap_fn(buf, alloc);
        m->buf = 0;
        m->buf_alloc = 0;
        return;
    }

    m->run = 1;
    if (create(&m->thread, 0, mic_thread, m, "BTAudio4 Mic") == 0) {
        m->alive = 1;
    } else {
        m->run = 0;
        unmap_fn(buf, alloc);
        m->buf = 0;
        m->buf_alloc = 0;
        return;
    }

    u64 halloc = (sizeof(struct bta_https_buf) + 0x3fffULL) & ~0x3fffULL;
    struct bta_https_buf *hbuf = map_fn(0, halloc, 3, 0x1002, -1, 0);
    if (hbuf && hbuf != (void *)-1) {
        memset(hbuf, 0, sizeof(*hbuf));
        m->hbuf = hbuf;
        m->hbuf_alloc = halloc;
        if (create(&m->https_thread, 0, https_thread, m, "BTAudio4 HTTPS") == 0) {
            m->https_alive = 1;
        } else {
            unmap_fn(hbuf, halloc);
            m->hbuf = 0;
            m->hbuf_alloc = 0;
        }
    }
}

void bta_mic_stop(struct bta_mic *m) {
    if (!m) return;
    if (m->alive || m->https_alive) {
        __atomic_store_n(&m->enabled, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&m->run, 0, __ATOMIC_RELEASE);
        if (m->https_alive) {
            for (int i = 0; i < 100 && !__atomic_load_n(&m->https_exited, __ATOMIC_ACQUIRE); i++) {
                m->sleep(10000U);
            }
            if (m->join) m->join(m->https_thread, 0);
            m->https_alive = 0;
        }
        if (m->alive) {
            for (int i = 0; i < 100 && !__atomic_load_n(&m->exited, __ATOMIC_ACQUIRE); i++) {
                m->sleep(10000U);
            }
            if (m->join) m->join(m->thread, 0);
            m->alive = 0;
        }
    }
    if (m->hbuf && m->unmap) {
        m->unmap(m->hbuf, m->hbuf_alloc);
        m->hbuf = 0;
        m->hbuf_alloc = 0;
    }
    if (m->buf && m->unmap) {
        m->unmap(m->buf, m->buf_alloc);
        m->buf = 0;
        m->buf_alloc = 0;
    }
}

void bta_mic_set_enabled(struct bta_mic *m, int enabled) {
    if (!m) return;
    if (enabled && (!m->supported || !m->alive)) return;
    __atomic_store_n(&m->enabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

void bta_mic_set_muted(struct bta_mic *m, int muted) {
    if (!m) return;
    __atomic_store_n(&m->muted, muted ? 1 : 0, __ATOMIC_RELEASE);
}

void bta_mic_set_gain(struct bta_mic *m, int gain) {
    if (!m) return;
    if (gain < 0) gain = 0;
    if (gain > 200) gain = 200;
    __atomic_store_n(&m->gain, gain, __ATOMIC_RELEASE);
}

void bta_mic_set_security(struct bta_mic *m, int sec_mode, const char *pin) {
    if (!m) return;
    for (int i = 0; i < 11; i++) {
        char c = (pin && pin[i]) ? pin[i] : 0;
        m->sec_pin[i] = c;
        if (!c) {
            for (int j = i + 1; j < 12; j++) m->sec_pin[j] = 0;
            break;
        }
    }
    m->sec_pin[11] = 0;
    __atomic_store_n(&m->sec_mode, sec_mode, __ATOMIC_RELEASE);
}

void bta_mic_trigger_test(struct bta_mic *m, u64 duration_us) {
    if (!m || !m->supported || !m->alive || !m->clock) return;
    __atomic_store_n(&m->enabled, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&m->test_until, m->clock() + duration_us, __ATOMIC_RELEASE);
}

void bta_mic_get_status(struct bta_mic *m, struct bta_mic_status *out) {
    memset(out, 0, sizeof(*out));
    if (!m) return;
    out->supported = m->supported;
    out->enabled = __atomic_load_n(&m->enabled, __ATOMIC_RELAXED);
    out->active = __atomic_load_n(&m->active, __ATOMIC_RELAXED);
    out->capturing = __atomic_load_n(&m->capturing, __ATOMIC_RELAXED);
    out->muted = __atomic_load_n(&m->muted, __ATOMIC_RELAXED);
    out->gain = __atomic_load_n(&m->gain, __ATOMIC_RELAXED);
    out->meter = __atomic_load_n(&m->meter, __ATOMIC_RELAXED);
    out->source = __atomic_load_n(&m->source, __ATOMIC_RELAXED);
    out->packets = __atomic_load_n(&m->packets, __ATOMIC_RELAXED);
    out->rx_packets = __atomic_load_n(&m->rx_packets, __ATOMIC_RELAXED);
    out->underruns = __atomic_load_n(&m->underruns, __ATOMIC_RELAXED);
    out->rc = __atomic_load_n(&m->last_rc, __ATOMIC_RELAXED);
}
