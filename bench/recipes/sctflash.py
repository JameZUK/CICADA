"""sctflash — upgrade a radio's SCT3258 baseband image through benchctl: probe=1 proves the radio is quiet; yes_erase=1 ERASES + writes + verifies.

Warning: yes_erase=1 ERASES BASEBAND FLASH. Every use is a deliberate decision by the person running the bench
(sctrecover's rule).

Why: the SCT must read V2.01.07BA before any measurement (R-B6; 05NJ emits no field 0x77 and has no encrypted-voice
relay), and preflight refuses every other version, so a radio that arrives on 05NJ cannot be provisioned or measured
at all. tools/sct_doflash.py <hex> BUILDS + STAGES the blocks (the vendor .hex is not in the repository) into the
bench host's staging directory (STAGE: <name>.json + .bin); tools/sct_flashdrv.py is the ONE driver (its
fault-injected selftest runs in `make gateselftests`); this recipe is the only thing that runs it on a radio (R-B1).

Why the radio goes to MODE_OFF first: with the radio in DMR and armed, `sct boot 1` starts a new SCT lifetime and
boot_arm_service()'s generation guard queues a re-arm that RELOADS bank 0 (sct_boot(0)) whenever no console command
owns the radio, i.e. in the gaps between the ~1,166 block commands. boot_arm_service reloads whenever sct_boot's latch
says a non-operational bank is loaded, so this reload does happen in DMR. `hw mode off` (mon_set_mode: RAM only,
g_mode_armed = 0, nothing saved) takes the radio out of every DMR / analog service path; background time sync is
paused (its replies key the PA and use the SCT) and FH is cleared. probe=1 PROVES that state without erasing anything:
`sct boot 1` (the version must CHANGE from the user bank's to the System bank's, so the instrument can see a bank
change), an idle window, then the version again; unchanged means nothing reloaded the chip behind the console. The
radio is rebooted afterwards either way (the boot path re-arms DMR). PASS (exit 0): the probe saw no reload and the
version came back unchanged; or the flash finished with no NAK and the SCT reads benchlib.SCT_REQUIRED.

Args: who=tx|rx (required: the bench role that holds the radio)
      probe=1                   the non-destructive quiet check only
      image=<name> yes_erase=1  flash STAGE/<name>.json + .bin, reboot, and require benchlib.SCT_REQUIRED
      idle=<s>                  probe idle window, DECIMAL seconds (default 20)
NEVER keys the PA (PA safety is the teardown's, as every run).
"""
import json
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _common as C
import benchctl as B
import benchlib as BL

RX_REQUIRED = False
NO_PREFLIGHT = True          # preflight REFUSES the very radio this exists to fix (its SCT is not SCT_REQUIRED)
STAGE = os.path.join(B.HOME, "sctflash")   # <bench directory>/sctflash: where tools/sct_doflash.py stages the blocks


def quiet(ctx, m, sid):
    """Time sync paused, FH cleared, MODE_OFF — each confirmed by the radio. -> True when all three hold."""
    if not B.ts_quiet(m, ctx.log, "sctflash", sid):
        return False
    if not B.fh_clear_home(m, ctx.log, "sctflash", sid):
        return False
    r = " ".join((m.cmd("hw mode off", read_secs=40, idle_gap=10) or "").split())
    s = " ".join((m.cmd("hw status", read_secs=10) or "").split())
    ok = "hw mode -> OFF" in r and re.search(r"\bmode=OFF\b", s) is not None
    ctx.log("  %s: hw mode off -> %s" % (sid, "MODE_OFF confirmed (`hw status` mode=OFF)" if ok
                                      else "NOT confirmed (%s | %s)" % (r[:60], s[:60])))
    return ok


def probe(ctx, m, sid, idle_s):
    """The non-destructive proof that nothing reboots the SCT behind the console in MODE_OFF. -> True on PASS."""
    user = BL.sct_version(m)
    r = m.cmd("sct boot 1", read_secs=70, idle_gap=45) or ""
    booted = any("17 01" in l or "17 0a" in l for l in r.splitlines())
    sys1 = BL.sct_version(m)
    ctx.log("  %s: user bank %s -> `sct boot 1` %s -> System bank %s" % (sid, user, "loaded" if booted else "NO HANDSHAKE",
                                                                         sys1))
    if not booted or sys1 is None or sys1 == user:
        ctx.log("  ❌ the bank change is not visible (boot %s, %s -> %s): the instrument cannot see a reload — no verdict"
                % ("ok" if booted else "failed", user, sys1))
        return False
    ctx.log("  %s: idle %d s in MODE_OFF on the System bank (no console command owns the radio meanwhile)" % (sid, idle_s))
    time.sleep(idle_s)
    after = BL.sct_version(m)
    ok = after == sys1
    ctx.log("  %s %s: after the idle window the SCT reads %s (%s)" % ("✅" if ok else "❌", sid, after,
            "still the System bank — nothing reloaded it" if ok else "IT MOVED — a background path reloaded the chip"))
    return ok


def run(ctx, args):
    from mon_client import Mon
    import sct_flashdrv as D
    who = args.get("who", "")
    if who not in ("tx", "rx"):
        ctx.log("sctflash: who=tx|rx is required (the bench role that holds the radio)")
        return 1
    sid = B.TX_ID if who == "tx" else B.RX_ID
    do_probe = args.get("probe", "0") == "1"
    image = args.get("image", "")
    if not do_probe and not (image and args.get("yes_erase", "0") == "1"):
        ctx.log("sctflash: REFUSING — pass probe=1 (non-destructive), or image=<name> yes_erase=1 (ERASES the SCT flash)")
        return 1
    if not do_probe:
        jp, bp = os.path.join(STAGE, image + ".json"), os.path.join(STAGE, image + ".bin")
        if not (os.path.isfile(jp) and os.path.isfile(bp)):
            ctx.log("sctflash: image %s is not staged (%s / .bin) — run tools/sct_doflash.py <hex> on the dev box" % (image, jp))
            return 1
        meta, blob = json.load(open(jp)), open(bp, "rb").read()
        import hashlib
        if hashlib.sha256(blob).hexdigest() != meta.get("blob_sha256") or len(blob) != meta.get("bytes"):
            ctx.log("sctflash: REFUSING — %s.bin does not match its manifest (sha256/size)" % image)
            return 1
        ctx.log("sctflash: %s = %s, %d blocks, %d B, erase mode %d (%s)" % (image, meta["source"], len(meta["blocks"]),
                len(blob), meta["erase_mode"], meta["erase_name"]))
    m = Mon(B.port_wait(sid))
    before = BL.sct_version(m)
    ctx.log("sctflash %s (%s): SCT reads %s before; %s" % (who, sid, before,
            "PROBE (no erase)" if do_probe else "FLASH %s" % image))
    if not quiet(ctx, m, sid):
        ctx.log("  ⛔ the radio could not be put in the quiet state — nothing was erased")
        C.reboot(sid, ctx)
        return 1
    if do_probe:
        ok = probe(ctx, m, sid, int(args.get("idle", "20")))
        m.close()
        C.reboot(sid, ctx)
        back = BL.sct_version(Mon(B.port_wait(sid)))
        ctx.log("  after the reboot the SCT reads %s (%s)" % (back, "as before" if back == before else "CHANGED from %s" % before))
        ctx.record(rx_required=False, action="sctflash-probe", relayed=0, verified=ok and back == before,
                   note="probe %s; %s -> %s" % ("PASS" if ok else "FAIL", before, back))
        return 0 if ok and back == before else 1
    res = D.flash(m, meta["blocks"], blob, meta["erase_mode"], meta["erase_name"], log=ctx.log)
    m.close()
    with open(ctx.artifact("sctflash_%s.json" % sid), "w") as f:
        json.dump(dict(res, naks=[["0x%06x" % a, w] for a, w in res["naks"]], image=image, before=before), f, indent=1)
    C.reboot(sid, ctx)
    after = BL.sct_version(Mon(B.port_wait(sid)))
    ok = res["aborted"] is None and res["nak"] == 0 and after == BL.SCT_REQUIRED
    ctx.log("%s sctflash %s: %s -> %s; blocks ok=%d nak=%d of %d (%.0f s)%s" % (
        "✅" if ok else "❌", sid, before, after, res["ok"], res["nak"], res["n"], res["secs"],
        "" if res["aborted"] is None else "; ABORTED at %s (the System bank stays bootable: re-run)" % res["aborted"]))
    ctx.record(rx_required=False, action="sctflash", relayed=res["ok"], verified=ok,
               note="%s: %s -> %s, ok=%d nak=%d/%d" % (image, before, after, res["ok"], res["nak"], res["n"]))
    return 0 if ok else 1
