#!/usr/bin/env python3
"""check_rxaudio_table.py — is g_stock_rxaudio's CONTENT what a real D878 writes?

WHY THIS EXISTS
---------------
`check_capture_tables.py` proves every replay table ANNOUNCES itself; it deliberately does not judge contents. This is
the content gate for the one replay table that actually reaches hardware on a user path (`analog_rx_entry`,
MODE_ANALOG / `audio rx`) — 62 AT1846S writes captured live at 145.5 MHz and replayed at 440.

Decoded against the D878 image, the 29-entry run from {0x0A,0x43A0} to {0x7F,0x0000} is stock's own 25 kHz WIDE analog
channel-bandwidth profile (WIDE below), whose 23-write tail the capture reproduces byte-for-byte and in order. Its
sibling (NARROW) is the 12.5 kHz profile. Everything outside that run is a single-purpose stock setter (reg 0x30 main
control, CTCSS, squelch, volume, band path).

Note: a capture can bake in a frequency. {0x05,0x8763},{0x29,0x0023},{0x2A,0x85C0} — sub-band + freq_hi + freq_lo =
145.500 MHz (word/16 = 145500 kHz) — inside a table named "rxaudio" is harmless only while every call site follows with
rf_tune(g_cur_khz). Frequency belongs to rf_tune (per-unit trim + VCO cal + latch); it must never enter this table.

WHAT IS ENFORCED
----------------
 1. The bandwidth-profile run matches stock's wide profile: its TAIL (0x3A onward) exactly, and its 0x32/0x33/0x34
    triple must be one of the three arms stock's if/else chain can take.
 2. Every register outside that run is in DECODE below — i.e. somebody wrote down what it does and which stock
    function owns it. An undecoded register cannot be added silently.
 3. Registers 0x05 / 0x29 / 0x2A are BANNED outright: band + frequency are rf_tune's, not a config table's.
Stock's side is derived from the image, never a golden list pasted here, so agreement means something.

    --show      print the full annotated decode
    --selftest  prove the gate by reintroducing each fault
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one
import check_rf_init as C                      # single source of the objdump-walk method

AUDIO = C._find(fwsrc.path("audio.inc.c"),
                os.path.join(HERE, "audio.inc.c"))

# stock's two analog channel-bandwidth profiles (flash VAs; ELF sits 0x10000 higher)
WIDE   = (0x0805ee0e, 0x0805ef96)      # stock's 25 kHz wide profile
NARROW = (0x0805eab0, 0x0805ec4c)      # stock's 12.5 kHz narrow profile
PROFILE_HEAD = (0x0A, 0x13, 0x15)      # writes stock emits before the 0x32/33/34 triple
TRIPLE = (0x32, 0x33, 0x34)

BANNED = {
    0x05: "sub-band select — rf_tune() owns it (at1846s_freq_set writes 0x05/0x29/0x2A)",
    0x29: "freq_hi (kHz*16) — a frequency in an audio-config table is a landmine",
    0x2A: "freq_lo (kHz*16) — a frequency in an audio-config table is a landmine",
}

# reg -> (name, which stock function owns it). Everything outside the bandwidth profile must be here.
DECODE = {
    0x1F: ("band path / front-end select",   "at1846s_bandpath, gpio7_tx_set, at1846s_tx_gpio and six more band-path writers (runtime)"),
    0x30: ("main control: b7=mute b5=rx_on b4=tx_on", "at1846s_ctl30 — 16-entry truth table; at1846s_ctl30_b6 — 8 more"),
    0x3A: ("voice / signalling mux",         "at1846s_set_3a, dcs_rx_set, ctcss_rx_set, ste_rx_set, tone_tx_stop, the tone-on write (runtime)"),
    0x40: ("(stock writes 0x0030 here)",     "analog_key (the analog key; also aprs_key, the APRS beacon TX) — exact match"),
    0x44: ("Rx voice volume",                "at1846s_rx_volume(0x0AFA), at1846s_pa_bias(0x0BFF), at1846s_dmr_tx_prep / tone_tx_prep(0x08FF)"),
    0x48: ("squelch open/close threshold",   "squelch_write (with 0x49)"),
    0x49: ("squelch threshold",              "squelch_write"),
    0x4A: ("CTCSS/CDCSS freq",               "ste_park(0x1590/0x6540), ctcss_tx_set, dcs_tx_set, dcs_rx_set, ctcss_rx_set"),
    0x4D: ("CTCSS/CDCSS freq",               "ste_park(0x1590/0x6540), ctcss_tx_set, dcs_tx_set, dcs_rx_set, ctcss_rx_set"),
    0x4E: ("CTCSS/CDCSS + SQ control",       "ste_park(0x2002), ctcss_tx_set, dcs_tx_set, dcs_rx_set, ctcss_rx_set"),
    0x58: ("filter / de-emphasis enables",   "at1846s_dmr_tx_prep / tone_tx_prep(0x808D), aprs_key(0x8405), dcs_rx_set / ctcss_rx_set runtime"),
    0x5B: ("(runtime)",                      "subaudio_threshold_set"),
    0x64: ("(runtime)",                      "at1846s_set_64"),
    0x79: ("(runtime)",                      "at1846s_set_79, tone_tx_stop, the tone-on write; also main init at1846s_init"),
    0x7A: ("(runtime)",                      "at1846s_set_79, tone_tx_stop, the tone-on write"),
}


def stock_profile(rng):
    """Stock's profile AS IT RUNS ON THESE RADIOS: an AT1846S (NAND 0x02FA0120 != "1846N", the chip flag clear). The
    walker tags each write with the flag/arm it sits under; the AT1846N arm (`0x13 = 0xB100`) is dropped (listing both
    arms in a row would read as "a B100 strobe, then A100")."""
    out = []
    for k, r, *rest in C.walk(C.disasm(*rng)):
        if k != "w":
            continue
        cond = rest[1]
        if cond is not None and cond[0] == C.RF_CHIP_FLAG:
            if cond[1] == "set":
                continue                      # AT1846N-only arm — never runs on these units
        elif cond is not None:
            raise SystemExit("FAIL: stock profile write reg 0x%02x sits under an unmodelled condition %s" % (r, cond))
        out.append((r, rest[0]))
    return out


def shipped(src=None):
    src = src if src is not None else open(AUDIO, encoding="utf-8", errors="replace").read()
    m = re.search(r"static const uint16_t g_stock_rxaudio\[\]\[2\]\s*=\s*\{(.*?)\n\};", src, re.S)
    if not m:
        return None
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    return [(int(a, 0), int(b, 0))
            for a, b in re.findall(r"\{\s*(0x[0-9A-Fa-f]+)\s*,\s*(0x[0-9A-Fa-f]+)\s*\}", body)]


def split_profile(ours, stock):
    """Return (lo, hi) bounds of the bandwidth-profile run in `ours`, or None.
    Anchored on stock's tail: the profile ends at the last {0x7F,0x0000}, and starts at the
    {0x0A,<head>} that opens stock's own sequence."""
    tail_start = next(i for i, t in enumerate(stock) if t[0] not in PROFILE_HEAD + TRIPLE)
    tail = stock[tail_start:]
    for lo in range(len(ours)):
        if ours[lo] != stock[0]:
            continue
        hi = lo + 1
        while hi < len(ours) and ours[hi][0] in PROFILE_HEAD + TRIPLE:
            hi += 1
        if ours[hi:hi + len(tail)] == tail:
            return lo, hi + len(tail)
    return None


def check(src=None):
    ours = shipped(src)
    if ours is None:
        return ["audio.inc.c: g_stock_rxaudio[][2] not found — if it was renamed, update this gate "
                "in the SAME change (a stale gate is worse than none)."]
    stock = stock_profile(WIDE)
    errs = []

    span = split_profile(ours, stock)
    if span is None:
        errs.append("the 25 kHz bandwidth profile (stock at1846s_map_wide) is NOT present intact.\n"
                    "      Its 23-write tail from {0x3A,0x44C3} to {0x7F,0x0000} must appear verbatim,\n"
                    "      in order. If stock's profile genuinely changed, re-derive — do not edit by hand.")
        lo, hi = len(ours), len(ours)
    else:
        lo, hi = span
        # VALUE-check the profile head (0x0A/0x13/0x15), not membership only: membership would pass the AT1846N arm
        #   (0x13 = 0xB100) on an AT1846S unit.
        shead = {}
        for r, v in stock:                                   # the HEAD's own (bank-0) write: the first one
            if r in PROFILE_HEAD and r not in shead:
                shead[r] = v
        seen = set()
        for r, v in ours[lo:hi]:
            if r in PROFILE_HEAD and r not in seen and shead.get(r) != v:
                errs.append("profile head {0x%02X,0x%04X}: stock's AT1846S arm writes 0x%04X here"
                            % (r, v, shead.get(r, -1)))
            if r in PROFILE_HEAD:
                seen.add(r)
        arms = [stock[i:i + 3] for i in range(len(stock)) if stock[i][0] == 0x32]
        got = [t for t in ours[lo:hi] if t[0] in TRIPLE]            # ORDER counts (not sorted())
        if not any(list(a) == got for a in arms):
            errs.append("the 0x32/0x33/0x34 triple %s is not one of stock's %d arms %s"
                        % (["%02X=%04X" % t for t in got], len(arms),
                           [["%02X=%04X" % t for t in a] for a in arms]))

    for i, (r, v) in enumerate(ours):
        if lo <= i < hi:
            continue
        if r in BANNED:
            errs.append("[%2d] {0x%02X,0x%04X} is BANNED: %s" % (i, r, v, BANNED[r]))
        elif r not in DECODE:
            errs.append("[%2d] {0x%02X,0x%04X}: register 0x%02X has no decode. Add it to DECODE with "
                        "what it does and which stock function owns it, or drop the entry." % (i, r, v, r))
    return errs


def _rf_src():
    return open(C.RFINC, encoding="utf-8", errors="replace").read()


def tx_tables(src):
    """The analog TX profile in rf.inc.c: (arms, tail, head-body, tx44 table) or None per missing piece."""
    def tab(name):
        m = re.search(r"static const uint\d+_t " + name + r"\[[^\]]*\](?:\[\d+\])?\s*=\s*\{(.*?)\n\};", src, re.S)
        if not m:
            return None
        body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
        return body
    arms_b, tail_b = tab("g_ana_wide_arm"), tab("g_ana_wide_tail")
    arms = [tuple(int(x, 0) for x in re.findall(r"0x[0-9A-Fa-f]+", row))
            for row in re.findall(r"\{([^{}]*)\}", arms_b)] if arms_b else None
    tail = [(int(a, 0), int(b, 0)) for a, b in
            re.findall(r"\{\s*(0x[0-9A-Fa-f]+)\s*,\s*(0x[0-9A-Fa-f]+)\s*\}", tail_b)] if tail_b else None
    m = re.search(r"static void rf_ana_wide_profile\(uint32_t khz\)\{(.*?)\n\}", src, re.S)
    fn = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S) if m else None
    m = re.search(r"static const uint8_t g_ana_tx44_hi\[5\]\s*=\s*\{([^}]*)\}", src)
    t44 = [int(x, 0) for x in re.findall(r"0x[0-9A-Fa-f]+", m.group(1))] if m else None
    return arms, tail, fn, t44


TX44_TABLE = 0x080af1d2          # stock's analog TX 0x44 table {07,08,09,0A,0C} — a DATA flash VA


def check_tx(src=None):
    """the ANALOG TX map is stock's wide profile too, and analog reg 0x44 is stock's TX 0x44 table (TX44_TABLE) — not
    the 868's (g_tx_cfg_uhf / g_tx_gain)."""
    src = src if src is not None else _rf_src()
    arms, tail, fn, t44 = tx_tables(src)
    if arms is None or tail is None or fn is None or t44 is None:
        return ["rf.inc.c: g_ana_wide_arm / g_ana_wide_tail / rf_ana_wide_profile / g_ana_tx44_hi not all found — "
                "if renamed, update this gate in the SAME change"]
    stock = stock_profile(WIDE)
    errs = []
    st_start = next(i for i, t in enumerate(stock) if t[0] not in PROFILE_HEAD + TRIPLE)
    if tail != stock[st_start:]:
        errs.append("g_ana_wide_tail is not at1846s_map_wide's tail verbatim (%d vs %d writes)" % (len(tail), len(stock) - st_start))
    sarms = [tuple(v for _, v in stock[i:i + 3]) for i in range(len(stock)) if stock[i][0] == 0x32]
    if any([r for r, _ in stock[i:i + 3]] != list(TRIPLE) for i in range(len(stock)) if stock[i][0] == 0x32):
        errs.append("stock's triple is no longer written 0x32,0x33,0x34 — re-derive the profile")
    # stock has three branches (<200, 200-300, >=300): the arm that appears TWICE is the <200/>=300 one = row 0
    twice = [a for a in set(sarms) if sarms.count(a) == 2]
    once = [a for a in set(sarms) if sarms.count(a) == 1]
    if len(arms) != 2 or not twice or not once or arms[0] != twice[0] or arms[1] != once[0]:
        errs.append("g_ana_wide_arm %s != stock's arms (row 0 = the <200/>=300 arm %s, row 1 = the 200-300 arm %s)"
                    % (arms, twice, once))
    if not re.search(r"g_ana_wide_arm\[\(khz >= 200000u && khz < 300000u\) \? 1 : 0\]", fn):
        errs.append("rf_ana_wide_profile: the arm selector is not (khz >= 200000u && khz < 300000u) ? 1 : 0")
    if not re.search(r"at1846_write\(0x32, t\[0\]\); at1846_write\(0x33, t\[1\]\); at1846_write\(0x34, t\[2\]\);", fn):
        errs.append("rf_ana_wide_profile: the triple is not written 0x32,0x33,0x34 in stock's order")
    shead = {}
    for r, v in stock:
        if r in PROFILE_HEAD and r not in shead:
            shead[r] = v
    heads = re.findall(r"at1846_write\(0x([0-9A-Fa-f]{2}),\s*([^;]*)\);", fn)[:3]
    if [int(r, 16) for r, _ in heads] != list(PROFILE_HEAD):
        errs.append("rf_ana_wide_profile: the head is not 0x0A,0x13,0x15 in order")
    else:
        for r, expr in heads:
            r = int(r, 16)
            if r == 0x13:
                m = re.fullmatch(r"\s*rf_chip_1846n\(\)\s*\?\s*0xB100u\s*:\s*0x([0-9A-Fa-f]{4})u\s*", expr)
                v = int(m.group(1), 16) if m else None
            else:
                m = re.fullmatch(r"\s*0x([0-9A-Fa-f]{4})u?\s*", expr)
                v = int(m.group(1), 16) if m else None
            if v != shead.get(r):
                errs.append("rf_ana_wide_profile head 0x%02X = %r; stock's AT1846S arm writes 0x%04X" % (r, expr, shead.get(r, -1)))
    with open(C.IMAGE, "rb") as f:
        f.seek(TX44_TABLE - C.BASE)
        img = list(f.read(5))
    if t44 != img:
        errs.append("g_ana_tx44_hi %s != the image's at1846s_tx_volume table %s" % (["%02X" % x for x in t44], ["%02X" % x for x in img]))
    return errs


def check_narrow(src=None):
    """the 12.5 kHz analog profile rf_ana_narrow_profile = stock's narrow profile AS IT RUNS ON AN AT1846S, every write
    in order: head 0x0A, 0x13 (the chip branch, AT1846S arm), then g_ana_narrow_tail."""
    src = src if src is not None else _rf_src()
    m = re.search(r"static const uint16_t g_ana_narrow_tail\[\]\[2\]\s*=\s*\{(.*?)\n\};", src, re.S)
    f = re.search(r"static void rf_ana_narrow_profile\(void\)\{(.*?)\n\}", src, re.S)
    if not m or not f:
        return ["rf.inc.c: g_ana_narrow_tail / rf_ana_narrow_profile not found — if renamed, update this gate in the SAME change"]
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    tail = [(int(a, 0), int(b, 0)) for a, b in re.findall(r"\{\s*(0x[0-9A-Fa-f]+)\s*,\s*(0x[0-9A-Fa-f]+)\s*\}", body)]
    fn = re.sub(r"/\*.*?\*/", "", f.group(1), flags=re.S)
    head = []
    for r, expr in re.findall(r"at1846_write\(0x([0-9A-Fa-f]{2}),\s*([^;]*)\);", fn):
        if expr.strip() == "rf_rx_0a()":            # the ONE receive 0x0A; this profile runs only for NARROW analog
            head.append((int(r, 16), 0x4380)); continue
        mm = re.fullmatch(r"\s*rf_chip_1846n\(\)\s*\?\s*0xB100u\s*:\s*0x([0-9A-Fa-f]{4})u\s*", expr) or \
             re.fullmatch(r"\s*0x([0-9A-Fa-f]{4})u?\s*", expr)
        head.append((int(r, 16), int(mm.group(1), 16) if mm else None))
    # the tail is only stock's if the profile WRITES all of it: comparing `ours = head + tail` from the table's text
    #   would still print "12.5 kHz profile = stock" with the loop that sends it deleted (or short-bounded)
    if not re.search(r"for\(unsigned i=0;i<sizeof\(g_ana_narrow_tail\)/sizeof\(g_ana_narrow_tail\[0\]\);i\+\+\)\s*"
                     r"at1846_write\(\(uint8_t\)g_ana_narrow_tail\[i\]\[0\], g_ana_narrow_tail\[i\]\[1\]\);", fn):
        return ["rf_ana_narrow_profile does not write the WHOLE g_ana_narrow_tail (the loop is gone or not bounded by the table) — "
                "the 12.5 kHz profile never fully reaches the chip"]
    ours = head + tail
    stock = stock_profile(NARROW)
    if ours != stock:
        diff = next((i for i, (a, b) in enumerate(zip(ours, stock)) if a != b), min(len(ours), len(stock)))
        return ["rf_ana_narrow_profile is not at1846s_map_narrow (AT1846S arm) verbatim: first difference at write %d "
                "(ours %s, stock %s; %d vs %d writes)" % (diff, ours[diff:diff + 1], stock[diff:diff + 1], len(ours), len(stock))]
    if "if(g_ana_wide) rf_ana_wide_profile(khz); else rf_ana_narrow_profile();" not in src:
        return ["rf_ana_profile no longer selects wide/narrow on g_ana_wide (stock chan_is_wide)"]
    return []


def show():
    ours, stock = shipped(), stock_profile(WIDE)
    span = split_profile(ours, stock)
    lo, hi = span if span else (len(ours), len(ours))
    print("g_stock_rxaudio — %d entries; bandwidth profile at [%d..%d)\n" % (len(ours), lo, hi))
    for i, (r, v) in enumerate(ours):
        if i == lo:
            print("  [%2d..%2d] ── stock at1846s_map_wide: 25 kHz WIDE analog bandwidth profile ──" % (lo, hi - 1))
            print("            (sibling at1846s_map_narrow = 12.5 kHz NARROW; this table has no narrow arm)")
        if lo <= i < hi:
            continue
        name, owner = DECODE.get(r, ("*** UNDECODED ***", "-"))
        print("  [%2d] {0x%02X,0x%04X}  %-34s %s" % (i, r, v, name, owner))


def selftest():
    src = open(AUDIO, encoding="utf-8", errors="replace").read()
    m = re.search(r"(static const uint16_t g_stock_rxaudio\[\]\[2\]\s*=\s*\{)(.*?)(\n\};)", src, re.S)
    body = m.group(2)
    faults = [
        ("a frequency word sneaks back in", body.replace("{0x40,0x0030}", "{0x29,0x0023},{0x2A,0x85C0}", 1)),
        ("an undecoded register is added",  body.replace("{0x40,0x0030}", "{0x6B,0x1234}", 1)),
        ("the profile tail is edited",      body.replace("{0x50,0x010A}", "{0x50,0x010B}", 1)),
        ("the 32/33/34 triple is wrong",    body.replace("{0x32,0x75E3}", "{0x32,0x75E5}", 1)),
        ("0x13 takes the AT1846N arm",      body.replace("{0x13,0xA100}", "{0x13,0xB100}", 1)),
    ]
    bad = 0
    for why, mutated in faults:
        if mutated == body:
            print("  SELFTEST BROKEN: could not inject '%s' — the anchor text moved" % why); bad += 1; continue
        errs = check(src[:m.start(2)] + mutated + src[m.end(2):])
        print("  %-34s -> %s" % (why, "caught" if errs else "*** NOT CAUGHT ***"))
        if not errs:
            bad += 1
    errs = check(src)
    print("  %-34s -> %s" % ("unmutated source", "clean" if not errs else "*** FAILS ***"))
    rf = _rf_src()
    from gateproof import code_mutant              # code-anchored: the 0x13 arm of the wide analog profile
    txfaults = [
        ("TX: 0x13 takes the AT1846N arm",  code_mutant(rf, r"rf_chip_1846n\(\) \? 0xB100u : 0xA100u\);",
                                                        "rf_chip_1846n() ? 0xB100u : 0xB100u);", scope=r"static void rf_ana_wide_profile\s*\(")),
        ("TX: arms swapped",                rf.replace("{0x75E3,0x4495,0x2B89},                               /* [0]", "{0x75E4,0x4495,0x2B8B},                               /* [0]", 1)),
        ("TX: 868 UHF 0x32 value",          rf.replace("{0x75E3,0x4495,0x2B89},", "{0x75A4,0x4495,0x2B8A},", 1)),
        ("TX: triple written 32,34,33",     rf.replace("at1846_write(0x32, t[0]); at1846_write(0x33, t[1]); at1846_write(0x34, t[2]);",
                                                       "at1846_write(0x32, t[0]); at1846_write(0x34, t[2]); at1846_write(0x33, t[1]);", 1)),
        ("TX: band split at 200 only",      rf.replace("(khz >= 200000u && khz < 300000u) ? 1 : 0", "(khz < 200000u) ? 1 : 0", 1)),
        ("TX: tail edited",                 rf.replace("{0x3F,0x29D2},{0x48,0x1E3B}", "{0x3F,0x29D3},{0x48,0x1E3B}", 1)),
        ("TX: 0x44 is the 868 table",       rf.replace("{0x07,0x08,0x09,0x0A,0x0C}", "{0x07,0x08,0x09,0x0A,0x0B}", 1)),
        ("TX: head 0x15 wrong",             rf.replace("at1846_write(0x15, 0x1F00);\n    const", "at1846_write(0x15, 0x1100);\n    const", 1)),
    ]
    for why, mutated in txfaults:
        if mutated == rf:
            print("  SELFTEST BROKEN: could not inject '%s' — the anchor text moved" % why); bad += 1; continue
        e = check_tx(mutated)
        print("  %-34s -> %s" % (why, "caught" if e else "*** NOT CAUGHT ***"))
        if not e:
            bad += 1
    nfaults = [
        ("NARROW: profile value edited",     rf.replace("{0x60,0x1CB8},{0x62,0x0A10}", "{0x60,0x1CB9},{0x62,0x0A10}", 1)),
        ("NARROW: 0x35/0x36 dropped",        rf.replace("{0x35,0x51EC},{0x36,0x51EC},", "", 1)),
        ("NARROW: head 0x0A wrong",          rf.replace("    at1846_write(0x0A, rf_rx_0a());\n    at1846_write(0x13", "    at1846_write(0x0A, 0x43A0);\n    at1846_write(0x13", 1)),
        ("NARROW: selector always wide",     rf.replace("if(g_ana_wide) rf_ana_wide_profile(khz); else rf_ana_narrow_profile();",
                                                        "rf_ana_wide_profile(khz);", 1)),
        ("NARROW: the tail loop deleted", rf.replace("        at1846_write((uint8_t)g_ana_narrow_tail[i][0], g_ana_narrow_tail[i][1]);", "        (void)0;", 1)),
        ("NARROW: the tail loop bounded at 4", rf.replace("i<sizeof(g_ana_narrow_tail)/sizeof(g_ana_narrow_tail[0]);", "i<4u;", 1)),
    ]
    for why, mutated in nfaults:
        if mutated == rf:
            print("  SELFTEST BROKEN: could not inject '%s' — the anchor text moved" % why); bad += 1; continue
        e = check_narrow(mutated)
        print("  %-34s -> %s" % (why, "caught" if e else "*** NOT CAUGHT ***"))
        if not e:
            bad += 1
    nerrs = check_narrow(rf)
    print("  %-34s -> %s" % ("unmutated rf.inc.c (NARROW)", "clean" if not nerrs else "*** FAILS *** %s" % nerrs))
    txerrs = check_tx(rf) + nerrs
    print("  %-34s -> %s" % ("unmutated rf.inc.c (TX profile)", "clean" if not txerrs else "*** FAILS *** %s" % txerrs))
    faults2 = [("RX: triple 32,34,33 (order)", body.replace("{0x32,0x75E3},{0x33,0x4495},{0x34,0x2B89}", "{0x32,0x75E3},{0x34,0x2B89},{0x33,0x4495}", 1))]
    for why, mutated in faults2:
        if mutated == body:
            print("  SELFTEST BROKEN: could not inject '%s'" % why); bad += 1; continue
        e = check(src[:m.start(2)] + mutated + src[m.end(2):])
        print("  %-34s -> %s" % (why, "caught" if e else "*** NOT CAUGHT ***"))
        if not e:
            bad += 1
    return 1 if bad or errs or txerrs else 0


def main():
    private_ref.need(C.IMAGE)
    for need in (AUDIO, C.RFINC):          # the lab is a FLAT deploy; both sides may be absent there
        if not os.path.exists(need):
            print("SKIP: %s not present" % need); return 0
    if "--selftest" in sys.argv:
        return selftest()
    if "--show" in sys.argv:
        show(); return 0
    errs = check() + check_tx() + check_narrow()
    if errs:
        print("g_stock_rxaudio does NOT match the D878 image / is not fully decoded:")
        for e in errs:
            print("  " + e)
        print("\nFAIL: %d problem(s): decode the register against stock's AT1846S driver, then table it." % len(errs))
        return 1
    ours = shipped()
    print("g_stock_rxaudio: %d entries — bandwidth profile matches D878 at1846s_map_wide, "
          "all other registers decoded, no frequency/band words; analog TX profile + 0x44 table + 12.5 kHz profile = stock." % len(ours))
    return 0


if __name__ == "__main__":
    sys.exit(main())
