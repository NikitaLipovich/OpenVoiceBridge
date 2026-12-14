"""The headphone path of U1 (plan u1-audio-fix goal 005): the firmware's main/hp_path.c on the PC (hphost.dll through
tools/dsp/hp_offline.py) - a volume step makes no step in the signal, a stream starts and stops without a click, the
limiter keeps every peak under the amplifier's ceiling (both profiles), a lone spike is repaired and speech-like sound is
not touched, DC is removed, the glue in main.c/hp_path_ctl.c read from the source.
"""
import sys
import unittest
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "dsp"))
import hp_offline as H  # noqa: E402

MAIN = HERE.parent.parent / "main"
FS = 16000


def sine(f, db, n, phase=0.0):
    t = np.arange(n) / FS
    return np.round(10 ** (db / 20) * 32767 * np.sin(2 * np.pi * f * t + phase)).astype(np.int16)


def frames(p, x, vol, first=True):
    out = []
    for k in range(0, len(x), H.FRAME):
        out.append(p.frame(x[k:k + H.FRAME], vol, first and k == 0))
    return np.concatenate(out).astype(np.float64)


class HpPath(unittest.TestCase):
    def test_volume_step_is_ramped(self):
        p = H.Path_(dc_hz=0)
        x = sine(1000, -6, 240 * 40)
        a = frames(p, x[:240 * 20], 0.0)
        b = frames(p, x[240 * 20:], -20.0, first=False)
        y = np.concatenate([a, b])
        slope = 2 * np.pi * 1000 / FS * 10 ** (-6 / 20) * 32767      # largest step of the sine itself
        self.assertLess(np.abs(np.diff(y)).max(), slope * 1.02)
        # it gets to the new volume: last frame's peak at -26 dBFS
        self.assertAlmostEqual(20 * np.log10(np.abs(y[-240:]).max() / 32767), -26.0, delta=0.3)

    def test_stream_start_fades_in(self):
        p = H.Path_(dc_hz=0, ceil_nhpt=0)
        x = sine(500, -6, 240 * 4, phase=np.pi / 2)    # starts at its peak: a hard start would step by 0.5 FS
        y = frames(p, x, 0.0)
        self.assertEqual(y[0], 0)
        slope = 2 * np.pi * 500 / FS * 0.5 * 32767
        self.assertLess(np.abs(np.diff(y)).max(), 0.5 * 32767 / (5 * 16) + slope + 2)

    def test_stream_stop_fades_out(self):
        p = H.Path_(dc_hz=0, ceil_nhpt=0)
        x = sine(500, -6, 240 * 3)
        y = list(frames(p, x, 0.0))
        last = x[-240:].copy()
        last[100:] = 0
        z = p.frame(last, 0.0, False, real=100).astype(np.float64)
        end = 100 - 1 + p.delay
        self.assertTrue(np.all(z[end:] == 0))
        self.assertLess(np.abs(np.diff(np.concatenate([y, z]))).max(), 0.5 * 32767 / (5 * 16) + 2 * np.pi * 500 / FS * 0.5 * 32767 + 2)
        self.assertEqual(p.stats()["tails"], 1)

    def test_limiter_ceiling_both_profiles(self):
        for amp, key in (("nhpt", "ceil_nhpt"), ("tda1308", "ceil_tda")):
            p = H.Path_(amp=amp)
            x = np.concatenate([sine(300, -40, 240 * 10), sine(300, 0, 240 * 30), sine(2500, 0, 240 * 10)])
            y = frames(p, x, 0.0)
            ceil = 10 ** (p.cfg()[key] / 20) * 32768
            self.assertLessEqual(np.abs(y).max(), ceil + 1, amp)
            s = p.stats()
            self.assertGreater(s["lim_samples"], 0)
            # the look-ahead brings the gain down in time: the last clamp catches almost nothing
            self.assertLess(s["clamps"], 10, amp)

    def test_quiet_sound_passes(self):
        p = H.Path_(dc_hz=0)
        x = sine(700, -30, 240 * 20)
        y = frames(p, x, 0.0)
        d = p.delay
        self.assertLess(np.abs(y[d + 240:] - x[240:len(x) - d]).max(), 2)
        self.assertEqual(p.stats()["lim_samples"], 0)

    def test_spike_repaired_speech_untouched(self):
        p = H.Path_(dc_hz=0)
        x = sine(200, -26, 240 * 6).astype(np.int32)
        x[700] += 26000
        y = frames(p, x.astype(np.int16), 0.0)
        self.assertEqual(p.stats()["spikes"], 1)
        self.assertLess(np.abs(np.diff(y[400:])).max(), 300)
        q = H.Path_(dc_hz=0, ceil_nhpt=0)
        rng = np.random.default_rng(1)
        n = 240 * 50
        # band-limited noise (speech-like spectrum, falling above 1 kHz) and loud tones up to 7 kHz: nothing repaired
        w = np.convolve(rng.standard_normal(n), np.exp(-np.arange(16) / 3.0), mode="same")
        speechy = np.clip(w / w.std() * 0.15 * 32767 * np.abs(np.sin(np.arange(n) / 900)), -32000, 32000)
        frames(q, speechy.astype(np.int16), 0.0)
        for f in (3000, 4000, 5333, 6000, 7000):
            frames(q, sine(f, -3, 240 * 4), 0.0)
        self.assertEqual(q.stats()["spikes"], 0)

    def test_dc_removed(self):
        p = H.Path_(dc_hz=30)
        x = (sine(400, -20, 240 * 100).astype(np.int32) + 3000).astype(np.int16)
        y = frames(p, x, 0.0)
        self.assertLess(abs(y[-240 * 20:].mean()), 20)

    def test_lowpass(self):
        p = H.Path_(dc_hz=0, lpf_hz=2000, ceil_nhpt=0)
        y = frames(p, sine(6000, -6, 240 * 20), 0.0)
        self.assertLess(np.abs(y[-240:]).max(), 10 ** (-6 / 20) * 32768 * 0.15)

    def test_gate_zeros_in_pauses(self):
        # speech-level tone, then the phone's comfort noise (-78 dBFS) for 1 s, then the tone again
        p = H.Path_(dc_hz=0)
        rng = np.random.default_rng(2)
        noise = np.round(rng.standard_normal(16000) * 10 ** (-84 / 20) * 32767).astype(np.int16)
        x = np.concatenate([sine(400, -20, 240 * 20), noise[:240 * 66], sine(400, -20, 240 * 20)])
        y = frames(p, x, 0.0)
        a, b = 240 * 20, 240 * 86
        hold = int(0.3 * 16000) + p.delay + 5 * 16 + 240
        self.assertTrue(np.all(y[a + hold:b] == 0), "the pause is not exact zeros")
        self.assertGreater(p.stats()["gated"], 30)
        # it opens within the frame the tone comes back in, without a step
        self.assertGreater(np.abs(y[b + 240:b + 480]).max(), 0.09 * 32767)
        slope = 2 * np.pi * 400 / FS * 0.1 * 32767
        self.assertLess(np.abs(np.diff(y)).max(), slope + 0.1 * 32767 / 80 + 2)
        # gate off: the noise passes
        q = H.Path_(dc_hz=0, gate_db=-90)
        z = frames(q, x, 0.0)
        self.assertGreater(np.abs(z[a + hold:b]).max(), 0)

    def test_glue(self):
        main = (MAIN / "main.c").read_text(encoding="utf-8")
        self.assertTrue("hp_path_start()" in main, "main.c does not call hp_path_start()")
        self.assertTrue("hp_path_run(" in main, "main.c does not call hp_path_run()")
        ctl = (MAIN / "hp_path_ctl.c").read_text(encoding="utf-8")
        for name in ("hp_on", "hp_amp", "hp_ceil_nhpt", "hp_ceil_tda", "hp_dc_hz", "hp_lpf_hz", "hp_ramp_ms",
                     "hp_fade_ms", "hp_rel_ms", "hp_dck", "hp_gate_db", "hp_gate_ms", "hp_apll", "hp_ch"):
            self.assertIn(f'"{name}"', ctl)
            self.assertLessEqual(len(name), 15)
        self.assertIn("u1_audio_vol_in_path", ctl)


if __name__ == "__main__":
    unittest.main()
