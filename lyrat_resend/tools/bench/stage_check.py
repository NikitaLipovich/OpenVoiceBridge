#!/usr/bin/env python3
"""PASS/FAIL of one stage of the U1 return to the bench (goal u1-stand-fix/002): the starts of U1 from its log.

  stage_check.py analyze FILE [FILE...] [--stage NAME] [--expect-starts N] [--expect-poweron N] [--expect-sw N]
                 [--psram-min BYTES | --no-psram] [--out DIR | --no-save]
      Dry run on saved logs: udplog.log of udplog.py, serial.log of usb_boots.py / serial_watch.py, any text.
  stage_check.py watch --stage NAME [--seconds 1200] [--host ADDR] [--power-cycles 3] [--sw-restarts 3] [--api]
                 [--boot-timeout 150] [--keep-going] [--from-off] [--psram-min BYTES | --no-psram]
      On the live bench (R1: only after the owner has powered it): udplog.py of all boards for the whole stage; waits
      for the owner's power cycles (POWERON starts; --from-off: also the first power-on, started before it with
      --host), then sends "reboot" to U1 through U3 N times and waits for each start; with --api runs api_check.py at
      the end. Stops at the first failed start unless --keep-going. The start running when it begins is judged by
      the lines before the first start (app_st=bad, panic records) and by api_check.

A start is one updater start (its reason: POWERON, SW, PANIC...) with the firmware start after it; without updater
lines (other firmwares) the ROM banner or the firmware's BOOT line opens a start. A start is good when the firmware
logged "MAIN: BOOT", "self-test passed" and PSRAM (VNS "psram free N" or the UART "Adding pool of NK of PSRAM") is at
least --psram-min bytes. The stage FAILS on any of: a reset reason PANIC/INT_WDT/TASK_WDT/WDT/BROWNOUT/UNKNOWN (updater
or firmware), a ROM banner with a watchdog or brown-out reset, a panic record "PANIC_REC 2/5 ... state=new", "app_st=bad",
"self-test failed", a UART crash line (usb_boots.FAIL: Guru Meditation, abort(), Backtrace, PSRAM errors...), a jump of
the RTC counter boots (a start missing from the log), a start that is not good before the next one. It PASSES when
nothing failed and the good starts reach --expect-starts, of them --expect-poweron with reason POWERON (or EXT) and
--expect-sw with reason SW. "watch" sets them from the procedure: power cycles (+1 with --from-off) POWERON, sw restarts SW.

U1 lines come as boards "lyrat"/"u1" (the control UART C1 through U3) and, once UART0 is wired to U3, as "u1con"
(its console). Starts are counted from C1 when it is there; the console then only adds ROM/PSRAM lines and crash lines.
Output: the report on stdout; goals_harness/bench_runs/stage/<stamp>-<stage>/{verdict.json,report.txt[,u1_lines.log,
api_check.txt,udplog/]} unless --no-save. Exit code: 0 PASS, 1 FAIL, 2 bench not found (watch).
As a module: parse_line(), split_starts(), analyze_lines(), verdict(), format_report().
"""
import argparse
import json
import re
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from benchlib import redact, run_dir, write_json  # noqa: E402
import panic_report  # noqa: E402

# usb_boots.FAIL without importing pyserial; test_stage_check keeps the two the same.
UART_FAIL_PATTERN = (r"Guru Meditation|abort\(\)|Backtrace:|PSRAM.*(fail|not found|ID read error)|"
                     r"Failed to init external RAM|assert failed|invalid header|Brownout")
UART_FAIL = re.compile(UART_FAIL_PATTERN, re.I)

UDPLOG = re.compile(r"^(\d\d:\d\d:\d\d\.\d+)\s+(\w+)\s+-?[\d.]+\s(.*)$")
SERIAL = re.compile(r"^\s*(\d+\.\d+)\s(.*)$")
C1_BOARDS = {"lyrat", "u1"}
CON_BOARDS = {"u1con", "uart"}

UPD_BOOT = re.compile(r"updater: BOOT reset_reason=(\w+) code=(-?\d+)")
APP_BOOT = re.compile(r"MAIN: BOOT reset_reason=(\w+) code=(-?\d+) boots=(\d+) panic_rec=(\d+)")
ROM = re.compile(r"rst:0x([0-9a-f]+) \((\w+)\)")
SELF_OK = re.compile(r"self-test passed")
SELF_FAIL = re.compile(r"self-test failed|self-test fails on purpose")
PSRAM_FREE = re.compile(r"VNS: ns=\S+, psram free (\d+)")
PSRAM_POOL = re.compile(r"Adding pool of (\d+)K of PSRAM")
PSRAM_FOUND = re.compile(r"Found (\d+)MB PSRAM device")
APP_ST = re.compile(r"\bapp_st=(\w+)")
PANIC_NEW = re.compile(r"PANIC_REC 2/5 id=(\d+) .*\bstate=new\b")
BAD_REASONS = {"PANIC", "INT_WDT", "TASK_WDT", "WDT", "BROWNOUT", "UNKNOWN"}
FRESH_REASONS = {"POWERON", "EXT"}        # RTC counter boots starts again at 1 (u1-usb-diag/002: 15/15 after EN)
ROM_REASON = {"POWERON_RESET": "POWERON", "SW_CPU_RESET": "SW", "SW_RESET": "SW", "DEEPSLEEP_RESET": "DEEPSLEEP"}
DEFAULT_PSRAM_MIN = 1000000               # 4 MB are mapped; a working start shows ~4.0 MB free


def parse_line(raw):
    """(time, source, text) of one log line: source "c1" (U1 through its control UART), "con" (its UART0 console or
    a USB serial log), "other" (another board), "text" (a line of no known format)."""
    line = raw.rstrip("\r\n")
    m = UDPLOG.match(line)
    if m:
        board = m.group(2)
        src = "c1" if board in C1_BOARDS else "con" if board in CON_BOARDS else "other"
        return m.group(1), src, m.group(3)
    m = SERIAL.match(line)
    if m:
        return m.group(1), "con", m.group(2)
    return "", "text", line


def rom_reason(name):
    if name in ROM_REASON:
        return ROM_REASON[name]
    if "BROWN" in name:
        return "BROWNOUT"
    if "WDT" in name:
        return "WDT"
    return name


def new_start(n, t, kind, reason, text):
    return {"n": n, "t": t, "opened_by": kind, "reason": reason, "first_line": text[:160], "app_reason": None,
            "boots": None, "psram_free": None, "psram_pool_kb": None, "psram_found_mb": None, "selftest": None,
            "app_st": [], "panic_new": [], "fails": [], "good": False, "state": None}


def split_starts(lines):
    """Starts of U1 found in the lines: (starts, pre) where pre holds the fails of the lines before the first start."""
    parsed = [parse_line(l) for l in lines]
    have_c1 = any(s == "c1" for _, s, _ in parsed)
    main = "c1" if have_c1 else "con"
    texts = [x for _, s, x in parsed if s == main or (s == "text" and not have_c1)]
    if any(UPD_BOOT.search(x) for x in texts):
        opener = "updater"
    elif any(ROM.search(x) for x in texts):
        opener = "rom"
    else:
        opener = "app"
    starts, pre = [], new_start(0, "", "pre", None, "")
    cur = pre
    for t, src, text in parsed:
        counting = src == main or (src == "text" and not have_c1)
        side = src == "con" and have_c1                    # the console next to C1: no grouping, but crashes count
        if not counting and not side:
            continue
        if counting:
            m = UPD_BOOT.search(text) if opener == "updater" else ROM.search(text) if opener == "rom" \
                else APP_BOOT.search(text)
            if m:
                reason = rom_reason(m.group(2)) if opener == "rom" else m.group(1)
                cur = new_start(len(starts) + 1, t, opener, reason, text)
                starts.append(cur)
                if reason in BAD_REASONS:
                    cur["fails"].append("start after a %s reset (%s)" % (reason, text.strip()[:100]))
        st = cur
        m = ROM.search(text)
        if m and rom_reason(m.group(2)) in BAD_REASONS and opener != "rom":
            st["fails"].append("ROM banner: %s" % m.group(2))
        if UART_FAIL.search(text) and "PANIC_REC" not in text:     # a record's why= is judged by its state=
            line = "crash line: %s" % text.strip()[:120]
            if line not in st["fails"]:
                st["fails"].append(line)
        m = PSRAM_POOL.search(text)
        if m:
            st["psram_pool_kb"] = int(m.group(1))
        m = PSRAM_FOUND.search(text)
        if m:
            st["psram_found_mb"] = int(m.group(1))
        if side:
            continue
        m = APP_BOOT.search(text)
        if m:
            if st["app_reason"] is not None:
                st["fails"].append("a second firmware start without an updater start (boots=%s)" % m.group(3))
            st["app_reason"], st["boots"] = m.group(1), int(m.group(3))
            if m.group(1) in BAD_REASONS:
                st["fails"].append("firmware started after a %s reset" % m.group(1))
        m = PSRAM_FREE.search(text)
        if m:
            st["psram_free"] = int(m.group(1))
        if SELF_OK.search(text):
            st["selftest"] = st["selftest"] or "passed"
        if SELF_FAIL.search(text):
            st["selftest"] = "failed"
            st["fails"].append("self-test failed: %s" % text.strip()[:100])
        m = APP_ST.search(text)
        if m:
            if m.group(1) not in st["app_st"]:
                st["app_st"].append(m.group(1))
            if m.group(1) == "bad" and not any(f.startswith("app_st=bad") for f in st["fails"]):
                st["fails"].append("app_st=bad: the updater keeps the firmware out (%s)" % text.strip()[:100])
        m = PANIC_NEW.search(text)
        if m and m.group(1) not in st["panic_new"]:
            st["panic_new"].append(m.group(1))
            st["fails"].append("new panic record id=%s (firmware start %s crashed)" % (m.group(1), m.group(1)))
    return starts, pre


def psram_ok(st, psram_min):
    if psram_min <= 0:
        return True
    if st["psram_free"] is not None:
        return st["psram_free"] >= psram_min
    return st["psram_pool_kb"] is not None and st["psram_pool_kb"] * 1024 >= psram_min


def analyze_lines(lines, psram_min=DEFAULT_PSRAM_MIN):
    """Starts with their state (good / failed / incomplete) and the fails of the whole log."""
    starts, pre = split_starts(lines)
    last_boots = None
    for i, st in enumerate(starts):
        last = i == len(starts) - 1
        if st["boots"] is not None:
            fresh = st["reason"] in FRESH_REASONS
            if fresh and st["boots"] != 1:
                st["fails"].append("boots=%d after %s (expected 1)" % (st["boots"], st["reason"]))
            elif not fresh and last_boots is not None and st["boots"] != last_boots + 1:
                st["fails"].append("boots %d -> %d: %d firmware start(s) missing from the log" % (
                    last_boots, st["boots"], st["boots"] - last_boots - 1))
            last_boots = st["boots"]
        elif st["reason"] in FRESH_REASONS:
            last_boots = 0
        complete = st["app_reason"] is not None and st["selftest"] == "passed"
        if complete and not psram_ok(st, psram_min):
            st["fails"].append("PSRAM missing: free %s, pool %s KB (need >= %d bytes)" % (
                st["psram_free"], st["psram_pool_kb"], psram_min))
        if st["fails"]:
            st["state"] = "failed"
        elif complete:
            st["state"], st["good"] = "good", True
        elif last:
            st["state"] = "incomplete"
        else:
            st["state"] = "failed"
            st["fails"].append("no %s before the next start" % (
                "firmware start" if st["app_reason"] is None else "self-test passed"))
    u1 = sum(src in ("c1", "con") for _, src, _ in (parse_line(l) for l in lines))
    return {"starts": starts, "pre_fails": pre["fails"], "u1_lines": u1,
            "panic_records": [r.summary() for r in panic_report.parse_lines(lines)]}


def verdict(res, expect_starts=1, expect_poweron=0, expect_sw=0):
    starts = res["starts"]
    good = [s for s in starts if s["good"]]
    poweron = sum(s["reason"] in FRESH_REASONS for s in good)
    sw = sum(s["reason"] == "SW" for s in good)
    reasons = ["before the first start: %s" % f for f in res["pre_fails"]] + \
        ["start %d: %s" % (s["n"], f) for s in starts for f in s["fails"]]
    if not res.get("u1_lines"):
        reasons.append("no U1 lines in the log")
    if len(good) < expect_starts:
        reasons.append("good starts %d < %d expected" % (len(good), expect_starts))
    if poweron < expect_poweron:
        reasons.append("good POWERON starts %d < %d expected (power cycles)" % (poweron, expect_poweron))
    if sw < expect_sw:
        reasons.append("good SW starts %d < %d expected (reboots)" % (sw, expect_sw))
    return {"verdict": "FAIL" if reasons else "PASS", "starts": len(starts), "good": len(good),
            "good_poweron": poweron, "good_sw": sw, "incomplete": sum(s["state"] == "incomplete" for s in starts),
            "expect": {"starts": expect_starts, "poweron": expect_poweron, "sw": expect_sw}, "reasons": reasons}


def format_report(stage, res, v, sources=()):
    out = ["stage %s: %s - %d starts, %d good (POWERON %d, SW %d), expected %d (POWERON %d, SW %d)" % (
        stage or "-", v["verdict"], v["starts"], v["good"], v["good_poweron"], v["good_sw"], v["expect"]["starts"],
        v["expect"]["poweron"], v["expect"]["sw"])]
    if sources:
        out.append("log: " + ", ".join(str(s) for s in sources))
    out.append("  #  time          reason    boots  psram_free  selftest  state       note")
    for s in res["starts"]:
        psr = s["psram_free"] if s["psram_free"] is not None else (
            "%dK pool" % s["psram_pool_kb"] if s["psram_pool_kb"] is not None else "-")
        out.append("%3d  %-12s  %-8s  %5s  %10s  %-8s  %-10s  %s" % (
            s["n"], s["t"][:12], s["reason"], s["boots"] if s["boots"] is not None else "-", psr,
            s["selftest"] or "-", s["state"], "; ".join(s["fails"])[:140]))
    for r in res["panic_records"]:
        out.append("panic record id=%s state=%s: %s, task %s, stage %s, why %s" % (
            r["id"], r["state"], r["cause_name"], r["task"], r["stage"], (r["why"] or "-")[:80]))
    if v["reasons"]:
        out.append("FAIL because:")
        out += ["  - " + r for r in v["reasons"]]
    return "\n".join(out)


def save(out_dir, stage, res, v, report, extra=None):
    out_dir.mkdir(parents=True, exist_ok=True)
    write_json(out_dir / "verdict.json", {"stage": stage, **v, "starts_detail": res["starts"],
                                          "panic_records": res["panic_records"], **(extra or {})})
    (out_dir / "report.txt").write_text(report + "\n", encoding="utf-8")


def read_lines(paths):
    lines = []
    for p in paths:
        lines += Path(p).read_text(encoding="utf-8", errors="replace").splitlines()
    return lines


def cmd_analyze(a):
    lines = read_lines(a.files)
    res = analyze_lines(lines, a.psram_min)
    v = verdict(res, a.expect_starts, a.expect_poweron, a.expect_sw)
    report = format_report(a.stage, res, v, a.files)
    print(report)
    if not a.no_save:
        out = Path(a.out) if a.out else run_dir("stage", "%s-dry" % (a.stage or "log"))
        save(out, a.stage, res, v, report, {"mode": "analyze", "files": [str(f) for f in a.files]})
        print("saved: %s" % out)
    return 0 if v["verdict"] == "PASS" else 1


class Collector:
    """udplog.py --echo in a thread: every line kept in order (already MAC-redacted by udplog)."""

    def __init__(self, cmd):
        self.lines, self.lock = [], threading.Lock()
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                     encoding="utf-8", errors="replace")
        self.tail = []
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.proc.stdout:
            line = line.rstrip("\n")
            with self.lock:
                if UDPLOG.match(line):
                    self.lines.append(redact(line))
                else:
                    self.tail.append(line)

    def snapshot(self):
        with self.lock:
            return list(self.lines)

    def stop(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()


def cmd_watch(a):
    out = run_dir("stage", a.stage)
    udp = [sys.executable, str(HERE / "udplog.py"), "--seconds", str(a.seconds), "--board", "all", "--echo",
           "--out", str(out / "udplog"), "--label", a.stage]
    if a.host:
        udp += ["--host", a.host]
    if a.replay:   # host test: a saved log played back as udplog --echo would print it, no bench touched
        udp = [sys.executable, "-c", "import sys,time\nfor l in open(sys.argv[1], encoding='utf-8'):\n"
               "    print(l, end='', flush=True); time.sleep(0.002)", a.replay]
    col = Collector(udp)
    t0 = time.monotonic()
    want_poweron = a.power_cycles + (1 if a.from_off else 0)
    events, seen = [], {"n": 0}

    def state():
        res = analyze_lines(col.snapshot(), a.psram_min)
        return res, verdict(res, 0, 0, 0)

    def say(text):
        stamp = "%6.0f s" % (time.monotonic() - t0)
        events.append("%s %s" % (stamp, text))
        print("%s  %s" % (stamp, text), flush=True)

    def wait_for(pred, seconds, what):
        end = min(time.monotonic() + seconds, t0 + a.seconds)
        while time.monotonic() < end:
            if col.proc.poll() is not None and not col.snapshot():
                return "udplog ended: %s" % " | ".join(col.tail[-3:])
            res, v = state()
            for s in res["starts"][seen["n"]:]:
                if s["state"] in ("good", "failed"):
                    say("start %d %s %s boots=%s psram_free=%s self-test=%s %s" % (
                        s["n"], s["reason"], s["state"].upper(), s["boots"], s["psram_free"], s["selftest"],
                        "; ".join(s["fails"])[:120]))
                    seen["n"] = s["n"]
            if (res["pre_fails"] or any(s["fails"] for s in res["starts"])) and not a.keep_going:
                return "failed"
            if pred(res, v):
                return "ok"
            time.sleep(1.0)
        return "timeout waiting for %s" % what

    say("stage %s: watching U1 (udplog -> %s); owner: %s%d power cycles (off >= 10 s, on, wait >= 60 s)" % (
        a.stage, out, "power on, then " if a.from_off else "", a.power_cycles))
    end_state = wait_for(lambda r, v: v["good_poweron"] >= want_poweron, a.seconds,
                         "%d good POWERON starts" % want_poweron)
    say("power part: %s" % end_state)
    if end_state == "ok" and a.sw_restarts:
        from s3_uart import Channel
        ch = Channel(a.host)
        for i in range(a.sw_restarts):
            _, v0 = state()
            r = ch.command("reboot", timeout=0.5)
            say("reboot %d/%d: %s" % (i + 1, a.sw_restarts, r.get("text") or "no answer (%s attempts)" % r["attempts"]))
            if r["status"] is None:
                end_state = "no answer to reboot"
                break
            target = v0["good_sw"] + 1
            end_state = wait_for(lambda r_, v: v["good_sw"] >= target, a.boot_timeout, "SW start %d" % (i + 1))
            if end_state != "ok":
                break
        ch.close()
        say("reboot part: %s" % end_state)
    api_rc = None
    if a.api and end_state == "ok":
        p = subprocess.run([sys.executable, str(HERE / "api_check.py")], capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=180)
        (out / "api_check.txt").write_text(p.stdout + p.stderr, encoding="utf-8")
        api_rc = p.returncode
        say("api_check: rc=%d %s" % (p.returncode, (p.stdout.strip().splitlines() or ["-"])[-1]))
    time.sleep(2.0)
    col.stop()
    lines = col.snapshot()
    (out / "u1_lines.log").write_text("\n".join(lines) + "\n", encoding="utf-8")
    if not lines and any("not found" in t for t in col.tail):
        print("U3 not found: %s" % " | ".join(col.tail[-3:]))
        return 2
    res = analyze_lines(lines, a.psram_min)
    v = verdict(res, max(1, want_poweron + a.sw_restarts), want_poweron, a.sw_restarts)
    if end_state != "ok":
        v["reasons"].append("procedure: %s" % end_state)
        v["verdict"] = "FAIL"
    if a.api and api_rc != 0:
        v["reasons"].append("api_check rc=%s" % api_rc)
        v["verdict"] = "FAIL"
    report = format_report(a.stage, res, v, [out / "u1_lines.log"])
    print(report)
    save(out, a.stage, res, v, report, {"mode": "watch", "events": events, "api_rc": api_rc,
                                         "procedure": {"power_cycles": a.power_cycles, "sw_restarts": a.sw_restarts}})
    print("saved: %s" % out)
    return 0 if v["verdict"] == "PASS" else 1


def main(argv=None):
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(errors="replace")
        except (AttributeError, ValueError):
            pass
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def psram(p):
        g = p.add_mutually_exclusive_group()
        g.add_argument("--psram-min", type=int, default=DEFAULT_PSRAM_MIN, help="bytes of free PSRAM a good start needs")
        g.add_argument("--no-psram", dest="psram_min", action="store_const", const=0, help="a build without PSRAM")

    p = sub.add_parser("analyze", help="dry run on saved logs")
    p.add_argument("files", nargs="+")
    p.add_argument("--stage", default="")
    p.add_argument("--expect-starts", type=int, default=1)
    p.add_argument("--expect-poweron", type=int, default=0)
    p.add_argument("--expect-sw", type=int, default=0)
    p.add_argument("--out")
    p.add_argument("--no-save", action="store_true")
    psram(p)
    p = sub.add_parser("watch", help="live stage on the bench (R1: only once the owner has powered it)")
    p.add_argument("--stage", required=True)
    p.add_argument("--seconds", type=float, default=1200)
    p.add_argument("--host")
    p.add_argument("--power-cycles", type=int, default=3)
    p.add_argument("--sw-restarts", type=int, default=3)
    p.add_argument("--boot-timeout", type=float, default=150)
    p.add_argument("--api", action="store_true")
    p.add_argument("--keep-going", action="store_true")
    p.add_argument("--replay", help=argparse.SUPPRESS)
    p.add_argument("--from-off", action="store_true",
                   help="started before the owner powers the bench (needs --host): the first power-on counts too")
    psram(p)
    a = ap.parse_args(argv)
    return cmd_analyze(a) if a.cmd == "analyze" else cmd_watch(a)


if __name__ == "__main__":
    sys.exit(main())
