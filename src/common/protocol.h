#ifndef BT_AUDIO_PROTOCOL_H
#define BT_AUDIO_PROTOCOL_H
#define BT_DEVICE_LIMIT 32
#define BT_NATIVE_MAGIC 0x32415442u
struct bt_device { unsigned long address; unsigned cod,services,flags,reserved; char name[96]; };
struct bt_devices { unsigned count,reserved; struct bt_device items[BT_DEVICE_LIMIT]; };
/* What the Bluetooth audio link is really doing. A UI must show this, not guess it
 * from "selected" or "wanted": a selected device may be offline or retrying. */
#define BT_LINK_IDLE 0       /* nothing requested */
#define BT_LINK_CONNECTING 1 /* attempt in progress */
#define BT_LINK_STREAMING 2  /* audio is flowing to the device */
#define BT_LINK_LOST 3       /* was streaming, link dropped, reconnecting */
#define BT_LINK_FAILED 4     /* last attempt failed, waiting to retry */
#define BT_LINK_SEARCHING 5  /* scanning for the selected device */
#define BTA_PRESET_LOW_LATENCY 0
#define BTA_PRESET_BALANCED    1
#define BTA_PRESET_STABILITY   2
#define BTA_PRESET_COUNT       3
#define BTA_SEC_OFF            0
#define BTA_SEC_PIN            1
#define BTA_SEC_LOCAL_ONLY     2
#define BTA_SEC_COUNT          3
#define BTA_EQ_MIN_DB          (-12)
#define BTA_EQ_MAX_DB          12
#define BTA_BAL_MIN            (-100)
#define BTA_BAL_MAX            100
#define BTA_PROFILE_LIMIT      16
#define BTA_ST_IDLE            0
#define BTA_ST_RUNNING         1
#define BTA_ST_DONE            2
#define BTA_ST_CANCELLED       3
#define BTA_ST_ERROR           4
#define BTA_ST_STEP_VOLUME     0
#define BTA_ST_STEP_EQ_DSP     1
#define BTA_ST_STEP_AUDIO      2
#define BTA_ST_STEP_COUNT      3
#define BTA_STRES_PENDING      0
#define BTA_STRES_PASS         1
#define BTA_STRES_FAIL         2
struct bta_eq_cfg {
 int bass_db;
 int mid_db;
 int treble_db;
 int balance;
 unsigned char bass_boost;
 unsigned char night_mode;
 unsigned char mono;
 unsigned char pad;
};
struct bt_native { unsigned magic,version; int streaming,wanted,tv,muted,scanning,count,pin_pending,volume; unsigned long selected; char message[128]; struct bt_device devices[BT_DEVICE_LIMIT];
 /* Appended fields (service 2.5+). Apps built before them read only the prefix
  * and ignore the rest; apps built with them must tolerate a shorter reply. */
 int link;          /* BT_LINK_* */
 int attempts;      /* connection attempts since the last successful stream */
 int retry_ms;      /* until the next automatic attempt; 0 = none pending */
 int meter;         /* recent output peak, 0..100 */
 int quiet_ms;      /* while streaming: ms since a packet was last sent */
 int test;          /* test tone playing */
 int connect_rc,audio_rc; /* last driver results; 0 = fine */
 int volume_synced;       /* 1 when synced with device AVRCP hardware volume */
 int preset;              /* BTA_PRESET_* */
 int bitpool;             /* active SBC bitpool */
 /* Appended DSP, privacy, security & power fields. */
 int eq_bass, eq_mid, eq_treble, balance;
 int bass_boost, night_mode, mono;
 int diag_opt_out;        /* 1 when diagnostic uploads are disabled */
 int sec_mode;            /* BTA_SEC_* */
 int sec_pin_set;         /* 1 when a LAN PIN is configured */
 int silence_min;         /* 0, 5, 15, 30, 60 */
 int silence_rem_s;       /* remaining seconds before silence auto-disconnect */
 /* Appended interactive self-test fields. */
 int st_state;            /* BTA_ST_* */
 int st_step;             /* BTA_ST_STEP_* */
 int st_sub;              /* active sub-stage index */
 int st_sub_count;        /* total sub-stages in active step */
 int st_res[BTA_ST_STEP_COUNT]; /* BTA_STRES_* */
 int meter_l, meter_r;    /* recent stereo peak, 0..100 */
 char st_label[48];       /* short text for active sub-stage */
};
static inline int bt_is_audio(const struct bt_device*d){return (d->services&8)||(((d->cod>>8)&31)==4&&!(d->services&0x40));}
#define BT_CONN_SNAP_LIMIT 8
struct bt_conn_slot {
 unsigned long bdaddr;
 unsigned state,policy,dev_services,dev_flags,dev_cod;
 unsigned short handle,stream_ok;
 int min_bp,max_bp;
 unsigned st_dropped;
 int st_inflight,st_queued,st_frames,st_bitpool,st_enc_bp;
};
struct bt_prep_diag {
 int rc,skipped;
 unsigned conn_state,conn_policy,dev_services;
 unsigned short handle,reserved;
 int lps_rc,role_rc;
 int slot_count,pad;
 struct bt_conn_slot slots[BT_CONN_SNAP_LIMIT];
};
struct bt_stream_diag {
 int rc;
 unsigned dropped;
 unsigned ring_drops;
 int inflight;
 int queued;
 unsigned ring_used;
 unsigned ring_cap;
 int frames;
 int rate_idx;
 int bitpool;
 int enc_bp;
 int min_bp;
 int max_bp;
 int neg_rate;
 int neg_ch;
 int slot_count;
 struct bt_conn_slot slots[BT_CONN_SNAP_LIMIT];
};
struct bt_full_diag {
 int rc;
 int slot_count;
 int target_found;
 int pad;
 unsigned long dev_ptr;
 unsigned long conn_ptr;
 unsigned long stream_ptr;
 struct bt_conn_slot slots[BT_CONN_SNAP_LIMIT];
 unsigned char dev_raw[160];
 unsigned char conn_hdr[64];
 unsigned char conn_tail[64];
 unsigned char stream_cfg[128];
};
#define BTA_LAUNCH_MAGIC 0x01434e4c41544255ULL
struct bta_launch_trace {
 unsigned long magic;
 int stage;
 int rc;
 unsigned long bytes;
};
struct bt_koff;
int bt_list(struct bt_devices*);
int bt_prepare(unsigned long address);
int bt_prepare_diag(unsigned long address, struct bt_prep_diag *diag);
int bt_stream_tune(unsigned long address, int target_bp, struct bt_stream_diag *diag);
int bt_stream_peek(unsigned long address, struct bt_stream_diag *diag);
int bt_full_diag(unsigned long address, struct bt_full_diag *diag);
const struct bt_koff *bt_koff_info(void);
const struct bt_koff *bt_koff_ensure(void);
struct bt_mic_kstate {
 unsigned long conn, bdaddr;
 unsigned short ds4_hdl;
 unsigned char orig_641, c_643, active, pad[3];
 int rx_1608, last_rc;
};
int bt_mic_supported(void);
int bt_mic_enable(struct bt_mic_kstate *st);
int bt_mic_feed(struct bt_mic_kstate *st, const unsigned char *pkt, unsigned len, int allow_exit_sniff);
int bt_mic_disable(struct bt_mic_kstate *st);
#endif
