"""N boots of a USB-connected ESP32 board (EN reset via RTS, IO0 released), one UART0 log per boot, OK/FAIL table.
Based on serial_watch.py (SerialWatch: port handling, reset pulse, MAC redaction); goal u1-usb-diag/001.

usage: python usb_boots.py --out DIR --tag NAME [--ok REGEX] [--runs 5] [--seconds 40] [--settle 3] [--roms 1]
                           [--port COM15]
A boot is OK when the --ok regex shows up, no panic/abort/PSRAM-failure line came before it and at most --roms ROM
banners were seen (2 for the U1 updater -> app handover). The window then runs --settle more seconds to catch a late
crash or a second reset. Writes DIR/<tag>/runN/{serial.log,events.jsonl,summary.json} (MAC fully masked) and appends
rows to DIR/boots.csv; prints one line per boot and "SUMMARY <tag>: k/n OK". Exit code 0 all OK, 1 any FAIL.
Not a bench tool: needs the board's own USB port, nothing else running on it.
"""
import argparse, csv, re, sys, time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from serial_watch import SerialWatch  # noqa: E402

FAIL = re.compile(r"Guru Meditation|abort\(\)|Backtrace:|PSRAM.*(fail|not found|ID read error)|"
                  r"Failed to init external RAM|assert failed|invalid header|Brownout", re.I)
PMAC = re.compile(r"\b(?:[0-9a-fA-Fx]{2}[:-]){5}[0-9a-fA-F]{2}\b")
ROM = re.compile(r"rst:0x([0-9a-f]+) \((\w+)\)")


def one(tag, n, a):
    out = Path(a.out) / tag / ("run%d" % n)
    w = SerialWatch(a.port, out)
    w.pump(time.monotonic() + 0.6)            # open the port, drain stale bytes
    if w.sp is None:
        raise SystemExit("port %s not available" % a.port)
    start = len(w.recent)
    w.pulse_reset()
    ok_re = re.compile(a.ok)
    st = {"ok_t": None, "fail": None}

    def seen():
        for t, line in w.recent[start:]:
            if st["fail"] is None and FAIL.search(line):
                st["fail"] = line[:200]
            if st["ok_t"] is None and st["fail"] is None and ok_re.search(line):
                st["ok_t"] = t
        return st["ok_t"] is not None or st["fail"] is not None
    w.pump(time.monotonic() + a.seconds, until=seen)
    w.pump(time.monotonic() + a.settle)       # extra window: late crash / extra reset
    seen()
    lines = [l for _, l in w.recent[start:]]
    roms = [m.group(2) for l in lines for m in [ROM.search(l)] if m]
    w.close_port()
    s = w.finish(a.seconds)
    log = out / "serial.log"   # SerialWatch keeps the last 2 MAC octets; drop them too (R7)
    log.write_text(PMAC.sub("<MAC>", log.read_text(encoding="utf-8", errors="replace")), encoding="utf-8")
    verdict = "OK" if st["ok_t"] is not None and st["fail"] is None and len(roms) <= a.roms else "FAIL"
    if verdict == "FAIL" and st["fail"] is None:
        st["fail"] = "no OK marker" if st["ok_t"] is None else "extra reset after OK (%d ROM banners)" % len(roms)
    return {"tag": tag, "run": n, "verdict": verdict, "rom_banners": len(roms), "rom_first": roms[0] if roms else "",
            "ok_at_s": st["ok_t"], "fail": st["fail"] or "", "lines": s["lines"], "log": str(out / "serial.log")}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True)
    ap.add_argument("--out", required=True, help="log root directory")
    ap.add_argument("--ok", default="self-test passed")
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--seconds", type=float, default=40)
    ap.add_argument("--settle", type=float, default=3)
    ap.add_argument("--port", default="COM15")
    ap.add_argument("--roms", type=int, default=1, help="ROM banners allowed per boot (2 with updater handover)")
    a = ap.parse_args()
    csvp = Path(a.out) / "boots.csv"
    csvp.parent.mkdir(parents=True, exist_ok=True)
    rows = []
    for n in range(1, a.runs + 1):
        r = one(a.tag, n, a)
        rows.append(r)
        print("%s run%d %s roms=%d ok_at=%s %s" % (r["tag"], n, r["verdict"], r["rom_banners"], r["ok_at_s"], r["fail"]),
              flush=True)
        time.sleep(0.5)
    new = not csvp.exists()
    with csvp.open("a", newline="", encoding="utf-8") as f:
        wr = csv.DictWriter(f, fieldnames=list(rows[0]))
        if new:
            wr.writeheader()
        wr.writerows(rows)
    okn = sum(r["verdict"] == "OK" for r in rows)
    print("SUMMARY %s: %d/%d OK" % (a.tag, okn, len(rows)))
    return 0 if okn == len(rows) else 1


if __name__ == "__main__":
    sys.exit(main())
