"""check_bandplan — the band-plan constants ARE the PA calibration's, and a hop cannot cross bands blind.

TWO PARTS.

PART 1 — THE CONSTANTS. Five numbers in bandplan.inc.c (BP_VHF_LO/HI, BP_UHF_LO/HI, BP_BAND_SPLIT) mirror cal_apc()'s
constants in rf.inc.c, and this gate holds them together: a comment claiming they are checked, with no gate behind it,
is worse than no gate, because it reads as coverage. cal_apc() indexes a per-MHz NAND table clamped at idx 38 (VHF from
136 MHz) and idx 80 (UHF from 400 MHz); OUTSIDE those windows the clamp silently returns the EDGE entry, so the PA is
keyed with a calibration meant for a different frequency — the class of fault that has destroyed a radio.

PART 2 — THE HOP.
A mid-call hop happens WHILE THE PA IS KEYED, and rf_hop_fast() is the path it takes. That path is FAST by
construction: it writes 0x29/0x2A and re-latches, deliberately skipping the VCO calibration, reg 0x05 (sub-band
filter), reg 0x1F (band mux) and DAC0 (the APC). Across the VHF/UHF divide all four are wrong at once, and the APC one
means driving one band's PA with the other band's code.

So two invariants, and neither is visible by reading:
  (a) rf_hop_fast REFUSES a hop that would cross RF_BAND_SPLIT_KHZ, and refuses it BEFORE touching any register -- a
      half-applied cross-band retune is worse than a refused one;
  (b) on a keyed hop it drops the drive to 0, retunes, and re-applies FROM THE NEW FREQUENCY after g_cur_khz has moved.
      The order is the whole point: dac0_apc() clamps against rf_apc_turbo_cap(g_cur_khz), so re-applying before the
      assignment would put the new band's value under the OLD band's ceiling -- a subtler version of the same bug.
And the caller must honour the refusal, or the display reports a channel the radio is not on.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
RF   = fwsrc.path("rf.inc.c")
CALF = fwsrc.path("calfmt.h")   # RF_BAND_SPLIT_KHZ + the APC formula (cf_apc) live here
BP   = fwsrc.path("bandplan.inc.c")
DMR  = fwsrc.path("mode_dmr.inc.c")
BPS  = fwsrc.path("bandplan_store.inc.c")   # mastership's boot init

err = []


def need(cond, msg):
    if not cond:
        err.append(msg)
    return cond


def strip_comments(src):
    """Blank out C comments, keeping length and newlines. The wiring checks below match CODE, and a
    commented-out call is UNWIRED -- the trap check_vocoder_tone.py shipped without and had to be
    taught. String literals are respected so a "/*" inside one cannot start a comment."""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c == '"' or c == "'":
            q = c; out.append(c); i += 1
            while i < n:
                out.append(src[i])
                if src[i] == '\\' and i + 1 < n:
                    i += 1
                    if i < n: out.append(src[i])
                elif src[i] == q:
                    i += 1; break
                else:
                    i += 1
            continue
        if c == '/' and i + 1 < n and src[i + 1] == '*':
            j = src.find('*/', i + 2); j = n if j < 0 else j + 2
            out.append(''.join('\n' if ch == '\n' else ' ' for ch in src[i:j])); i = j; continue
        if c == '/' and i + 1 < n and src[i + 1] == '/':
            j = src.find('\n', i); j = n if j < 0 else j
            out.append(' ' * (j - i)); i = j; continue
        out.append(c); i += 1
    return ''.join(out)


def body_of(code, name):
    """Brace-balanced body of `static <type> name(...)`, or None."""
    m = re.search(r"^static\s+[A-Za-z_][\w \t*]*\b" + re.escape(name) + r"\s*\([^;{]*\)\s*\{",
                  code, re.M)
    if not m:
        return None
    i, depth = m.end() - 1, 0
    while i < len(code):
        if code[i] == '{': depth += 1
        elif code[i] == '}':
            depth -= 1
            if depth == 0:
                return code[m.end():i]
        i += 1
    return None


def defines(code):
    return {m.group(1): int(m.group(2), 0)
            for m in re.finditer(r"^#define\s+(\w+)\s+(0x[0-9A-Fa-f]+|\d+)u?\s*$", code, re.M)}


def main():
    rf, bp, dmr = strip_comments(open(RF).read()), strip_comments(open(BP).read()), strip_comments(open(DMR).read())
    cf = strip_comments(open(CALF).read())
    d_rf, d_bp = defines(rf), defines(bp)
    d_rf.update(defines(cf))

    # ---- PART 1: the constants ------------------------------------------------------------------
    split = d_rf.get("RF_BAND_SPLIT_KHZ")
    need(split is not None,
         "rf.inc.c: RF_BAND_SPLIT_KHZ is not defined. It is the VHF/UHF divide -- the line where\n"
         "        cal_apc() changes to a different NAND calibration entirely.")

    need(re.search(r"cal_valid\(\)\s*\?\s*cf_apc\(g_calimg,\s*khz,\s*pl\)", body_of(rf, "cal_apc") or ""),
         "rf.inc.c: cal_apc() must be calfmt.h's cf_apc() on the loaded cal image (one implementation).")
    cal = body_of(cf, "cf_apc")
    if need(cal is not None, "calfmt.h: cf_apc() not found -- it is the authority for every number here."):
        # the branch must use the NAME, not a re-typed literal
        need(re.search(r"khz\s*>=\s*RF_BAND_SPLIT_KHZ\s*\)\s*\{\s*bo\s*=", cal) and not re.search(r"\b200000u?\b", cal),
             "cal_apc()'s band branch is not written in terms of RF_BAND_SPLIT_KHZ. With a bare literal\n"
             "        there, the hop guard and the calibration can diverge silently -- and they would\n"
             "        diverge in the direction of keying a PA on the wrong band's cal.")
        # the two windows, read straight out of cal_apc's own arithmetic
        got = {}
        anchors = re.findall(r"khz\s*-\s*(\d+)\s*;.*?idx\s*>\s*(\d+)u\s*\)\s*idx\s*=\s*\2u", cal, re.S)
        need(len(anchors) == 2,
             "cal_apc(): could not read the two per-band windows (anchor kHz + clamp index). The gate\n"
             "        must derive them, not be told them -- found %d." % len(anchors))
        if len(anchors) == 2:
            (uhf_lo, uhf_ix), (vhf_lo, vhf_ix) = anchors      # UHF branch is written first
            got["BP_UHF_LO"] = int(uhf_lo)
            got["BP_UHF_HI"] = int(uhf_lo) + int(uhf_ix) * 1000
            got["BP_VHF_LO"] = int(vhf_lo)
            got["BP_VHF_HI"] = int(vhf_lo) + int(vhf_ix) * 1000
            # CONTAINMENT, not equality: the plan must sit INSIDE the calibrated window. Stock's UHF APC table is 121
            #   entries (400-520 MHz) while its band limit for this variant is 400-480: a band narrower than the cal is
            #   normal; a band WIDER is the bug.
            for k, v in sorted(got.items()):
                bp = d_bp.get(k)
                ok = bp is not None and ((bp >= v) if k.endswith("_LO") else (bp <= v))
                need(ok,
                     "bandplan.inc.c %s = %s lies OUTSIDE cal_apc()'s own window (%s %d, anchor + clamp*1 MHz).\n"
                     "        Outside that window cal_apc returns the EDGE entry, so the plan would let\n"
                     "        an operator configure a hopset the calibration cannot describe."
                     % (k, bp, ">=" if k.endswith("_LO") else "<=", v))

    need(d_bp.get("BP_BAND_SPLIT") == split,
         "bandplan.inc.c BP_BAND_SPLIT = %s but rf.inc.c RF_BAND_SPLIT_KHZ = %s. These MUST be one\n"
         "        number: the plan refuses a straddling range on one, and the hop refuses a crossing\n"
         "        retune on the other." % (d_bp.get("BP_BAND_SPLIT"), split))

    # ---- PART 2: the hop -----------------------------------------------------------------------
    hop = body_of(rf, "rf_hop_fast")
    if need(hop is not None, "rf.inc.c: rf_hop_fast() not found -- it is the KEYED mid-call retune path."):
        # (a) the guard, and it must come FIRST
        mg = re.search(r"\(\s*khz\s*>=\s*RF_BAND_SPLIT_KHZ\s*\)\s*!=\s*"
                       r"\(\s*g_cur_khz\s*>=\s*RF_BAND_SPLIT_KHZ\s*\)", hop)
        need(mg,
             "rf_hop_fast() has no band-crossing guard. This path SKIPS the VCO cal, reg 0x05, reg\n"
             "        0x1F and the APC, so a VHF<->UHF hop lands unlocked, through the wrong filter and\n"
             "        front end, driving the PA at the other band's calibration. (#123, R1's failure class)")
        m_first_write = re.search(r"\bat1846_(write|read)\s*\(", hop)
        if mg and m_first_write:
            need(mg.start() < m_first_write.start(),
                 "the band guard runs AFTER the first AT1846S access. It must be the FIRST thing in\n"
                 "        rf_hop_fast(): a half-applied cross-band retune is worse than a refused one.")
        need(re.search(r"g_fh_bandrej\s*\+\+", hop),
             "a refused hop is not counted. A radio silently sitting out dwells while the schedule\n"
             "        moves looks exactly like a dead link -- `dmr2 stat` must be able to say which.")

        # (b) break-before-make, in the right ORDER
        m_drop  = re.search(r"dac0_apc\s*\(\s*0\s*\)", hop)
        m_assign= re.search(r"g_cur_khz\s*=\s*khz\s*;", hop)
        need(m_drop, "rf_hop_fast() does not drop the PA drive to 0 before retuning. The PA must not be\n"
                     "        driven while the synthesiser is being moved and re-latched (break-before-make,\n"
                     "        the discipline PE5/PE6 already use and stock's slot gate applies every 30 ms).")
        need(m_assign, "rf_hop_fast() no longer publishes g_cur_khz -- dac0_apc()'s own per-band clamp reads it.")
        if m_assign:
            after = hop[m_assign.end():]
            need(re.search(r"dac0_apc\s*\(", after),
                 "THE APC IS NEVER RE-APPLIED AFTER THE RETUNE. The PA keeps the code latched at\n"
                 "        key-down, for the band it was on THEN.")
            need(re.search(r"rf_apc_eff\s*\(\s*khz\s*\)", after),
                 "the post-hop APC is not derived from the NEW frequency via rf_apc_eff(khz). A cached\n"
                 "        or constant value defeats the point: the drive must follow the frequency.")
            need(re.search(r"g_slotgate_apc\s*=\s*a\s*;", after),
                 "the slot gate's cached APC is not updated. It re-applies its own copy on every\n"
                 "        RF_TIMING edge (~30 ms), so a stale copy overwrites the re-apply within a slot.\n"
                 "        (Inert today -- slotgate_arm has never run, #92 -- which is exactly why a\n"
                 "        person would not connect the two when #92 is fixed.)")
            # never radiate unlocked: the keyed re-apply is guarded by the lock verdict, and a miss OWES it
            need(re.search(r"if\s*\(\s*g_fh_hop_locked\s*\)\s*\{[^}]*?dac0_apc\s*\(\s*a\s*\)", after),
                 "rf_hop_fast() re-applies the drive without checking the hop LOCKED. A keyed hop that\n"
                 "        missed lock then radiates off-frequency until the watchdog's next poll (E-0305 on\n"
                 "        one radio at VHF, 2/5 two-band Between-overs runs).")
            need(re.search(r"g_hop_drive_owed\s*=\s*a\s*;", after),
                 "an unlocked keyed hop holds the drive off but does not OWE it -- nothing restores it, so\n"
                 "        the rest of the dwell goes out silent.")
        # the repay is ONE helper (pll_repay_owed) that the watchdog calls — both the quiet poll and the keyed repair's
        # relock wait — so the body checked is the helper's, and the watchdog must still call it.
        wd = body_of(rf, "pll_watchdog_poll")
        rp = body_of(rf, "pll_repay_owed")
        need(wd is not None and rp is not None and re.search(r"if\s*\(\s*rf_pll_locked\s*\(\s*\)\s*\)\s*\{[^}]*?if\s*\(\s*r30\s*&\s*0x0040u?\s*\)\s*\(void\)\s*pll_repay_owed\s*\(", wd)
             and re.search(r"uint8_t\s+a\s*=\s*g_hop_drive_owed\s*;.*?g_slotgate_apc\s*=\s*a\s*;", rp, re.S)
             # ... and the repay actually DRIVES (dac0_apc(a)), and both keyed repairs' relock waits repay
             and re.search(r"dac0_apc\s*\(\s*a\s*\)", rp)
             and len(re.findall(r"if\s*\(\s*rf_pll_locked\s*\(\s*\)\s*\)\s*\{\s*\(void\)\s*pll_repay_owed\s*\(\s*\)\s*;\s*break;", wd)) >= 2,
             "pll_watchdog_poll() never repays an owed drive: an over whose keyed hop missed lock stays\n"
             "        silent until the next dwell's hop, even after the PLL relocks.")
        if m_drop and m_assign:
            need(m_drop.start() < m_assign.start(),
                 "the drive is dropped AFTER g_cur_khz moves. Break-before-make means before the retune.")

    # ---- the caller must honour the refusal -----------------------------------------------------
    tick = body_of(dmr, "fh_hop_tick")
    if need(tick is not None, "mode_dmr.inc.c: fh_hop_tick() not found -- it is rf_hop_fast()'s only caller."):
        need(re.search(r"if\s*\(\s*!\s*rf_hop_fast\s*\(\s*khz\s*\)\s*\)\s*return\s*;", tick),
             "fh_hop_tick() ignores rf_hop_fast()'s return. A REFUSED hop would then be counted as a\n"
             "        hop and published as the live channel -- putting a frequency the radio is NOT on\n"
             "        onto the display and the trail. An operator would chase the link on the wrong one.")
        need(re.search(r"g_fh_lock_us\s*\+\s*g_fh_apc_us|g_fh_apc_us\s*\+\s*g_fh_lock_us", tick),
             "g_fh_us no longer excludes the APC break-before-make. It is documented to mean THE RETUNE\n"
             "        and has been tracked at ~121 us across every run; letting the drive writes leak in\n"
             "        silently redefines a number wearing the same name.")


    # THE REJECTION MUST BE VISIBLE WHEN EVERY HOP IS REFUSED. g_fh_hops counts SUCCESSFUL hops, so a plan spanning
    # both bands leaves it at 0 and suppresses any report guarded by it. Printing the band count inside `if(g_fh_hops)`
    # hides the one diagnostic that explains a dead-looking link exactly when it is needed.
    stat = strip_comments(open(DMR).read())
    m_rej = re.search(r"if\s*\(\s*g_fh_bandrej\s*\)\s*\{", stat)
    need(m_rej,
         "nothing reports g_fh_bandrej under its OWN condition. A radio refusing every hop shows no\n"
         "        hops and no reason — the counter exists precisely to prevent that, and guarding it on\n"
         "        g_fh_hops (which counts only SUCCESSFUL hops) makes it invisible in the one case that\n"
         "        matters.")
    m_hops = re.search(r"if\s*\(\s*g_fh_hops\s*\)\s*\{", stat)
    if m_rej and m_hops:
        need(m_rej.start() < m_hops.start(),
             "the g_fh_bandrej report sits inside or after the `if(g_fh_hops)` block. It must be\n"
             "        reachable when g_fh_hops is ZERO — that is the whole point of it.")

    # the worst-lock figure counts LOCKED hops only — a deadline expiry is a nolock, not a slow lock
    need(re.search(r"if\(locked && g_fh_lock_us > g_fh_lock_us_max\) g_fh_lock_us_max = g_fh_lock_us;", rf)
         and not re.search(r"(?<!locked && )g_fh_lock_us > g_fh_lock_us_max\) g_fh_lock_us_max", rf.replace("if(locked && g_fh_lock_us", "")),
         "rf.inc.c: lock_us(worst) takes a hop that TIMED OUT (FH_LOCK_US_MAX) as its worst lock — a nolock reported as a slow\n"
         "        lock")
    # mastership is initialised before bandplan_load's first early return (a blank/refused record would leave g_ms
    # all-zero: "radio 0 is master", and a handover to id 0 taken as ours), and its self id follows a DMR-ID change
    bps = strip_comments(open(BPS).read())
    bl = body_of(bps, "bandplan_load") or ""
    i_init = bl.find("ms_init(&g_ms, (uint16_t)rid_dmr_id(), 0u, 0u);")
    # ...on the BOOT path only: a runtime `plan load` with no / a refused record must not demote a master
    need(re.search(r"static void bandplan_load\(int boot\)", bps) and
         re.search(r"#ifndef BPS_FAULT_RUNTIME_DEMOTES[^\n]*\n\s*if\(boot == 1\)\s*#endif\s*ms_init\(&g_ms, \(uint16_t\)rid_dmr_id\(\), 0u, 0u\);", bps) and
         "bandplan_load(argc > 2 && streq(argv[2], \"stored\") ? 2 : 0);" in bps and "bandplan_load(1);" in strip_comments(open(fwsrc.path("main.c")).read()),
         "bandplan_store.inc.c: a runtime `plan load` re-inits mastership before its blank/refused returns — a live master is\n"
         "        demoted to term 0 while the console says 'RAM plan unchanged'")
    # ...and a runtime load never moves the term BACKWARDS (live term above the record's stands) ...by VERSION, keeping
    #   a newer live plan WHOLE (g_bp = save) and never re-initing mastership on an equal version; and `plan load` is
    #   refused while a pairing is undecided ...per CHANNEL: the reload is the selected channel's plan (bpc_select),
    #   compared by ITS version (the live one snapshotted first), and only an older live plan (or `stored`) restores
    #   mastership from the radio's record
    need(re.search(r"const bandplan_t live = g_bp; const uint16_t lt = g_bp_term, ls = g_bp_seq; const int hm = g_hop_mode;\s*"
                   r"\(void\)bpc_select\(g_bpc_slot, g_bpc_khz, g_bpc_hb\);\s*"
                   r"#ifndef BPS_FAULT_RUNTIME_TERM_BACK[^\n]*\n\s*if\(boot == 0\)\{\s*const uint32_t was = \(\(uint32_t\)lt << 16\) \| ls, "
                   r"stored = bp_version\(\);\s*if\(was > stored\)\{ g_bp = live; g_bp_term = lt; g_bp_seq = ls; g_hop_mode = hm; g_bps_kept_live\+\+; return; \}\s*"
                   r"if\(was == stored\)\{[^}]*return; \}\s*\}\s*#endif\s*"
                   r"if\(have\) bps_ms_restore\(&f\);", bps)
         and re.search(r'if\(streq\(s, "load"\)\)\{\s*if\(g_pend\.pending\)\{ puts_\([^;]*;\s*return; \}', bps),
         "bandplan_store.inc.c: a runtime `plan load` moves mastership back to the stored (older) term — slaves refuse the\n"
         "        master's adverts as stale and its plan versions fail anti-rollback")
    i_ret = bl.find("return")
    need(i_init >= 0 and (i_ret < 0 or i_init < i_ret),
         "bandplan_store.inc.c: bandplan_load() can return before ms_init(&g_ms, ...) — a blank or refused plan record leaves\n"
         "        mastership all-zero (self 0, master 0)")
    need(re.search(r"static void bandplan_identity_follow\(void\)\{ ms_set_self\(&g_ms, \(uint16_t\)rid_dmr_id\(\)\); \}", bps),
         "bandplan_store.inc.c: mastership's self id does not follow a DMR-ID change")
    # a mastership RECLAIM cancels a grant still being aired (else: two masters)
    bpw = strip_comments(open(fwsrc.path("bandplan_wire.inc.c")).read())
    need(re.search(r"if \(ms_tick\(&g_ms, k_ticks\) == MS_ADVERTISE\) \{ g_bpw_reclaim\+\+; g_bpw_adv_due = 1u;\s*"
                   r"(?:#ifndef BPW_FAULT_GRANT_SURVIVES_RECLAIM[^\n]*\n\s*)?g_bpw_grant_due = 0u;", bpw),
         "bandplan_wire.inc.c: a mastership reclaim leaves g_bpw_grant_due set — the grant is still aired after this radio\n"
         "        took mastership back, and both radios assert master")
    # `plan save` tells a failed WRITE (stored plan lost) from a refusal (nothing written)
    need(re.search(r"const uint32_t sf0 = g_bps_savefail;", strip_comments(open(fwsrc.path("bandplan_store.inc.c")).read()))
         and re.search(r"if\(g_bps_savefail != sf0\)\{ puts_\(\"plan SAVE FAILED", strip_comments(open(fwsrc.path("bandplan_store.inc.c")).read())),
         "bandplan_store.inc.c: a `plan save` whose flash write did not read back reports \"REFUSED, nothing written\" — the stored\n"
         "        plan is already erased and the next boot uses the defaults")
    # every plan / hopset EDITOR is refused while a pairing is undecided
    bps4 = strip_comments(open(fwsrc.path("bandplan_store.inc.c")).read())
    rth4 = strip_comments(open(fwsrc.path("rtc_hop.inc.c")).read())
    _ed1 = re.search(r"\(streq\(s,\"add\"\) \|\| streq\(s,\"on\"\) \|\| streq\(s,\"off\"\) \|\| streq\(s,\"del\"\) \|\| streq\(s,\"clear\"\) \|\| streq\(s,\"force\"\) \|\|\s*"
                   r"streq\(s,\"grant\"\)\) && \(pair_pending\(\) \|\| pwz_active\(\)\)\)\{\s*puts_\([^;]*;\s*return;", bps4)
    _ed2 = re.search(r"\(streq\(s,\"range\"\) \|\| streq\(s,\"add\"\) \|\| streq\(s,\"clear\"\)\) && \(pair_pending\(\) \|\| pwz_active\(\)\)\)\{\s*puts_\([^;]*;\s*return;", rth4)
    # ...AHEAD of the handlers it guards (below them — they return — it would guard nothing)
    _h1 = bps4.find('if(streq(s, "load"))'); _h2 = rth4.find('} else if (streq(s,"add") && argc>2){')
    # `hop band live|overs` edits the plan too (its Band Change flag): refused the same way, before the edit
    _ed3 = re.search(r"if\(pair_pending\(\) \|\| pwz_active\(\)\)\{\s*puts_\(\"hop band: REFUSED[^;]*;\s*return;\s*\}\s*\(void\)plan_edit\(PLAN_ED_FLAGS", rth4)
    need(_ed3, "rtc_hop.inc.c: `hop band` edits the plan's Band Change while a pairing is undecided")
    need(_ed1 and _ed2 and _h1 > _ed1.start() and _h2 > _ed2.start(),
         "bandplan_store.inc.c / rtc_hop.inc.c: a plan or hopset edit is accepted while a pairing is undecided — `pair confirm`\n"
         "        saves it under the handover's version (one version, two plans: an FH PLAN MISMATCH nothing resolves)")
    # a reload keeps the terms the net has heard (Take Master must land above them)
    need(re.search(r"const uint16_t heard0 = ms_term_seen\(&g_ms\);\s*ms_init\(&g_ms, [^;]*;\s*(?:#ifndef BPS_FAULT_RELOAD_FORGETS_HEARD[^\n]*\n\s*)?"
                   r"if \(heard0 > g_ms\.term_heard\) g_ms\.term_heard = heard0;", bps4),
         "bandplan_store.inc.c: `plan load stored` forgets the terms the net has heard — the next Take Master re-uses a version a peer "
         "already holds with a different plan")
    # A PLAN PER CHANNEL. The version two radios compare is the SELECTED CHANNEL's plan's (not mastership's term); a
    # save writes that channel's plan AND mastership (the radio's record — a save that skips it forgets a Take Master at
    # the next boot); a Take Master re-issues the selected plan under its new term at seq 0.
    need(re.search(r"static uint32_t bp_version\(void\)\{ return ms_version\(g_bp_term, g_bp_seq\); \}", bps4),
         "bandplan_store.inc.c: bp_version() is not the selected channel's (g_bp_term, g_bp_seq) — a channel's plan compared under\n"
         "        mastership's term out-ranks (or under-ranks) a peer's same edit after any channel change (Stage 1)")
    need(re.search(r"if\(!bpc_put\(g_bpc_slot, &g_bp, g_bp_term, g_bp_seq\) \|\| !bps_write_ms\(g_ms\.term, g_ms\.is_master\)\)\{ g_bps_savefail\+\+; return 0; \}",
                   body_of(bps4, "bandplan_save") or ""),
         "bandplan_store.inc.c: bandplan_save() does not write BOTH the channel's plan and mastership — a Take Master / grant is\n"
         "        forgotten at the next boot, or the plan saved under a term the radio no longer holds (Stage 1)")
    need(re.search(r"if \(ms_force\(&g_ms\) != MS_BECAME_MASTER\) return 0;\s*g_bp_term = g_ms\.term;\s*g_bp_seq = 0u;",
                   body_of(bps4, "bp_force_master") or ""),
         "bandplan_store.inc.c: Take Master no longer re-issues the selected channel's plan under the new term at seq 0 — `plan force`\n"
         "        stops resolving a mismatch and a stale peer's plan out-ranks the new master's (Stage 1)")
    # a grant to this radio's own id is refused before anything airs
    need(re.search(r"if\(\(uint16_t\)to == g_ms\.self_id\)\{ puts_\([^;]*;\s*return; \}\s*if\(ms_grant\(", bps4),
         "bandplan_store.inc.c: `plan grant <own id>` airs a grant nobody answers and reclaims at term+2")
    # ...and the menu's Take Master (the same refusal on the operator's path, R-U1)
    sap5 = strip_comments(open(fwsrc.path("settings_apply.inc.c")).read())
    need(re.search(r"case ACT_PLAN_FORCE:\s*(?:#ifndef SETAP_FAULT_FORCE_WHILE_PAIRING[^\n]*\n\s*)?"
                   r"if \(pair_pending\(\) \|\| pwz_active\(\)\) return SETAP_BAD;\s*(?:#endif\s*)?if \(!bp_force_master\(\)\) return SETAP_BAD;", sap5),
         "settings_apply.inc.c: the menu's Take Master seizes mastership while a pairing is undecided — the console refuses it")
    # ...and ANY change of mastership: the grant airs only while it is the handover still promised
    need(re.search(r"(?:#ifndef BPW_FAULT_GRANT_SURVIVES_CHANGE[^\n]*\n\s*)?if \(g_bpw_grant_due && !\(g_ms\.ho_pending && g_ms\.ho_to == g_bpw_grant_to && "
                   r"\(uint16_t\)\(ms_term_seen\(&g_ms\) \+ 1u\) == g_bpw_grant_term\)\)\s*g_bpw_grant_due = 0u;\s*(?:#endif\s*)?if \(g_bpw_grant_due\) \{", bpw),   # the term SEEN
         "bandplan_wire.inc.c: a grant goes on airing after a `plan force` / push / step-down / load / undo changed mastership —\n"
         "        the successor adopts term+1 next to a forced master")
    # ...and the follower is CALLED from the identity chokepoint, before its call-wire early return
    cw = strip_comments(open(fwsrc.path("call_wire.inc.c")).read())
    cif = body_of(cw, "call_identity_follow") or ""
    i_f, i_r = cif.find("bandplan_identity_follow();"), cif.find("return")
    need(i_f >= 0 and (i_r < 0 or i_f < i_r),
         "call_wire.inc.c: call_identity_follow() does not call bandplan_identity_follow() before its first return — the\n"
         "        mastership self id stays the boot-time DMR ID after an ID change")

    # THE CHANNEL'S HOP BANDS reach every hopset question. The plan's walk takes a band mask (bandplan.inc.c bp_*_in);
    # rtc_hop's four hopset functions must pass the channel's selection (hop_sel). One of the four on the whole plan = a
    # radio whose slow schedule, burst picks or Between-overs walk disagree about the set. The selection is the
    # channel's OWN plan's bands (g_bp is the selected channel's): every band it has a range switched on in. A selection
    # narrower than that = a channel that silently skips part of its plan.
    rth6 = strip_comments(open(fwsrc.path("rtc_hop.inc.c")).read())
    bp6  = strip_comments(open(BP).read())     # (`bp` is reused as a number further up)
    need(re.search(r"^\s*return bp_bands_on\(\);\s*$", body_of(rth6, "hop_sel") or "", re.M),
         "rtc_hop.inc.c: hop_sel() is not bp_bands_on() — the channel's own plan's bands no longer decide the hopset (Stage 1)")
    need(re.search(r"g_hop_mode \? bp_total_in\(hop_sel\(\)\) : g_hopset_n", body_of(rth6, "hop_N") or ""),
         "rtc_hop.inc.c: hop_N() does not count the channel's selected bands (bp_total_in(hop_sel()))")
    need(re.search(r"g_hop_mode \? bp_freq_hz_in\(idx, hop_sel\(\)\)", body_of(rth6, "hop_freq_hz") or ""),
         "rtc_hop.inc.c: hop_freq_hz() does not walk the channel's selected bands — its index space and hop_N()'s disagree")
    need(re.search(r"bp_total_in\(hop_sel\(\) & \(1u << \(band & 1u\)\)\)", body_of(rth6, "hop_band_count") or "")
         and re.search(r"bp_freq_hz_in\(k, hop_sel\(\) & \(1u << \(band & 1u\)\)\)", body_of(rth6, "hop_band_khz") or ""),
         "rtc_hop.inc.c: hop_band_count()/hop_band_khz() do not narrow the channel's selection to the band — burst picks\n"
         "        and Between overs would see a band the channel does not hop")
    need(re.search(r"return bp_total_in\(BP_BANDS_ALL\);", body_of(bp6, "bp_total") or "")
         and re.search(r"return bp_freq_hz_in\(idx, BP_BANDS_ALL\);", body_of(bp6, "bp_freq_hz") or ""),
         "bandplan.inc.c: bp_total()/bp_freq_hz() are not the ONE masked walk on every band — a second walk to drift (P1)")

    # ...and a new CHANNEL under a running hop re-lands: its frequency picks the bands (Own), but the hop owns the tune,
    # so the one channel setter must invalidate the landing or the radio sits on the old band's channel — deaf to its
    # net — until the next 8 s dwell edge (seen moving from a UHF to a VHF burst-FH channel: still on 401.040 MHz).
    ch6 = strip_comments(open(fwsrc.path("channels.inc.c")).read())
    need(re.search(r"if\(!tune_now && g_mode != MODE_ANALOG && hop_N\(\)\)\{\s*(?:#ifndef CHAN_FAULT_FREQ_NO_RELAND[^\n]*\n\s*)?"
                   r"g_fh_last_ctr = 0xFFFFFFFFu;\s*(?:#endif\s*)?return 1;\s*\}", body_of(ch6, "radio_set_channel_khz") or ""),
         "channels.inc.c: radio_set_channel_khz() stores a new channel under a running hop without invalidating the landing —\n"
         "        a VHF channel selected from a UHF one stays on a UHF channel until the next dwell edge (re-land)")

    if err:
        print("check_bandplan: %d PROBLEM(S)" % len(err))
        for e in err:
            print("  - %s" % e)
        return 1
    print("check_bandplan: OK (split %d kHz shared with cal_apc; VHF %d-%d / UHF %d-%d derived from its\n"
          "                own table; the keyed hop refuses a band crossing and re-applies the drive)"
          % (split, d_bp.get("BP_VHF_LO"), d_bp.get("BP_VHF_HI"), d_bp.get("BP_UHF_LO"), d_bp.get("BP_UHF_HI")))
    return 0


def selftest():
    """Fault injection. Every case leaves the firmware COMPILING and, on a same-band bench, BEHAVING —
    which is why only a machine catches them."""
    import gateproof
    return gateproof.prove(__file__, [
        # --- the guard ---
        ("the band-crossing guard removed", "rf.inc.c",
         "    if((khz >= RF_BAND_SPLIT_KHZ) != (g_cur_khz >= RF_BAND_SPLIT_KHZ)){",
         "    if(0){"),
        ("the guard moved AFTER the first register access", "rf.inc.c",
         ["    if((khz >= RF_BAND_SPLIT_KHZ) != (g_cur_khz >= RF_BAND_SPLIT_KHZ)){\n"
          "        g_fh_bandrej++;\n"
          "        return 0;                     /* stay on the current channel; g_cur_khz unchanged */\n"
          "    }\n",
          "    uint16_t r = at1846_read(0x30);                        /* keep the LIVE enables (tx_on included) */"],
         ["",
          "    uint16_t r = at1846_read(0x30);\n"
          "    if((khz >= RF_BAND_SPLIT_KHZ) != (g_cur_khz >= RF_BAND_SPLIT_KHZ)){ g_fh_bandrej++; return 0; }"]),
        ("a refused hop is not counted", "rf.inc.c",
         "        g_fh_bandrej++;\n", ""),
        # --- the drive ---
        ("the APC re-apply removed (THE defect this task is about)", "rf.inc.c",
         "            if(!g_slotgate_armed || g_slotgate_last) dac0_apc(a);\n", ""),
        ("the re-apply uses a cached value instead of the new frequency's cal", "rf.inc.c",
         "        uint8_t a = rf_apc_eff(khz);", "        uint8_t a = g_slotgate_apc;"),
        ("break-before-make dropped (the PA driven through the retune)", "rf.inc.c",
         "if(g_tx_active){ apc_was = 1; uint32_t a0 = DWT_CYCCNT; g_slotgate_apc = 0u; dac0_apc(0); apc_cyc += DWT_CYCCNT - a0; }",
         "if(g_tx_active){ apc_was = 1; }"),
        ("the slot gate's cached APC left stale", "rf.inc.c",
         "        g_slotgate_apc = a;\n", ""),
        ("the keyed re-apply no longer waits for lock", "rf.inc.c",
         "        if(g_fh_hop_locked){", "        if(1){"),
        ("an unlocked keyed hop does not owe its drive", "rf.inc.c",
         "g_hop_drive_owed = a; g_hop_keyed_held++;", "g_hop_keyed_held++;"),
        ("the watchdog never repays an owed drive", "rf.inc.c",
         "g_slotgate_apc = a; g_hop_drive_owed = 0u;", "g_hop_drive_owed = 0u;"),
        ("the repay stamps the slot gate but never drives", "rf.inc.c",
         "    if(!g_slotgate_armed || g_slotgate_last) dac0_apc(a);\n    __asm__ volatile(\"msr primask, %0\" :: \"r\"(pm) : \"memory\");\n    g_hop_drive_repaid++;",
         "    __asm__ volatile(\"msr primask, %0\" :: \"r\"(pm) : \"memory\");\n    g_hop_drive_repaid++;"),
        ("a keyed repair's relock wait no longer repays", "rf.inc.c",
         "if(rf_pll_locked()){ (void)pll_repay_owed(); break; } } }", "if(rf_pll_locked()){ break; } } }"),
        ("the watchdog's quiet poll no longer calls the repay", "rf.inc.c",
         "if(r30 & 0x0040u) (void)pll_repay_owed();", "if(r30 & 0x0040u) (void)0;"),
        ("the re-apply moved BEFORE g_cur_khz (new value, old band's ceiling)", "rf.inc.c",
         "    g_cur_khz = khz;\n", ""),
        ("a timed-out hop counted as the worst lock", "rf.inc.c",
         "if(locked && g_fh_lock_us > g_fh_lock_us_max)", "if(g_fh_lock_us > g_fh_lock_us_max)"),
        # --- mastership's init ---
        ("bandplan_load returns before initialising mastership", "bandplan_store.inc.c",
         "    ms_init(&g_ms, (uint16_t)rid_dmr_id(), 0u, 0u);\n", ""),
        ("a failed write reported as nothing written", "bandplan_store.inc.c",
         "            if(g_bps_savefail != sf0){ puts_(\"plan SAVE FAILED", "            if(0){ puts_(\"plan SAVE FAILED"),
        ("`plan force` while a pairing is undecided", "bandplan_store.inc.c",
         "streq(s,\"clear\") || streq(s,\"force\") ||", "streq(s,\"clear\") ||"),
        ("a reload forgets the heard terms", "bandplan_store.inc.c",
         "    if (heard0 > g_ms.term_heard) g_ms.term_heard = heard0;\n", ""),
        ("a grant to our own id", "bandplan_store.inc.c",
         "        if((uint16_t)to == g_ms.self_id){", "        if(0){"),
        ("the menu's Take Master while a pairing is undecided", "settings_apply.inc.c",
         "            if (pair_pending() || pwz_active()) return SETAP_BAD;\n", ""),
        ("the plan-editor refusal moved below the `load` handler", "bandplan_store.inc.c",
         ['    if((streq(s,"add") || streq(s,"on") || streq(s,"off") || streq(s,"del") || streq(s,"clear") || streq(s,"force") ||\n        streq(s,"grant")) && (pair_pending() || pwz_active())){\n        puts_("plan: REFUSED — a pairing is undecided (`pair confirm`, `pair reject` or `pair cancel` first)\\n"); return;\n    }\n#endif\n', '    if(streq(s, "load")){'],   # the refusal (code only) out, then into the load branch
         ['#endif\n', '    if(streq(s, "load")){\n    if((streq(s,"add") || streq(s,"on") || streq(s,"off") || streq(s,"del") || streq(s,"clear") || streq(s,"force") ||\n        streq(s,"grant")) && (pair_pending() || pwz_active())){\n        puts_("plan: REFUSED — a pairing is undecided (`pair confirm`, `pair reject` or `pair cancel` first)\\n"); return;\n    }\n']),
        ("`hop band` while a pairing is undecided", "rtc_hop.inc.c",
         "            if(pair_pending() || pwz_active()){ puts_(\"hop band: REFUSED", "            if(0){ puts_(\"hop band: REFUSED"),
        ("`hop range` while a pairing is undecided", "rtc_hop.inc.c",
         "if ((streq(s,\"range\") || streq(s,\"add\")", "if ((streq(s,\"add\")"),
        ("a grant keeps airing after mastership changed", "bandplan_wire.inc.c",
         "    if (g_bpw_grant_due && !(g_ms.ho_pending && g_ms.ho_to == g_bpw_grant_to && (uint16_t)(ms_term_seen(&g_ms) + 1u) == g_bpw_grant_term))\n        g_bpw_grant_due = 0u;\n", ""),
        ("the grant guard compares the HELD term (cancels every grant when heard > held)", "bandplan_wire.inc.c",
         "(uint16_t)(ms_term_seen(&g_ms) + 1u) == g_bpw_grant_term))", "(uint16_t)(g_ms.term + 1u) == g_bpw_grant_term))"),
        ("a reclaim keeps airing the grant", "bandplan_wire.inc.c",
         "                                                   g_bpw_grant_due = 0u;\n", ""),
        ("a runtime plan load rolls the term back", "bandplan_store.inc.c",
         "    if(boot == 0){\n        const uint32_t was", "    if(0){\n        const uint32_t was"),
        ("the teardown's revert keeps the newer live plan", "bandplan_store.inc.c",
         "    if(boot == 0){\n        const uint32_t was", "    if(boot != 1){\n        const uint32_t was"),
        ("the revert demotes like a boot", "bandplan_store.inc.c",
         "    if(boot == 1)\n#endif", "    if(boot)\n#endif"),
        ("a newer live plan takes the stored ranges", "bandplan_store.inc.c",
         "        if(was > stored){ g_bp = live; g_bp_term = lt; g_bp_seq = ls; g_hop_mode = hm; g_bps_kept_live++; return; }",
         "        if(was > stored){ g_bps_kept_live++; return; }"),
        ("an equal version re-inits mastership", "bandplan_store.inc.c",
         "        if(was == stored){ g_bps_loaded++; return; }", ""),
        ("Stage 1 the runtime reload is not the selected channel's", "bandplan_store.inc.c",
         "    (void)bpc_select(g_bpc_slot, g_bpc_khz, g_bpc_hb);\n", ""),
        ("Stage 1 a save forgets mastership", "bandplan_store.inc.c",
         "    if(!bpc_put(g_bpc_slot, &g_bp, g_bp_term, g_bp_seq) || !bps_write_ms(g_ms.term, g_ms.is_master)){",
         "    if(!bpc_put(g_bpc_slot, &g_bp, g_bp_term, g_bp_seq)){"),
        ("Stage 1 the version reads mastership's term", "bandplan_store.inc.c",
         "return ms_version(g_bp_term, g_bp_seq); }", "return ms_version(g_ms.term, g_bp_seq); }"),
        ("Stage 1 Take Master keeps the plan's old term", "bandplan_store.inc.c",
         "    g_bp_term = g_ms.term;", ""),
        ("plan load during an undecided pairing", "bandplan_store.inc.c",
         "        if(g_pend.pending){ puts_(\"plan load: REFUSED", "        if(0){ puts_(\"plan load: REFUSED"),
        ("a runtime plan load demotes the master", "bandplan_store.inc.c",
         "    if(boot == 1)\n#endif", "#endif"),
        ("the identity chokepoint stops calling the mastership follower", "call_wire.inc.c",
         "    bandplan_identity_follow();\n    if (!g_call_ready) return;", "    if (!g_call_ready) return;"),
        ("the follower called only after the not-ready return", "call_wire.inc.c",
         "    bandplan_identity_follow();\n    if (!g_call_ready) return;", "    if (!g_call_ready) return;\n    bandplan_identity_follow();"),
        # --- the caller ---
        ("the caller ignores a refusal (reports a channel it is not on)", "mode_dmr.inc.c",
         "    if(!rf_hop_fast(khz)) return;", "    (void)rf_hop_fast(khz);"),
        ("the APC cost leaks into the hop-timing number", "mode_dmr.inc.c",
         "        uint32_t off = g_fh_lock_us + g_fh_apc_us;", "        uint32_t off = g_fh_lock_us;"),
        # --- the constants (the half bandplan.inc.c claimed for weeks) ---
        ("the two split constants diverge", "bandplan.inc.c",
         "#define BP_BAND_SPLIT 200000u", "#define BP_BAND_SPLIT 300000u"),
        ("a band window edited away from the calibration's reach", "bandplan.inc.c",
         "#define BP_VHF_HI 174000u", "#define BP_VHF_HI 180000u"),
        ("cf_apc's branch re-typed as a literal", "calfmt.h",
         "    if(khz>=RF_BAND_SPLIT_KHZ){ bo=0x02u+pl;", "    if(khz>=200000u){ bo=0x02u+pl;"),
        ("cal_apc no longer the shared formula", "rf.inc.c",
         "return cal_valid() ? cf_apc(g_calimg, khz, pl) : 0u;", "return cal_valid() ? cal_u8(0x02u + (uint32_t)pl) : 0u;"),
        ("the rejection report hidden behind the successful-hop count", "mode_dmr.inc.c",
         "    if(g_fh_bandrej){", "    if(g_fh_hops && g_fh_bandrej){"),
        # --- the channel's Hop Bands ---
        ("hop_N counts the whole plan", "rtc_hop.inc.c",
         "g_hop_mode ? bp_total_in(hop_sel()) : g_hopset_n", "g_hop_mode ? bp_total() : g_hopset_n"),
        ("hop_freq_hz walks the whole plan", "rtc_hop.inc.c",
         "g_hop_mode ? bp_freq_hz_in(idx, hop_sel())", "g_hop_mode ? bp_freq_hz(idx)"),
        ("hop_band_count ignores the selection", "rtc_hop.inc.c",
         "return bp_total_in(hop_sel() & (1u << (band & 1u)));", "return bp_total_in(1u << (band & 1u));"),
        ("Stage 1 hop_sel drops a band of the channel's own plan", "rtc_hop.inc.c",
         "    return bp_bands_on();\n}", "    return bp_bands_on() & 2u;\n}"),
        ("bp_total re-walks the ranges itself", "bandplan.inc.c",
         "static uint32_t bp_total(void){ return bp_total_in(BP_BANDS_ALL); }",
         "static uint32_t bp_total(void){ uint32_t t = 0, i; for(i = 0; i < g_bp.n; i++) if(g_bp.r[i].on) t += g_bp.r[i].count; return t; }"),
        ("a new channel under a running hop does not re-land", "channels.inc.c",
         "        g_fh_last_ctr = 0xFFFFFFFFu;\n#endif\n        return 1;", "#endif\n        return 1;"),
        # POSITIVE CONTROL: the gate must not simply notice edits.
        ("a comment reworded (must still PASS)", "rf.inc.c",
         "/* g_slotgate_armed + g_slotgate_last: declared beside g_slotgate_apc; rf_hop_fast reads them. */",
         "/* g_slotgate_armed + g_slotgate_last live beside g_slotgate_apc; rf_hop_fast reads them. */", False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())
