#!/usr/bin/env python3
"""Panic record of the U1 headset firmware (goal u1-panic/001, lyrat_resend/docs/PANIC.md): fetch, decode, report.

The firmware saves a record of each panic in RTC slow memory and, at its next start, before sound and Bluetooth, sends
it as five log lines "PANIC_REC n/5 ..." through the control UART and U3 (also the reply of the console command
"panic"). This tool collects those lines, decodes the addresses with addr2line against the ELF of build_u1 and prints
the cause and the stack as file:line.

  panic_report.py fetch [--seconds 40] [--start]   udplog.py for N s (all boards); --start: "app" to U1 when it waits
                                                   in its updater, so the firmware starts and reports
  panic_report.py cmd                              the console command "panic" through U3 (firmware running)
  panic_report.py decode FILE [FILE...]            lines from files: udplog.log, a saved reply, any text
  panic_report.py rtc-check [--app ELF] [--updater ELF]   the record lies outside the RTC memory the updater loads
  common: --elf ELF (default lyrat_resend/build_u1/lyrat_resend.elf) --addr2line EXE --out DIR --no-save

Output: the report on stdout; goals_harness/bench_runs/panic/<stamp>/{report.txt,report.json,lines.txt} unless
--no-save. Exit code: 0 a record decoded, 1 no record (or rtc-check failed), 2 U3 not found.
As a module: parse_lines(), Record, decode(), cause_name(), format_report(), rtc_check(), find_addr2line().
"""
import argparse
import glob
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

HERE = Path(__file__).resolve().parent
LYRAT = HERE.parent.parent
REPO = LYRAT.parent
RUNS = REPO / "goals_harness" / "bench_runs" / "panic"
DEFAULT_ELF = LYRAT / "build_u1" / "lyrat_resend.elf"
UPDATER_ELF = LYRAT / "updater" / "build" / "lyrat_updater.elf"
PARTS = 5
LINE = re.compile(r"PANIC_REC (\d)/(\d) (.*)$")
KEYVAL = re.compile(r"(\w+)=(\S*)")

# Xtensa EXCCAUSE values (ESP32 technical reference, Xtensa ISA).
CAUSES = {
    0: "IllegalInstruction", 1: "Syscall", 2: "InstructionFetchError", 3: "LoadStoreError", 4: "Level1Interrupt",
    5: "Alloca", 6: "IntegerDivideByZero", 7: "PCValue", 8: "Privileged", 9: "LoadStoreAlignment",
    12: "InstrPIFDataError", 13: "LoadStorePIFDataError", 14: "InstrPIFAddrError", 15: "LoadStorePIFAddrError",
    16: "InstTLBMiss", 17: "InstTLBMultiHit", 18: "InstFetchPrivilege", 20: "InstFetchProhibited",
    24: "LoadStoreTLBMiss", 25: "LoadStoreTLBMultihit", 26: "LoadStorePrivilege", 28: "LoadProhibited",
    29: "StoreProhibited", **{32 + i: "Cp%dDisabled" % i for i in range(8)},
}


def cause_name(kind, cause, pseudo=0):
    """The cause of an exception; for abort/watchdogs the EXCCAUSE in the frame says nothing of its own."""
    if kind == "abort":
        return "abort() / assert / ESP_ERROR_CHECK"
    if kind in ("iwdt", "twdt"):
        return {"iwdt": "interrupt watchdog", "twdt": "task watchdog"}[kind]
    if pseudo:
        return "pseudo cause %d (see why)" % cause
    return CAUSES.get(cause, "cause %d" % cause)


def stack_pc(value):
    """esp_cpu_process_stack_pc(): a return address with the window bits, back to the call instruction."""
    if value & 0x80000000:
        value = (value & 0x3FFFFFFF) | 0x40000000
    return value - 3


class Record:
    def __init__(self, rid):
        self.id = rid
        self.parts = {}
        self.fields = {}
        self.bt = []

    @property
    def complete(self):
        return len(self.parts) == PARTS

    def add(self, n, rest):
        if n in self.parts:
            return
        self.parts[n] = rest
        why = None
        if " why=" in rest or rest.startswith("why="):
            rest, _, why = rest.partition("why=")
        for k, v in KEYVAL.findall(rest):
            if k == "bt":
                continue
            self.fields[k] = v
        if why is not None:
            self.fields["why"] = why.strip()
        self._rebuild_bt()

    def _rebuild_bt(self):
        bt = []
        for n in (3, 4):
            m = re.search(r"\bbt=(\S+)", self.parts.get(n, ""))
            if m and m.group(1) != "-":
                bt += [int(x, 16) for x in m.group(1).split(",") if x]
        self.bt = bt

    def num(self, key, default=0):
        v = self.fields.get(key)
        if v is None:
            return default
        try:
            return int(v, 0)
        except ValueError:
            return default

    def summary(self):
        f = self.fields
        return {"id": self.id, "complete": self.complete, "parts": sorted(self.parts), "kind": f.get("kind"),
                "cause": self.num("cause"), "cause_name": cause_name(f.get("kind"), self.num("cause"), self.num("pseudo")),
                "pc": "0x%08x" % self.num("pc"), "excvaddr": "0x%08x" % self.num("excvaddr"), "a0": "0x%08x" % self.num("a0"),
                "sp": "0x%08x" % self.num("sp"), "core": self.num("core"), "task": f.get("task"), "stage": f.get("stage"),
                "uptime_ms": self.num("uptime_ms"), "boots": self.num("boots"), "panics": self.num("panics"),
                "state": f.get("state"), "depth": self.num("depth"), "end": f.get("end"), "elf": f.get("elf"),
                "why": f.get("why"), "bt": ["0x%08x" % x for x in self.bt]}


def parse_lines(lines):
    """Records found in text lines, in order of their id's first line; a repeat of a part is ignored."""
    recs = {}
    for line in lines:
        m = LINE.search(line)
        if not m or int(m.group(2)) != PARTS:
            continue
        n, rest = int(m.group(1)), m.group(3)
        idm = re.match(r"id=(\d+)\s*(.*)$", rest)
        if not idm:
            continue
        rid = int(idm.group(1))
        recs.setdefault(rid, Record(rid)).add(n, idm.group(2))
    return list(recs.values())


def find_addr2line(explicit=None):
    if explicit:
        return explicit
    if os.environ.get("BENCH_ADDR2LINE"):
        return os.environ["BENCH_ADDR2LINE"]
    found = shutil.which("xtensa-esp32-elf-addr2line")
    if found:
        return found
    tools = os.environ.get("IDF_TOOLS_PATH", r"C:\Espressif")
    hits = sorted(glob.glob(os.path.join(tools, "tools", "xtensa-esp-elf", "*", "xtensa-esp-elf", "bin",
                                         "xtensa-esp32-elf-addr2line*")))
    return hits[-1] if hits else None


def elf_sha_prefix(elf):
    h = hashlib.sha256()
    with open(elf, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()[:16]


def addr2line(exe, elf, addrs):
    """{addr: "func at file:line"} for the addresses, one addr2line call."""
    if not exe or not addrs:
        return {}
    res = subprocess.run([exe, "-pfiaC", "-e", str(elf)] + ["0x%08x" % a for a in addrs], capture_output=True,
                         text=True, timeout=60)
    out, cur = {}, None
    for line in res.stdout.splitlines():
        m = re.match(r"0x([0-9a-fA-F]+): (.*)$", line)
        if m:
            cur = int(m.group(1), 16)
            out[cur] = m.group(2).strip()
        elif cur is not None and line.strip():
            out[cur] += "\n      " + line.strip()      # " (inlined by) ..."
    return out


def decode(rec, elf=DEFAULT_ELF, exe=None):
    """The record's addresses as source lines: pc, a0 (caller), the backtrace frames."""
    exe = find_addr2line(exe)
    pc, a0 = rec.num("pc"), rec.num("a0")
    caller = stack_pc(a0) if a0 else 0
    addrs = [a for a in [pc, caller] + rec.bt if a]
    elf_ok = None
    lines = {}
    if elf and Path(elf).exists():
        lines = addr2line(exe, elf, list(dict.fromkeys(addrs)))
        if rec.fields.get("elf") and rec.fields["elf"].strip("0"):
            elf_ok = elf_sha_prefix(elf) == rec.fields["elf"].lower()
    return {"elf": str(elf), "elf_matches": elf_ok, "addr2line": exe, "pc": lines.get(pc), "caller": lines.get(caller),
            "frames": [{"pc": "0x%08x" % a, "where": lines.get(a)} for a in rec.bt]}


def format_report(rec, dec):
    s = rec.summary()
    out = ["U1 panic record id=%s (start %s, panics since power-on %s, state %s)" % (s["id"], s["id"], s["panics"],
                                                                                      s["state"]),
           "  cause : %s (kind=%s cause=%s)" % (s["cause_name"], s["kind"], s["cause"]),
           "  why   : %s" % (s["why"] or "-"),
           "  where : task=%s core=%s stage=%s uptime=%s ms%s" % (
               s["task"], s["core"], s["stage"], s["uptime_ms"],
               " (before app_main: start id 0, the IDF startup)" if s["id"] == 0 else ""),
           "  regs  : pc=%s excvaddr=%s a0=%s sp=%s" % (s["pc"], s["excvaddr"], s["a0"], s["sp"]),
           "  pc    : %s" % (dec.get("pc") or "?"),
           "  caller: %s" % (dec.get("caller") or "?")]
    if dec.get("elf_matches") is True:
        out.append("  elf   : %s matches the record (%s)" % (dec["elf"], s["elf"]))
    if dec.get("elf_matches") is False:
        out.append("  WARNING: the ELF %s is not the firmware that panicked (record elf=%s)" % (dec["elf"], s["elf"]))
    out.append("  backtrace (%s frames, end=%s):" % (s["depth"], s["end"]))
    for i, fr in enumerate(dec.get("frames", [])):
        out.append("   #%-2d %s  %s" % (i, fr["pc"], fr["where"] or "?"))
    if not rec.complete:
        out.append("  INCOMPLETE: parts %s of %d" % (s["parts"], PARTS))
    return "\n".join(out)


# --- RTC layout ------------------------------------------------------------------------------------------------------

def _objdump(elf, exe):
    tool = (exe or "").replace("addr2line", "objdump")
    res = subprocess.run([tool, "-h", str(elf)], capture_output=True, text=True, timeout=60)
    secs = []
    for line in res.stdout.splitlines():
        p = line.split()
        if len(p) >= 4 and p[0].isdigit():
            secs.append((p[1], int(p[3], 16), int(p[2], 16)))       # name, vma, size
    return secs


def _symbol(elf, exe, name):
    tool = (exe or "").replace("addr2line", "nm")
    res = subprocess.run([tool, "-S", str(elf)], capture_output=True, text=True, timeout=60)
    for line in res.stdout.splitlines():
        p = line.split()
        if len(p) == 4 and p[3] == name:
            return int(p[0], 16), int(p[1], 16)
    return None


def rtc_check_ranges(keep, gap, updater_secs):
    """keep = (addr, size) of s_panic_keep; the part after the gap must miss every RTC slow section of the updater
    that holds bytes (loaded or reserved). Returns (ok, protected range, list of overlaps)."""
    lo, hi = keep[0] + gap, keep[0] + keep[1]
    hits = [(n, v, s) for n, v, s in updater_secs if s and 0x50000000 <= v < 0x50002000 and v < hi and v + s > lo]
    return not hits, (lo, hi), hits


def rtc_check(app=DEFAULT_ELF, updater=UPDATER_ELF, exe=None, gap=32):
    exe = find_addr2line(exe)
    keep = _symbol(app, exe, "s_panic_keep")
    if not keep:
        return {"ok": False, "error": "s_panic_keep not in %s" % app}
    ok, (lo, hi), hits = rtc_check_ranges(keep, gap, _objdump(updater, exe))
    return {"ok": ok, "record": ["0x%08x" % lo, "0x%08x" % hi], "overlaps": [
        {"section": n, "vma": "0x%08x" % v, "size": s} for n, v, s in hits], "app": str(app), "updater": str(updater)}


# --- sources ---------------------------------------------------------------------------------------------------------

def fetch_udplog(seconds, start, out_dir):
    """udplog.py of all boards into out_dir; with start, "app" to U1 when its updater waits. Returns (lines, info)."""
    out_dir.mkdir(parents=True, exist_ok=True)
    cmd = [sys.executable, str(HERE / "udplog.py"), "--seconds", str(seconds), "--board", "all", "--out",
           str(out_dir / "udplog")]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    info = {"udplog": cmd[1:], "started_app": None}
    if start:
        time.sleep(2.0)
        try:
            sys.path.insert(0, str(HERE))
            from s3_uart import Channel
            ch = Channel()
            st = ch.command("ota", timeout=0.5)
            if st.get("text") and "mode=updater" in st["text"]:
                info["started_app"] = ch.command("app", timeout=0.5).get("text")
            else:
                info["started_app"] = "not in the updater: %s" % ((st.get("text") or "no reply")[:120])
            ch.close()
        except OSError as e:
            info["started_app"] = "error: %s" % e
    out, _ = proc.communicate(timeout=seconds + 60)
    info["udplog_out"] = out.strip()[-600:]
    log = out_dir / "udplog" / "udplog.log"
    return (log.read_text(encoding="utf-8", errors="replace").splitlines() if log.exists() else []), info


def fetch_cmd():
    sys.path.insert(0, str(HERE))
    from s3_uart import Channel
    ch = Channel()
    try:
        r = ch.command("panic", timeout=0.6)
    finally:
        ch.close()
    return (r.get("text") or "").splitlines(), {"reply_status": r.get("status")}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("what", choices=["fetch", "cmd", "decode", "rtc-check"])
    ap.add_argument("files", nargs="*")
    ap.add_argument("--seconds", type=float, default=40.0)
    ap.add_argument("--start", action="store_true", help="fetch: send 'app' when U1 waits in its updater")
    ap.add_argument("--elf", default=str(DEFAULT_ELF))
    ap.add_argument("--app", default=str(DEFAULT_ELF))
    ap.add_argument("--updater", default=str(UPDATER_ELF))
    ap.add_argument("--addr2line")
    ap.add_argument("--out")
    ap.add_argument("--no-save", action="store_true")
    args = ap.parse_args(argv)
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(errors="replace")
        except (AttributeError, ValueError):
            pass

    if args.what == "rtc-check":
        res = rtc_check(args.app, args.updater, args.addr2line)
        print(json.dumps(res, indent=1))
        return 0 if res["ok"] else 1

    out_dir = Path(args.out) if args.out else RUNS / datetime.now().strftime("%Y%m%d-%H%M%S")
    info = {}
    try:
        if args.what == "fetch":
            lines, info = fetch_udplog(args.seconds, args.start, out_dir)
        elif args.what == "cmd":
            lines, info = fetch_cmd()
        else:
            lines = []
            for f in args.files:
                lines += Path(f).read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError as e:
        print("U3 not reachable: %s" % e)
        return 2

    recs = parse_lines(lines)
    report = {"what": args.what, "info": info, "records": []}
    texts = []
    for rec in recs:
        dec = decode(rec, args.elf, args.addr2line)
        report["records"].append({"record": rec.summary(), "decoded": dec})
        texts.append(format_report(rec, dec))
    text = "\n\n".join(texts) if texts else "no PANIC_REC lines found (%d lines read)" % len(lines)
    print(text)
    if not args.no_save:
        out_dir.mkdir(parents=True, exist_ok=True)
        (out_dir / "report.txt").write_text(text + "\n", encoding="utf-8")
        (out_dir / "report.json").write_text(json.dumps(report, indent=1), encoding="utf-8")
        (out_dir / "lines.txt").write_text("\n".join(l for l in lines if "PANIC_REC" in l) + "\n", encoding="utf-8")
        print("saved: %s" % out_dir)
    return 0 if any(r.complete for r in recs) else 1


if __name__ == "__main__":
    sys.exit(main())
