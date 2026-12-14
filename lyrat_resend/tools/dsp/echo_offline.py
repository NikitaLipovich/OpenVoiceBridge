"""Offline run of the U1 echo and howl control (plan u1-audio-fix goal 004): the firmware's main/echo_howl.c (echohost.dll,
built by tools/ota_test/build_echo.cmd when missing or older) frame by frame as mic_rx_task runs it (240 samples), with
the headphone signal as the reference on the same timeline, the way i2s_tx_task writes it.

As a module: Echo(**cfg).run(mic, ref) -> dict(y=..., frames=..., stats=...); cfg names in CFG_NAMES.
As a tool, on a call record (call_check folder: <stamp>_up.wav = mic, <stamp>_down.wav = headphones):

  python tools/dsp/echo_offline.py CALL_DIR [--out OUT.wav] [--json R.json] [--set name=value ...]
         [--mic up|sent] [--no-ref]

prints/writes: howl detections and notches, the AEC's input/output power where the reference is active, level of the
420..530 Hz band in/out, and the change of the output against the input over the whole record (a module that only acts
on echo and howl leaves a record without them nearly untouched).
"""
import argparse
import ctypes as C
import json
import subprocess
import sys
import wave
from pathlib import Path

import numpy as np

TOOLS = Path(__file__).resolve().parent.parent
MAIN = TOOLS.parent / "main"
OTA = TOOLS / "ota_test"
DLL = OTA / "build" / "echohost.dll"
BUILD = OTA / "build_echo.cmd"
SOURCES = [MAIN / "echo_howl.c", MAIN / "echo_howl.h", OTA / "echo_host.c", BUILD]
RATE = 16000
FRAME = 240
CFG_NAMES = ["aec_on", "delay_ms", "parts", "res_db", "howl_on", "howl_db", "howl_th_db"]
FS_NAMES = ["erle_db", "leak", "res_g", "notches", "have_ref"]

_lib = None


def lib():
    global _lib
    if _lib is None:
        if not DLL.exists() or DLL.stat().st_mtime < max(s.stat().st_mtime for s in SOURCES):
            r = subprocess.run(["cmd", "/c", str(BUILD)], capture_output=True, text=True, timeout=300)
            if r.returncode != 0 or not DLL.exists():
                raise RuntimeError("echohost.dll build failed: " + (r.stdout + r.stderr)[-2000:])
        L = C.CDLL(str(DLL))
        F, S, U8 = C.POINTER(C.c_float), C.POINTER(C.c_short), C.POINTER(C.c_ubyte)
        L.host_eh_size.restype = C.c_int
        L.host_eh_defaults.argtypes = [F]
        L.host_eh_init.argtypes = [C.c_void_p, F]
        L.host_eh_apply.argtypes = [C.c_void_p, F]
        L.host_eh_run.argtypes = [C.c_void_p, S, S, U8, S, C.c_int, C.c_int, F]
        L.host_eh_stats.argtypes = [C.c_void_p, C.POINTER(C.c_uint), C.POINTER(C.c_double)]
        L.host_eh_notches.argtypes = [C.c_void_p, F, F]
        L.host_eh_notches.restype = C.c_int
        L.host_eh_notch_coefs.argtypes = [C.c_float, C.c_float, C.c_float, F]
        _lib = L
    return _lib


def defaults():
    v = (C.c_float * 7)()
    lib().host_eh_defaults(v)
    return dict(zip(CFG_NAMES, [float(x) for x in v]))


def notch_coefs(f, depth_db, q=10.0):
    c = (C.c_float * 5)()
    lib().host_eh_notch_coefs(f, depth_db, q, c)
    return [float(x) for x in c]


class Echo:
    """One instance of the C state (its own memory, any number at once)."""

    def __init__(self, **cfg):
        self.L = lib()
        self.buf = C.create_string_buffer(self.L.host_eh_size())
        self.cfg = defaults()
        self._upd(cfg)
        self.L.host_eh_init(self.buf, self._cv())

    def _upd(self, kw):
        for k, v in kw.items():
            if k not in self.cfg:
                raise KeyError(k)
            self.cfg[k] = float(v)

    def _cv(self):
        return (C.c_float * 7)(*[self.cfg[k] for k in CFG_NAMES])

    def set(self, **kw):
        self._upd(kw)
        self.L.host_eh_apply(self.buf, self._cv())

    def run(self, mic, ref=None, write=None):
        """mic, ref: int16 on the same timeline (ref None: no headphone signal). write: per frame 0/1, the headphone
        side wrote that frame (None: always)."""
        mic = np.ascontiguousarray(mic, dtype=np.int16)
        n = len(mic) // FRAME * FRAME
        mic = mic[:n]
        out = np.zeros(n, np.int16)
        nf = n // FRAME
        fs = np.zeros(nf * 5, np.float32)
        S = C.POINTER(C.c_short)
        rp = None
        if ref is not None:
            ref = np.ascontiguousarray(ref[:n], dtype=np.int16)
            rp = ref.ctypes.data_as(S)
        wp = None
        if write is not None:
            write = np.ascontiguousarray(np.asarray(write, np.uint8)[:nf])
            wp = write.ctypes.data_as(C.POINTER(C.c_ubyte))
        self.L.host_eh_run(self.buf, mic.ctypes.data_as(S), rp, wp, out.ctypes.data_as(S), n, FRAME,
                           fs.ctypes.data_as(C.POINTER(C.c_float)))
        return {"y": out, "frames": {k: fs[i::5].copy() for i, k in enumerate(FS_NAMES)}, "stats": self.stats(),
                "notches": self.notches()}

    def stats(self):
        u = (C.c_uint * 8)()
        d = (C.c_double * 4)()
        self.L.host_eh_stats(self.buf, u, d)
        s = dict(zip(["frames", "blocks", "resyncs", "underruns", "diverged", "resets", "howls", "adapted"],
                     [int(x) for x in u]))
        s.update(zip(["sum_d", "sum_e", "sum_y", "last_howl_hz"], [float(x) for x in d]))
        return s

    def notches(self):
        f = (C.c_float * 4)()
        dp = (C.c_float * 4)()
        k = self.L.host_eh_notches(self.buf, f, dp)
        return [(float(f[i]), float(dp[i])) for i in range(k)]


# ---------------------------------------------------------------------------------------------------------------------
def read_wav(p):
    with wave.open(str(p), "rb") as w:
        if w.getframerate() != RATE or w.getsampwidth() != 2:
            raise SystemExit(f"{p}: need 16 kHz 16-bit")
        x = np.frombuffer(w.readframes(w.getnframes()), np.int16).reshape(-1, w.getnchannels())
    return x[:, 0].copy()


def write_wav(p, x):
    with wave.open(str(p), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(np.asarray(x, np.int16).tobytes())


def band_db(x, lo, hi, win=1024):
    """Power of x in lo..hi Hz, dBFS, over the whole signal (Welch-like, Hann)."""
    x = np.asarray(x, float) / 32768
    if len(x) < win:
        return -200.0
    k = np.arange(0, len(x) - win, win // 2)
    w = np.hanning(win)
    f = np.fft.rfftfreq(win, 1 / RATE)
    m = (f >= lo) & (f <= hi)
    p = 0.0
    for i in k:
        p += np.sum(np.abs(np.fft.rfft(x[i:i + win] * w)[m]) ** 2)
    return float(10 * np.log10(p / len(k) / np.sum(w ** 2) * 2 + 1e-20))


def db(p):
    return float(10 * np.log10(p + 1e-12))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("call_dir")
    ap.add_argument("--out")
    ap.add_argument("--json")
    ap.add_argument("--mic", default="up", choices=["up", "sent"])
    ap.add_argument("--no-ref", action="store_true")
    ap.add_argument("--set", nargs="*", default=[], metavar="name=value")
    a = ap.parse_args(argv)
    d = Path(a.call_dir)
    mics = sorted(d.glob(f"*_{a.mic}.wav"))
    downs = sorted(d.glob("*_down.wav"))
    if not mics:
        raise SystemExit(f"no *_{a.mic}.wav in {d}")
    mic = read_wav(mics[0])
    ref = None if a.no_ref or not downs else read_wav(downs[0])
    if ref is not None:
        n = min(len(mic), len(ref))
        mic, ref = mic[:n], ref[:n]
    cfg = dict(kv.split("=", 1) for kv in a.set)
    e = Echo(**cfg)
    r = e.run(mic, ref)
    y = r["y"]
    x = mic[:len(y)].astype(float)
    have = np.repeat(r["frames"]["have_ref"] > 0, FRAME)[:len(y)]
    rep = {
        "mic": str(mics[0]), "ref": None if ref is None else str(downs[0]), "cfg": e.cfg, "stats": r["stats"],
        "notches_at_end": r["notches"],
        "frames_with_notch": int(np.sum(r["frames"]["notches"] > 0)),
        "in_db": db(np.mean(x ** 2) / 32768 ** 2), "out_db": db(np.mean(y.astype(float) ** 2) / 32768 ** 2),
        "band_420_530_in_db": band_db(x, 420, 530), "band_420_530_out_db": band_db(y, 420, 530),
        "diff_db": db(np.mean((y - x) ** 2) / 32768 ** 2),
        "ref_frames_pct": float(100 * np.mean(r["frames"]["have_ref"])),
        "res_g_min": float(np.min(r["frames"]["res_g"])) if len(y) else 1.0,
    }
    s = r["stats"]
    if s["sum_d"] > 0:
        rep["aec_in_out_db"] = db(s["sum_d"]) - db(s["sum_e"])
    rep["diff_rel_db"] = rep["diff_db"] - rep["in_db"]
    print(json.dumps(rep, indent=1, ensure_ascii=False))
    if a.out:
        write_wav(a.out, y)
    if a.json:
        Path(a.json).write_text(json.dumps(rep, indent=1, ensure_ascii=False), encoding="utf-8")
    return rep


if __name__ == "__main__":
    sys.exit(0 if main() else 1)
