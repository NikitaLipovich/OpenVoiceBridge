#!/usr/bin/env python3
"""Losses of the three streams of the board to the PC, without a call (u1-audio-fix 001).

  stream_check.py [--seconds 300] [--out DIR] [--max-loss 2.0] [--raw] [--no-test]

U1 is asked for "tap test" (firmware 4cdc3d9 or newer): with SCO idle it plays a speech-like synthetic signal into the
headphones (the down line the S3 hears) and codes one microphone frame to mSBC every 7.5 ms into senttap, the load of
a call while nobody calls (R1). Meanwhile the S3's down and up lines are recorded as call_check does (TapRecorder, slots
L and M, lossless coded packets unless --raw) and senttap (UDP 5009) as sent_tap.SentTap does. Then U1 is asked for
"tap test off" and "senttap off".

Losses: down and up from the sequence numbers of the S3 (udp_record), senttap from the frame indices of U1 (sent_tap);
each must be under --max-loss percent. Also checked: the down line carries the test signal (not all zeros) and senttap
brought at least 90 % of the frames its time asks for. --no-test leaves U1 alone (a real call, or nothing on the lines).

The headphone gate of U1 (hp_gate_db, u1-audio-fix 005) closes below -60 dBFS and the test signal peaks at -66 dBFS, so
for the test the gate is switched off (p set hp_gate_db -90, not saved) and set back to its old value afterwards
(u1-audio-fix 006 #001); a firmware without the knob is left as it is.

Output: DIR (default <bench runs>/stream_check/<stamp>) with call.wav, mic.wav, tap.json of udp_record, sent.bin,
stream_check.json {verdict, seconds, down, up, senttap: {loss_pct, lost, ...}, board_status, tap_test} and the printed
lines in output.txt. Exit code 0 PASS, 1 FAIL, 2 the S3 or U1 did not answer.
"""
import argparse
import json
import sys
import time
import wave
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
from benchlib import run_dir  # noqa: E402
import sent_tap  # noqa: E402
from udp_record import TapRecorder  # noqa: E402

FRAME_S = 0.0075
EXTRA_S = 30            # U1's timers run this much longer than the recording: they never stop first
GATE = "hp_gate_db"
GATE_OFF = -90          # HP_GATE_OFF of main/hp_path.h


class Tee:
    def __init__(self, path):
        self.f = open(path, "w", encoding="utf-8")

    def __call__(self, text):
        print(text, flush=True)
        self.f.write(text + "\n")
        self.f.flush()


def nonzero_pct(path):
    with wave.open(str(path)) as w:
        x = np.frombuffer(w.readframes(w.getnframes()), "<i2")
    return round(100.0 * np.count_nonzero(x) / len(x), 2) if len(x) else 0.0


def gate_value(st):
    """The board's hp_gate_db now, or None (no answer, or a firmware without it)."""
    status, text = st.command("p get %s" % GATE)
    text = (text or "").strip()
    if status != 0 or not text.startswith(GATE + "="):
        return None
    try:
        return float(text.split()[0].split("=", 1)[1])
    except ValueError:
        return None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--seconds", type=float, default=300.0)
    ap.add_argument("--out")
    ap.add_argument("--max-loss", type=float, default=2.0)
    ap.add_argument("--raw", action="store_true", help="PCM packets as before u1-audio-fix 001 (comparison)")
    ap.add_argument("--no-test", action="store_true", help="do not start U1's tap test")
    args = ap.parse_args(argv)
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")      # a Windows console in cp1252 too
    out = Path(args.out) if args.out else run_dir("stream_check")
    out.mkdir(parents=True, exist_ok=True)
    say = Tee(out / "output.txt")
    st = sent_tap.SentTap(out)
    gate_before = None
    if not args.no_test:
        gate_before = gate_value(st)
        if gate_before is not None and gate_before > GATE_OFF:
            st.command("p set %s %g" % (GATE, GATE_OFF))
            say("U1: гейт наушников %s %g -> %g на время теста (не сохраняется)" % (GATE, gate_before, GATE_OFF))
        else:
            gate_before = None
    try:
        return run(args, out, say, st)
    finally:
        if gate_before is not None:
            st.command("p set %s %g" % (GATE, gate_before))
            say("U1: %s снова %s" % (GATE, gate_value(st)))


def run(args, out, say, st):
    tap_test = None
    if not args.no_test:
        status, text = st.command("tap test %d" % int(args.seconds + EXTRA_S))
        tap_test = text
        say("U1: %s" % text)
        if status != 0 or not (text or "").startswith("tap test on=1"):
            say("U1 не включил tap test (нужна прошивка U1 4cdc3d9+ и SCO не открыт)")
            return 2
    ok, text = st.enable(int(args.seconds + EXTRA_S))
    say("U1: %s" % text)
    if not ok:
        say("U1 не включил senttap")
        return 2
    st.start()
    rec = TapRecorder(("L", "M"), coded=not args.raw).start()
    t0 = time.monotonic()
    try:
        while time.monotonic() - t0 < args.seconds:
            time.sleep(min(30.0, args.seconds - (time.monotonic() - t0)))
            s = rec.board_status or {}
            say("%4.0f s: пакетов вниз %d, вверх %d, senttap %d; S3 send_fail %s/%s" % (
                time.monotonic() - t0, rec.received("call"), rec.received("mic"), len(st.packets),
                (s.get("call") or {}).get("send_fail"), (s.get("mic") or {}).get("send_fail")))
    except KeyboardInterrupt:
        say("остановлено Ctrl+C")
    seconds = time.monotonic() - t0
    rec.stop()
    st.stop()
    if not args.no_test:
        st.command("tap test off")
    summary = rec.save(out)
    _, sstats = sent_tap.assemble(st.packets)
    s_total = sstats["frames"] + sstats["lost_frames"]
    res = {"seconds": round(seconds, 1), "request": summary.get("request"), "board_status": summary.get("board_status"),
           "decode_errors": summary.get("decode_errors"), "tap_test": tap_test, "max_loss_pct": args.max_loss}
    for line, name in (("down", "call"), ("up", "mic")):
        f = summary[name]
        res[line] = {k: f.get(k) for k in ("unique", "lost_packets", "loss_pct", "max_burst", "send_fail", "ovf",
                                           "channels", "floor_rms")}
        res[line]["nonzero_pct"] = nonzero_pct(out / (name + ".wav")) if f.get("unique") else 0.0
    res["senttap"] = dict(sstats, loss_pct=round(100.0 * sstats["lost_frames"] / s_total, 3) if s_total else None,
                          expected_frames=int(seconds / FRAME_S))
    problems = []
    for line in ("down", "up", "senttap"):
        loss = res[line]["loss_pct"]
        if loss is None or loss >= args.max_loss:
            problems.append("%s: потери %s %% (предел %.1f %%)" % (line, loss, args.max_loss))
    if not args.no_test and res["down"]["nonzero_pct"] < 10:
        problems.append("down: тестового сигнала нет (ненулевых отсчётов %.1f %%)" % res["down"]["nonzero_pct"])
    if s_total < 0.9 * res["senttap"]["expected_frames"]:
        problems.append("senttap: кадров %d из ожидаемых %d" % (s_total, res["senttap"]["expected_frames"]))
    res["problems"] = problems
    res["verdict"] = "FAIL" if problems else "PASS"
    (out / "stream_check.json").write_text(json.dumps(res, ensure_ascii=False, indent=2), encoding="utf-8")
    say("потери: вниз %s %%, вверх %s %%, senttap %s %% за %.0f с" % (res["down"]["loss_pct"], res["up"]["loss_pct"],
                                                                    res["senttap"]["loss_pct"], seconds))
    for p in problems:
        say("  " + p)
    say("%s  %s" % (res["verdict"], out))
    return 0 if not problems else 1


if __name__ == "__main__":
    sys.exit(main())
