"""The lossless coding of the S3 stream packets (u1-audio-fix 001): the firmware's s3_codec.c on the PC (s3codec.dll,
built on first use) against the decoder of s3_codec.py on silence, full-scale steps, noise of every level, tones and
voice-like signals, one and two channels; broken payloads refused; version 1 packets untouched; the glue in the S3's
main.c (M slot, Z word, version 2, the send queue); TapRecorder asking the old way when an older S3 refuses.
"""
import re
import struct
import sys
import unittest
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "bench"))
import s3_codec  # noqa: E402

S3_MAIN = HERE.parent.parent.parent / "s3_eth_bridge" / "main"


def signals(seed=7):
    r = np.random.default_rng(seed)
    out = [np.zeros(480, np.int16), np.tile([32767, -32768], 240).astype(np.int16),
           np.full(480, -32768, np.int16), np.full(480, 32767, np.int16),
           r.integers(-32768, 32768, 480).astype(np.int16),
           (8000 * np.sin(np.arange(480) * 0.1)).astype(np.int16)]
    x = np.zeros(480, np.int16)
    x[100] = 1
    out.append(x)
    for _ in range(200):
        out.append((r.standard_normal(480) * 10 ** r.uniform(0, 4.6)).clip(-32768, 32767).astype(np.int16))
    return out


class RoundTrip(unittest.TestCase):
    def test_lossless_one_and_two_channels(self):
        for x in signals():
            for ch in (1, 2):
                xx = x[:240 * ch]
                p = s3_codec.make_v2(9, 4800, 77, xx, ch, ovf=3, send_fail=4, stream=1)
                v1 = s3_codec.to_v1(p)
                self.assertEqual(v1[2], 1)
                self.assertEqual(v1[:2] + v1[3:24], p[:2] + p[3:24])
                np.testing.assert_array_equal(np.frombuffer(v1[24:], "<i2"), xx)

    def test_never_larger_than_raw(self):
        for x in signals():
            self.assertLessEqual(len(s3_codec.encode(x[:240])), 1 + 480)
        self.assertEqual(s3_codec.encode(np.zeros(240, np.int16)), b"\x01")

    def test_quiet_signal_is_small(self):
        r = np.random.default_rng(1)
        noise = (r.standard_normal(240) * 120).astype(np.int16)
        self.assertLess(len(s3_codec.encode(noise)), 0.65 * 480)

    def test_version_1_untouched_and_broken_refused(self):
        v1 = b"S3\x01\x00" + bytes(20) + bytes(480)
        self.assertIs(s3_codec.to_v1(v1), v1)
        p = s3_codec.make_v2(1, 0, 1, (np.arange(240) * 50).astype(np.int16))
        for cut in (25, 30, len(p) - 1):
            with self.assertRaises(ValueError):
                s3_codec.to_v1(p[:cut])
        bad = bytearray(p)
        bad[24] = 7
        with self.assertRaises(ValueError):
            s3_codec.to_v1(bytes(bad))


class Glue(unittest.TestCase):
    def test_s3_main_c(self):
        src = (S3_MAIN / "main.c").read_text(encoding="utf-8")
        self.assertIn('#include "s3_codec.h"', src)
        self.assertRegex(src, r"#define PACKET_CODED\s+2\b")
        self.assertIn('strcmp(text, "M") == 0', src)
        self.assertIn('strcmp(codec, "Z") == 0', src)
        self.assertIn("s3_codec_block(pcm + c, frames, channels", src)
        self.assertIn('\\"codec\\":%d', src)
        # Every stream packet goes through the send queue: no sendto() left in the listener or in sent_forward.
        for fn in ("static void listener_send", "static void sent_forward"):
            body = src[src.index(fn):]
            body = body[:body.index("\n}\n")]
            self.assertNotIn("sendto(", body, fn)
            self.assertIn("txq_send(", body, fn)
        self.assertIn('"s3_codec.c"', (S3_MAIN / "CMakeLists.txt").read_text())
        self.assertNotRegex((S3_MAIN / "s3_codec.c").read_text() + (S3_MAIN / "s3_codec.h").read_text(),
                            re.compile(r"#include\s*[<\"](esp_|freertos|lwip)"))

    def test_header_constants_match(self):
        h = (S3_MAIN / "s3_codec.h").read_text()
        self.assertEqual(int(re.search(r"#define S3_CODEC_MAX_FRAMES\s+(\d+)", h).group(1)), s3_codec.MAX_FRAMES)
        for name, value in (("RAW", s3_codec.RAW), ("ZERO", s3_codec.ZERO), ("RICE", s3_codec.RICE)):
            self.assertEqual(int(re.search(r"#define S3_CODEC_%s\s+(\d+)" % name, h).group(1)), value)


class Recorder(unittest.TestCase):
    def test_request_and_legacy(self):
        import udp_record
        rec = udp_record.TapRecorder.__new__(udp_record.TapRecorder)
        rec.slots = ("L", "M")
        rec.request = b"TAP1 L M Z"
        rec._go_legacy()
        self.assertEqual(rec.request, b"TAP1 L LR")
        self.assertTrue(rec.legacy)


if __name__ == "__main__":
    unittest.main()
