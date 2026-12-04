"""provision — set BOTH radios to DMR + AES on 440.000 MHz and make it survive a reboot.

Why: both radios configured for DMR AES on 440.000, so they can be tested radio to radio.

This is a PROVISIONING recipe, not a test. Everything it writes is persisted with `cfg save` (the NAND settings store)
and then PROVED by rebooting and reading it back: a `cfg save` that printed "saved" is not a radio that comes up
configured.

WHY THE SEED IS SET, AND WHY IT IS THE SAME ON BOTH. AES here is derived from a shared root seed:
two radios with different seeds will key, transmit and receive perfectly and decode nothing, which
looks exactly like a broken radio. So the seed is part of "configure for radio-to-radio", not an
extra. It is benchlib.SEED, imported rather than retyped: a second copy of a key constant is a
second thing to get wrong (R-S1).
Warning: do NOT import it from oracle_prefill. That file is a SCRIPT, not a module: `from oracle_prefill import SEED`
executes its module level, which OPENS BOTH RADIOS and runs a keying experiment. benchlib is safe to import.
Note: it is a BENCH seed (the radio stores it sealed). It is not a secret and must never be used as one.

WHY MODE IS SET BY A BRIEF RX. There is no standalone `mode` command — g_mode becomes MODE_DMR as a
side effect of entering the DMR driver. `dmr2 rx` enters it and does NOT key the PA, so a 2 s RX is
the cheapest honest way to put the radio in DMR before saving (mode_dmr.inc.c: the RX teardown does not put g_mode
back).

TX safety / licensing: this recipe NEVER KEYS; it tunes, arms RX and writes flash. The radios it
leaves behind are armed for ENCRYPTED DMR, and encrypted emissions must go into a dummy load (charter
+ FCC Part 97); the bench is already set up that way, but a radio carried off this bench is not.

Note: colour code is not an argument. There is no `dmr2 cc`: g_dmr_cc defaults to 1 on both radios, rides the same
saved struct, and `dmr2 rx` takes its CC from it. A `cc=` option would send an unknown subcommand that the monitor
silently swallows, so the recipe would report success while changing nothing. It verifies that the two radios AGREE
on the colour code instead, which is the property that actually matters.

Also written: the v3 role (TX radio 0, RX radio 1) and, with vlow_*=, the Very Low APC. Exit 1 when a setting could
not be established, the save failed, or the reboot read-back disagrees.

Args: who=tx|rx|both (default both)   freq=<kHz> (default 440000)
      vlow_tx=<apc> vlow_rx=<apc> (DECIMAL) — persist each radio's MEASURED Very Low APC (`rf vlow`), reboot-verified

THE CHANNEL LIST, a mode of its own: with either argument below NOTHING ELSE runs (no seed, role,
frequency or Very Low step), so a paired seed is never overwritten by the bench seed.
      chans_export=1   write each radio's channels to <run>/chans_<radio>.json (_chanconf's JSON; the radio is not changed)
      chans=<json>     make each radio's channel list EXACTLY the file's: a slot the file has is created (`chan new`) and
                       set whole (`chan set`, `chan name`); a slot the file lacks is DELETED; then the slot in use,
                       `cfg save`, a read-back of every slot, a reboot and the read-back again. The radio's list before
                       any change is written to <run>/chans_before_<radio>.json first — that file is the way back.
                       The file is an export (any radio's: a channel list is portable) or a settings snapshot
                       (bench/snapshots/, deployed beside benchctl as snapshots/), whose entry is chosen by the radio's
                       own DMR ID (`dmrid`). A relative path is looked up as given, then under the bench directory.
                       The JSON's "slot" is the STORAGE slot (0..63); the console and this log speak the channel
                       NUMBER (slot + 1, as on the screen). A 0-based firmware (it lists channel 0) is refused.

THE MAIN SCREEN'S FONT TABLES, a mode of its own, like the channels (nothing else runs):
      font=1           erase each radio's font window (`font erase`, MCU flash 0x080F8000, 32 KB — font.inc.c), stream the
                       committed assets/cicada_a.fnt (deploy.sh ships it from assets/fonts/ to the bench host) in
                       40-byte `font w` lines, `font commit`, then REBOOT and read `font` back: the radio must report OK
                       with the file's CRC.
                       Without the tables the screen draws its 5x7 fallback; a stock-firmware flash wipes them, so this is
                       re-run after one. Never keys; refused by the firmware while the PA is live or a call is up.
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
# nandlib (the font load, shared with nandtool.py): beside benchctl on the bench host (deploy.sh), firmware/tools in the repo
sys.path.append(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "..", "firmware", "tools"))
import _common as C
import benchctl as B
import benchlib as BL
import _chanconf as CC                   # the ONE `chan get` reader / `chan set` builder (pure, host-tested)
import nandlib as L                      # the ONE font-load sequence (font_load / font_confirm), shared with nandtool.py
import json

SEED = BL.SEED                           # the ONE shared root seed (see the warning above)

RX_REQUIRED = False        # no RF measurement, no PA — this tunes, arms RX and writes flash
KEEP_TIMESYNC = True   # persists the radios' settings (`cfg save`), the time sync among them



def _vlow_echo_says(echo, lead, v):
    """Does `rf vlow`'s echo carry APC `v` (an int) after `lead` ("APC=" / "(set ")? An older firmware prints it DECIMAL
    ("APC=68"); put_apc prints BOTH bases ("APC=0x44(68)"). Either is accepted, so a radio on either build reads right,
    never a bare number that could be taken for the other base (R-M5)."""
    return ("%s%d" % (lead, v)) in echo or ("%s0x%02x(%d)" % (lead, v, v)) in echo

def field(name, txt):
    m = re.search(r"\b%s=(\S+)" % re.escape(name), txt or "")
    return m.group(1) if m else None


def block(txt, which):
    """`cfg show` prints a LIVE: line and a FLASH: line. Return one of them, or ''.

    Both matter and they answer different questions: LIVE proves radio_cfg_load() APPLIED the values
    at boot, FLASH proves the bytes are actually on the page. Checking only one passes with the other
    half broken — the exact hole cfgtest was extended to close."""
    if which == "LIVE":
        seg = txt.split("LIVE:")[1] if "LIVE:" in txt else ""
        return seg.split("FLASH:")[0]
    return txt.split("FLASH:")[1] if "FLASH:" in txt else ""


# ===================== the channel list =====================
def chan_read(sid):
    """-> (channels sorted by slot, the slot in use) as the radio reports them: `chan list` names the used slots and the one in
    use (`*`), `chan get` reads each one whole. Raises BenchError when a listed slot does not read back as one exact line, or the
    list does not mark exactly one slot in use — half a channel list is never exported, imported over or compared."""
    lst = B.mon(sid, "chan list", read_secs=10) or ""
    # one row per channel as chan_show_rec prints it — AFTER Mon.cmd strips the line (mon_client.reply_text), so the
    # in-use mark is a leading `*` and there is no leading blank (anchoring on a blank finds no row)
    rows = re.findall(r"(?m)^(\*?)(\d{1,2}) {2,3}.{12} \d{3}\.\d{3}  (?:DMR|FM)", lst)
    if not rows:
        raise B.BenchError("%s: `chan list` listed no channel (%r)" % (sid, " ".join(lst.split())[:80]))
    # the list prints channel NUMBERS (slot + 1). A 0 is a 0-based firmware that prints SLOTS: refused, never shifted
    # (reading it as numbers would put every channel one slot off).
    if any(int(n) == 0 for _s, n in rows):
        raise B.BenchError("%s: `chan list` printed channel 0 — an older 0-based firmware that numbers SLOTS; flash it first" % sid)
    in_use = [CC.slot_of(n) for star, n in rows if star == "*"]
    if len(in_use) != 1:
        raise B.BenchError("%s: `chan list` marks %d channels in use (want exactly 1)" % (sid, len(in_use)))
    chans = []
    for _star, n in rows:
        got = B.mon(sid, "chan get %d" % int(n), read_secs=8) or ""
        ch = next((c for c in map(CC.parse_get, got.splitlines()) if c and c["slot"] == CC.slot_of(n)), None)
        if ch is None:
            raise B.BenchError("%s: `chan get %s` is not one exact channel line (%r) — an older firmware?"
                               % (sid, n, " ".join(got.split())[:100]))
        chans.append(ch)
    return chans, in_use[0]


def chan_diff(want, want_use, got, got_use):
    """-> one line per difference between two channel lists (empty = identical)."""
    w, g, out = {c["slot"]: c for c in want}, {c["slot"]: c for c in got}, []
    for sl in sorted(set(w) | set(g)):
        if sl not in g:
            out.append("ch %d missing" % CC.con_no(sl))
        elif sl not in w:
            out.append("ch %d is extra" % CC.con_no(sl))
        elif not CC.same(w[sl], g[sl]):
            out.append("ch %d: want %s name=%s | got %s name=%s" % (CC.con_no(sl), CC.keyvals(w[sl]), w[sl]["name"],
                                                                   CC.keyvals(g[sl]), g[sl]["name"]))
    if want_use is not None and got_use != want_use:
        out.append("in use: want ch %d, got ch %d" % (CC.con_no(want_use), CC.con_no(got_use)))   # the screen's numbers
    return out


def _ok(sid, cmd, reply_must, fails, read_secs=10):
    r = B.mon(sid, cmd, read_secs=read_secs) or ""
    if reply_must not in r:
        fails.append("%s: `%s` -> %s" % (sid, cmd, " ".join(r.split())[:100] or "(no reply)"))
        return False
    return True


def chan_import(ctx, sid, chans, in_use, fails):
    """Make `sid`'s channel list exactly `chans` (+ the slot in use), saved and reboot-verified. Appends to `fails`."""
    before, before_use = chan_read(sid)
    with open(ctx.artifact("chans_before_%s.json" % sid), "w") as f:
        json.dump(CC.to_json(before, before_use), f, indent=1)
    want = {int(c["slot"]): c for c in chans}
    use = in_use if in_use in want else (before_use if before_use in want else min(want))
    used = {c["slot"] for c in before}
    ctx.log("  %s: %d channels now (ch %d in use) -> %d from the file (ch %d in use); before -> chans_before_%s.json"
            % (sid, len(before), CC.con_no(before_use), len(want), CC.con_no(use), sid))
    # every console command below takes the channel NUMBER (CC.con_no); `chan new` prints one (CC.slot_of)
    for sl in sorted(want):
        while sl not in used:              # `chan new` takes the LOWEST free slot: walk up to this one
            r = B.mon(sid, "chan new", read_secs=10) or ""
            m = re.search(r"new channel (\d+)", r)
            got_sl = CC.slot_of(m.group(1)) if m else None
            if got_sl is None or got_sl < 0 or got_sl in used or got_sl > sl:
                fails.append("%s: `chan new` for ch %d -> %s" % (sid, CC.con_no(sl), " ".join(r.split())[:80])); return
            used.add(got_sl)
        c = want[sl]
        if not (_ok(sid, "chan %d" % CC.con_no(sl), "CH ", fails) and all(_ok(sid, sc, "chan set: OK", fails) for sc in CC.set_cmds(c))
                and _ok(sid, "chan name %s" % c["name"], "renamed", fails)):
            return
    if not _ok(sid, "chan %d" % CC.con_no(use), "CH ", fails):
        return
    for sl in sorted(used - set(want)):
        if not _ok(sid, "chan del %d" % CC.con_no(sl), "deleted", fails):
            return
    if not _ok(sid, "cfg save", "cfg saved", fails):
        return
    for when in ("after the save", "after a reboot"):
        if when == "after a reboot":
            C.reboot(sid, ctx)
        got, got_use = chan_read(sid)
        d = chan_diff(chans, use, got, got_use)
        ctx.log("  %s: %s — %s" % (sid, when, "all %d channels + ch %d in use read back exactly" % (len(got), CC.con_no(got_use))
                                    if not d else "%d DIFFER" % len(d)))
        fails.extend("%s %s: %s" % (sid, when, x) for x in d)
        if d:
            return


def chans_file(path):
    for p in (path, os.path.join(B.HOME, path)):          # as given, then relative to the bench directory
        if os.path.isfile(p):
            with open(p) as f:
                return json.load(f)
    raise B.BenchError("chans=%s: no such file (looked as given and under %s)" % (path, B.HOME))


def run_chans(ctx, args, sids):
    fails, obj = [], (chans_file(args["chans"]) if args.get("chans") else None)
    for sid in sids:
        if obj is None:
            chans, use = chan_read(sid)
            path = ctx.artifact("chans_%s.json" % sid)
            with open(path, "w") as f:
                json.dump(CC.to_json(chans, use), f, indent=1)
            ctx.log("  %s: %d channels (ch %d in use) -> %s" % (sid, len(chans), CC.con_no(use), path))
            continue
        m = re.search(r"src ID\s+(\d+)", B.mon(sid, "dmrid", read_secs=8) or "")
        try:
            chans, use = CC.from_json(obj, int(m.group(1)) if m else None)
        except ValueError as e:
            fails.append("%s: %s" % (sid, e)); continue
        chan_import(ctx, sid, chans, use, fails)
    if fails:
        for f in fails:
            ctx.log("❌ %s" % f)
        raise B.BenchError("channel %s FAILED (%d problem(s))" % ("import" if obj is not None else "export", len(fails)))
    ctx.log("✅ %s: channel list %s" % (", ".join(sids), "imported, saved and reboot-verified" if obj is not None
                                       else "exported"))


FONT_FILE = os.path.join(B.HOME, "assets", "cicada_a.fnt")     # deploy.sh ships the committed blob there


def run_font(ctx, sids):
    """Load the font tables into each radio's flash window and prove them across a reboot (see the docstring).
    The sequence and its checks are nandlib.font_load / font_confirm (the user tool nandtool.py runs the same one);
    this is the bench's transport: one console per radio for the load, benchctl's reboot, then benchctl.mon."""
    from mon_client import Mon
    if not os.path.isfile(FONT_FILE):
        raise B.BenchError("font=1: %s is not on the lab — run bench/deploy.sh" % FONT_FILE)
    blob = open(FONT_FILE, "rb").read()
    if L.font_crc(blob) is None:
        raise B.BenchError("font=1: %s is not a valid CFN1 blob (magic/CRC) — refusing to load it" % FONT_FILE)
    crc = "crc=0x%08x" % L.font_crc(blob)
    fails = []
    for sid in sids:
        ctx.log(L.font_banner(sid, blob))
        m = Mon(B.port_wait(sid))
        try:
            bad = L.font_load(m, blob, ctx.log, sid)
        finally:
            m.close()
        if bad:
            fails.append(bad); continue
        C.reboot(sid, ctx)
        bad = L.font_confirm(L.ViaMon(B.mon, sid), blob, ctx.log, sid)
        if bad:
            fails.append(bad)
    if fails:
        for f in fails:
            ctx.log("❌ %s" % f)
        raise B.BenchError("font load FAILED (%d problem(s))" % len(fails))
    ctx.log("✅ %s: font tables loaded, %s, reboot-verified" % (", ".join(sids), crc))


def run(ctx, args):
    who = args.get("who", "both")
    khz = str(args.get("freq", "440000"))
    sids = {"tx": [B.TX_ID], "rx": [B.RX_ID], "both": [B.TX_ID, B.RX_ID]}[who]
    if args.get("chans") or args.get("chans_export"):
        return run_chans(ctx, args, sids)     # channels ONLY (see the docstring): the seed steps below never run
    if str(args.get("font", "")) == "1":
        return run_font(ctx, sids)            # the font tables ONLY: nothing else in this recipe runs
    fails, seen = [], {}

    for sid in sids:
        ctx.log("=== %s: provisioning DMR + AES @ %s kHz ===" % (sid, khz))

        B.mon(sid, "hop seed %s" % SEED, read_secs=8)
        # Clear the hop before setting the base, or the frequency cannot be verified: a radio with an armed plan hops
        # off whatever is set within one dwell, so `rf freq` followed by a read-back is unwinnable (set 440000, read
        # 440100). That is not a fault: radios boot with the converged plan armed and hop together. RAM-only by
        # design: this configures the BASE channel and must not disturb the SAVED plan.
        B.mon(sid, "hop clear", read_secs=6)
        B.mon(sid, "rf freq %s" % khz, read_secs=10)
        B.mon(sid, "voice enc on", read_secs=8)
        # The v3 role is part of provisioning. IV_0 = role(bit31) | over; the two radios MUST differ or, with one seed,
        # both draw the SAME IV_0s = keystream reuse between them. A radio whose lease pages are lost comes back role
        # 0/0, so setting it per session elsewhere is not enough. TX radio = role 0, RX radio = role 1; persisted.
        B.mon(sid, "dmr2 role 0x%x" % (0 if sid == B.TX_ID else 1), read_secs=6)

        # A brief RX purely to put the radio in DMR mode (no PA). `dmr2 rx <secs> [plain|enc|ptt]` is
        # the whole argument surface — `recover=1` belongs to the dmr2rx RECIPE, not to the monitor
        # command, and passing it here would just have been parsed as a stray token.
        ctx.log("  entering DMR (2 s RX, PA stays off)")
        B.mon(sid, "dmr2 rx d2", read_secs=40, idle_gap=6)
        B.mon(sid, "dmr2 stop", read_secs=10)

        live = B.mon(sid, "cfg show", read_secs=8) or ""
        lv = block(live, "LIVE")
        ctx.log("  live before save: freq=%s mode=%s enc=%s cc=%s seed=%s"
                % (field("freq", lv), field("mode", lv), field("enc", lv),
                   field("cc", lv), C.seed_id(lv)))   # the ONE reader (seedkcv= / old seedcrc=)
        # Refuse to save a config we could not even establish: saving it would persist the WRONG
        # settings and every later run would inherit them, which is worse than failing here.
        want = {"freq": khz + "kHz", "mode": "DMR", "enc": "AES"}
        for k, v in want.items():
            if field(k, lv) != v:
                fails.append("%s: could not SET %s=%s live (got %s) — refusing to save"
                             % (sid, k, v, field(k, lv)))
        if fails:
            continue

        # this radio's MEASURED Very Low APC (DECIMAL, `rf vlow` uses parse_dec): `vlow_tx=` / `vlow_rx=`. A derived
        # default (Low - 15 counts) can put one radio 30 dB under Low and another off entirely; each value comes from a
        # txcarrier hackrf=1 sweep. Saved with the rest, re-read below.
        vwant = args.get("vlow_tx" if sid == B.TX_ID else "vlow_rx")
        if vwant:
            vr = B.mon(sid, "rf vlow %d" % int(vwant), read_secs=8) or ""
            if not _vlow_echo_says(vr, "APC=", int(vwant)):
                fails.append("%s: `rf vlow %s` not accepted (%s)" % (sid, vwant, " ".join(vr.split())[:60])); continue
        B.mon(sid, "cfg save", read_secs=10)
        C.reboot(sid, ctx)
        if vwant:
            vb = B.mon(sid, "rf vlow", read_secs=8) or ""
            ctx.log("  %s: after reboot %s" % (sid, " ".join(vb.split())[:90]))
            if not _vlow_echo_says(vb, "(set ", int(vwant)):
                fails.append("%s: Very Low APC %s did not survive the reboot (%s)" % (sid, BL.apc_fmt(int(vwant)), " ".join(vb.split())[:60]))

        back = B.mon(sid, "cfg show", read_secs=8) or ""
        ctx.log("  after reboot: %s" % " ".join(back.split())[:200])
        if "stored=VALID" not in back:
            fails.append("%s: saved page did not read back VALID (magic/ver/CRC)" % sid)
        if "loaded-at-boot=yes" not in back:
            fails.append("%s: page is VALID but was NOT loaded at boot" % sid)
        # After a reboot the saved plan re-arms and the radio hops, so LIVE freq is a SCHEDULE channel, not the base
        # (FLASH 440000, LIVE 440050). FLASH is the record of what was provisioned and is checked strictly; LIVE freq
        # is only meaningful when nothing is hopping, so it is checked only then, and the skip is LOGGED rather than
        # silent. Every other field is still checked in both.
        hop_armed = "N=0" not in (B.mon(sid, "hop", read_secs=8) or "N=0")
        for label in ("LIVE", "FLASH"):
            blob = block(back, label)
            for k, v in want.items():
                if k == "freq" and label == "LIVE" and hop_armed:
                    ctx.log("  %s: LIVE freq check SKIPPED — a hop plan is armed, so the live channel "
                            "is a schedule channel by design (FLASH is still checked)" % sid)
                    continue
                if field(k, blob) != v:
                    fails.append("%s: %s=%s did not survive the reboot in %s (got %s)"
                                 % (sid, k, v, label, field(k, blob)))
        rr = B.mon(sid, "dmr2 role", read_secs=8, idle_gap=3.0) or ""
        m = re.search(r"dmr2 role = (\d).*?lease-fail=(\d+)", rr, re.S)
        want_role = 0 if sid == B.TX_ID else 1
        if not m or int(m.group(1)) != want_role:
            fails.append("%s: v3 role did not survive the reboot as %d (got %s)"
                         % (sid, want_role, m.group(1) if m else "?"))
        elif int(m.group(2)) != 0:
            fails.append("%s: v3 lease reports lease-fail=%s — the over counter is NOT persisting" % (sid, m.group(2)))
        elif "assigned=yes" not in rr:
            # The role must be ASSIGNED, not merely read back as the default 0: an unassigned role refuses every
            # encrypted v3 over ("NO KEY: PAIR FIRST"). A firmware that prints no `assigned=` at all fails here too,
            # since it cannot say.
            fails.append("%s: v3 role is %d but NOT ASSIGNED (%s) — encrypted v3 overs will be refused"
                         % (sid, want_role, "assigned=NO" if "assigned=NO" in rr else "no assigned= field"))
        ctx.log("  %s: %s" % (sid, " ".join(rr.split())[:160]))
        seen[sid] = (C.seed_id(block(back, "LIVE")), field("cc", block(back, "LIVE")))   # the ONE seed reader
        ctx.log("  %s: seed=%s cc=%s" % (sid, seen[sid][0], seen[sid][1]))

    # ── the radio-to-radio invariant: same seed, same colour code, or they will not talk ──────────
    # This is the check that makes this recipe worth running over two `cfg save`s by hand. Mismatched
    # seeds decode NOTHING while every other indicator looks healthy, and a colour-code mismatch is
    # rejected at the DMR layer before AES is ever reached — both look like "the radio is broken".
    if len(seen) == 2:
        (a, b) = seen.values()
        if a[0] != b[0] or not a[0] or a[0].endswith(":00000000"):
            fails.append("ROOT SEEDS DIFFER between the two radios (%s vs %s) — they will key and "
                         "receive but decode nothing" % (a[0], b[0]))
        else:
            ctx.log("✅ both radios share root seed (check value %s)" % a[0])
        if a[1] != b[1]:
            fails.append("COLOUR CODES DIFFER (%s vs %s) — the DMR layer rejects the call before AES"
                         % (a[1], b[1]))
        else:
            ctx.log("✅ both radios on colour code %s" % a[1])

    if fails:
        for f in fails:
            ctx.log("❌ %s" % f)
        raise B.BenchError("provisioning FAILED (%d problem(s))" % len(fails))
    ctx.log("✅ %s provisioned: DMR + AES @ %s kHz, persisted and reboot-verified."
            % (", ".join(sids), khz))
    ctx.log("   ⚠ encrypted emissions must stay in the dummy load.")
