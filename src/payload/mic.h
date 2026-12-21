#ifndef BTA_MIC_H
#define BTA_MIC_H

#include "runtime.h"
#include "../common/protocol.h"

#define BTA_MIC_SRC_NONE 0
#define BTA_MIC_SRC_UDP  1
#define BTA_MIC_SRC_WS   2
#define BTA_MIC_SRC_TEST 3

struct bta_mic_buf;
struct bta_https_buf;

struct bta_mic_status {
    int supported;
    int enabled;
    int active;
    int capturing;
    int muted;
    int gain;
    int meter;
    int source;
    u64 packets;
    u64 rx_packets;
    u64 underruns;
    int rc;
};

struct bta_mic {
    struct bta_mic_buf *buf;
    u64 buf_alloc;
    struct bta_https_buf *hbuf;
    u64 hbuf_alloc;
    void *thread;
    void *https_thread;
    int (*sleep)(unsigned);
    u64 (*clock)(void);
    void *(*map)(void *, u64, int, int, int, u64);
    int (*unmap)(void *, u64);
    int (*join)(void *, void **);
    int run;
    int alive;
    int exited;
    int https_alive;
    int https_exited;
    int supported;
    int enabled;
    int muted;
    int gain;
    int sec_mode;
    char sec_pin[12];
    int active;
    int capturing;
    int meter;
    int source;
    int last_rc;
    u64 test_until;
    u64 packets;
    u64 rx_packets;
    u64 underruns;
};

void bta_mic_init(struct bta_mic *m,
                  int (*sleep_fn)(unsigned),
                  u64 (*clock_fn)(void),
                  void *(*map_fn)(void *, u64, int, int, int, u64),
                  int (*unmap_fn)(void *, u64));
void bta_mic_stop(struct bta_mic *m);
void bta_mic_set_enabled(struct bta_mic *m, int enabled);
void bta_mic_set_muted(struct bta_mic *m, int muted);
void bta_mic_set_gain(struct bta_mic *m, int gain);
void bta_mic_set_security(struct bta_mic *m, int sec_mode, const char *pin);
void bta_mic_trigger_test(struct bta_mic *m, u64 duration_us);
void bta_mic_get_status(struct bta_mic *m, struct bta_mic_status *out);

#endif
