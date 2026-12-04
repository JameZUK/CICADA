"""nandbackup — READ-ONLY whole-chip backup of a radio's SPI-NAND (codeplug, settings, identity, factory cal), verified twice.

Why: the backup is what lets a radio's codeplug be restored to as-it-was once this firmware keeps its settings on the
NAND, and every radio's stock NAND must be backed up before that happens. `caldump` reads ONE cal blob through `flash
nread` (512 B, hex rows, BBT-remapped) and `read_codeplug.py` speaks stock's CPS protocol, which only stock firmware
answers; neither can image a chip, so this is the one tool that does (R-S5).
One implementation: every command, check and verdict below is firmware/tools/nandlib.py (backup, arm, verify), shared
with the stand-alone user tool firmware/tools/nandtool.py; this recipe is the bench's transport (benchctl.mon, the run
dir, the run records) and its arguments. On the bench host deploy.sh ships nandlib.py beside benchctl.py.

WHAT. The radio's `flash backup <block> <n>` streams PHYSICAL pages (no bad-block remap: the image is the chip, so a
restore can put any block back where it came from), the 2048-B main area of each, every page that is not erased-and-clean
as `P <page> <status> <base64>`, a `B <block> <data pages>` line per block and an `NBEND ... crc=` line with the MCU CRC
unit's CRC-32 of every page in order (protocol v2; the CRC unit replaces a SHA-256 computed in software, which cost
5.5 ms a page; nandlib.gd32_crc() is the unit's definition, checked against a bit-by-bit model there).
Per chunk this recipe:
  1. rebuilds the chunk (0xFF for every page not sent) and checks the header, every block's line and count, page order,
     line lengths and the radio's CRC against its own — a corrupted, dropped or duplicated line cannot pass;
  2. runs `flash bkhash` over the same blocks — a SECOND PHYSICAL READ, checked on the radio — and requires the same CRC;
  3. reads the chunk again (up to TRIES) when either check fails, and stops the run if it never agrees.
The CRC answers "did both reads and the wire carry the same bytes" (non-adversarial errors); the IMAGE's identity is the
host's SHA-256 in the manifest.
The radio's chip size comes from its JEDEC id (98/C2 = 1 Gbit, 98/EB = 2 Gbit); the firmware refuses a part it does not
know rather than guess. Notation: every number on the wire is HEX (R-M5); `chunk=` and `blocks=` are hex too.

OUTPUT (run dir): nand_<id>.bin (the raw image), nand_<id>.json (manifest: radio, build, UID, JEDEC, per-chunk hashes of
both reads, non-zero page statuses, blocks marked bad (the whole block reads 0x00 — datasheet 6.6, nandlib.bad_marked()), the stock bad-block table
parsed from block 0, whole-image SHA-256) and nand_<id>.bin.zst when zstd is on the bench host. Copy all three off it.

ARM: no NAND write until this recipe (or nandtool) has verified the image and armed the radio.
The firmware's NAND writer (flash.inc.c, the settings store's only way to program or erase) refuses every write until the
radio carries an ARM RECORD. `arm=1` writes it — through `nv arm <crc>`, where <crc> is nandlib.fingerprint(): the CRC
over block 0 (stock's bad-block table) and blocks 376..383 (cal A/B, identity A/B, Cal-2) OF THE VERIFIED IMAGE. The radio
recomputes it from its own chip and refuses on any difference — so the record says "a verified backup of THIS chip, as it
is now, exists". Before the real arm the recipe sends the WRONG fingerprint (fp ^ 1) and requires a refusal that leaves
the armed state unchanged: the control, every run.
  arm=1              back up the whole chip (as above), then arm from that image (only if the run is COMPLETE)
  arm=1 image=<p>    arm from an image a previous run verified: <p> = its nand_<id>.bin or .bin.zst on the bench host
                     (relative to the bench directory, or absolute); its nand_<id>.json must sit beside it, say
                     complete, and name this radio, JEDEC and UID; the image must hash to the manifest's sha256_image.
                     No chip read but the fingerprint.
VERIFY (`verify=1 image=<p>`): "nothing outside the store changed" — `flash bkhash` over every block OUTSIDE the store
region (the region is what the radio's `nv` says: first= n=, DECIMAL) and each chunk's CRC compared with the image's;
a mismatch is re-read up to TRIES times and counts only if every read disagrees. The region's own blocks are read and
reported (same as the image / changed), never failed: the store writes there by design.
The recipe itself never writes the NAND. `arm=1` writes one INTERNAL flash page (the arm record, NVK_ADDR) on the radio.
After a successful arm, a radio whose store refused writes before it (`nv store` unarmed=N: a first boot's channel list,
its saved config — the radio retries none of them) is rebooted once, and the store must then show no refused write
(nandlib.finish_setup, #113). Nothing is keyed.
Args: who=tx|rx (one radio per run)  chunk=40 (hex blocks per call)  blocks=<hex> (stop after this many blocks — a timing
      probe; default the whole chip)  first=0 (hex first block)  arm=1  verify=1  image=<path>
"""
import os, sys, shutil, subprocess, tempfile

_HERE = os.path.dirname(os.path.abspath(__file__))
_UP = os.path.dirname(_HERE)
# nandlib: beside benchctl on the bench host (deploy.sh), firmware/tools in the repository — before bench/, whose
# mon_client.py is an old copy (the bench host's own copy sits beside benchctl and is current)
sys.path[:0] = [_HERE, os.path.join(_UP, "..", "firmware", "tools"), _UP]
import nandlib as L

RX_REQUIRED = False
NO_PREFLIGHT = True          # a console read of the NAND; nothing is keyed or tuned


def run(ctx, args):
    import benchctl as B
    import benchlib as BL
    who = str(args.get("who", "")).lower()
    if who not in ("tx", "rx"):
        ctx.log("nandbackup: who=tx|rx — one radio per run")
        return 1
    sid = BL.tx_id() if who == "tx" else BL.rx_id()
    radio = L.ViaMon(B.mon, sid)
    chunk = int(str(args.get("chunk", "40")), 16)
    first0 = int(str(args.get("first", "0")), 16)
    info = L.identify(radio)
    if info["mfr"] is None:
        ctx.log("nandbackup: `flash id` did not answer with a NAND id (%s) — VOID" % " ".join(info["flash_id_text"].split())[:80])
        return 1
    total = info["total"]
    if not total:
        ctx.log("nandbackup: NAND %s/%s is not a part we know the size of — refusing to guess" % (info["mfr"], info["dev"]))
        return 1
    last = total if "blocks" not in args else min(total, first0 + int(str(args["blocks"]), 16))
    arm, verify, image = str(args.get("arm", "0")) == "1", str(args.get("verify", "0")) == "1", args.get("image")
    if verify and not image:
        ctx.log("nandbackup: verify=1 needs image=<the verified nand_%s.bin[.zst]>" % sid)
        return 1
    if image:
        if not (arm or verify):
            ctx.log("nandbackup: image= is for arm=1 / verify=1"); return 1
        path = image if os.path.isabs(image) else os.path.join(B.HOME, image)      # relative to the bench directory
        try:
            img, iman = L.load_image(path, sid, info["uid"], info["jedec"])
        except ValueError as e:
            ctx.log("nandbackup: image %s REFUSED: %s" % (image, e)); return 1
        ctx.log("nandbackup %s: image %s verified against its manifest (sha256 %s, taken on %s)"
                % (sid, image, iman["sha256_image"][:16], iman.get("build")))
        rc = _arm(ctx, radio, sid, img) if arm else 0
        if rc == 0 and verify:
            rc, rec = L.verify(radio, img, chunk, ctx.log, sid)
            if rec is not None:
                ctx.record(rx_required=False, action="nandverify", relayed=1, **rec)
        return rc
    ctx.log("nandbackup %s (%s): NAND %s/%s = %d blocks (%d MB); reading blocks 0x%x..0x%x, 0x%x per call, each verified twice"
            % (who, sid, info["mfr"], info["dev"], total, total * L.BLOCK >> 20, first0, last - 1, chunk))
    img_path = ctx.artifact("nand_%s.bin" % sid)
    man = L.new_manifest(sid, who, info, first0, last)
    img, done = L.backup(radio, ctx.log, img_path, ctx.artifact("nand_%s.json" % sid), man, chunk)
    if done and shutil.which("zstd"):
        subprocess.run(["zstd", "-q", "-19", "-f", "-k", img_path], check=False)
        ctx.log("  compressed copy: %s.zst" % os.path.basename(img_path))
    ctx.record(rx_required=False, action="nandbackup", relayed=1, verified=done,
               note="read-only whole-NAND image, every chunk read twice + CRC-32 on both ends, SHA-256 of the image")
    if not done:
        return 1
    if arm:
        if not man["complete"]:
            ctx.log("nandbackup: arm=1 needs a COMPLETE image (first=0, no blocks=) — not arming"); return 1
        return _arm(ctx, radio, sid, img)
    return 0


def _arm(ctx, radio, sid, img):
    """nandlib.arm (the wrong fingerprint first, then the right one) and its run record; then nandlib.finish_setup (#113):
    a radio that had writes refused before the arm is rebooted once so its first-boot setup saves, and checked after."""
    rc, rec = L.arm(radio, img, ctx.log, sid)
    if rec is not None:
        ctx.record(rx_required=False, action="nandarm", relayed=1, **rec)
    if rc == 0:
        rc, _radio = L.finish_setup(radio, lambda: radio if _reboot_radio(ctx, sid) else None, ctx.log, sid,
                                    rec.get("unarmed"))
    return rc


def _reboot_radio(ctx, sid):
    """The bench's one reboot (_common.reboot: waits for the radio back on USB, puts it back on the bench channel). True =
    it came back. (The selftest replaces this with the simulated radio's `reset`.)"""
    import _common as C
    try:
        C.reboot(sid, ctx)
        return True
    except Exception as e:
        ctx.log("  reboot %s: %s" % (sid, e))
        return False


def _selftest():
    """The recipe's glue over nandlib (whose own --selftest proves the protocol): run() against nandlib.SimRadio through a
    stub benchctl / benchlib — a whole-chip backup with arm=1 (both run records, the manifest, the image = the chip),
    arm=1 image= and verify=1 image= from that image, and the refusals that are this recipe's own (an image of another
    radio, arm=1 on a partial read, verify=1 without image=, a radio that arms on a wrong fingerprint)."""
    import json, types
    bad = []

    class Ctx:
        def __init__(self, d): self.d, self.logs, self.recs = d, [], []
        def log(self, m): self.logs.append(m)
        def artifact(self, n): return os.path.join(self.d, n)
        def record(self, **kw): self.recs.append(kw)

    def run_on(sim, args, d):
        global _reboot_radio
        sys.modules["benchctl"] = types.SimpleNamespace(mon=lambda sid, c, read_secs=12, idle_gap=None: sim.cmd(c, read_secs, idle_gap))
        sys.modules["benchlib"] = types.SimpleNamespace(tx_id=lambda: sim.tag, rx_id=lambda: "e5f6a7b8")
        keep_reboot = _reboot_radio
        # the simulated reset; a radio that ignores it did not reboot (as _common.reboot's uptime check would find)
        _reboot_radio = lambda ctx, sid: (sim.cmd("reset"), not sim.faults.get("reset_ignored"))[1]
        ctx = Ctx(d)
        try:
            return run(ctx, args), ctx
        finally:
            _reboot_radio = keep_reboot
            for k in ("benchctl", "benchlib"):
                sys.modules.pop(k, None)

    which = shutil.which
    shutil.which = lambda n: None if n == "zstd" else which(n)   # no 128 MB zstd -19 in a build
    try:
        with tempfile.TemporaryDirectory() as td:
            sim = L.SimRadio()
            rc, ctx = run_on(sim, {"who": "tx", "arm": "1", "chunk": "100"}, td)
            acts = [(r["action"], r["verified"]) for r in ctx.recs]
            img = os.path.join(td, "nand_%s.bin" % sim.tag)
            if rc or acts != [("nandbackup", True), ("nandarm", True)] or not sim.armed:
                bad.append("backup arm=1: rc=%s records=%s armed=%s" % (rc, acts, sim.armed))
            if open(img, "rb").read() != sim.chip or not json.load(open(img[:-4] + ".json")).get("complete"):
                bad.append("backup arm=1: the image is not the chip, or the manifest is not complete")
            if not any(l.startswith("nandbackup tx (%s): NAND 98/c2 = 1024 blocks (128 MB)" % sim.tag) for l in ctx.logs):
                bad.append("the opening log line changed")
            sim = L.SimRadio()
            rc, ctx = run_on(sim, {"who": "tx", "arm": "1", "image": img}, td)
            if rc or [r["action"] for r in ctx.recs] != ["nandarm"] or sim.epoch != 0:
                bad.append("arm=1 image=: rc=%s records=%s epoch=%d (no write was refused: no reboot)" % (rc, ctx.recs, sim.epoch))
            sim = L.SimRadio(faults={"pre_arm_writes": 12})          # #113: the store refused the first boot's writes
            rc, ctx = run_on(sim, {"who": "tx", "arm": "1", "image": img}, td)
            if rc or sim.epoch != 1 or sim.unarmed or ctx.recs[-1].get("unarmed") != 12 or not any("setup saved" in l for l in ctx.logs):
                bad.append("arm=1 after refused writes: rc=%s epoch=%d record=%s (#113)" % (rc, sim.epoch, ctx.recs[-1:]))
            for flt, what in (({"pre_arm_writes": 12, "store_refuses": 3}, "a store still refusing after the reboot"),
                              ({"pre_arm_writes": 12, "reset_ignored": 1}, "a reboot that did not happen")):
                rc, ctx = run_on(L.SimRadio(faults=flt), {"who": "tx", "arm": "1", "image": img}, td)
                if rc == 0:
                    bad.append("NOT caught (#113): %s" % what)
            sim = L.SimRadio(); sim.chip[1022 * L.BLOCK] = 0x00     # the store wrote: verify still passes
            rc, ctx = run_on(sim, {"who": "tx", "verify": "1", "image": img, "chunk": "100"}, td)
            if rc or ctx.recs[-1]["action"] != "nandverify" or ctx.recs[-1]["checked"] != 1020:
                bad.append("verify=1 image=: rc=%s records=%s" % (rc, ctx.recs))
            for name, sim, args, why in (
                    ("another radio's image", L.SimRadio(), {"who": "rx", "arm": "1", "image": img}, "REFUSED"),
                    ("arm=1 on a partial read", L.SimRadio(), {"who": "tx", "arm": "1", "blocks": "2"}, "needs a COMPLETE image"),
                    ("verify=1 without image=", L.SimRadio(), {"who": "tx", "verify": "1"}, "needs image="),
                    ("a radio that arms on a wrong fingerprint", L.SimRadio(faults={"arm_any": 1}),
                     {"who": "tx", "arm": "1", "image": img}, "CONTROL FAILED")):
                rc, ctx = run_on(sim, args, tempfile.mkdtemp(dir=td))   # its own run dir: a partial read must not replace img
                if rc == 0 or not any(why in l for l in ctx.logs) or sim.armed and "arm_any" not in sim.faults:
                    bad.append("NOT refused: %s (rc=%s)" % (name, rc))
    finally:
        shutil.which = which
    print("nandbackup selftest:", "PASSED (backup + arm + verify on a simulated radio through run(); 4 refusals; #113 reboot after refused writes + 2 faults)"
          if not bad else "FAILED %s" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(_selftest() if "--selftest" in sys.argv else 0)
