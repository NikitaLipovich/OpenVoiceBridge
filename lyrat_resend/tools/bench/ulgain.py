"""The microphone path of U1 toward the phone on the PC (plan u1-audio-fix goal 003): main/ul_gain.c in two forms.

- Python: this file mirrors ul_gain.c and the call_agc.c it uses line by line (the high-pass and the test source in the
  same fixed point, the AGC in float32 in the same order), so the algorithm can be read, changed and checked here;
- C: the firmware's own files built as tools/ota_test/build/ulgainhost.dll (build_ulgain.cmd, MSVC), built on first use.
  The parity test (tools/tests/test_ul_gain.py) runs both on the same buffers.

chain(x, cfg, impl) is the whole mic chain of main.c with ul on: ul_gain_pre -> the fixed LPF of main.c -> (NS off) ->
ul_gain_post, in frames of 240. The output is one frame late (the AGC's look-ahead); chain() returns it aligned.

  python ulgain.py <in.wav> [--out out.wav] [--hw DB] [--set name=value ...] [--impl c|py] [--msbc]
prints the levels before/after (active speech, peak, clipped samples); --msbc also codes the output to mSBC and back
(the firmware's codec, msbc.py) and counts the clips after it.
"""
import argparse
import ctypes as C
import math
import subprocess
import sys
import wave
from pathlib import Path

import numpy as np

RATE = 16000
FRAME = 240
f32 = np.float32

HERE = Path(__file__).resolve().parent
OTA_TEST = HERE.parent / "ota_test"
MAIN = HERE.parent.parent / "main"
DLL = OTA_TEST / "build" / "ulgainhost.dll"
BUILD = OTA_TEST / "build_ulgain.cmd"
SOURCES = [MAIN / "ul_gain.c", MAIN / "ul_gain.h", MAIN / "call_agc.c", MAIN / "call_agc.h", OTA_TEST / "ul_gain_host.c"]

# registry names (main/ul_gain_fw.c) -> cfg fields
PARAMS = {"ul_hpf_hz": "hpf_hz", "ul_agc": "agc_on", "ul_target_db": "target_db", "ul_gain_db": "gain_db",
          "ul_max_db": "max_db", "ul_min_db": "min_db", "ul_lim_db": "lim_db", "ul_test_db": "test_db"}
FIELDS = ["hpf_hz", "agc_on", "target_db", "gain_db", "max_db", "min_db", "lim_db", "test_db"]

GUARD_DBFS = -0.915
AGC_LIMIT = 29491
T_PERIOD, T_ON, T_RAMP, T_RMS_DB = 5600, 3200, 32, 4.7712
T_LVL_Q15 = (32768, 16423, 23198, 11627)
LPF_ALPHA_Q15 = 20316           # main.c "LPF 4kHz (always on)"


def defaults():
    return {"hpf_hz": 100.0, "agc_on": 1, "target_db": -22.5, "gain_db": 10.0, "max_db": 18.0, "min_db": -12.0,
            "lim_db": -2.0, "test_db": 0.0}


# ---------------------------------------------------------------- C (the firmware's files)

class Cfg(C.Structure):
    _fields_ = [("hpf_hz", C.c_float), ("agc_on", C.c_int), ("target_db", C.c_float), ("gain_db", C.c_float),
                ("max_db", C.c_float), ("min_db", C.c_float), ("lim_db", C.c_float), ("test_db", C.c_float)]


class Stats(C.Structure):
    _fields_ = [("frames", C.c_uint32), ("speech_frames", C.c_uint32), ("lim_frames", C.c_uint32),
                ("clips", C.c_uint32), ("in_db", C.c_float), ("out_db", C.c_float), ("speech_out_db", C.c_float),
                ("in_pk", C.c_int32), ("out_pk", C.c_int32), ("gain_db", C.c_float), ("level_db", C.c_float),
                ("floor_db", C.c_float)]


_lib = None


def build(timeout=300):
    """Builds the DLL; returns None or the tail of the compiler output on failure."""
    r = subprocess.run(["cmd", "/c", str(BUILD)], capture_output=True, text=True, timeout=timeout)
    if r.returncode == 0 and DLL.exists():
        return None
    return (r.stdout + r.stderr)[-2000:]


def lib():
    global _lib
    if _lib is None:
        stale = not DLL.exists() or DLL.stat().st_mtime < max(p.stat().st_mtime for p in SOURCES)
        if stale:
            err = build()
            if err:
                raise RuntimeError(f"ulgainhost.dll build failed: {err}")
        L = C.CDLL(str(DLL))
        L.host_ul_size.restype = C.c_int
        L.host_ul_init.argtypes = [C.c_void_p, C.POINTER(Cfg)]
        L.host_ul_apply.argtypes = [C.c_void_p, C.POINTER(Cfg)]
        L.host_ul_defaults.argtypes = [C.POINTER(Cfg)]
        L.host_ul_hpf_coefs.argtypes = [C.c_float, C.c_void_p]
        L.host_ul_pre.argtypes = [C.c_void_p, C.c_void_p, C.c_int, C.c_int]
        L.host_ul_post.argtypes = [C.c_void_p, C.c_void_p, C.c_int, C.c_int, C.c_void_p, C.c_void_p, C.c_void_p]
        L.host_ul_stats.argtypes = [C.c_void_p, C.POINTER(Stats)]
        L.host_ul_clips.argtypes = [C.c_void_p]
        L.host_ul_clips.restype = C.c_uint
        _lib = L
    return _lib


def to_cfg(d):
    return Cfg(*[(int(d[k]) if k == "agc_on" else float(d[k])) for k in FIELDS])


class CUl:
    """One ul_gain_t of the DLL."""

    def __init__(self, cfg):
        self.L = lib()
        self.mem = C.create_string_buffer(self.L.host_ul_size())
        self.L.host_ul_init(self.mem, C.byref(to_cfg(cfg)))

    def apply(self, cfg):
        self.L.host_ul_apply(self.mem, C.byref(to_cfg(cfg)))

    def pre(self, x):
        x = np.asarray(x, np.int16)
        y = np.ascontiguousarray(x[:len(x) // FRAME * FRAME]).copy()     # whole frames, as the Python side
        self.L.host_ul_pre(self.mem, y.ctypes.data, len(y), FRAME)
        return y

    def post(self, x):
        x = np.asarray(x, np.int16)
        y = np.ascontiguousarray(x[:len(x) // FRAME * FRAME]).copy()
        nf = len(y) // FRAME
        g = np.zeros(nf, np.float32)
        sp = np.zeros(nf, np.int32)
        lm = np.zeros(nf, np.int32)
        self.L.host_ul_post(self.mem, y.ctypes.data, len(y), FRAME, g.ctypes.data, sp.ctypes.data, lm.ctypes.data)
        return y, {"gain_db": g, "speech": sp.astype(bool), "lim": lm.astype(bool)}

    def stats(self):
        s = Stats()
        self.L.host_ul_stats(self.mem, C.byref(s))
        return {k: getattr(s, k) for k, _ in Stats._fields_}

    def clips(self):
        return int(self.L.host_ul_clips(self.mem))


def c_hpf_coefs(fc):
    q = np.zeros(5, np.int32)
    lib().host_ul_hpf_coefs(C.c_float(fc), q.ctypes.data)
    return [int(v) for v in q]


# ---------------------------------------------------------------- Python mirror

def _q30(c):
    return int(math.floor(c * 1073741824.0 + 0.5))


def hpf_coefs(fc):
    fc = float(f32(fc))
    if not fc > 0:
        return [1 << 30, 0, 0, 0, 0]
    f = 20.0 if fc < 20 else 400.0 if fc > 400 else fc
    k = math.tan(3.14159265358979323846 * f / 16000.0)
    r2 = 1.4142135623730951
    norm = 1.0 / (1.0 + r2 * k + k * k)
    return [_q30(norm), _q30(-2.0 * norm), _q30(norm), _q30(2.0 * (k * k - 1.0) * norm), _q30((1.0 - r2 * k + k * k) * norm)]


def _lin_f(db):
    return f32(10.0 ** (db / 20.0))


def _sat16(v):
    return 32767 if v > 32767 else -32768 if v < -32768 else v


def _db_to_lin(db):
    return f32(np.power(f32(10.0), f32(db) / f32(20.0)))


def _lin_to_db(g):
    return f32(f32(20.0) * np.log10(f32(g if g > f32(1e-9) else f32(1e-9))))


def _pow_to_db(p):
    return f32(f32(10.0) * np.log10(f32(p if p > f32(1e-12) else f32(1e-12))))


class PyAgc:
    """call_agc.c in float32, the same order of operations."""
    SUBWIN = 8
    BIG = f32(1e9)

    def __init__(self, init_gain):
        self.target_db, self.gain_min, self.gain_max, self.init_gain = f32(-18), f32(0.25), f32(8), f32(init_gain)
        self.reset()

    def reset(self):
        g0 = self.init_gain
        if g0 < self.gain_min:
            g0 = self.gain_min
        if g0 > self.gain_max:
            g0 = self.gain_max
        self.delay = np.zeros(FRAME, np.int16)
        self.have_delay = False
        self.delay_peak = f32(0)
        self.g_prev = g0
        self.g_agc = g0
        self.g_lim = f32(16)
        l0 = f32(self.target_db - _lin_to_db(g0))
        self.level_p = f32(np.power(f32(10.0), l0 / f32(10.0)))
        self.speech_s = f32(0.5)
        self.e_smooth = f32(0)
        self.sub_min = [self.BIG] * self.SUBWIN
        self.cur_min = self.BIG
        self.sub_idx = 0
        self.sub_frames = 0
        self.floor_p = f32(np.power(f32(10.0), f32(-75.0) / f32(10.0)))
        self.frames = self.speech_frames = self.lim_frames = self.clips = 0
        self.last_rms_db = f32(-120)
        self.flux_db = f32(0)
        self.last_speech = 0

    def drop_delay(self):
        self.have_delay = False
        self.delay_peak = f32(0)

    def _analyse(self, e, dt):
        self.e_smooth = f32(self.e_smooth + f32(f32(1.0) - np.exp(-dt / f32(0.03))) * f32(e - self.e_smooth))
        if self.e_smooth < self.cur_min:
            self.cur_min = self.e_smooth
        self.sub_frames += 1
        if f32(self.sub_frames) * dt >= f32(0.25):
            self.sub_min[self.sub_idx] = self.cur_min
            self.sub_idx = (self.sub_idx + 1) % self.SUBWIN
            self.cur_min = self.BIG
            self.sub_frames = 0
        fl = self.cur_min
        for v in self.sub_min:
            if v < fl:
                fl = v
        fl_min = f32(np.power(f32(10.0), f32(-75.0) / f32(10.0)))
        self.floor_p = fl_min if fl < fl_min else fl

        e_db = _pow_to_db(e)
        step = f32(abs(f32(e_db - self.last_rms_db)))
        if step > f32(6.0):
            step = f32(6.0)
        self.flux_db = f32(self.flux_db + f32(dt / f32(0.3)) * f32(step - self.flux_db))
        self.last_rms_db = e_db
        speech = (e_db > f32(_pow_to_db(self.floor_p) + f32(10.0)) and e_db > f32(-60.0)
                  and self.flux_db >= f32(1.0))
        self.last_speech = int(speech)
        if not speech:
            return
        self.speech_frames += 1
        self.speech_s = f32(self.speech_s + dt)
        tau = self.speech_s if self.speech_s < f32(3.0) else f32(3.0)
        self.level_p = f32(self.level_p + f32(dt / tau) * f32(e - self.level_p))
        l_db = _pow_to_db(self.level_p)
        want = f32(self.target_db - l_db)
        lo, hi = _lin_to_db(self.gain_min), _lin_to_db(self.gain_max)
        if want < lo:
            want = lo
        if want > hi:
            want = hi
        cur = _lin_to_db(self.g_agc)
        learning = self.speech_s < f32(3.0) + f32(0.5)
        if want > cur:
            if f32(l_db - _pow_to_db(self.floor_p)) >= f32(10.0):
                up = f32((f32(6.0) if learning else f32(2.0)) * dt)
                d = f32(want - cur)
                cur = f32(cur + (d if d < up else up))
        else:
            down = f32((f32(12.0) if learning else f32(4.0)) * dt)
            d = f32(cur - want)
            cur = f32(cur - (d if d < down else down))
        self.g_agc = _db_to_lin(cur)

    @staticmethod
    def _frame_peak(x):
        pk = int(np.max(np.abs(x.astype(np.int32))))
        f = x.astype(np.float32) / f32(32768.0)
        e = np.cumsum(f * f, dtype=np.float32)[-1]
        return f32(pk), f32(e / f32(len(x)))

    def process(self, frame):
        n = len(frame)
        dt = f32(f32(n) / f32(16000.0))
        nxt = frame.copy()
        p_next, e = self._frame_peak(nxt)
        self._analyse(e, dt)
        self.frames += 1
        if not self.have_delay:
            out = np.zeros(n, np.int16)
        else:
            p_cur = self.delay_peak
            p = p_cur if p_cur > p_next else p_next
            cap = f32(f32(AGC_LIMIT) / (p if p > f32(1.0) else f32(1.0)))
            cap_cur = f32(f32(AGC_LIMIT) / (p_cur if p_cur > f32(1.0) else f32(1.0)))
            if self.g_prev > cap_cur:
                self.g_prev = cap_cur
            g_lim = f32(self.g_lim * _db_to_lin(f32(f32(6.0) * dt)))
            if g_lim > f32(16.0):
                g_lim = f32(16.0)
            if g_lim > cap:
                g_lim = cap
            self.g_lim = g_lim
            g_end = self.g_agc
            if g_lim < g_end:
                g_end = g_lim
                self.lim_frames += 1
            g0 = self.g_prev
            dg = f32(f32(g_end - g0) / f32(n))
            g = f32(g0) + f32(dg) * np.arange(1, n + 1, dtype=np.float32)
            y = np.rint(g * self.delay.astype(np.float32)).astype(np.int64)
            self.clips += int(np.sum(y > 32767) + np.sum(y < -32767))
            out = np.clip(y, -32767, 32767).astype(np.int16)
            self.g_prev = g_end
        self.delay = nxt
        self.delay_peak = p_next
        self.have_delay = True
        return out

    def gain_db(self):
        return _lin_to_db(self.g_prev)


class PyUl:
    """ul_gain.c in Python."""

    def __init__(self, cfg):
        self.cfg = dict(cfg)
        self.coef = hpf_coefs(self.cfg["hpf_hz"])
        self.hpf_used = f32(self.cfg["hpf_hz"])
        self.st = [0, 0, 0, 0]
        self.agc = PyAgc(1.0)
        self._agc_settings(True)
        self.lcg = 12345
        self.t = 0
        self._test_level()
        self.clips = 0
        self.last_speech_out = []

    def _agc_settings(self, restart):
        c = self.cfg
        lim = float(f32(c["lim_db"]))
        lim = -1.0 if lim > -1.0 else lim
        kdb = lim - float(f32(GUARD_DBFS))
        self.k = _lin_f(kdb)
        g0 = float(f32(c["gain_db"])) - kdb
        self.agc.target_db = f32(float(f32(c["target_db"])) - kdb)
        if c["agc_on"]:
            self.agc.gain_min = _lin_f(float(f32(c["min_db"])) - kdb)
            self.agc.gain_max = _lin_f(float(f32(c["max_db"])) - kdb)
        else:
            self.agc.gain_min = self.agc.gain_max = _lin_f(g0)
        self.agc.init_gain = _lin_f(g0)
        if restart:
            self.agc.reset()

    def _test_level(self):
        a = 32768.0 * 10.0 ** ((float(f32(self.cfg["test_db"])) + T_RMS_DB) / 20.0)
        self.amp_q15 = 2000000000 if a > 2000000000.0 else int(math.floor(a + 0.5))

    def apply(self, cfg):
        old = self.cfg
        self.cfg = dict(cfg)
        c = self.cfg
        if f32(c["hpf_hz"]) != f32(old["hpf_hz"]):
            self.coef = hpf_coefs(c["hpf_hz"])
            if not f32(c["hpf_hz"]) > 0:
                self.st = [0, 0, 0, 0]
            self.hpf_used = f32(c["hpf_hz"])
        keys = ("agc_on", "gain_db", "target_db", "max_db", "min_db", "lim_db")
        if any(f32(c[k]) != f32(old[k]) for k in keys):
            self._agc_settings(int(c["agc_on"]) != int(old["agc_on"]) or f32(c["gain_db"]) != f32(old["gain_db"]))
        if f32(c["test_db"]) != f32(old["test_db"]):
            self._test_level()

    def _test_fill(self, n):
        out = np.zeros(n, np.int16)
        for i in range(n):
            self.lcg = (self.lcg * 1664525 + 1013904223) & 0xFFFFFFFF
            v = (self.lcg >> 16) - 32768
            pos, burst = self.t % T_PERIOD, (self.t // T_PERIOD) % 4
            s = (v * self.amp_q15) >> 15
            s = (s * T_LVL_Q15[burst]) >> 15
            if pos >= T_ON:
                s = 0
            elif pos < T_RAMP:
                s = (s * pos) >> 5
            elif pos >= T_ON - T_RAMP:
                s = (s * (T_ON - pos)) >> 5
            out[i] = _sat16(s)
            self.t = (self.t + 1) & 0xFFFFFFFF
        return out

    def pre(self, x):
        x = np.asarray(x, np.int16)
        out = np.empty(len(x), np.int16)
        for f in range(len(x) // FRAME):
            buf = x[f * FRAME:(f + 1) * FRAME].copy()
            if f32(self.cfg["test_db"]) < 0:
                buf = self._test_fill(FRAME)
            if self.hpf_used > 0:
                b0, b1, b2, a1, a2 = self.coef
                x1, x2, y1, y2 = self.st
                b = buf.tolist()
                for i, v in enumerate(b):
                    xq = v * 4096
                    acc = b0 * xq + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2
                    yq = (acc + (1 << 29)) >> 30
                    x2, x1, y2, y1 = x1, xq, y1, yq
                    b[i] = _sat16((yq + 2048) >> 12)
                self.st = [x1, x2, y1, y2]
                buf = np.array(b, np.int16)
            out[f * FRAME:(f + 1) * FRAME] = buf
        return out[:len(x) // FRAME * FRAME]

    def post(self, x):
        x = np.asarray(x, np.int16)
        nf = len(x) // FRAME
        out = np.empty(nf * FRAME, np.int16)
        g = np.zeros(nf, np.float32)
        sp = np.zeros(nf, bool)
        lm = np.zeros(nf, bool)
        for f in range(nf):
            lf = self.agc.lim_frames
            y = self.agc.process(x[f * FRAME:(f + 1) * FRAME].copy())
            lm[f] = self.agc.lim_frames != lf
            s = np.rint(self.k * y.astype(np.float32)).astype(np.int64)
            self.clips += int(np.sum(s > 32766) + np.sum(s < -32766))
            out[f * FRAME:(f + 1) * FRAME] = np.clip(s, -32766, 32766).astype(np.int16)
            g[f] = f32(self.agc.gain_db() + f32(f32(20.0) * np.log10(self.k)))
            sp[f] = bool(self.agc.last_speech)
        return out, {"gain_db": g, "speech": sp, "lim": lm}


# ---------------------------------------------------------------- the chain of main.c

def lpf_main(x, state=0):
    """main.c 'LPF 4kHz (always on)': 1-pole, Q15, int64 arithmetic with an arithmetic shift."""
    a = LPF_ALPHA_Q15
    y = np.empty(len(x), np.int16)
    p = state
    for i, v in enumerate(np.asarray(x, np.int64).tolist()):
        p = (a * v + (32768 - a) * p) >> 15
        y[i] = p
    return y


def lpf_main_fast(x):
    """Float version of lpf_main for long signals (levels only; differs by rounding)."""
    from scipy.signal import lfilter
    al = LPF_ALPHA_Q15 / 32768
    return np.clip(np.round(lfilter([al], [1, -(1 - al)], np.asarray(x, float))), -32768, 32767).astype(np.int16)


def hw_gain(up16, hw_db):
    """u1_pcm_from_mic on the top 16 bits of the 24 (the _up.wav of call_check): gain_q8 and the 16-bit saturation."""
    gq8 = int(round(256 * 10 ** (min(max(hw_db, 0), 40) / 20)))
    v = (np.asarray(up16, np.int64) << 8) * gq8 >> 16
    return np.clip(v, -32768, 32767).astype(np.int16), int(np.sum(np.abs(v) > 32767))


def chain(x, cfg=None, impl="c", exact_lpf=None):
    """x int16 (after hw gain) -> (sent int16 aligned with x, per-frame info). impl c|py."""
    cfg = cfg or defaults()
    x = np.asarray(x, np.int16)
    n = len(x) // FRAME * FRAME
    u = CUl(cfg) if impl == "c" else PyUl(cfg)
    a = u.pre(x[:n])
    exact = (impl == "py") if exact_lpf is None else exact_lpf
    b = lpf_main(a) if exact else lpf_main_fast(a)
    y, info = u.post(b)
    y = np.concatenate([y[FRAME:], np.zeros(FRAME, np.int16)])     # one frame late
    info["pre"] = a
    return y, info


# ---------------------------------------------------------------- levels

def levels(x, ref=None):
    """Active speech level (frames 15 dB over the 10th percentile, over -60 dBFS; ref picks the frames), peak, clips."""
    x = np.asarray(x)
    nf = len(x) // FRAME
    r = x if ref is None else np.asarray(ref)
    rf = r[:nf * FRAME].astype(float).reshape(nf, FRAME)
    valid = np.abs(rf).max(axis=1) > 0
    db = 10 * np.log10(np.maximum(np.mean(rf ** 2, axis=1), 1e-3) / 32768 ** 2)
    fl = np.percentile(db[valid], 10) if valid.any() else -120
    act = valid & (db > fl + 15) & (db > -60)
    xf = x[:nf * FRAME].astype(float).reshape(nf, FRAME)
    sp = 10 * np.log10(np.mean(xf[act] ** 2) / 32768 ** 2) if act.any() else float("nan")
    a = np.abs(x.astype(int))
    return {"speech_dbfs": round(float(sp), 2), "peak": int(a.max()), "peak_dbfs": round(20 * math.log10(max(a.max(), 1) / 32768), 2),
            "clips": int(np.sum(a >= 32767)), "speech_frames": int(act.sum())}


def read_wav(p):
    w = wave.open(str(p))
    x = np.frombuffer(w.readframes(w.getnframes()), np.int16)
    if w.getnchannels() == 2:
        x = x.reshape(-1, 2)[:, 0]
    return x.copy()


def write_wav(p, x):
    with wave.open(str(p), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(np.asarray(x, np.int16).tobytes())


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("wav")
    ap.add_argument("--out")
    ap.add_argument("--hw", type=float, default=0.0, help="hw_db of u1_pcm_from_mic applied to the input first")
    ap.add_argument("--set", nargs="*", default=[], help="registry name=value (ul_target_db=-22 ...)")
    ap.add_argument("--impl", choices=["c", "py"], default="c")
    ap.add_argument("--msbc", action="store_true")
    a = ap.parse_args(argv)
    cfg = defaults()
    for kv in a.set:
        k, v = kv.split("=")
        cfg[PARAMS.get(k, k)] = float(v)
    x = read_wav(a.wav)
    xin, sat = hw_gain(x, a.hw)
    y, info = chain(xin, cfg, a.impl)
    print("in ", levels(xin), f"hw_saturated={sat}")
    print("out", levels(y, ref=xin))
    print(f"guard frames {int(info['lim'].sum())} of {len(info['lim'])}, gain dB p10/50/90 "
          f"{np.percentile(info['gain_db'], [10, 50, 90]).round(1).tolist()}")
    if a.msbc:
        import msbc
        d, _ = msbc.decode(msbc.encode(y))
        print("msbc", levels(d[:len(y)], ref=xin))
    if a.out:
        write_wav(a.out, y)
    return 0


if __name__ == "__main__":
    sys.exit(main())
