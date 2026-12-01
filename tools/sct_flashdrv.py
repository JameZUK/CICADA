#!/usr/bin/env python3
"""sct_flashdrv — the ONE SCT3258 baseband flash driver (System boot, contract probe, erase, WritFlash stream, verify).

Note: IT ERASES AND WRITES BASEBAND FLASH. It is a library: `benchctl run sctflash` (bench/recipes/sctflash.py) is the
only caller that touches a radio (R-B1). `tools/sct_doflash.py` builds the blocks from the vendor .hex and stages them;
this module streams them. `python3 sct_flashdrv.py --selftest` runs it against a fake SCT, including the fault cases it
must refuse (wired into `make gateselftests`).

WHY IT IS A MODULE. A driver kept as a string, copied to the lab and run there directly, is a bench action outside
benchctl (R-B1). Its gates are the proven ones (a full flash of 1166/1166 blocks, nak=0), plus two rules for the
console:
  * a block's verdict is read from its WHOLE result line: returning at the first "WFLASH " and testing that chunk for
    "-> ACK" scores a written block as a NAK when the result line is split across two USB reads.
  * after the raw stream Mon's prompt-sync flag is cleared (mon_client skips the resync after a command that ended at
    its prompt), so the next command resynchronises instead of reading the stream's tail.

SEQUENCE (RE'd from the vendor's C#)
  1  `sct boot 1`            BootFromSystem — the ONLY state that accepts flash commands (must report 17 01 / 17 0a)
  2  `sct send 00 93 00`     non-erasing contract probe, up to 10 tries (the probe is noisy; a miss is not a refusal)
  3  `sct eraseflash 0x<m>`  InitFlash(start, mode) — Note: THE ERASE; must positively ACK (ERASE-OK) before any block
  4  N x `sct wflash a n`    WritFlash; only "-> ACK" counts — NO-REPLY / BAD are failures, never passes
  5  `sct send 00 93 00`     InitFlash(end)
  6  boot 0 / 1 / 3          read each bank's version; leave it on bank 0
RECOVERY: erase mode 7 (EraseUserFlashNoVocode) leaves the System bank (V2.01.06PE) bootable, so a failed run is re-run
from step 1.
"""
import re
import time

VER_RE = re.compile(r"32 0[0-9a-f] ([0-9a-f ]+)\]")
RESULT_RE = re.compile(r"WFLASH addr=0x([0-9a-fA-F]{6}) len=(\d+)\s+-> (ACK|BAD|NO-REPLY)[^\n]*\n|WFLASH-TIMEOUT[^\n]*\n")


def read_until(m, pattern, secs):
    """Read the raw console until `pattern` (a str token or a compiled regex) is in the buffer -> (found, bytes)."""
    end, buf = time.time() + secs, bytearray()
    while time.time() < end:
        try:
            c = m.s.recv(4096)
        except Exception:
            c = b""
        if c:
            buf += c
            txt = buf.decode("ascii", "replace")
            if (pattern.search(txt) if hasattr(pattern, "search") else pattern in txt):
                return True, bytes(buf)
        else:
            time.sleep(0.005)
    return False, bytes(buf)


def sct_ver(m):
    """The running bank's Q_SW_VER string, or '(no reply)'."""
    s = m.cmd("sct send 0x23 0x32", read_secs=16, idle_gap=5) or ""
    mm = VER_RE.search(s)
    return bytes(int(x, 16) for x in mm.group(1).split()).decode("ascii", "replace") if mm else "(no reply)"


def flash(m, blocks, blob, erase_mode, erase_name="", log=print, progress_every=50):
    """Run the whole sequence on an open Mon `m`. blocks = [[addr24, offset_in_blob, len], ...].
    -> {"aborted": None|"boot1"|"probe"|"erase"|"writes"|"stream", "ok", "nak", "n", "secs", "naks", "ver": {bank: str}}"""
    res = {"aborted": None, "ok": 0, "nak": 0, "n": len(blocks), "secs": 0.0, "naks": [], "ver": {}}
    # 1 — BootFromSystem
    r = m.cmd("sct boot 1", read_secs=70, idle_gap=45) or ""
    hs = [l.strip()[-40:] for l in r.splitlines() if "->" in l]
    log("1  sct boot 1: %s" % (hs[-1] if hs else "(no handshake)"))
    if not any("17 01" in l or "17 0a" in l for l in r.splitlines()):
        log("ABORT: BootFromSystem did not report an app loaded")
        res["aborted"] = "boot1"; return res
    time.sleep(0.3)
    # 2 — the non-erasing contract probe, retried: the first command after `sct boot 1` often comes back as a truncated
    # echo (the probe has missed 2 of 3 on a radio that then flashed 1166/1166 with no NAK). It must still SEE a
    # contract.
    for attempt in range(10):
        p = m.cmd("sct send 00 93 00", read_secs=30, idle_gap=8) or ""
        reply = p.split("reply", 1)[1] if "reply" in p else ""
        log("2  probe 93 00 (try %d) -> %s" % (attempt, reply.strip()[:70]))
        if "no frame" not in reply and "93" in reply:
            break
        time.sleep(0.6)
    else:
        log("ABORT: flash-command contract not met; refusing to erase")
        res["aborted"] = "probe"; return res
    # 3 — THE ERASE, through the command that waits 20 s for the vendor ACK. `0x` is mandatory: the monitor reads a
    # leading 'd' as a decimal prefix, so a bare hex mode could name a different erase.
    log("3  ERASE: sct eraseflash 0x%x (%s)" % (erase_mode, erase_name))
    e = m.cmd("sct eraseflash 0x%x" % erase_mode, read_secs=40, idle_gap=25) or ""
    log("   " + " | ".join(l.strip() for l in e.splitlines() if "ERASE" in l))
    if "ERASE-OK" not in e:
        log("ABORT: erase did not ACK — refusing to stream blocks into a chip that is not ready")
        res["aborted"] = "erase"; return res
    time.sleep(0.5)
    # 4 — stream the blocks
    t0 = time.time()
    try:
        for i, (addr, off, ln) in enumerate(blocks):
            m.s.sendall(("sct wflash 0x%x 0x%x\n" % (addr, ln)).encode())
            got, tail = read_until(m, "WFLASH-READY", 10)
            if not got:
                log("ABORT at block %d/%d addr=0x%06x: no WFLASH-READY %r" % (i, len(blocks), addr, tail[-120:]))
                res["aborted"] = "stream"; break
            m.s.sendall(bytes(blob[off:off + ln]))
            got, tail = read_until(m, RESULT_RE, 30)          # the WHOLE result line, not its first chunk
            mm = RESULT_RE.search(tail.decode("ascii", "replace"))
            if got and mm and mm.group(3) == "ACK" and int(mm.group(1), 16) == addr:
                res["ok"] += 1
            else:
                res["nak"] += 1
                why = mm.group(0).strip()[:70] if mm else ("no result line" if not got else "?")
                res["naks"].append((addr, why))
                if res["nak"] <= 5:
                    log("   FAIL block %d addr=0x%06x: %s" % (i, addr, why))
                if res["nak"] >= 20 and res["ok"] == 0:
                    log("ABORT: first 20 blocks all failed — the SCT is not accepting writes")
                    res["aborted"] = "writes"; break
            if progress_every and i % progress_every == 0:
                log("   %d/%d  ok=%d nak=%d  %.0fs" % (i, len(blocks), res["ok"], res["nak"], time.time() - t0))
    finally:
        m._at_prompt = False                                   # the raw stream left no prompt proof: resync next
    res["secs"] = time.time() - t0
    log("4  blocks done: ok=%d nak=%d of %d  (%.0fs)" % (res["ok"], res["nak"], len(blocks), res["secs"]))
    # 5 — InitFlash end (always, even after an abort: it closes the vendor's sequence)
    f = m.cmd("sct send 00 93 00", read_secs=40, idle_gap=10) or ""
    log("5  InitFlash-END -> %s" % (f.split("reply", 1)[1] if "reply" in f else f).strip()[:80])
    # 6 — what each bank now says; end on bank 0
    for bank in ("0", "1", "3"):
        m.cmd("sct boot %s" % bank, read_secs=70, idle_gap=45); time.sleep(1.0 if bank == "0" else 0.8)
        res["ver"][bank] = sct_ver(m)
        log("6  boot %s SW = %s" % (bank, res["ver"][bank]))
    m.cmd("sct boot 0", read_secs=70, idle_gap=45)
    if res["naks"]:
        log("NAK addresses (first 20): %s" % ["0x%06x" % a for a, _ in res["naks"][:20]])
    return res


# ===================== selftest: a fake SCT console, and the faults the driver must refuse =====================
class _FakeSock:
    def __init__(self, sct):
        self.sct, self.out = sct, bytearray()
    def sendall(self, b):
        self.sct.raw(bytes(b))
    def recv(self, n):
        if not self.sct.pending:
            return b""
        c = self.sct.pending.pop(0)
        return c


class _FakeSct:
    """Enough of the monitor's SCT flash commands to drive flash(). `fault` names the one thing that goes wrong."""
    def __init__(self, fault=None):
        self.fault, self.pending, self.erased, self.cmds, self.writes = fault, [], False, [], 0
        self.want, self.cur = 0, None
        self.bank = "0"
        self.s = _FakeSock(self)
        self._at_prompt = True

    def cmd(self, c, read_secs=0, idle_gap=0):
        self.cmds.append(c)
        if c.startswith("sct boot "):
            self.bank = c.split()[2]
            if self.fault == "boot1" and self.bank == "1":
                return "SCT boot: mode 1 ...\n  -> no 17 xx handshake (timeout)\n"
            return "SCT boot: mode %s ...\n  -> 17 01: APP LOADED, SCT running\n" % self.bank
        if c == "sct send 00 93 00":
            if self.fault == "probe":
                return "sent; reply (no frame)\n"
            return "sent; reply [00 00 00 00 00 00 93 00]\n"
        if c.startswith("sct eraseflash"):
            if self.fault == "erase":
                return "ERASE: 93 0f  (waiting up to 20s for the ACK)\nERASE-NO-REPLY (20s) — do NOT stream blocks after this\n"
            self.erased = True
            return "ERASE: 93 0f  (waiting up to 20s for the ACK)\nERASE-OK [93 00]\n"
        if c == "sct send 0x23 0x32":
            v = {"0": "V2.01.07BA", "1": "V2.01.06PE", "3": "V2.01.07PV"}[self.bank]
            return "reply [32 0%d %s]\n" % (len(v) % 10, " ".join("%02x" % ord(ch) for ch in v))
        return ""

    def raw(self, b):
        if self.cur is None:
            line = b.decode()
            assert line.startswith("sct wflash "), line
            _, _, a, n = line.split()
            self.cur, self.want, self.got = int(a, 16), int(n, 16), bytearray()
            self.pending.append(("WFLASH-READY %d\n" % self.want).encode())
            return
        self.got += b
        if len(self.got) < self.want:
            return
        self.writes += 1
        a, n = self.cur, self.want
        self.cur = None
        verdict = "ACK [00 ]"
        if self.fault == "allfail" or (self.fault == "noreply1" and self.writes == 3):
            verdict = "NO-REPLY"
        line = "WFLASH addr=0x%06x len=%d  -> %s\n> " % (a, n, verdict)
        if self.fault == "split":                               # the result line arrives in two USB reads
            k = line.index("-> ")
            self.pending += [line[:k].encode(), line[k:].encode()]
        else:
            self.pending.append(line.encode())


def _selftest():
    blocks = [[0x010000 + 0xff * i, 0xff * i, 0xff] for i in range(30)]
    blob = bytes(range(256)) * 30
    quiet = lambda *_: None
    fails = []

    def check(name, cond):
        if not cond:
            fails.append(name)

    sct = _FakeSct(); r = flash(sct, blocks, blob, 7, "EraseUserFlashNoVocode", log=quiet)
    check("happy: all 30 blocks ACKed", r["aborted"] is None and r["ok"] == 30 and r["nak"] == 0)
    check("happy: bank 0 reads 07BA", r["ver"].get("0") == "V2.01.07BA")
    check("happy: ends on bank 0", sct.cmds[-1] == "sct boot 0")
    check("happy: prompt flag cleared after the raw stream", sct._at_prompt is False)

    sct = _FakeSct("split"); r = flash(sct, blocks, blob, 7, log=quiet)
    check("split result line still counts as ACK (the August reader scored it a NAK)", r["ok"] == 30 and r["nak"] == 0)

    sct = _FakeSct("boot1"); r = flash(sct, blocks, blob, 7, log=quiet)
    check("no System boot -> abort before any probe or erase",
          r["aborted"] == "boot1" and not any(c.startswith("sct eraseflash") or "93 00" in c for c in sct.cmds))

    sct = _FakeSct("probe"); r = flash(sct, blocks, blob, 7, log=quiet)
    check("no contract -> abort, NOTHING erased", r["aborted"] == "probe" and not sct.erased
          and not any(c.startswith("sct eraseflash") for c in sct.cmds))

    sct = _FakeSct("erase"); r = flash(sct, blocks, blob, 7, log=quiet)
    check("erase not ACKed -> abort, NO block streamed", r["aborted"] == "erase" and sct.writes == 0)

    sct = _FakeSct("noreply1"); r = flash(sct, blocks, blob, 7, log=quiet)
    check("a NO-REPLY block is a failure, never a pass", r["ok"] == 29 and r["nak"] == 1 and r["naks"][0][0] == blocks[2][0])

    sct = _FakeSct("allfail"); r = flash(sct, blocks, blob, 7, log=quiet)
    check("20 failed blocks and none written -> abort", r["aborted"] == "writes" and r["ok"] == 0 and r["nak"] == 20)

    sct = _FakeSct(); r = flash(sct, blocks, blob, 0xd, log=quiet)
    check("the erase mode is sent with an explicit 0x prefix", "sct eraseflash 0xd" in sct.cmds)

    if fails:
        print("sct_flashdrv --selftest FAILED: " + "; ".join(fails))
        return 1
    print("sct_flashdrv --selftest OK (happy path, split result line, 6 fault cases refused)")
    return 0


if __name__ == "__main__":
    import sys
    if "--selftest" in sys.argv:
        sys.exit(_selftest())
    print(__doc__)
    sys.exit(2)
