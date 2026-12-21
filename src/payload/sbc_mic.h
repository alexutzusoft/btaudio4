#ifndef BTA_SBC_MIC_H
#define BTA_SBC_MIC_H

/* Freestanding 16 kHz, 16-block, Mono, Loudness, 8-subband, bitpool 28 SBC encoder.
 * Matches the DualShock 4 microphone report format: 128 PCM16 samples -> 64 bytes. */
#define BTA_SBC_MIC_SAMPLES   128U
#define BTA_SBC_MIC_FRAME_LEN 64U
#define BTA_SBC_MIC_BITPOOL   28U

struct sbc_mic_enc {
    float x[80];
    int pos;
};

void sbc_mic_init(struct sbc_mic_enc *e);
void sbc_mic_encode_frame(struct sbc_mic_enc *e, const short pcm[128], unsigned char out[64]);

#endif
