/* DualShock 4 virtual microphone kernel bridge (compiled with -mgeneral-regs-only).
 * Dynamically resolved via kresolve.c (KR_RES_MIC_HOOK); cleanly exits Sniff Mode
 * on the DS4 ACL link so orbis_audiod decodes the SBC mic ring while A2DP stays 48 kHz. */
#include "../../common/protocol.h"
#include "kresolve.h"

__attribute__((noinline)) static long msc3(long n, long a, long b, long c) {
    long o;
    __asm__ volatile("syscall; jnc 1f; neg %%rax; 1:"
                     : "=a"(o), "+d"(c), "+D"(a), "+S"(b)
                     : "a"(n)
                     : "rcx", "r8", "r9", "r10", "r11", "cc", "memory");
    return o;
}

struct mic_kargs {
    void *fn;
    void *in;
};

struct mic_en_in {
    const struct bt_koff *k;
    struct bt_mic_kstate *out;
};

struct mic_feed_in {
    const struct bt_koff *k;
    struct bt_mic_kstate *st;
    u64 conn;
    u64 bdaddr;
    u16 ds4_hdl;
    u8 allow_exit_sniff;
    u8 orig_641;
    u32 len;
    u8 pkt[160];
};

struct mic_feed_out {
    u8 c_643;
    u8 active;
    u8 pad[2];
    int rx_1608;
};

struct mic_dis_in {
    const struct bt_koff *k;
    u64 conn;
    u64 bdaddr;
    u8 orig_641;
    u8 pad[7];
};

static int mic_k_ok(const struct bt_koff *k) {
    if (!k || !k->valid || !(k->resolved_mask & KR_RES_MIC_HOOK)) return 0;
    if (!k->base || !k->copyout_fn || !k->lock_fn || !k->unlock_fn || !k->ctx_ptr) return 0;
    if (!k->mic_writer_fn || !k->push_evt_fn || !k->jack_branch_site) return 0;
    if (*(const u32 *)k->copyout_fn != 0xe5894855U) return 0;
    if (*(const u32 *)k->mic_writer_fn != 0xe5894855U) return 0;
    if (*(const u32 *)k->push_evt_fn != 0xe5894855U) return 0;
    return 1;
}

static int apply_atomic_u64(volatile u64 *site, u64 original, u64 replacement) {
    u64 cur = *site;
    if (cur == replacement) return 0;
    if (cur != original) return 5;
    u64 flags, cr0, expected = original;
    __asm__ volatile("pushfq; popq %0; cli; mov %%cr0,%1" : "=r"(flags), "=r"(cr0) :: "memory");
    u64 writable = cr0 & ~0x10000UL;
    __asm__ volatile("mov %0,%%cr0" :: "r"(writable) : "memory");
    __asm__ volatile("lock cmpxchgq %2,(%1)" : "+a"(expected) : "r"(site), "r"(replacement) : "cc", "memory");
    __asm__ volatile("mov %0,%%cr0; pushq %1; popfq" :: "r"(cr0), "r"(flags) : "cc", "memory");
    if (expected != original || *site != replacement) return 6;
    return 0;
}

static unsigned char *find_ds4_conn(const struct bt_koff *k) {
    unsigned char *ctx = *(void **)k->ctx_ptr;
    if (!ctx || ((u64)ctx >> 48) != 0xffff) return 0;
    for (unsigned off = k->conn_off; off < k->conn_end; off += k->conn_stride) {
        unsigned char *c = ctx + off;
        u64 bd = *(const u64 *)(c + k->conn_bdaddr_off);
        if (!bd || (bd >> 48)) continue;
        unsigned char *rx = *(void **)(c + 0x10);
        if (!rx || ((u64)rx >> 48) != 0xffff) continue;
        unsigned char *d = *(void **)(c + k->conn_dev_off);
        if (!d || ((u64)d >> 48) != 0xffff) continue;
        if (*(const u8 *)(d + 0x2f) == 2 &&
            *(const u16 *)(d + 0x28) == 0x054c &&
            *(const u16 *)(d + 0x2a) == 0x05c4) {
            return c;
        }
    }
    return 0;
}

static void send_exit_sniff(const struct bt_koff *k, u16 hdl) {
    if (!k->cmd_fn || *(const u32 *)k->cmd_fn != 0xe5894855U) return;
    unsigned char *ctx = *(void **)k->ctx_ptr;
    if (!ctx || ((u64)ctx >> 48) != 0xffff) return;
    int (*command)(void *, unsigned, const char *, ...) = (void *)k->cmd_fn;
    u8 hp[2];
    hp[0] = (u8)(hdl & 0xff);
    hp[1] = (u8)((hdl >> 8) & 0xff);
    char fmt[2];
    fmt[0] = '#';
    fmt[1] = 0;
    (void)command(ctx, 0x0804U, fmt, hp, 2);
}

static int valid_ds4_conn(const struct bt_koff *k, unsigned char *conn, u64 bdaddr) {
    if (!conn || ((u64)conn >> 48) != 0xffff) return 0;
    unsigned char *ctx = *(void **)k->ctx_ptr;
    if (!ctx || ((u64)ctx >> 48) != 0xffff) return 0;
    u64 lo = (u64)ctx + k->conn_off;
    u64 hi = (u64)ctx + k->conn_end;
    if ((u64)conn < lo || (u64)conn >= hi) return 0;
    if (*(const u64 *)(conn + k->conn_bdaddr_off) != bdaddr) return 0;
    unsigned char *rx = *(void **)(conn + 0x10);
    if (!rx || ((u64)rx >> 48) != 0xffff) return 0;
    return 1;
}

static int mic_enable_cb(void *td, struct mic_kargs *a) {
    (void)td;
    struct mic_en_in *in = (struct mic_en_in *)a->in;
    const struct bt_koff *k = in->k;
    if (!mic_k_ok(k) || !in->out) return 22;

    int (*lock)(void) = (void *)k->lock_fn;
    void (*unlock)(int) = (void *)k->unlock_fn;
    void (*push_evt)(int, int, int, u64) = (void *)k->push_evt_fn;
    int (*copyout)(const void *, void *, u64) = (void *)k->copyout_fn;
    volatile u64 *jack_site = (volatile u64 *)k->jack_branch_site;

    struct bt_mic_kstate s;
    u8 *sp = (u8 *)&s;
    for (u64 i = 0; i < sizeof(s); i++) sp[i] = 0;

    int lrc = lock();
    if (lrc) return lrc;

    unsigned char *conn = find_ds4_conn(k);
    if (!conn) {
        unlock(0);
        s.last_rc = 2;
        copyout(&s, in->out, sizeof(s));
        return 2;
    }

    s.conn = (u64)conn;
    s.bdaddr = *(const u64 *)(conn + k->conn_bdaddr_off);
    s.ds4_hdl = *(const u16 *)(conn + k->conn_handle_off);
    s.orig_641 = *(const u8 *)(conn + k->conn_jack_off);

    if (*(const u32 *)(conn + k->conn_mode_off) == 2) {
        send_exit_sniff(k, s.ds4_hdl);
        *(u32 *)(conn + k->conn_mode_off) = 0;
    }

    int rc = apply_atomic_u64(jack_site, k->jack_branch_orig, k->jack_branch_hold);
    if (rc == 0) {
        *(u8 *)(conn + k->conn_jack_off) = 0x0b;
        push_evt(0x12, 0, 0x0b, s.bdaddr);
        s.active = 1;
        s.c_643 = *(const u8 *)(conn + 0x643);
        unsigned char *rx = *(void **)(conn + 0x10);
        if (rx && ((u64)rx >> 48) == 0xffff) s.rx_1608 = *(const int *)(rx + 0x1608);
    }
    s.last_rc = rc;

    unlock(0);
    int cprc = copyout(&s, in->out, sizeof(s));
    return cprc ? cprc : rc;
}

static int mic_feed_cb(void *td, struct mic_kargs *a) {
    (void)td;
    struct mic_feed_in *in = (struct mic_feed_in *)a->in;
    const struct bt_koff *k = in->k;
    if (!mic_k_ok(k) || !in->st || in->len == 0 || in->len > sizeof(in->pkt)) return 22;

    u8 kpkt[160];
    for (u32 i = 0; i < in->len; i++) kpkt[i] = in->pkt[i];

    int (*lock)(void) = (void *)k->lock_fn;
    void (*unlock)(int) = (void *)k->unlock_fn;
    void (*mic_writer)(void *, u32, const u8 *, u32) = (void *)k->mic_writer_fn;
    int (*copyout)(const void *, void *, u64) = (void *)k->copyout_fn;
    volatile u64 *jack_site = (volatile u64 *)k->jack_branch_site;

    int lrc = lock();
    if (lrc) return lrc;

    unsigned char *conn = (unsigned char *)in->conn;
    if (!valid_ds4_conn(k, conn, in->bdaddr)) {
        (void)apply_atomic_u64(jack_site, k->jack_branch_hold, k->jack_branch_orig);
        unlock(0);
        return 2;
    }

    if (*(const u32 *)(conn + k->conn_mode_off) == 2) {
        if (in->allow_exit_sniff) send_exit_sniff(k, in->ds4_hdl);
        *(u32 *)(conn + k->conn_mode_off) = 0;
    }
    if (*(const u8 *)(conn + k->conn_jack_off) != 0x0b) {
        *(u8 *)(conn + k->conn_jack_off) = 0x0b;
    }

    mic_writer(conn, 0x10000000U, kpkt, in->len);

    u8 c643 = *(const u8 *)(conn + 0x643);
    int r1608 = -1;
    unsigned char *rx = *(void **)(conn + 0x10);
    if (rx && ((u64)rx >> 48) == 0xffff) r1608 = *(const int *)(rx + 0x1608);

    unlock(0);

    (void)copyout(&c643, &in->st->c_643, sizeof(c643));
    (void)copyout(&r1608, &in->st->rx_1608, sizeof(r1608));
    return 0;
}

static int mic_disable_cb(void *td, struct mic_kargs *a) {
    (void)td;
    struct mic_dis_in *in = (struct mic_dis_in *)a->in;
    const struct bt_koff *k = in->k;
    if (!mic_k_ok(k)) return 22;

    int (*lock)(void) = (void *)k->lock_fn;
    void (*unlock)(int) = (void *)k->unlock_fn;
    void (*push_evt)(int, int, int, u64) = (void *)k->push_evt_fn;
    volatile u64 *jack_site = (volatile u64 *)k->jack_branch_site;

    int lrc = lock();
    if (lrc) return lrc;

    int rc = apply_atomic_u64(jack_site, k->jack_branch_hold, k->jack_branch_orig);
    unsigned char *conn = (unsigned char *)in->conn;
    if (in->bdaddr && valid_ds4_conn(k, conn, in->bdaddr)) {
        *(u8 *)(conn + k->conn_jack_off) = in->orig_641;
        push_evt(0x12, 0, (int)in->orig_641, in->bdaddr);
    }

    unlock(0);
    return rc;
}

int bt_mic_supported(void) {
    const struct bt_koff *k = bt_koff_ensure();
    return (k && (k->resolved_mask & KR_RES_MIC_HOOK)) ? 1 : 0;
}

int bt_mic_enable(struct bt_mic_kstate *st) {
    if (!st) return 22;
    const struct bt_koff *k = bt_koff_ensure();
    if (!k || !(k->resolved_mask & KR_RES_MIC_HOOK)) return 45;
    struct mic_en_in in = {.k = k, .out = st};
    int rc = (int)msc3(11, (long)mic_enable_cb, (long)&in, 0);
    st->last_rc = rc;
    return rc;
}

int bt_mic_feed(struct bt_mic_kstate *st, const unsigned char *pkt, unsigned len, int allow_exit_sniff) {
    if (!st || !st->active || !pkt || len == 0 || len > 160) return 22;
    const struct bt_koff *k = bt_koff_ensure();
    if (!k || !(k->resolved_mask & KR_RES_MIC_HOOK)) return 45;
    struct mic_feed_in in;
    in.k = k;
    in.st = st;
    in.conn = st->conn;
    in.bdaddr = st->bdaddr;
    in.ds4_hdl = st->ds4_hdl;
    in.allow_exit_sniff = allow_exit_sniff ? 1 : 0;
    in.orig_641 = st->orig_641;
    in.len = len;
    for (u32 i = 0; i < len; i++) in.pkt[i] = pkt[i];
    int rc = (int)msc3(11, (long)mic_feed_cb, (long)&in, 0);
    if (rc == 2 || rc == -2) st->active = 0;
    st->last_rc = rc;
    return rc;
}

int bt_mic_disable(struct bt_mic_kstate *st) {
    if (!st) return 22;
    const struct bt_koff *k = bt_koff_ensure();
    if (!k || !(k->resolved_mask & KR_RES_MIC_HOOK)) {
        st->active = 0;
        return 45;
    }
    struct mic_dis_in in;
    in.k = k;
    in.conn = st->conn;
    in.bdaddr = st->bdaddr;
    in.orig_641 = st->orig_641;
    for (int i = 0; i < 7; i++) in.pad[i] = 0;
    int rc = (int)msc3(11, (long)mic_disable_cb, (long)&in, 0);
    st->active = 0;
    st->c_643 = 0;
    st->last_rc = rc;
    return rc;
}
