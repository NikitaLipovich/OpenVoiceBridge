// Lossless coding of the stream packets (u1-audio-fix 001): the PC asks for it with "TAP1 <call> <mic> Z", the packet
// then has version 2 and this payload instead of the PCM. Plain C without ESP-IDF: the PC builds the same file
// (lyrat_resend/tools/ota_test/build_s3codec.cmd) and lyrat_resend/tools/bench/s3_codec.py decodes it.
//
// Payload: one block per channel, the channels one after the other (not interleaved), each block:
//   u8 mode   0 raw: frames x int16 LE
//             1 zero: every sample 0, nothing follows
//             2 rice: u8 order (0..2, fixed predictor), u8 k (0..17), u16 LE unary bytes, then `order` warm-up samples
//               as int16 LE, then the unary part, then the remainder part
// Residual e of order 0: x[i]; 1: x[i] - x[i-1]; 2: x[i] - 2 x[i-1] + x[i-2], for i from `order` on (each packet on its
// own: a lost packet costs nothing to the next). u = zigzag(e) = e >= 0 ? 2e : -2e - 1, q = u >> k. Unary part: for
// every residual q one bits then a zero bit. Remainder part: the low k bits of every u, most significant first. Both
// parts start on a byte, bits are taken most significant first, the last byte is padded with zeros.
#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(_MSC_VER) && defined(S3_CODEC_DLL)
#define S3_CODEC_API __declspec(dllexport)
#else
#define S3_CODEC_API
#endif

#define S3_CODEC_MAX_FRAMES 256      // 1 KiB of stack in s3_codec_block
#define S3_CODEC_RAW 0
#define S3_CODEC_ZERO 1
#define S3_CODEC_RICE 2

// The block of one channel of `frames` samples taken every `stride` samples of x (stride 2 for one slot of stereo).
// Writes at most 1 + 2 * frames bytes (it falls back to raw when coding would not be smaller); returns the length.
S3_CODEC_API size_t s3_codec_block(const int16_t *x, size_t frames, size_t stride, uint8_t *out);
