#!/usr/bin/env python3
"""check_pllwd_backoff — the PLL watchdog must be backed off after every retune, as stock does.

Stock never judges a PLL that a retune has just disturbed: its watchdog runs only when a backoff counter is 0, and BOTH
the watchdog itself AND the channel-entry state machine re-arm that counter to 10 — a suppression window on both sides
of the retune. Without the equivalent, pll_watchdog_poll() samples a PLL that is still relocking: on RX every E-0302
landed 5-10 ms behind an E-0303, i.e. the watchdog re-reported the retune's own failure as a second, differently named
fault, which looks like a spontaneous background event on a "flaky" unit.

WHAT IT PINS, and why each half matters:
  1. rf_tune() is a WRAPPER that calls pllwd_retune_hold(). rf_tune_run() has five exits; re-arming
     at each is the per-call-site rule rf.inc.c explicitly rejects, and the next exit added would
     forget. The wrapper is what makes "no exit can miss it" structural.
  2. rf_hop_fast() calls it too — a hop IS a retune.
  3. pll_watchdog_poll() actually CONSULTS g_pllwd_hold_until. A hold nothing reads is decoration.
  4. pllwd_retune_hold() sets a DEADLINE (g_boot_ms + ...; not k_ticks, which is frozen pre-kernel), never a bare flag.
     A flag-style guard on this watchdog can disable it PERMANENTLY (chip_cal_en is left set, so such a condition never
     clears). A deadline expires on its own; a flag does not. This gate refuses a flag.
  5. PLLWD_RETUNE_HOLD_MS is stock's value, 100 — derived, not guessed: stock's poll cadence is
     MEASURED at 100.001 ms (n=1650) and its counter reloads with 10, so the tick is 10 ms and the
     backoff is 10 ticks. (The end-to-end gap after a stock retune measures 327.6-328.1 ms, n=3 —
     that is channel-entry work PLUS the backoff. Do not "correct" the constant to 328.)

HOW. Pure source text over this firmware (an internal policy invariant; there is no binary to diff). Brace-matches the
functions and strips C comments AND string-literal contents before every token test, length-preserving, so a
commented-out call FAILS rather than passing — the substring fail-open class (R-C5).

Prove it: `python3 check_pllwd_backoff.py --selftest` runs the fault injections against copies of the real source, so
the proof runs in the build rather than living in a commit message.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
RF   = fwsrc.path("rf.inc.c")
MD   = fwsrc.path("mode_dmr.inc.c")
HOLD = "pllwd_retune_hold"
DEADLINE = "g_pllwd_hold_until"
CONST = "PLLWD_RETUNE_HOLD_MS"
STOCK_MS = 100


def fail(msg):
    sys.stderr.write("check_pllwd_backoff: FAIL - %s\n" % msg)
    raise SystemExit(1)


def strip_comments_and_strings(s):
    """Blank comments and the CONTENTS of literals, 1 byte for 1 byte, so offsets stay aligned and
    braces survive for the matcher."""
    out, i, n = [], 0, len(s)
    while i < n:
        c, two = s[i], s[i:i + 2]
        if two == "/*":
            j = s.find("*/", i + 2); j = n if j < 0 else j + 2
            out.append(" " * (j - i)); i = j; continue
        if two == "//":
            j = s.find("\n", i); j = n if j < 0 else j
            out.append(" " * (j - i)); i = j; continue
        if c in "\"'":
            q = c; out.append(c); i += 1
            while i < n:
                if s[i] == "\\": out.append("  "); i += 2; continue
                if s[i] == q:    out.append(q); i += 1; break
                out.append(" "); i += 1
            continue
        out.append(c); i += 1
    return "".join(out)


def body_from(raw, clean, sig_regex, what):
    m = re.search(sig_regex, raw)
    if not m:
        fail("could not find %s (signature /%s/)" % (what, sig_regex))
    i = clean.index("{", m.start())
    depth, j = 0, i
    while j < len(clean):
        if clean[j] == "{": depth += 1
        elif clean[j] == "}":
            depth -= 1
            if depth == 0:
                return clean[i:j + 1]
        j += 1
    fail("unbalanced braces scanning %s" % what)


def main():
    raw = open(RF).read(); cl = strip_comments_and_strings(raw)
    ns = lambda t: re.sub(r"\s+", "", t)

    # 5) the constant is stock's
    m = re.search(r"#define\s+" + CONST + r"\s+(\d+)u?", cl)
    if not m:
        fail("%s is gone — the backoff constant must stay named and derivable." % CONST)
    if int(m.group(1)) != STOCK_MS:
        fail("%s is %s, stock's is %d ms (cadence MEASURED 100.001 ms / reload 10 => 10 ms tick). "
             "If this is a deliberate deviation it needs the four-bar justification, not an edit."
             % (CONST, m.group(1), STOCK_MS))

    # 4) the hold is a DEADLINE, not a flag
    hb = body_from(raw, cl, r"static\s+void\s+" + HOLD + r"\s*\(\s*void\s*\)", HOLD + "()")
    if not re.search(re.escape(DEADLINE) + r"=g_boot_ms\+" + CONST, ns(hb)):
        fail("%s() no longer sets %s = g_boot_ms + %s. A bare flag can never expire, and a hold that "
             "never expires silently DISABLES the watchdog — a failure mode that nearly "
             "shipped. Keep it a deadline. (body: %r)" % (HOLD, DEADLINE, CONST, hb.strip()))

    # 1) rf_tune is the wrapper and re-arms
    tb = body_from(raw, cl, r"static\s+int\s+rf_tune_at\s*\(\s*uint32_t\s+khz\s*\)", "rf_tune_at()")
    # the public name must stay a CALLER-TAGGING macro, or E_RF_TUNE loses the one thing that says
    # which of the four 440 MHz boot retunes failed (its context is MHz and cannot tell them apart)
    if not re.search(r"#define\s+rf_tune\(k\)\s*\(_rf_tune_file\s*=\s*MON_FILE\s*,\s*_rf_tune_line\s*=.*rf_tune_at", ns(cl)) \
       and not re.search(r"#definerf_tune\(k\)\(_rf_tune_file=MON_FILE,_rf_tune_line=\(uint16_t\)MON_LINE,rf_tune_at\(k\)\)", ns(cl)):
        fail("rf_tune is no longer the caller-tagging macro over rf_tune_at(). E_RF_TUNE's context is "
             "the frequency in MHz, so it cannot tell one 440 MHz call site from another — the tag is "
             "the only thing that names which retune failed.")
    tbn = ns(tb)
    if "rf_tune_run(khz)" not in tbn:
        fail("rf_tune() no longer wraps rf_tune_run(). The wrapper is what makes the backoff "
             "structural — rf_tune_run has five exits and a per-exit rule will be forgotten.")
    if (HOLD + "()") not in tbn:
        fail("rf_tune() does not call %s(). Every retune must back the watchdog off, or E-0302 "
             "resumes chasing E-0303 by 5-10 ms." % HOLD)

    # 1b) the DURING half — the deadline alone is not enough (refuted on hardware)
    if "g_pllwd_tuning=1u" not in ns(tb) or "g_pllwd_tuning=0u" not in ns(tb):
        fail("rf_tune() no longer brackets rf_tune_run() with g_pllwd_tuning. The deadline covers "
             "AFTER the retune; it is not armed until rf_tune_run RETURNS, and the failing path sits "
             "in a 100x1 ms lock poll before that — measured E-0303/E-0302 still back to back. Stock "
             "suppresses DURING entry too (tx_request_reason). Both halves or neither.")

    nb = body_from(raw, cl, r"static\s+int\s+rf_tune_nolock\s*\(\s*uint32_t\s+khz\s*\)", "rf_tune_nolock()")
    if "g_rf_tf_file=_rf_tune_file" not in ns(nb):
        fail("rf_tune_nolock() no longer records the caller. The fault ring only carries MHz; without "
             "the file:line a boot retune and an idle FH hop 25 kHz away are indistinguishable.")

    # 2) a hop is a retune
    hf = body_from(raw, cl, r"static\s+int\s+rf_hop_fast\s*\(\s*uint32_t\s+khz\s*\)", "rf_hop_fast()")
    if (HOLD + "()") not in ns(hf):
        fail("rf_hop_fast() does not call %s(). A hop IS a retune; the FH path is exactly where the "
             "un-backed-off watchdog was observed misfiring." % HOLD)

    # 3) the watchdog actually consults it
    wb = body_from(raw, cl, r"static\s+void\s+pll_watchdog_poll\s*\(\s*void\s*\)", "pll_watchdog_poll()")
    if "g_pllwd_tuning" not in ns(wb):
        fail("pll_watchdog_poll() does not check g_pllwd_tuning — it can still judge a PLL while the "
             "retune that is disturbing it is still running.")
    if DEADLINE not in ns(wb):
        fail("pll_watchdog_poll() does not read %s — the backoff is decoration; the watchdog still "
             "judges a PLL mid-relock." % DEADLINE)

    # 4) THE DMR ENTRY LANDS A DERIVED CHANNEL THROUGH hop_land(), NOT A BARE rf_tune. Measured: rf_tune's caller tag
    # named the DMR entry's retune ("last no-lock: 440050 kHz asked by mode_dmr.inc.c") with 18 never-locked on one
    # radio, while in the SAME minutes on the SAME chip and channels the idle cold-hop path — which goes through
    # hop_land() — landed 94 of 94 and added ZERO in 600 s. One landing function for both, or the entry silently drifts
    # back to a single attempt and the E-0303s come back with it.
    mdraw = open(MD).read(); mdcl = strip_comments_and_strings(mdraw)
    # the entry body is dmr_drv_arm(c, front) — dmr_drv_enter() and the post-TX dmr_drv_rearm() are both one-line
    # callers of it, so the landing is pinned where it actually lives.
    eb = body_from(mdraw, mdcl, r"static\s+(?:int|void)\s+dmr_drv_arm\s*\(", "dmr_drv_arm()")
    ebn = ns(eb)
    if "hop_land(tune_khz)" not in ebn:
        fail("dmr_drv_arm() (dmr_drv_enter/dmr_drv_rearm) no longer lands the derived channel through hop_land(). A bare rf_tune "
             "there is ONE attempt; hop_land makes a second and reports the outcome in the same three "
             "counters `rf pllwd` already prints. That single attempt is the measured source of the "
             "E-0303 ring (caller tag: mode_dmr.inc.c, 440050 kHz = channel 2 of the armed hopset).")
    # Note: AND NOT GUARDED BY THE WRONG QUESTION. `tune_khz != c->khz` asks whether the derivation MOVED the radio, not
    # whether the target is derived — so a radio already sitting on the rendezvous or on the current schedule channel
    # falls through to the single-attempt rf_tune, which is the failing path. Pin the shape.
    if re.search(r"tune_khz!=c->khz\)\?hop_land", ebn):
        fail("dmr_drv_arm() (dmr_drv_enter/dmr_drv_rearm) guards hop_land() with `tune_khz != c->khz`. That tests whether the "
             "derivation MOVED the target, not whether the target IS derived — a radio already on "
             "the rendezvous/schedule channel derives the kHz it is on and falls through to the "
             "single-attempt rf_tune, the exact path that raises E-0303 (measured: 440350 kHz, "
             "still-deaf=0). Ask `pair_hop_parked() || hop_N()` instead.")
    if "g_fh_last_ctr=0xFFFFFFFFu" not in ebn:
        fail("dmr_drv_arm() (dmr_drv_enter/dmr_drv_rearm) no longer invalidates g_fh_last_ctr on a failed landing. Without it a "
             "failed entry tune waits a whole FH_DWELL_S before anything re-drives it, and the radio "
             "sits DEAF on a schedule channel for the entire dwell.")

    # 6) STOCK'S POST-CALL RX RE-ENTRY. Stock posts an RF event when a received DMR call ends — a full RX re-entry
    # ending in the rx_on EDGE — at once; without it a listening D878 keeps the stuck receive state a High-power signal
    # leaves (56/56 before any High key, 105/140 after; the edge alone clears it, 3/3). Pinned: the state-2 teardown
    # re-enters IN PLACE (rx_postcall_reenter), the function only touches a receiving unkeyed chip and backs the
    # watchdog off, the re-entry has ONE implementation, and it is NEVER deferred — deferred to the 100 ms watchdog
    # tick, a pairing joiner (whose reply keys inside that window) pays it AFTER its reply as the next frame arrives
    # (0/3).
    if not re.search(r"g_dmr_rxtrans=0;rx_postcall_reenter\(\);", ns(mdcl)):
        fail("mode_dmr's state-2 teardown no longer re-enters the receiver in place (`g_dmr_rxtrans = 0; rx_postcall_reenter();`). "
             "Stock rx_call_end posts RF event 4 at every received call's end; without it the receiver keeps the stuck state a "
             "High-power signal leaves.")
    pb = body_from(raw, cl, r"static\s+void\s+rx_postcall_reenter\s*\(\s*void\s*\)", "rx_postcall_reenter()")
    if "if(g_tx_active||(r30&0x0060u)!=0x0020u)return;rf_rx_reenter(r30);g_pllwd_postcall++;pllwd_retune_hold();" not in ns(pb):
        fail("rx_postcall_reenter() must re-enter ONLY a receiving, unkeyed chip (rx_on set, tx_on clear, not g_tx_active), through "
             "rf_rx_reenter(), count it, then back the watchdog off — stock ends chan_setup with pllwd_backoff = 10.")
    if "g_rx_reenter_owed" in ns(cl) or "g_rx_reenter_owed" in ns(mdcl):
        fail("the post-call re-entry is DEFERRED again (g_rx_reenter_owed). Stock runs it at the call's end; efbd1551's 100 ms "
             "watchdog deferral let a pairing joiner pay it after its own reply, as the initiator's next frame arrived (0/3).")
    if re.search(r"at1846_write\(0x2A", ns(wb)) or ns(wb).count("rf_rx_reenter(r30);") != 1:
        fail("the RX re-entry is not ONE implementation: pll_watchdog_poll() writes 0x2A itself, or its unlock repair no longer "
             "calls rf_rx_reenter() — two copies drift, and only one of them is the one that gets measured (P1).")
    rb = body_from(raw, cl, r"static\s+void\s+rf_rx_reenter\s*\(\s*uint16_t\s+r30\s*\)", "rf_rx_reenter()")
    rbn = ns(rb)
    edge = "at1846_write(0x30,(uint16_t)((r30&~0x0040u)|0x0020u));"
    idle = "at1846_write(0x30,(uint16_t)(r30&~0x0060u));"
    first_idle, band = rbn.find(idle), rbn.find("at1846_write_v(0x05,")
    if not rbn.endswith(idle + edge + "}") or first_idle < 0 or band < 0 or first_idle > band or "at1846_write(0x2A," not in rbn:
        fail("rf_rx_reenter() is not stock's order — idle (0x30 x006) first, the freq words, then at1846s_ctl30's x006 -> x026 "
             "EDGE last. The edge is what restarts the receive chain (mode=stuck steps=edge 3/3).")

    print("check_pllwd_backoff: PASS - rf_tune wraps rf_tune_run and re-arms the hold; rf_hop_fast "
          "re-arms it; pll_watchdog_poll honours it; hold is a deadline at stock's %d ms; the DMR "
          "entry lands derived channels through hop_land(); a received call's end re-enters the receiver in place through the "
          "ONE rf_rx_reenter()" % STOCK_MS)
    return 0


def _selftest():
    import tempfile, shutil
    global RF, MD
    real = open(RF).read()
    realmd = open(MD).read()
    md0 = MD
    cases = [
        ("clean tree", real, True),
        ("rf_tune stops calling the hold",
         real.replace("    pllwd_retune_hold();                  /* AFTER:", "    /* AFTER:"), False),
        ("the hold call is commented out",
         real.replace("    pllwd_retune_hold();                  /* AFTER:",
                      "    /* pllwd_retune_hold(); */            /* AFTER:"), False),
        ("rf_hop_fast stops re-arming",
         real.replace("    pllwd_retune_hold();              /* a hop IS a retune", "    /* a hop IS a retune"), False),
        ("watchdog stops honouring the hold",
         real.replace("    if((int32_t)(g_boot_ms - g_pllwd_hold_until) < 0){ g_pllwd_held++; return; }", ""), False),
        ("hold becomes a FLAG instead of a deadline",
         real.replace("static void pllwd_retune_hold(void){ g_pllwd_hold_until = g_boot_ms + PLLWD_RETUNE_HOLD_MS; }",
                      "static void pllwd_retune_hold(void){ g_pllwd_hold_until = 1u; }"), False),
        ("constant drifts off stock's 100 ms",
         real.replace("#define PLLWD_RETUNE_HOLD_MS 100u", "#define PLLWD_RETUNE_HOLD_MS 328u"), False),
        ("the DURING half (g_pllwd_tuning) is dropped from rf_tune",
         real.replace("    g_pllwd_tuning = 1u;                  /* DURING", "    /* DURING"), False),
        ("watchdog stops checking g_pllwd_tuning",
         real.replace("    if(g_pllwd_tuning){ g_pllwd_held++; return; }       /* a retune is IN FLIGHT */", ""), False),
        ("rf_tune stops wrapping rf_tune_run",
         real.replace("    int locked = rf_tune_run(khz);", "    int locked = 1;"), False),
        ("the caller-tagging macro is dropped",
         real.replace("#define rf_tune(k) (_rf_tune_file = MON_FILE, _rf_tune_line = (uint16_t)MON_LINE, rf_tune_at(k))",
                      "#define rf_tune(k) rf_tune_at(k)"), False),
        ("rf_tune_nolock stops recording the caller",
         real.replace("    g_rf_tf_file = _rf_tune_file; g_rf_tf_line = _rf_tune_line;   /* WHO asked for this tune */", ""), False),
        # the post-call RX re-entry
        ("the call teardown stops re-entering (mode_dmr)",
         ("md", realmd.replace("                rx_postcall_reenter();", "", 1)), False),
        ("...or defers it to the watchdog again (mode_dmr)",
         ("md", realmd.replace("                rx_postcall_reenter();", "                g_rx_reenter_owed = 1u;", 1)), False),
        ("rx_postcall_reenter re-enters a keyed chip",
         real.replace("    if(g_tx_active || (r30 & 0x0060u) != 0x0020u) return;", "    if((r30 & 0x0020u) == 0u) return;"), False),
        ("rx_postcall_reenter skips the backoff",
         real.replace("    g_pllwd_postcall++;\n    pllwd_retune_hold();\n}", "    g_pllwd_postcall++;\n}"), False),
        ("rf_rx_reenter loses the rx_on edge",
         real.replace("    at1846_write(0x30, (uint16_t)((r30 & ~0x0040u) | 0x0020u));         /* ... -> x026, the rx_on edge */",
                      "    at1846_write(0x30, (uint16_t)(r30 | 0x0020u));"), False),
        ("the unlock repair grows its own inline copy again",
         real.replace("        rf_rx_reenter(r30);\n        g_pllwd_rxreentry++;",
                      "        at1846_write(0x2A, 0);\n        g_pllwd_rxreentry++;"), False),
    ]
    d = tempfile.mkdtemp(); ok = True
    try:
        for name, src, want in cases:
            # AN INJECTION THAT CHANGES NOTHING IS NOT AN INJECTION. A case that targets comment text since reworded
            # matches nothing in .replace(), so the "injected" source IS the clean source and the case passes while
            # testing nothing. Refuse that outright.
            tgt = "rf"
            if isinstance(src, tuple):
                tgt, src = src
            if want is False and src == (realmd if tgt == "md" else real):
                print("  %-46s -> *** INJECTION IS A NO-OP (anchor text has drifted) ***" % name)
                ok = False; continue
            RF = os.path.join(d, "rf.inc.c"); open(RF, "w").write(src if tgt == "rf" else real)
            MD = os.path.join(d, "mode_dmr.inc.c"); open(MD, "w").write(src if tgt == "md" else realmd)
            try:
                main(); got = True
            except SystemExit:
                got = False
            print("  %-46s -> %-4s %s" % (name, "PASS" if got else "FAIL",
                                          "ok" if got == want else "*** WRONG ***"))
            if got != want: ok = False
    finally:
        shutil.rmtree(d, ignore_errors=True)
        MD = md0
    print("SELFTEST PASSED" if ok else "SELFTEST FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(_selftest() if "--selftest" in sys.argv else main())
