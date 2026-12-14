// Sample formats of the U1 bus, see u1_pcm.h.
#include "u1_pcm.h"

#include <math.h>

static int16_t sat16(int64_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

int u1_pcm_from_mic(const int32_t *words, int16_t *stereo, size_t frames, int32_t gain_q8)
{
    int64_t e[2] = {0, 0};
    for (size_t i = 0; i < frames; i++) {
        int32_t l = words[i * 2] >> 8, r = words[i * 2 + 1] >> 8;   // 24-bit samples
        e[0] += l < 0 ? -(int64_t)l : l;
        e[1] += r < 0 ? -(int64_t)r : r;
    }
    int slot = e[1] > e[0] ? 1 : 0;
    for (size_t i = 0; i < frames; i++) {
        int64_t s24 = words[i * 2 + slot] >> 8;
        int16_t s = sat16((s24 * gain_q8) >> 16);        // 24 -> 16 bits is >> 8, gain_q8 carries another >> 8
        stereo[i * 2] = s;
        stereo[i * 2 + 1] = s;
    }
    return slot;
}

void u1_pcm_to_dac(const int16_t *stereo, int32_t *words, size_t frames, int32_t vol_q15)
{
    for (size_t i = 0; i < frames * 2; i++) {
        int32_t s = (int32_t)(((int64_t)stereo[i] * vol_q15) >> 15);
        words[i] = (int32_t)((uint32_t)s << 16);
    }
}

int32_t u1_pcm_gain_q8(int db)
{
    if (db < 0) db = 0;
    if (db > 40) db = 40;
    return (int32_t)lroundf(256.0f * powf(10.0f, (float)db / 20.0f));
}

int32_t u1_pcm_vol_q15_db(float db)
{
    if (!(db > U1_VOL_DB_OFF)) return 0;
    if (db > 0.0f) db = 0.0f;
    return (int32_t)lroundf(32767.0f * powf(10.0f, db / 20.0f));
}

int32_t u1_pcm_vol_q15(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    return (int32_t)(32767 * percent / 100);
}
