// Lossless coding of the stream packets, see s3_codec.h.
#include "s3_codec.h"

#include <stdbool.h>
#include <string.h>

#define MAX_ORDER 2
#define MAX_K     17         // u < 2^19 for order 2 of 16-bit samples

typedef struct {
    uint8_t *p;
    uint32_t acc;
    int bits;
} bitw_t;

static void put_bits(bitw_t *w, uint32_t value, int n)   // n <= 24
{
    w->acc = (w->acc << n) | (value & ((1u << n) - 1u));
    w->bits += n;
    while (w->bits >= 8) {
        w->bits -= 8;
        *w->p++ = (uint8_t)(w->acc >> w->bits);
    }
}

static void flush_bits(bitw_t *w)
{
    if (w->bits > 0) *w->p++ = (uint8_t)(w->acc << (8 - w->bits));
    w->bits = 0;
    w->acc = 0;
}

static int32_t residual(const int16_t *x, size_t stride, size_t i, int order)
{
    int32_t a = x[i * stride];
    if (order == 0) return a;
    int32_t b = x[(i - 1) * stride];
    if (order == 1) return a - b;
    return a - 2 * b + x[(i - 2) * stride];
}

static uint32_t zigzag(int32_t e) { return e >= 0 ? (uint32_t)e << 1 : ((uint32_t)(-(e + 1)) << 1) | 1u; }

size_t s3_codec_block(const int16_t *x, size_t frames, size_t stride, uint8_t *out)
{
    uint32_t u[S3_CODEC_MAX_FRAMES];     // on the stack: both I2S tasks code at once
    size_t raw = 1 + 2 * frames;
    if (frames == 0 || frames > S3_CODEC_MAX_FRAMES) goto as_raw;

    bool zero = true;
    for (size_t i = 0; i < frames && zero; i++) zero = x[i * stride] == 0;
    if (zero) {
        out[0] = S3_CODEC_ZERO;
        return 1;
    }

    // The order with the smallest sum of |residual|.
    int order = 0;
    uint64_t best_sum = UINT64_MAX;
    for (int o = 0; o <= MAX_ORDER && (size_t)o < frames; o++) {
        uint64_t sum = 0;
        for (size_t i = (size_t)o; i < frames; i++) {
            int32_t e = residual(x, stride, i, o);
            sum += (uint64_t)(e < 0 ? -(int64_t)e : e);
        }
        if (sum < best_sum) {
            best_sum = sum;
            order = o;
        }
    }
    size_t m = frames - (size_t)order;
    for (size_t i = 0; i < m; i++) u[i] = zigzag(residual(x, stride, i + (size_t)order, order));

    // The k with the fewest bits, counted exactly.
    int k = 0;
    uint64_t best_bits = UINT64_MAX;
    for (int kk = 0; kk <= MAX_K; kk++) {
        uint64_t q = 0;
        for (size_t i = 0; i < m; i++) q += u[i] >> kk;
        uint64_t bits = ((q + m + 7) / 8 + (m * (size_t)kk + 7) / 8) * 8;
        if (bits < best_bits) {
            best_bits = bits;
            k = kk;
        }
    }
    uint64_t q_total = 0;
    for (size_t i = 0; i < m; i++) q_total += u[i] >> k;
    size_t unary = (size_t)((q_total + m + 7) / 8);
    size_t rem = (m * (size_t)k + 7) / 8;
    size_t len = 5 + 2 * (size_t)order + unary + rem;
    if (len >= raw || unary > 0xFFFF) goto as_raw;

    out[0] = S3_CODEC_RICE;
    out[1] = (uint8_t)order;
    out[2] = (uint8_t)k;
    out[3] = (uint8_t)(unary & 0xFF);
    out[4] = (uint8_t)(unary >> 8);
    uint8_t *p = out + 5;
    for (int i = 0; i < order; i++) {
        int16_t v = x[(size_t)i * stride];
        p[0] = (uint8_t)((uint16_t)v & 0xFF);
        p[1] = (uint8_t)((uint16_t)v >> 8);
        p += 2;
    }
    bitw_t w = {.p = p};
    for (size_t i = 0; i < m; i++) {
        uint32_t q = u[i] >> k;
        while (q >= 24) {
            put_bits(&w, 0xFFFFFFu, 24);
            q -= 24;
        }
        put_bits(&w, ((1u << q) - 1u) << 1, (int)q + 1);   // q ones, then a zero
    }
    flush_bits(&w);
    if (k > 0) {
        for (size_t i = 0; i < m; i++) put_bits(&w, u[i], k);
        flush_bits(&w);
    }
    return len;

as_raw:
    out[0] = S3_CODEC_RAW;
    for (size_t i = 0; i < frames; i++) {
        uint16_t v = (uint16_t)x[i * stride];
        out[1 + 2 * i] = (uint8_t)(v & 0xFF);
        out[2 + 2 * i] = (uint8_t)(v >> 8);
    }
    return raw;
}
