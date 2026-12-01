#!/usr/bin/env python3
"""check_hpl_shadow — the codec P1/R0x10 (HPL mute/unmute) writers are a FROZEN set, and every
one that MUTES also clears the audio-gate shadow.

The audio-output gate is shadowed like stock's: it skips the wire when the HPL state is already what is being asked for.
Stock's shadow CANNOT desync, because its gate is the only writer of P1/R0x10. This firmware's CAN: the RX entry table
and the RX leave table write the same register directly, so a mute applied by a table while the shadow still says
"unmuted" would make the next call skip its unmute as redundant — and the radio would be SILENT with every counter
reading healthy. So it gets a machine and not a comment.

The gate is a RATCHET: a new writer, or a changed value, fails until it is declared here — which forces whoever adds it
to answer "does the shadow follow this?".
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

MON = pathlib.Path(fwsrc.MON)
# every way this codebase writes the codec relay P1/R0x10:
#   S_RAW(0x40, 0x00, 0x01,0x10,VAL,0x00,0x00)          — a table row
#   uint8_t x[6] = { 0x00, 0x01, 0x10, VAL, 0x00, 0x00 } — a byte array sent with sct_send(0x40,...)
#   S_RAW(0x40, 0x00, 0x01,0x10,VAL,0x00,0x00)            — an arm-table row
#   uint8_t x[6] = { 0x00, 0x01, 0x10, VAL, 0x00, 0x00 }    — a byte array sent with sct_send(0x40,..)
#   0x40,0x06,0x00,0x01,0x10,VAL,0x00,0x00,                 — a RAW BYTE-STREAM record (TYPE,NFIELDS,..)
# Note: the RAW BYTE-STREAM form is the most common one (eleven HPL writes in audio.inc.c's capture-replay tables); a
# pattern set that cannot see it reports "5 writers, all declared" while eleven more go unchecked — a gate that is
# confidently wrong is worse than no gate.
#   S_FIELD(F_HPL, VAL)                                 — an arm-table row driving the ENGINE FIELD
#     The DMR entry/leave tables drive F_HPL, so the engine owns the register. Note: the engine form is the one that
#     MUST be tracked hardest: S_RAW moves the chip and leaves the shadow stale, which is visible on a wire capture;
#     S_FIELD moves both, so a wrong value here is invisible everywhere except the speaker.
PATS = [re.compile(r"S_RAW\s*\(\s*0x40\s*,\s*0x00\s*,\s*0x01\s*,\s*0x10\s*,\s*(0x[0-9a-fA-F]{2})"),
        re.compile(r"\{\s*0x00\s*,\s*0x01\s*,\s*0x10\s*,\s*(0x[0-9a-fA-F]{2})\s*,"),
        re.compile(r"0x40\s*,\s*0x06\s*,\s*0x00\s*,\s*0x01\s*,\s*0x10\s*,\s*(0x[0-9a-fA-F]{2})"),
        re.compile(r"S_FIELD\s*\(\s*F_HPL\s*,\s*(0x[0-9a-fA-F]{2})")]
OWNER = re.compile(r"^(?:static\s+[\w \*]+?(\w+)\s*\(|ARM_TABLE\s*\(\s*(\w+)"
                   r"|static\s+const\s+[\w ]+\s+(\w+)\s*\[)")

# (owner, value) -> what it is. MUTE sites must be covered by a shadow clear (see SHADOW_CLEARED).
# (owner, value) -> (count, what it is). The COUNT is part of the ratchet: adding a twelfth HPL write
# to a capture-replay table must fail here rather than pass unnoticed.
EXPECTED = {
    # dmr_rx_enter declares no literal: its unmute is hw_hpl_unmute_locked (REQUIRED_CALLS below), at the operator's
    # volume gain — 0x19 is only where a captured radio's volume sat, and a literal run every over (dmr_rx_armtail)
    # would make the volume last one call. A literal reappearing in dmr_rx_enter fails as a NEW writer.
    # dmr_rx_leave_tbl declares none either: its mute is S_CALL(hw_hpl_mute_locked) (REQUIRED_CALLS below) — the same
    # 0x40 on the wire, with g_muted following it; a bare field would leave g_muted = 0 and the next volume change would
    # un-mute HPL at idle. A literal reappearing in dmr_rx_leave_tbl fails as a NEW writer.
    # There is no separate re-arm table (the per-over re-arm, dmr_rx_armtail, runs the tail of dmr_rx_enter, covered
    # above); a new one would need its HPL writer declared here.
    ("dmr_tx_arm",        "0x40"): (1, "HPL muted for TX (capture t=26.5) — same register on the TX path"),
    # dmr_rx_hpl_set does NOT write this register: it calls hw_mute()/hw_unmute(), so the write happens at the engine's
    # single chokepoint (hw_out_refresh: `g_muted ? 0x40 : (g_out_gain & 0x3F)`), where the value is COMPUTED from the
    # operator's setting. P1/R0x10 bits[5:0] are the HP driver GAIN, so a literal unmute (0x18/0x19 — capture literals,
    # the gain a recorded radio's pot sat at; R-S2's verbatim-replay trap) writes a fixed gain on every carrier event
    # and clobbers the volume knob. The gate keeps its teeth: a literal reappearing in dmr_rx_hpl_set fails as a NEW
    # writer. dmr_rx_hpl_set is the single shadowed, ack-checked unmute, and both of its triggers stand (NEW_EVENT
    # 0x0c/0x10, and the voice LC). There is no second unmute inside the SLOT_FOUND sequence: stock's P1/R0x10 unmute
    # lands ~250 ms AFTER voice is already flowing — delivery to the MCU and unmuting the speaker are separate concerns.
    # ---- the ANALOG path (audio.inc.c), a verbatim capture replay of 868 origin. These do NOT run during `dmr2 rx`,
    # and dmr_rx_state_reset() re-syncs the shadow at the start of every listen, so an analog excursion cannot leave a
    # stale shadow for a DMR call. Declared so the gate's count is HONEST and so a new one cannot appear silently.
    ("g_sct_init",        "0x40"): (4,  "analog init: HPL MUTE (D6=1)"),
    ("g_sct_init",        "0x14"): (6,  "analog init: HPL UNMUTED at gain 0x14 (D6=0)"),
    ("g_audio_mute_burst","0x10"): (1,  "⚠ the burst NAMED 'mute' writes 0x10 = D6 CLEAR = UNMUTED. "
                                        "Left alone deliberately: changing an undecoded capture-replay "
                                        "table is exactly what R-S2 forbids; it stays until decoded."),
}
# functions that must set g_rx_hpl_unmuted to what the register now IS: fn -> (why, required statement).
# dmr_rx_state_reset RE-SYNCS from the engine's F_HPL target (b6 = mute), which is right after either table. Forcing 0
# is wrong on the service's per-call path, where dmr_rx_armtail()'s F_HPL step has just UNMUTED: the call-end mute would
# then look redundant and the speaker would stay open.
SHADOW_CLEARED = {"dmr_drv_rx_leave": ("runs dmr_rx_leave_tbl", "g_rx_hpl_unmuted = 0"),
                  "dmr_rx_state_reset": ("a fresh listen re-syncs from the engine's F_HPL",
                                         "g_rx_hpl_unmuted = (hw_target_now(F_HPL) & 0x40u) ? 0u : 1u")}


# the DMR entry's unmute is an ENGINE call; a vanished unmute is a silent radio, so require it.
REQUIRED_CALLS = {"dmr_rx_enter": "S_CALL(hw_hpl_unmute_locked)",
                  "dmr_rx_leave_tbl": "S_CALL(hw_hpl_mute_locked)"}


def owners(path):
    """map line number -> enclosing function/table name (nearest preceding definition)."""
    out, cur = {}, "<file>"
    for i, ln in enumerate(path.read_text().splitlines(), 1):
        m = OWNER.match(ln)
        if m:
            cur = m.group(1) or m.group(2) or m.group(3)
        out[i] = cur
    return out


def main():
    found, bad = {}, []
    for f in sorted((pathlib.Path(_p) for _p in fwsrc.glob("*.inc.c"))):
        omap, txt = owners(f), f.read_text().splitlines()
        for i, ln in enumerate(txt, 1):
            if ln.lstrip().startswith("*") or ln.lstrip().startswith("//"):
                continue                      # a comment quoting the bytes is not a writer
            for p in PATS:
                m = p.search(ln)
                if m:
                    k = (omap[i], m.group(1).lower())
                    n, first = found.get(k, (0, (f.name, i)))
                    found[k] = (n + 1, first)

    for key in sorted(found):
        n, (fn, ln) = found[key]
        if key not in EXPECTED:
            bad.append("NEW HPL P1/R0x10 writer %s value=%s at %s:%d — declare it in check_hpl_shadow.py "
                       "AND say how the g_rx_hpl_unmuted shadow follows it" % (key[0], key[1], fn, ln))
        elif EXPECTED[key][0] != n:
            bad.append("HPL writer %s value=%s now appears %d time(s), expected %d (first at %s:%d) — "
                       "update the count here once you know why it changed"
                       % (key[0], key[1], n, EXPECTED[key][0], fn, ln))
    for key in sorted(EXPECTED):
        if key not in found:
            bad.append("EXPECTED HPL writer %s value=%s is GONE — if that is intended, remove it here "
                       "(a vanished unmute is a silent radio)" % key)

    src = (pathlib.Path(fwsrc.path("mode_dmr.inc.c"))).read_text()
    for tbl, need in sorted(REQUIRED_CALLS.items()):
        m = re.search(r"ARM_TABLE\s*\(\s*%s\s*,(.*?)\n\s*\);" % tbl, src, re.S)   # ARM_TABLE(name, ...) closes with ");"
        body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S) if m else ""
        if not m:
            bad.append("cannot find the %s table to check its HPL unmute" % tbl)
        elif need not in body:
            bad.append("%s no longer runs `%s` — the DMR arm would leave the speaker MUTED (a silent radio)" % (tbl, need))
    for fn, (why, need) in sorted(SHADOW_CLEARED.items()):
        m = re.search(r"static void %s\(void\)\s*\{(.*?)\n\}" % fn, src, re.S)
        if not m:
            bad.append("cannot find %s() to check the shadow clear" % fn)
        elif need not in m.group(1):
            bad.append("%s() (%s) does not set g_rx_hpl_unmuted by `%s` — the shadow desyncs from the "
                       "register and the next mute/unmute is skipped as redundant" % (fn, why, need))

    if bad:
        print("HPL shadow gate FAILED:")
        for b in bad:
            print("  " + b)
        return 1
    print("HPL shadow gate: %d P1/R0x10 write site(s) across %d owner/value pair(s), all declared; "
          "%d shadow-clearing site(s) verified"
          % (sum(n for n, _ in found.values()), len(found), len(SHADOW_CLEARED)))
    return 0


def selftest():
    """Fault injection via the shared gateproof harness — an unfrozen HPL writer / a desynced shadow."""
    import gateproof
    return gateproof.prove(__file__, [
        # A FOURTH writer of P1/R0x10 appearing outside the frozen set. Stock's shadow cannot desync
        # because its gate is the only writer of the register; ours can, and this is exactly how.
        ("a NEW unshadowed writer of the HPL register", "mode_dmr.inc.c", None,
         "\nstatic void zz_selftest_hpl(void){\n"
         "    static const uint8_t t[] = { 0x00, 0x01, 0x10, 0x40, 0x00 };\n"
         "    (void)t;\n}\n"),
        # the entry unmute is an engine call: a captured literal coming back must fail, and so must the call vanishing.
        # (An injection whose anchor is gone does not fail, it never fires, and the gate goes on printing PASS while
        # proving nothing — R-C3.)
        ("the entry unmute goes back to a captured gain literal", "mode_dmr.inc.c",
         "    S_CALL(hw_hpl_unmute_locked),",
         "    S_FIELD(F_HPL,      0x19),"),
        ("the entry unmute is dropped", "mode_dmr.inc.c",
         "    S_CALL(hw_hpl_unmute_locked),",
         "    /* (unmute removed) */"),
        ("the leave mute goes back to a bare field", "mode_dmr.inc.c",
         "    S_CALL(hw_hpl_mute_locked),",
         "    S_FIELD(F_HPL, 0x40),"),
        # the per-listen reset FORCING a value again instead of reading the engine.
        ("the listen reset forces the HPL shadow", "mode_dmr.inc.c",
         "g_rx_hpl_unmuted = (hw_target_now(F_HPL) & 0x40u) ? 0u : 1u;",
         "g_rx_hpl_unmuted = 0;"),
        # POSITIVE CONTROL: the frozen register is P1/R0x10. A write to the NEIGHBOURING P1/R0x11
        #   is not an HPL write, and sweeping it in would make the declared set unmaintainable.
        ("...a write to the neighbouring P1/R0x11", "mode_dmr.inc.c", None,
         "\nstatic void zz_selftest_nbr(void){\n"
         "    static const uint8_t t[] = { 0x00, 0x01, 0x11, 0x40, 0x00 };\n"
         "    (void)t;\n}\n", False),
    ])


# the __name__ guard: a bare module-level sys.exit(main()) would kill any importer (the proof harness imports gates).
if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())
