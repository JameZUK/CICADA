#!/usr/bin/env python3
"""check_sct_loaded_latch — sct_boot()'s load-once guard must VALIDATE the SCT, not just trust a latch.

g_sct_loaded (firmware/monitor/src/radio/sct.inc.c) is set on a successful personality stream and NOTHING clears it. A
PD6 pulse HARDWARE-RESETS the SCT outside sct_boot() — rf_poweron() (behind `rf full`/`rf wait`/`rf on`) and the `sct
reset` command — so the latch can claim "loaded" while the chip sits in boot mode. The load-once guard then takes its
early return, skips the re-stream, and the DMR entry fires WORK_MODE_RX/CHAN_D/CARRIER at a dead chip: every field
rejected with errcode 0x0c "chip not activated", relayed=0, the call does not sustain (a symptom easily mistaken for
"bench fatigue"). So the guard carries one extra condition — `&& sct_answers()` — which makes the CHIP confirm what the
latch claims.

Note: THE SHAPE OF THE FIX MATTERS, and this gate pins that too. Invalidating the latch inside rf_poweron() boot-loops
the radio: rf_poweron() runs three times in the PRE-USB boot sequence. So this gate asserts BOTH halves:
  1. the guard calls sct_answers()            — the validation is present
  2. rf_poweron() does NOT touch g_sct_loaded — the boot path stays clear of the latch

HOW. Pure source-text over this firmware (an internal state-coherence invariant; there is no binary to diff). It
brace-matches sct_boot() and rf_poweron() and strips C comments AND string-literal contents before every token check —
length-preserving, so anchors are found in the raw text and verified in the cleaned text. A commented-out call therefore
FAILS rather than passing (the substring fail-open class, R-C5).

THE DEAD-SCT DETECTOR rides here too — same subject (is the SCT alive?), same file, so this gate is extended rather
than another added (R-S5). An SCT can die AFTER a clean load (inside its own AMBE+2 load) and then loop an unsolicited
`17 01` every 24 ms, refusing everything with 0x04. Pinned:
  4. sct_inbound_ctrl()'s benign-0x17 branch feeds sct_note_unsol_reset()   — the detector is wired
  5. sct_boot_stream() never routes through sct_inbound_ctrl()               — so the ONE legitimate
     17-01 of a lifetime is not counted (the premise that makes "unsolicited" true)
  6. sct_new_lifetime() clears g_sct_dead, and sct_reset_stock() calls it     — a new lifetime is re-judged
  7. sct_answers() short-circuits on g_sct_dead, and boot_arm_service() tests g_sct_dead BEFORE its
     first sct_answers()                                                      — no 18 ms query storm

EVERY PD6 RESET IS A NEW LIFETIME. A PD6 pulse without the lifetime bookkeeping (as `rf full` does) leaves the driver
describing a DMR app the chip no longer runs (9 missed echoes, radio deaf). Pinned:
  8. every PD6 reset-ASSERT in the monitor (GD_BRR = HPI_RST, or GPIOD BRR REG(0x40011414u)=(1u<<6)) sits in one of the
     KNOWN reset functions, AFTER a call to sct_new_lifetime(). A new PD6 assert fails the gate until it both calls
     sct_new_lifetime() and is added to PD6_SITES here.
  9. recovery after such a reset: the service's per-call arm TAIL (run_table(dmr_rx_armtail())) is reached only past a
     !sct_in_dmr_valid() skip, and boot_arm_service()'s generation-guard branch (g_boot_arm_regen) calls sct_boot()
     BEFORE the sct_answers() wait — else the tail fires at a chip in its boot loader and the guard waits forever for a
     chip that cannot answer (E-0202, deaf radio).

Fault-injection proven: drop `&& sct_answers()` -> FAIL; comment it out -> FAIL; reintroduce a g_sct_loaded write inside
rf_poweron() -> FAIL; clean tree -> PASS.
Prove it: `python3 check_sct_loaded_latch.py --selftest` (runs those injections against copies of the real sources, so
the proof runs in the build instead of living in a commit message).
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON      # the tree the PD6 census (rule 8) searches; the selftest points it, SCT, RF and DMR at its copy
SCT  = fwsrc.path("sct.inc.c")
RF   = fwsrc.path("rf.inc.c")
DMR  = fwsrc.path("mode_dmr.inc.c")

PROBE = "sct_answers"
LATCH = "g_sct_loaded"
# the PD6 (SCT reset, active-low) ASSERT, in its two spellings, matched on whitespace-free cleaned text
PD6_ASSERT = r"GD_BRR\s*=\s*HPI_RST\b|REG\(0x40011414u\)\s*=\s*\(1u<<6\)"
PD6_SITES = [
    ("rf.inc.c",  (r"static\s+void\s+rf_poweron\s*\(\s*void\s*\)", "rf_poweron()")),
    ("sct.inc.c", (r"static\s+void\s+sct_reset_stock\s*\(\s*void\s*\)", "sct_reset_stock()")),
]


def fail(msg):
    sys.stderr.write("check_sct_loaded_latch: FAIL - %s\n" % msg)
    raise SystemExit(1)


def strip_comments_and_strings(s):
    """Blank /* */ and // comments and the CONTENTS of "..."/'...' literals, 1 byte for 1 byte so
    offsets stay aligned with the raw text. Braces are preserved for the brace-matcher."""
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
                if s[i] == "\\":
                    out.append("  "); i += 2; continue
                if s[i] == q:
                    out.append(q); i += 1; break
                out.append(" "); i += 1
            continue
        out.append(c); i += 1
    return "".join(out)


def body_from(raw, clean, sig_regex, what):
    """CLEANED brace-matched body of the function whose signature matches sig_regex in the RAW text."""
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
    raw_sct = open(SCT).read(); cl_sct = strip_comments_and_strings(raw_sct)
    raw_rf  = open(RF).read();  cl_rf  = strip_comments_and_strings(raw_rf)

    # 1) the probe exists and really queries the chip (not a stub that returns a constant)
    pb = body_from(raw_sct, cl_sct, r"static\s+int\s+sct_answers\s*\(\s*void\s*\)", "sct_answers()")
    if "sct_query(" not in re.sub(r"\s+", "", pb):
        fail("sct_answers() no longer calls sct_query() — it is not probing the chip (body: %r)"
             % pb.strip())

    # 2) sct_boot()'s load-once guard validates with that probe
    bb = body_from(raw_sct, cl_sct, r"static\s+int\s+sct_boot\s*\(\s*int\s+mode\s*\)", "sct_boot()")
    bb_ns = re.sub(r"\s+", "", bb)
    if LATCH not in bb_ns:
        fail("sct_boot() no longer references %s — gate premise changed; re-derive it." % LATCH)
    if (PROBE + "()") not in bb_ns:
        fail("sct_boot()'s load-once guard does NOT call %s() — the latch is trusted blind again. A "
             "PD6 reset (rf_poweron/`sct reset`) then leaves it claiming 'loaded' while the chip is in "
             "boot mode, and the DMR entry fires fields at a dead SCT (E-0201 0x0c, relayed=0)." % PROBE)

    # 3) the boot path stays clear of the latch: rf_poweron() must NOT write g_sct_loaded (that boot-loops the radio:
    #    rf_poweron runs pre-USB). rf_rails_on() too: boot powers up through it (rails, no SCT pulse), so it IS the
    #    pre-USB boot path. Both functions are checked; each has its own injection below.
    for _fn in ("rf_poweron", "rf_rails_on"):
        pw = body_from(raw_rf, cl_rf, r"static\s+void\s+%s\s*\(\s*void\s*\)" % _fn, _fn + "()")
        if re.search(LATCH + r"\s*=", re.sub(r"\s+", "", pw).replace(LATCH, " " + LATCH + " ")) \
           or re.search(LATCH + r"\s*=", pw) or "sct_loaded_invalidate" in pw:
            fail("%s() writes %s (or calls sct_loaded_invalidate). That shape was tried in "
                 "f6207ab8 and BOOT-LOOPED a radio — it runs in the PRE-USB boot sequence. "
                 "Validate in sct_boot()'s guard instead." % (_fn, LATCH))

    # 4-7) the dead-SCT detector
    raw_dmr = open(DMR).read(); cl_dmr = strip_comments_and_strings(raw_dmr)
    ic = re.sub(r"\s+", "", body_from(raw_sct, cl_sct,
                r"static\s+void\s+sct_inbound_ctrl\s*\([^)]*\)\s*\{", "sct_inbound_ctrl()"))
    if "if(ec==0x01u)sct_note_unsol_reset();" not in ic:
        fail("sct_inbound_ctrl() no longer feeds an unsolicited 17-01 (ec==0x01) to "
             "sct_note_unsol_reset() — a SCT in a restart loop is invisible again.")
    bs = re.sub(r"\s+", "", body_from(raw_sct, cl_sct,
                r"static\s+int\s+sct_boot_stream\s*\(\s*int\s+mode\s*\)", "sct_boot_stream()"))
    if "sct_inbound_ctrl(" in bs or "sct_note_unsol_reset(" in bs:
        fail("sct_boot_stream() routes frames through the detector — the ONE legitimate 17-01 of a "
             "lifetime would now count as unsolicited, and a healthy boot could latch g_sct_dead.")
    rs = re.sub(r"\s+", "", body_from(raw_sct, cl_sct,
                r"static\s+void\s+sct_reset_stock\s*\(\s*void\s*\)", "sct_reset_stock()"))
    nl = re.sub(r"\s+", "", body_from(raw_sct, cl_sct,
                r"static\s+void\s+sct_new_lifetime\s*\(\s*const\s+char\s*\*\s*why\s*\)", "sct_new_lifetime()"))
    if "g_sct_dead=0;" not in nl or "g_sct_gen++;" not in nl:
        fail("sct_new_lifetime() does not both bump g_sct_gen and clear g_sct_dead — a dead verdict (or "
             "the driver's belief about the chip) would outlive the chip lifetime it described.")

    # 8) every PD6 reset-assert is recorded as a new lifetime, and there are only the known ones
    sites = []
    for f in sorted(fwsrc.glob("*.c", MON) + fwsrc.glob("*.h", MON)):
        cl = strip_comments_and_strings(open(f).read())
        for m in re.finditer(PD6_ASSERT, cl):
            sites.append((os.path.basename(f), m.start()))
    if len(sites) != len(PD6_SITES):
        fail("found %d PD6 reset-asserts, expected %d (%s): %s. Every PD6 pulse is an SCT reset — call "
             "sct_new_lifetime() before it and register the site in PD6_SITES."
             % (len(sites), len(PD6_SITES), ", ".join(sig[1] for _, sig in PD6_SITES),
                ", ".join("%s@%d" % s for s in sites)))
    for fname, sig in PD6_SITES:
        raw = open(fwsrc.path(fname, MON)).read()
        body = re.sub(r"\s+", "", body_from(raw, strip_comments_and_strings(raw), sig[0], sig[1]))
        a = re.search(PD6_ASSERT, body)
        if not a:
            fail("%s no longer asserts PD6 — gate premise changed; re-derive PD6_SITES." % sig[1])
        i = body.find("sct_new_lifetime(")
        if i < 0 or i > a.start():
            fail("%s pulses PD6 (resets the SCT) without calling sct_new_lifetime() first — the driver "
                 "keeps describing an app the chip no longer runs: 9 missed echoes and a deaf radio."
                 % sig[1])
    pb_ns = re.sub(r"\s+", "", pb)
    if "if(g_sct_dead)return0;" not in pb_ns or pb_ns.index("if(g_sct_dead)") > pb_ns.index("sct_query("):
        fail("sct_answers() does not short-circuit on g_sct_dead before querying — every caller "
             "re-opens the 0x04 query storm.")
    ba = re.sub(r"\s+", "", body_from(raw_dmr, cl_dmr,
                r"static\s+void\s+boot_arm_service\s*\(\s*void\s*\)", "boot_arm_service()"))
    i_dead, i_ans = ba.find("if(g_sct_dead){"), ba.find("sct_answers()")
    if i_dead < 0 or i_ans < 0 or i_dead > i_ans:
        fail("boot_arm_service() does not stand off a dead SCT before its first sct_answers() — the "
             "8 s x 18 ms E-0201 storm (6536 faults on one radio) is back.")

    # 9) recovery after a reset
    dmr_ns = re.sub(r"\s+", "", cl_dmr)
    i_tail = dmr_ns.find("run_table(dmr_rx_armtail());")
    i_skip = dmr_ns.rfind("!g_svc_reasserted&&!sct_in_dmr_valid()){if(!g_svc_stale_noted)", 0, i_tail if i_tail >= 0 else 0)   # the stale-skip shape
    if dmr_ns.count("run_table(dmr_rx_armtail());") != 1:
        fail("run_table(dmr_rx_armtail()) has %d call sites, expected 1 — a second caller would bypass the "
             "sct_in_dmr_valid() skip; guard it too and update this check." % dmr_ns.count("run_table(dmr_rx_armtail());"))
    # STRUCTURE, not distance: a widened window can pass a covered latch that DETACHES the re-arm from the skip's
    # `else`. The tail must sit in the skip's else-chain: between the skip and the tail, every `if(carrier_now &&
    # !g_svc_reasserted` is introduced by `else`.
    seg = dmr_ns[i_skip:i_tail] if (i_tail > 0 and i_skip >= 0) else ""
    # EVERY head: seg starts after the skip's own `if(carrier_now&&`, so heads[0] is the covered branch; a [1:] here
    #   would drop it and the skip -> covered `else` could be removed unseen
    heads = [h.start() for h in re.finditer(r"if\(carrier_now&&!g_svc_reasserted&&", seg)]
    chained = bool(heads) and all(seg[max(0, h - 4):h] == "else" for h in heads)
    if i_tail < 0 or i_skip < 0 or not chained:
        fail("the service's per-call arm tail (run_table(dmr_rx_armtail())) is not preceded by the "
             "!sct_in_dmr_valid() skip — after an SCT reset it fires at a chip in its boot loader.")
    ba2 = re.sub(r"\s+", "", body_from(raw_dmr, cl_dmr,
                 r"static\s+void\s+boot_arm_service\s*\(\s*void\s*\)", "boot_arm_service()"))
    # the reload also fires when the latch says a non-operational personality is loaded — on EVERY arm, not behind
    # regen: a chip on personality 1 (V2.01.06PE) answers sct_answers(), and keep-armed's re-arms carry regen=0 once the
    # generations agree, so a regen-gated check misses the whole loop (measured: 6 min, 1478 x E-0201, no reload).
    if "constintsct_wrong=g_sct_loaded&&g_sct_loaded_mode!=hw_sct_personality(MODE_DMR);" not in ba2:
        fail("boot_arm_service() no longer derives sct_wrong from sct_boot's latch (g_sct_loaded_mode vs hw_sct_personality) — "
             "a chip left on the WRONG personality answers sct_answers() and is re-armed forever (E-0201 storm, 2026-11-18).")
    # ...and NOT AT ONCE: a reload within ms of the System bank's load WEDGES the SCT (a 17-01 loop only a rail cycle
    # clears); 10 s later it is clean. The arm defers SCT_BANK_SETTLE_MS (staying pending) before the wrong-bank reload.
    i_set = ba2.find("if((uint32_t)(k_ticks-g_sct_wrong_tk)<SCT_BANK_SETTLE_MS){g_boot_arm_t0=0;return;}")
    if i_set < 0 or i_set > ba2.find("if(g_hpi_ready&&(sct_wrong||"):
        fail("boot_arm_service() reloads a wrong bank without first waiting SCT_BANK_SETTLE_MS — an immediate reload out of the "
             "System bank wedged the SCT in the 17-01 loop (only a rail cycle cleared it).")
    i_reg = ba2.find("if(g_hpi_ready&&(sct_wrong||(g_boot_arm_regen&&!sct_answers()))){")
    if i_reg < 0:
        fail("boot_arm_service()'s reload condition is not `g_hpi_ready && (sct_wrong || (g_boot_arm_regen && !sct_answers()))` — "
             "a wrong personality must reload on EVERY arm (not only a regen one), a silent chip only on a regen arm.")
    i_boot = ba2.find("sct_boot(", i_reg if i_reg >= 0 else 0)
    i_wait = ba2.find("if(!g_hpi_ready||!sct_answers()){")
    if i_reg < 0 or i_boot < 0 or i_wait < 0 or not (i_reg < i_boot < i_wait):
        fail("boot_arm_service()'s generation-guard branch does not reload the SCT (sct_boot) before its "
             "sct_answers() wait — a reset chip is never reloaded: E-0202 and a deaf radio.")
    # every consumption of the pending arm also consumes its wait start, or the next arm inherits a stale one
    for m in re.finditer(r"g_boot_arm_pending=0;", ba2):
        if "g_boot_arm_t0=0;" not in ba2[m.end():m.end() + 40]:
            fail("boot_arm_service() clears g_boot_arm_pending without g_boot_arm_t0 (at ...%s...) — the next arm "
                 "inherits a STALE wait start and faults E-0202 B0 + reloads the SCT on one slow reply."
                 % ba2[max(0, m.start() - 30):m.end() + 20])
            break
    # sct_boot's OWN reset clears the loaded latch before the stream (success sets it back): otherwise a failed reload
    # leaves the old personality's claim standing and the wrong-bank reload loops (sct-reloads 2 -> 24 in a minute).
    sb = re.sub(r"\s+", "", body_from(raw_sct, cl_sct, r"static\s+int\s+sct_boot\s*\(\s*int\s+mode\s*\)", "sct_boot()"))
    if "sct_reset_stock();g_sct_loaded=0;intr=sct_boot_stream(mode);" not in sb:
        fail("sct_boot() no longer clears g_sct_loaded right after its own sct_reset_stock() — a FAILED reload keeps the old "
             "personality's claim and the wrong-bank reload loops.")
    # a new SCT lifetime cancels the old lifetime's self-report requests
    nl = re.sub(r"\s+", "", body_from(raw_sct, cl_sct, r"static\s+void\s+sct_new_lifetime\s*\(", "sct_new_lifetime()"))
    if "g_sct_boot_status=0;" not in nl:
        fail("sct_new_lifetime() does not clear g_sct_boot_status — after a PD6 reset the status bar names the app and "
             "tones are sent into the boot loader.")
    if "g_sct_rpt_reload=0u;" not in nl or "g_sct_rpt_rearm=0u;" not in nl:
        fail("sct_new_lifetime() does not clear g_sct_rpt_reload/g_sct_rpt_rearm — an old lifetime's report resets the "
             "freshly loaded chip.")
    # the keep-armed re-arm of a disarmed radio reloads a chip reset since its arm
    if "g_boot_arm_regen=(uint8_t)(g_radio_arm_gen!=g_sct_gen);" not in ba2:
        fail("boot_arm_service()'s keep-armed branch does not set g_boot_arm_regen from the generations — a disarmed radio "
             "re-arms into a reset chip's boot loader for 8 s and faults E-0202 B0.")
    # no inbound frame reader truncates to 16 bytes (a CHAN_D delivery is 38 B and would be dropped)
    for m in re.finditer(r"sct_rd_frame\([^;]*?,\s*16\s*,", raw_sct):
        fail("an sct_rd_frame() reader caps frames at 16 bytes (sct.inc.c@%d) — a 38-B CHAN_D delivery is cut and "
             "dropped; read into a 40-byte buffer." % m.start()); break
    # a NAK the echo wait reads WAS waited for: the wait marks itself in-wait and restores the caller's state
    ew = re.sub(r"\s+", "", body_from(raw_sct, cl_sct, r"static\s+int\s+sct_wait_field_echo\s*\(", "sct_wait_field_echo()"))
    if "g_sct_in_wait=1u;" not in ew or "g_sct_in_wait=prev_w;" not in ew:
        fail("sct_wait_field_echo() does not mark itself in-wait (g_sct_in_wait = 1u ... = prev_w) — a NAK it reads is "
             "counted `nak-undrained` (nobody waited), which misattributes every arm-time rejection.")
    # a failed arm withdraws the "chip holds DMR" claim, or its retry runs the warm tail over a refused front
    fa = ba2.find("if(nak||!sct_answers()){")
    if fa < 0 or "g_sct_in_dmr=0;" not in ba2[fa:fa + 200]:
        fail("boot_arm_service()'s failed-arm branch no longer clears g_sct_in_dmr — the retry takes the warm tail "
             "(sct_in_dmr_valid) and never re-runs the front that was refused.")
    gg = dmr_ns.find("g_radio_arm_gen!=g_sct_gen")
    if gg < 0 or "g_boot_arm_regen=1;" not in dmr_ns[gg:gg + 600]:
        fail("the generation guard no longer marks its arm as a reload-allowed re-entry (g_boot_arm_regen=1).")

    print("check_sct_loaded_latch: PASS - sct_boot() guard validates via sct_answers(); "
          "rf_poweron() leaves the latch alone; dead-SCT detector wired")
    return 0


def _selftest():
    """Run the fault injections against COPIES of the real sources — the proof must be executable, not a claim in a
    docstring (a selftest nothing runs is not evidence)."""
    import tempfile, shutil
    global SCT, RF, DMR, MON
    real_sct, real_rf, real_dmr = open(SCT).read(), open(RF).read(), open(DMR).read()
    cases = [
        ("clean tree", real_sct, real_rf, True),
        ("guard loses && sct_answers()",
         real_sct.replace("        && sct_answers()){", "        ){"), real_rf, False),
        ("probe call commented out",
         real_sct.replace("&& sct_answers()){", "&& /*sct_answers()*/1){"), real_rf, False),
        ("sct_answers() stubbed (no sct_query)",
         re.sub(r"static int sct_answers\(void\)\{[^}]*\}",
                "static int sct_answers(void){ return 1; }", real_sct, count=1),
         real_rf, False),
        ("rf_poweron writes g_sct_loaded again (the shape that bricked a radio)",
         real_sct, real_rf.replace("    rf_rails_on();\n    sct_new_lifetime(", "    rf_rails_on(); g_sct_loaded = 0;\n    sct_new_lifetime(", 1), False),
        ("rf_rails_on (the boot power-up) writes g_sct_loaded",
         real_sct, real_rf.replace("static void rf_rails_on(void){\n", "static void rf_rails_on(void){\n    g_sct_loaded = 0;\n", 1), False),
        ("detector unhooked from sct_inbound_ctrl",
         real_sct.replace("if(ec == 0x01u) sct_note_unsol_reset();", ";"), real_rf, False),   # EVERY branch: wired-at-all is this gate's claim; per-branch is proven by schedhost
        ("detector hook commented out",
         real_sct.replace("if(ec == 0x01u) sct_note_unsol_reset();", "/*if(ec == 0x01u) sct_note_unsol_reset();*/"), real_rf, False),
        ("sct_new_lifetime no longer clears g_sct_dead",
         real_sct.replace("g_sct_unsol_rst = 0; g_sct_dead = 0;", "g_sct_unsol_rst = 0;", 1), real_rf, False),
        ("rf_poweron pulses PD6 without sct_new_lifetime",
         real_sct, real_rf.replace('    sct_new_lifetime("rf poweron");', "", 1), False),
        ("rf_poweron's sct_new_lifetime commented out",
         real_sct, real_rf.replace('    sct_new_lifetime("rf poweron");', '    /*sct_new_lifetime("rf poweron");*/', 1), False),
        ("sct_reset_stock stops calling sct_new_lifetime",
         real_sct.replace('    sct_new_lifetime("sct reset");', "", 1), real_rf, False),
        ("per-call arm tail loses its sct_in_dmr_valid() skip", real_sct, real_rf, False, "tailskip"),
        ("the full re-arm detached from the skip's else-chain", real_sct, real_rf, False, "unchain"),
        ("the covered branch detached from the skip's else", real_sct, real_rf, False, "unchain0"),
        ("generation guard stops reloading the SCT", real_sct, real_rf, False, "noreload"),
        ("a wrong personality no longer reloads", real_sct, real_rf, False, "nowrong"),
        ("the wrong-personality reload gated behind regen", real_sct, real_rf, False, "wrongregen"),
        ("sct_wrong no longer read from the latch", real_sct, real_rf, False, "wronglatch"),
        ("the wrong-bank reload no longer waits to settle", real_sct, real_rf, False, "nosettle"),
        ("sct_boot keeps the latch across its own reset",
         real_sct.replace("    g_sct_loaded = 0;", "", 1), real_rf, False),
        ("generation guard stops marking regen", real_sct, real_rf, False, "noregen"),
        ("a third, unregistered PD6 assert",
         real_sct.replace("static void sct_show_reply(int n)\n{", "static void sct_show_reply(int n)\n{ GD_BRR = HPI_RST;", 1), real_rf, False),
        ("sct_answers queries a dead SCT",
         real_sct.replace("    if(g_sct_dead) return 0;", "", 1), real_rf, False),
        ("boot stream counts its own 17-01",
         real_sct.replace("static int sct_boot_stream(int mode)\n{", "static int sct_boot_stream(int mode)\n{ sct_note_unsol_reset();", 1), real_rf, False),
        ("boot_arm_service polls a dead SCT", real_sct, real_rf, False, "boot_arm"),
        ("the successful arm leaves the wait start stale", real_sct, real_rf, False, "t0stale"),
        ("new lifetime keeps the old self-report requests",
         real_sct.replace("    g_sct_rpt_reload = 0u; g_sct_rpt_rearm = 0u;", "", 1), real_rf, False),
        ("the echo wait reads 16-byte frames again",
         real_sct.replace("for(int k = 0; k < 8 && sct_rd_frame(&type, f, (int)sizeof f, &len); k++){",
                          "for(int k = 0; k < 8 && sct_rd_frame(&type, f, 16, &len); k++){", 1), real_rf, False),
        ("keep-armed re-arm never reloads a reset chip", real_sct, real_rf, False, "noregenka"),
        ("the dead-SCT stand-off leaves the wait start stale", real_sct, real_rf, False, "t0dead"),
        ("a failed arm keeps the in-DMR claim", real_sct, real_rf, False, "d2"),
        ("a new lifetime keeps the old 'loaded' status",
         real_sct.replace("    g_sct_boot_status = 0;", "", 1), real_rf, False),
        ("the echo wait no longer marks itself in-wait",
         real_sct.replace("    g_sct_in_wait = 1u;\n    g_rx_echo_hit = 0;", "    g_rx_echo_hit = 0;", 1), real_rf, False),
        ("the echo wait leaves in-wait set",
         real_sct.replace("g_sct_nodrain = prev; g_sct_in_wait = prev_w;", "g_sct_nodrain = prev;", 1), real_rf, False),
    ]
    from gateproof import code_mutant              # code-anchored mutants (comments never anchor an injection)
    d = tempfile.mkdtemp(); ok = True
    try:
        for case in cases:
            name, sct_src, rf_src, want = case[:4]
            tag = case[4] if len(case) > 4 else None
            dmr_src = {
                "boot_arm":  lambda d: d.replace("    if(g_sct_dead){\n        g_boot_arm_pending = 0;", "    if(0){\n        g_boot_arm_pending = 0;", 1),
                "noregenka": lambda d: d.replace("            g_boot_arm_regen = (uint8_t)(g_radio_arm_gen != g_sct_gen);\n", "", 1),
                "t0stale":   lambda d: d.replace("    g_boot_arm_pending = 0; g_boot_arm_t0 = 0;\n", "    g_boot_arm_pending = 0;\n", 1),
                "t0dead":    lambda d: d.replace("g_boot_arm_pending = 0; g_boot_arm_t0 = 0; g_boot_arm_tries = 0;", "g_boot_arm_pending = 0; g_boot_arm_tries = 0;", 1),
                "d2":        lambda d: d.replace("        g_sct_in_dmr = 0;", "", 1),
                "tailskip":  lambda d: d.replace("g_svc_reasserted && !sct_in_dmr_valid()){", "g_svc_reasserted && 0){", 1),
                "unchain":   lambda d: d.replace("if(g_rx_call_torn) g_svc_torn_onset = 1u;\n        } else\n", "if(g_rx_call_torn) g_svc_torn_onset = 1u;\n        }\n", 1),
                "unchain0":  lambda d: d.replace("g_svc_rearm_stale++; }\n        } else\n", "g_svc_rearm_stale++; }\n        }\n", 1),
                "noreload":  lambda d: d.replace("        int br = sct_boot(hw_sct_personality(MODE_DMR));", "        int br = 0x01;", 1),
                "nowrong":   lambda d: d.replace("if(g_hpi_ready && (sct_wrong || (g_boot_arm_regen && !sct_answers()))){",
                                                 "if(g_hpi_ready && ((g_boot_arm_regen && !sct_answers()))){", 1),
                "wrongregen": lambda d: d.replace("if(g_hpi_ready && (sct_wrong || (g_boot_arm_regen && !sct_answers()))){",
                                                  "if(g_hpi_ready && g_boot_arm_regen && (sct_wrong || !sct_answers())){", 1),
                "nosettle":  lambda d: d.replace("        if((uint32_t)(k_ticks - g_sct_wrong_tk) < SCT_BANK_SETTLE_MS){ g_boot_arm_t0 = 0; return; }", "", 1),
                "wronglatch": lambda d: d.replace("const int sct_wrong = g_sct_loaded && g_sct_loaded_mode != hw_sct_personality(MODE_DMR);",
                                                  "const int sct_wrong = 0;", 1),
                "noregen":   lambda d: code_mutant(d, r"g_boot_arm_pending = 1;\s*(?P<x>g_boot_arm_regen = 1;)", "/* g_boot_arm_regen = 1; */"),
            }.get(tag, lambda d: d)(real_dmr)
            if tag and dmr_src == real_dmr:
                print("  injection did not apply: %s" % name); ok = False; continue
            SCT = os.path.join(d, "sct.inc.c"); RF = os.path.join(d, "rf.inc.c"); DMR = os.path.join(d, "mode_dmr.inc.c"); MON = d
            open(SCT, "w").write(sct_src); open(RF, "w").write(rf_src); open(DMR, "w").write(dmr_src)
            try:
                main(); got = True
            except SystemExit:
                got = False
            print("  %-58s -> %-4s %s" % (name, "PASS" if got else "FAIL",
                                          "ok" if got == want else "*** WRONG ***"))
            if got != want: ok = False
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("SELFTEST PASSED" if ok else "SELFTEST FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(_selftest())
    sys.exit(main())
