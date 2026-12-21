/* Freestanding 16 kHz Mono SBC encoder (A2DP v1.3, Table 12.15/12.19).
 * Profile: 16 kHz, 16 blocks, Mono, Loudness, 8 subbands, bitpool 28 -> 64 B/frame. */
#include "sbc_mic.h"

typedef unsigned char u8;
typedef unsigned int u32;

/* Standard Bluetooth A2DP v1.3 8-subband analysis prototype filter (80 taps),
 * symmetric and unclipped, with alternating block signs for Y[i] = sum Z[i+16j]. */
static const float SBC_PROTO8[80] = {
    -0.000000000f,  0.000159927f,  0.000343612f,  0.000556028f,
     0.000827312f,  0.001141923f,  0.001482745f,  0.001785472f,
     0.002012259f,  0.002105110f,  0.001995671f,  0.001616070f,
     0.000904083f, -0.000175872f, -0.001647075f, -0.003494607f,
     0.005659142f,  0.008031595f,  0.010458457f,  0.012749507f,
     0.014659405f,  0.015908374f,  0.016222186f,  0.015319673f,
     0.012942117f,  0.008858023f,  0.002926471f, -0.004912255f,
    -0.014636993f, -0.026109298f, -0.039077704f, -0.053187845f,
     0.068000063f,  0.082991793f,  0.097580326f,  0.111205179f,
     0.123271465f,  0.133275708f,  0.140762940f,  0.145402765f,
     0.146962352f,  0.145402765f,  0.140762940f,  0.133275708f,
     0.123271465f,  0.111205179f,  0.097580326f,  0.082991793f,
    -0.068000063f, -0.053187845f, -0.039077704f, -0.026109298f,
    -0.014636993f, -0.004912255f,  0.002926471f,  0.008858023f,
     0.012942117f,  0.015319673f,  0.016222186f,  0.015908374f,
     0.014659405f,  0.012749507f,  0.010458457f,  0.008031595f,
    -0.005659142f, -0.003494607f, -0.001647075f, -0.000175872f,
     0.000904083f,  0.001616070f,  0.001995671f,  0.002105110f,
     0.002012259f,  0.001785472f,  0.001482745f,  0.001141923f,
     0.000827312f,  0.000556028f,  0.000343612f,  0.000159927f
};

/* A2DP v1.3 §12.6.5 cos((k + 0.5) * (i - 4) * pi / 8) for k=0..7, i=0..15 */
static const float SBC_COS8[8][16] = {
    { 0.70710678f,  0.83146961f,  0.92387953f,  0.98078528f,
      1.00000000f,  0.98078528f,  0.92387953f,  0.83146961f,
      0.70710678f,  0.55557023f,  0.38268343f,  0.19509032f,
      0.00000000f, -0.19509032f, -0.38268343f, -0.55557023f },
    {-0.70710678f, -0.19509032f,  0.38268343f,  0.83146961f,
      1.00000000f,  0.83146961f,  0.38268343f, -0.19509032f,
     -0.70710678f, -0.98078528f, -0.92387953f, -0.55557023f,
      0.00000000f,  0.55557023f,  0.92387953f,  0.98078528f },
    {-0.70710678f, -0.98078528f, -0.38268343f,  0.55557023f,
      1.00000000f,  0.55557023f, -0.38268343f, -0.98078528f,
     -0.70710678f,  0.19509032f,  0.92387953f,  0.83146961f,
      0.00000000f, -0.83146961f, -0.92387953f, -0.19509032f },
    { 0.70710678f, -0.55557023f, -0.92387953f,  0.19509032f,
      1.00000000f,  0.19509032f, -0.92387953f, -0.55557023f,
      0.70710678f,  0.83146961f, -0.38268343f, -0.98078528f,
      0.00000000f,  0.98078528f,  0.38268343f, -0.83146961f },
    { 0.70710678f,  0.55557023f, -0.92387953f, -0.19509032f,
      1.00000000f, -0.19509032f, -0.92387953f,  0.55557023f,
      0.70710678f, -0.83146961f, -0.38268343f,  0.98078528f,
      0.00000000f, -0.98078528f,  0.38268343f,  0.83146961f },
    {-0.70710678f,  0.98078528f, -0.38268343f, -0.55557023f,
      1.00000000f, -0.55557023f, -0.38268343f,  0.98078528f,
     -0.70710678f, -0.19509032f,  0.92387953f, -0.83146961f,
      0.00000000f,  0.83146961f, -0.92387953f,  0.19509032f },
    {-0.70710678f,  0.19509032f,  0.38268343f, -0.83146961f,
      1.00000000f, -0.83146961f,  0.38268343f,  0.19509032f,
     -0.70710678f,  0.98078528f, -0.92387953f,  0.55557023f,
      0.00000000f, -0.55557023f,  0.92387953f, -0.98078528f },
    { 0.70710678f, -0.83146961f,  0.92387953f, -0.98078528f,
      1.00000000f, -0.98078528f,  0.92387953f, -0.83146961f,
      0.70710678f, -0.55557023f,  0.38268343f, -0.19509032f,
      0.00000000f,  0.19509032f, -0.38268343f,  0.55557023f }
};

/* A2DP Table 12.19: 16 kHz / 8 subbands loudness offsets */
static const int SBC_OFFSET8_16K[8] = { -2, 0, 0, 0, 0, 0, 0, 1 };

static u8 sbc_crc8(const u8 *data, u32 nbits) {
    u8 crc = 0x0f;
    u32 nbytes = nbits >> 3;
    for (u32 i = 0; i < nbytes; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80) ? (u8)((crc << 1) ^ 0x1d) : (u8)(crc << 1);
        }
    }
    return crc;
}

static inline void put_bits(u8 *out, u32 *bitpos, u32 val, u32 nbits) {
    for (int i = (int)nbits - 1; i >= 0; i--) {
        u32 bp = (*bitpos)++;
        if ((val >> i) & 1U) out[bp >> 3] |= (u8)(1U << (7U - (bp & 7U)));
    }
}

void sbc_mic_init(struct sbc_mic_enc *e) {
    for (int i = 0; i < 80; i++) e->x[i] = 0.0f;
    e->pos = 0;
}

void sbc_mic_encode_frame(struct sbc_mic_enc *e, const short pcm[128], unsigned char out[64]) {
    float sb[16][8];
    int pos = e->pos;

    for (int blk = 0; blk < 16; blk++) {
        for (int j = 7; j >= 0; j--) {
            pos = (pos + 79) % 80;
            e->x[pos] = (float)pcm[blk * 8 + (7 - j)];
        }
        float y[16];
        for (int i = 0; i < 16; i++) {
            float acc = 0.0f;
            for (int j = 0; j < 5; j++) {
                int idx = i + 16 * j;
                acc += e->x[(pos + idx) % 80] * SBC_PROTO8[idx];
            }
            y[i] = acc;
        }
        for (int k = 0; k < 8; k++) {
            float acc = 0.0f;
            for (int i = 0; i < 16; i++) acc += SBC_COS8[k][i] * y[i];
            sb[blk][k] = acc;
        }
    }
    e->pos = pos;

    int sf[8];
    for (int k = 0; k < 8; k++) {
        float peak = 0.0f;
        for (int blk = 0; blk < 16; blk++) {
            float v = sb[blk][k];
            if (v < 0.0f) v = -v;
            if (v > peak) peak = v;
        }
        int s = 0;
        float lim = 2.0f;
        while (s < 15 && peak >= lim) {
            s++;
            lim *= 2.0f;
        }
        sf[k] = s;
    }

    int bitneed[8];
    int max_bn = -100;
    for (int k = 0; k < 8; k++) {
        if (sf[k] == 0) {
            bitneed[k] = -5;
        } else {
            int l = sf[k] - SBC_OFFSET8_16K[k];
            bitneed[k] = (l > 0) ? (l >> 1) : l;
        }
        if (bitneed[k] > max_bn) max_bn = bitneed[k];
    }

    int bitpool = (int)BTA_SBC_MIC_BITPOOL;
    int bitcount = 0;
    int slicecount = 0;
    int bitslice = max_bn + 1;
    do {
        bitslice--;
        bitcount += slicecount;
        slicecount = 0;
        for (int k = 0; k < 8; k++) {
            if (bitneed[k] > bitslice + 1 && bitneed[k] < bitslice + 16) slicecount++;
            else if (bitneed[k] == bitslice + 1) slicecount += 2;
        }
    } while (bitcount + slicecount < bitpool);

    if (bitcount + slicecount == bitpool) {
        bitcount += slicecount;
        bitslice--;
    }

    int bits[8];
    for (int k = 0; k < 8; k++) {
        if (bitneed[k] < bitslice + 2) {
            bits[k] = 0;
        } else {
            int b = bitneed[k] - bitslice;
            bits[k] = (b > 16) ? 16 : b;
        }
    }
    for (int k = 0; bitcount < bitpool && k < 8; k++) {
        if (bits[k] >= 2 && bits[k] < 16) {
            bits[k]++;
            bitcount++;
        } else if (bitneed[k] == bitslice + 1 && bitpool > bitcount + 1) {
            bits[k] = 2;
            bitcount += 2;
        }
    }
    for (int k = 0; bitcount < bitpool && k < 8; k++) {
        if (bits[k] < 16) {
            bits[k]++;
            bitcount++;
        }
    }

    for (u32 i = 0; i < BTA_SBC_MIC_FRAME_LEN; i++) out[i] = 0;
    out[0] = 0x9c;
    out[1] = 0x31; /* 16 kHz | 16 blocks | Mono | Loudness | 8 subbands */
    out[2] = (u8)BTA_SBC_MIC_BITPOOL;
    out[4] = (u8)((sf[0] << 4) | sf[1]);
    out[5] = (u8)((sf[2] << 4) | sf[3]);
    out[6] = (u8)((sf[4] << 4) | sf[5]);
    out[7] = (u8)((sf[6] << 4) | sf[7]);

    u8 crc_in[6] = { out[1], out[2], out[4], out[5], out[6], out[7] };
    out[3] = sbc_crc8(crc_in, 48);

    u32 bitpos = 64;
    for (int blk = 0; blk < 16; blk++) {
        for (int k = 0; k < 8; k++) {
            int nb = bits[k];
            if (nb <= 0) continue;
            float levels = (float)((1U << nb) - 1U);
            float scale = (float)(1U << (sf[k] + 1));
            float qf = ((sb[blk][k] / scale) + 1.0f) * levels * 0.5f;
            int q = (int)qf;
            if (q < 0) q = 0;
            if (q > (int)((1U << nb) - 1U)) q = (int)((1U << nb) - 1U);
            put_bits(out, &bitpos, (u32)q, (u32)nb);
        }
    }
}
