#!/usr/bin/env python3
"""Gate the FH key-slot derivation: the slot must come from the dwell COUNTER, never the observed clock.

Two radios agree on the dwell counter; they do NOT agree on the instant their tick noticed it change.
Deriving the key slot from that instant makes the hop channel depend on scheduling latency, which
crypto-core/test_hop_skew.c measures as up to a 20% loss of channel agreement at ZERO clock skew.

That model test proves the RULE. It cannot notice the FIRMWARE drifting back to `t / HOP_SLOT_SECONDS`,
which is exactly what this gate is for. The invariant enforced here:

    HOP_SLOT_SECONDS may be referenced ONLY by its own #define, by hop_slot_for_ctr(), by lines that
    are printing it, and by lines carrying an explicit `hop-slot-exempt: <reason>` marker. Every other use is a
    slot being derived somewhere it should not be.

A marker is deliberately noisy and greppable: an exemption should be an act, not an accident. The one
that exists today is `hop slot rtc`, a MANUAL anchor whose definition is "take the slot from the wall
clock now" — it zeroes the dwell counter, so there is no counter to derive from, and it feeds only the
manual `hop step` paths, never the time-locked tick that two radios must agree on.

Order-only prerequisite of monitor.elf, so a drift cannot be flashed.
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

MON = pathlib.Path(fwsrc.MON)
NAME = "HOP_SLOT_SECONDS"
HELPER = "hop_slot_for_ctr"
EXEMPT = "hop-slot-exempt:"   # the reviewed-exemption marker, in a comment on the line (it must state its reason)
PRINTY = re.compile(r"\b(putdec|puts_|putc_|printf|snprintf)\b")


def strip_comments(src: str) -> str:
    """Blank out comments, preserving every newline so line numbers still line up.

    A regex cannot do this: the gate must tell a CALL from a MENTION, and a trailing comment on a
    line of code defeats any "does the line start with *" test — which is exactly how an earlier
    version of this gate scored `0u /* hop_slot_for_ctr(...) */` as a live call site."""
    out, i, n, st = [], 0, len(src), 0        # st: 0 code 1 block 2 line 3 "str" 4 'chr'
    while i < n:
        c = src[i]
        if st == 0:
            if src.startswith("/*", i): st, i = 1, i + 2; out.append("  "); continue
            if src.startswith("//", i): st, i = 2, i + 2; out.append("  "); continue
            if c == '"':  st = 3
            elif c == "'": st = 4
            out.append(c); i += 1
        elif st == 1:
            if src.startswith("*/", i): st, i = 0, i + 2; out.append("  "); continue
            out.append("\n" if c == "\n" else " "); i += 1
        elif st == 2:
            if c == "\n": st = 0; out.append("\n"); i += 1; continue
            out.append(" "); i += 1
        else:
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(src[i + 1]); i += 2; continue
            if (st == 3 and c == '"') or (st == 4 and c == "'"): st = 0
            i += 1
    return "".join(out)

def main() -> int:
    bad, helper_seen, helper_used = [], False, 0
    for f in sorted((pathlib.Path(_p) for _p in fwsrc.glob("*.inc.c"))):
        raw = f.read_text(errors="replace")
        src = strip_comments(raw)
        lines, rawlines = src.splitlines(), raw.splitlines()
        # span of the helper's definition — uses of the macro inside it are the point of the helper
        h_lo = h_hi = -1
        for i, ln in enumerate(lines):
            if re.search(r"static\s+uint32_t\s+" + HELPER + r"\s*\(", ln):
                helper_seen, h_lo = True, i
                h_hi = i + 1
                while h_hi < len(lines) and "}" not in lines[h_hi - 1]:
                    h_hi += 1
        # count CALLS, not mentions: counting matches across the whole file lets prose satisfy the gate (comments
        # describing the fix would score as call sites: 5 instead of 2).
        for i, ln in enumerate(lines):
            if h_lo <= i < h_hi:
                continue                       # the definition is not a call
            helper_used += len(re.findall(r"\b" + HELPER + r"\s*\(", ln))   # ln is comment-free
        for i, ln in enumerate(lines):
            if NAME not in ln:
                continue
            if ln.lstrip().startswith("#define") and NAME in ln.split()[1:2]:
                continue                       # the definition itself
            if h_lo <= i < h_hi:
                continue                       # inside hop_slot_for_ctr
            if PRINTY.search(ln):
                continue                       # displaying the value is fine
            if EXEMPT in rawlines[i]:
                continue                       # explicit, reviewed exemption (must state its reason)
            bad.append((f.name, i + 1, ln.strip()))

    if not helper_seen:
        print("check_hop_slot: FAIL — %s() is missing; the key slot no longer comes from the schedule." % HELPER)
        return 1
    # THE INVARIANT: the slot never comes from the observed clock, and the CALL path and the console's default path use
    # the SAME derivation, or an operator watching `hop auto` is not watching what a call does. With a LONG acquisition
    # dwell and short ones, `ctr * dwell` is not the elapsed seconds, so the DMR tick derives its slot from
    # fh_slot_of(), which uses the dwell's SCHEDULED start second — a rule demanding hop_slot_for_ctr() at N sites would
    # force the tick back onto an expression that is wrong under that schedule.
    # SCOPE THE TEST TO THE FUNCTION, NOT THE FILE. The derivation lives in fh_net_khz_at(), whose OWN body calls
    # fh_dwell_at(t,&dw) and fh_slot_of(&dw), so rtc_hop.inc.c satisfies a file-wide test no matter what `hop auto` does
    # (the selftest's `hop auto` mutation would go UNCAUGHT). "Name appears in file" is satisfied by the definitions,
    # "call site appears in file" by a helper's internals; the enclosing FUNCTION is the unit.
    def _fn_body(txt, name):
        m = re.search(r"static\s+[\w \*]+?\b" + re.escape(name) + r"\s*\([^)]*\)\s*\{", txt)
        if not m:
            return None
        i, depth = m.end() - 1, 0
        for j in range(i, len(txt)):
            if txt[j] == "{":
                depth += 1
            elif txt[j] == "}":
                depth -= 1
                if depth == 0:
                    return txt[i:j + 1]
        return None

    def _strip_comments(c):
        """TEST CODE, NOT PROSE. A comment naming fh_net_khz_at() would satisfy this check and let the DMR-tick mutation
        through (R-C5): the token present, just not as code."""
        c = re.sub(r"/\*.*?\*/", " ", c, flags=re.S)
        return re.sub(r"//[^\n]*", " ", c)

    def _derives(body):
        """Does this function body take its channel from the SHARED schedule?"""
        if body is None:
            return None                                   # absent: the caller reports it as such
        body = _strip_comments(body)
        b = re.sub(r"static\s+uint32_t\s+fh_net_khz_at\s*\([^)]*\)", "", body)
        if re.search(r"fh_net_khz_at\s*\(", b):
            return True                                   # via the ONE shared derivation
        return bool(re.search(r"fh_dwell_at\s*\(\s*\w+\s*,\s*&", body)
                    and re.search(r"fh_slot_of\s*\(\s*&", body))

    sched = {}
    for f in sorted((pathlib.Path(_p) for _p in fwsrc.glob("*.inc.c"))):
        if not f.exists():
            continue
        txt = f.read_text(errors="replace")
        # Note: NOT "does the name appear in this file". fh_dwell_at() and fh_slot_of() are DEFINED in rtc_hop.inc.c, so
        # a containment test there is satisfied by the definitions themselves and can never fail. Pin the CALL SITES: a
        # call passes an argument, a definition takes a parameter list.
        # FOLLOW THE INDIRECTION. The derivation lives in fh_net_khz_at() (rtc_hop.inc.c) so the VOICE and CONTROL
        # planes share ONE copy (separate inline computations, clock- and counter-derived, would disagree). A caller of
        # that helper satisfies this invariant exactly as a direct pair of calls does, BECAUSE the helper itself is
        # pinned below. Without this the gate would forbid the very de-duplication it exists to protect.
        # Note: CALL SITES ONLY. Searching the bare name matches the DEFINITION in rtc_hop.inc.c, which would make that
        # file unfailable (the selftest's `hop auto` mutation would go UNCAUGHT). Strip the definition, then look for
        # calls.
        txt_calls = re.sub(r"static\s+uint32_t\s+fh_net_khz_at\s*\([^)]*\)", "", txt)
        via_helper = bool(re.search(r"fh_net_khz_at\s*\(", txt_calls))
        sched[f.name] = (bool(re.search(r"fh_slot_of\s*\(\s*&", txt)) or via_helper,
                         bool(re.search(r"fh_dwell_at\s*\(\s*\w+\s*,\s*&", txt)) or via_helper)
    # AND PIN THE HELPER ITSELF — this is what makes following the indirection safe rather than a
    # loophole. If fh_net_khz_at() ever stops deriving from the schedule, every caller that this gate
    # accepts "via the helper" would be silently wrong, so the one place the arithmetic lives must
    # be checked directly.
    hop_txt = (pathlib.Path(fwsrc.path("rtc_hop.inc.c"))).read_text(errors="replace")
    m = re.search(r"static\s+uint32_t\s+fh_net_khz_at\s*\([^)]*\)\s*\{(.*?)\n\}", hop_txt, re.S)
    if not m:
        print("check_hop_slot: FAIL — fh_net_khz_at() not found in rtc_hop.inc.c. Callers are accepted\n"
              "  on the strength of THIS function deriving the slot from the schedule; if it is gone or\n"
              "  renamed, that acceptance is unbacked.")
        return 1
    body = re.sub(r"/\*.*?\*/", " ", m.group(1), flags=re.S)
    body = re.sub(r"//[^\n]*", " ", body)
    if not (re.search(r"fh_dwell_at\s*\(", body) and re.search(r"fh_slot_of\s*\(", body)):
        print("check_hop_slot: FAIL — fh_net_khz_at() no longer derives from fh_dwell_at + fh_slot_of.\n"
              "  It is the SINGLE source both the voice tick and the control burst read, so a wrong\n"
              "  derivation here puts the whole net on a channel its peers are not on.")
        return 1

    mono = (pathlib.Path(fwsrc.path("mode_dmr.inc.c"))).read_text(errors="replace")
    d_tick = _derives(_fn_body(mono, "fh_hop_tick"))
    d_cons = _derives(_fn_body(hop_txt, "cmd_hop"))
    if d_tick is None:
        print("check_hop_slot: FAIL — fh_hop_tick() not found in mode_dmr.inc.c.")
        return 1
    if d_cons is None:
        print("check_hop_slot: FAIL — cmd_hop() not found in rtc_hop.inc.c.")
        return 1
    tick_ok = (d_tick, d_tick)
    cons_ok = (d_cons, d_cons)
    if not (tick_ok[0] and tick_ok[1]):
        print("check_hop_slot: FAIL — the DMR tick (mode_dmr.inc.c) no longer derives its key slot\n"
              "  from the schedule (fh_dwell_at + fh_slot_of). Under a non-uniform dwell, ctr*dwell is\n"
              "  NOT the elapsed seconds, so any other derivation computes the WRONG KEY SLOT and the\n"
              "  two radios derive different keys. (#77, and the #94 invariant it carries forward.)")
        return 1
    if not (cons_ok[0] and cons_ok[1]):
        print("check_hop_slot: FAIL — the console `hop auto` default no longer follows the call\n"
              "  schedule (fh_dwell_at + fh_slot_of). It is the operator's window onto the hop\n"
              "  sequence; if it runs a different schedule it shows something a call never does.")
        return 1
    if helper_used < 1:
        print("check_hop_slot: FAIL — %s() used at %d site(s); the manual `hop auto <dwell>` sweep\n"
              "  still needs it (a 2 s vs 8 s dwell comparison is exactly that sweep)." % (HELPER, helper_used))
        return 1
    if bad:
        print("check_hop_slot: FAIL — %s used to derive a slot outside %s():" % (NAME, HELPER))
        for fn, ln, txt in bad:
            print("  %s:%d  %s" % (fn, ln, txt))
        print("\nThe key slot must be hop_slot_for_ctr(ctr, dwell). Deriving it from the observed\n"
              "clock makes the channel depend on tick latency — see test_hop_skew.c.")
        return 1
    # EACH CHANNEL ITS OWN NET: every hop derivation is keyed by the channel's net (frequency + colour code) through
    # rtc_hop's two helpers. A direct crypto call keys the ROOT seed alone — that radio would hop the old shared
    # sequence and meet every channel again, or split from its own net.
    def _code(t): return re.sub(r"/\*.*?\*/", lambda m: " " * len(m.group(0)), t, flags=re.S)
    direct = []
    for f in sorted(fwsrc.glob("*.inc.c") + [str(pathlib.Path(fwsrc.path("main.c")))]):
        for m in re.finditer(r"\baesfh_(hop|bfh)_index(_net)?\s*\(", _code(open(f, errors="replace").read())):
            direct.append("%s:%s" % (pathlib.Path(f).name, m.group(0)))
    want = ["rtc_hop.inc.c:aesfh_hop_index_net(", "rtc_hop.inc.c:aesfh_bfh_index_net("]
    if sorted(direct) != sorted(want):
        print("check_hop_slot: FAIL — hop derivation outside rtc_hop's hop_index()/bfh_index(): %s (want exactly %s). Route it "
              "through the helpers, which key the channel's net." % (direct, want))
        return 1
    hc = re.sub(r"\s+", "", _code(hop_txt))
    if ("returnaesfh_hop_index_net(ckey(),hop_net(),slot,ctr,n);" not in hc
            or "returnaesfh_bfh_index_net(ckey(),hop_net(),slot,iv,burst,every,n);" not in hc):
        print("check_hop_slot: FAIL — hop_index()/bfh_index() no longer pass hop_net(): every channel would hop ONE sequence again "
              "(radios meet on any channel).")
        return 1
    # EVERY KEY IS THE CHANNEL'S. The root (g_hseed) is what pairing makes and what is stored; every message / voice /
    # hop / plan-digest key is ckey() = aesfh_chan_key(root, key_net()). A consumer that reads the root again is a
    # channel that opens every other channel's traffic. Allowed: the key's own units (the root's declaration, the seed
    # commands, its store, pairing, the replay table's fingerprint and the "a seed is present" checks).
    ROOT_OK = {"rtc_hop.inc.c", "radio_cfg.inc.c", "pair_wire.inc.c", "crypto_cmds.inc.c", "ctl_seq.inc.c", "voice_cmds.inc.c"}
    bad = []
    for f in sorted(fwsrc.glob("*.inc.c") + [str(pathlib.Path(fwsrc.path("main.c")))]):
        name = pathlib.Path(f).name
        code = _code(open(f, errors="replace").read())
        for m in re.finditer(r"\bg_hseed\b", code):
            line = code[code.rfind("\n", 0, m.start()) + 1: code.find("\n", m.start())]
            if name in ROOT_OK:
                continue
            if name == "ctl_msg.inc.c" and (re.search(r"hkdf_sha256\(0, 0, g_hseed, 32u, \(const uint8_t \*\)\"aesfh-replay\"", line)
                                            or re.search(r"any = \(uint8_t\)\(any \| g_hseed\[i\]\)", line)):
                continue
            bad.append("%s: %s" % (name, line.strip()[:90]))
    rk = re.sub(r"\s+", "", _code(hop_txt))
    if bad:
        print("check_hop_slot: FAIL — the ROOT is used as a key outside key management (Stage 4: every key is the channel's, ckey()):\n  "
              + "\n  ".join(bad))
        return 1
    if ("constuint32_tfp=ckey_fp(g_hseed);if(net!=g_ckey_net||fp!=g_ckey_fp){" not in rk or "aesfh_chan_key(k,g_hseed,net);" not in rk
            or "constuint32_tnet=key_net();" not in rk):
        print("check_hop_slot: FAIL — ckey() no longer derives aesfh_chan_key(root, key_net()) afresh when the root or the net changes "
              "(a new pairing / a channel change would keep the old channel's key) (Stage 4)")
        return 1
    pwc = re.sub(r"\s+", "", _code((pathlib.Path(fwsrc.path("pair_wire.inc.c"))).read_text(errors="replace")))
    if "if(pair_hop_parked_peek())return(pair_park_channel()<<4)|(uint32_t)PAIR_TAKE_CC;returnhop_net();" not in pwc:
        print("check_hop_slot: FAIL — key_net() is not the pairing channel while parked (else the channel's net): two radios pairing "
              "from different channels would each seal the proofs / plan handover under their own channel's key (Stage 4)")
        return 1
    vc = re.sub(r"\s+", "", _code((pathlib.Path(fwsrc.path("voice.inc.c"))).read_text(errors="replace")))
    if "staticuint32_thop_net(void){return(g_chan_khz<<4)|(uint32_t)(g_dmr_cc&0x0Fu);}" not in vc:
        print("check_hop_slot: FAIL — hop_net() is no longer (channel kHz << 4) | colour code — the rule for 'the same net' "
              "(frequency + colour code).")
        return 1
    mc = re.sub(r"\s+", "", _code((pathlib.Path(fwsrc.path("mode_dmr.inc.c"))).read_text(errors="replace")))
    if "{constuint32_tnet=hop_net();if(net!=g_fh_last_net){g_fh_last_net=net;g_fh_last_ctr=0xFFFFFFFFu;}}if(ctr==g_fh_last_ctr)return;" not in mc:
        print("check_hop_slot: FAIL — fh_hop_tick no longer re-lands on a net change: a channel / colour-code change under a running "
              "hop would sit on the OLD net's channel until the next dwell edge.")
        return 1
    errs = vbert_mirror(hop_txt, VBERT.read_text(errors="replace"))
    if errs:
        print("check_hop_slot: FAIL — vbert's key-slot mirror (_next_slot_edge, keyat=) disagrees with the firmware:")
        for e in errs:
            print("  " + e)
        print("  keyat= aims each key at the slot edge THIS computes; a wrong copy aims every run at an instant that is not one.")
        return 1
    print("check_hop_slot: PASS — tick+console on the shared schedule; manual sweep keeps %s() (%d site(s)); vbert mirror = "
          "slot %ss / dwell %ss" % (HELPER, helper_used, *_vbert_consts(VBERT.read_text(errors="replace"))))
    return 0


VBERT = MON.parents[1] / "bench" / "recipes" / "vbert.py"


def _vbert_consts(vb):
    m1 = re.search(r"(?m)^SLOT_S\s*=\s*(\d+)\b", vb); m2 = re.search(r"(?m)^DWELL_S\s*=\s*(\d+)\b", vb)
    return (int(m1.group(1)) if m1 else None, int(m2.group(1)) if m2 else None)


def vbert_mirror(fw, vb):
    """vbert's _next_slot_edge is a host MIRROR of voice_key_slot() = fh_slot_of(fh_dwell_at(t)) — it
    must be: the recipe runs on the lab machine, which has no firmware to call. A mirror is allowed only when gated (R-S1):
    SLOT_S == HOP_SLOT_SECONDS, DWELL_S == FH_ACQ_S, and FH_SHORT_N == 0, the uniform schedule its arithmetic assumes.
    Returns the list of disagreements (empty = the mirror holds)."""
    def d(name):
        m = re.search(r"(?m)^#define\s+" + name + r"\s+(\d+)u?\b", fw)
        return int(m.group(1)) if m else None
    slot, acq, shortn = d("HOP_SLOT_SECONDS"), d("FH_ACQ_S"), d("FH_SHORT_N")
    vs, vd = _vbert_consts(vb)
    errs = []
    if None in (slot, acq, shortn):
        errs.append("firmware constant unreadable: HOP_SLOT_SECONDS=%s FH_ACQ_S=%s FH_SHORT_N=%s" % (slot, acq, shortn))
    if None in (vs, vd):
        errs.append("vbert constant unreadable: SLOT_S=%s DWELL_S=%s" % (vs, vd))
    if errs:
        return errs
    if vs != slot:
        errs.append("SLOT_S=%d but HOP_SLOT_SECONDS=%d" % (vs, slot))
    if vd != acq:
        errs.append("DWELL_S=%d but FH_ACQ_S=%d" % (vd, acq))
    if shortn != 0:
        errs.append("FH_SHORT_N=%d: _next_slot_edge assumes the UNIFORM schedule (FH_SHORT_N 0)" % shortn)
    return errs



def selftest():
    """Fault injection via the shared gateproof harness — the counter-vs-clock regression and its exemption — then the
    vbert mirror rule on in-memory copies (gateproof mirrors the firmware tree only, and the recipe lives outside
    it)."""
    global VBERT
    import gateproof
    rc = _prove_main(gateproof)
    fw = (pathlib.Path(fwsrc.path("rtc_hop.inc.c"))).read_text(errors="replace"); vb = VBERT.read_text(errors="replace")
    bad = 0
    if vbert_mirror(fw, vb):
        print("  vbert mirror: clean tree -> *** FALSE POSITIVE ***"); bad += 1
    for name, f2, v2 in (
            ("FH_ACQ_S changed, vbert not", re.sub(r"(?m)^(#define\s+FH_ACQ_S\s+)8u", r"\g<1>6u", fw), vb),
            ("HOP_SLOT_SECONDS changed, vbert not", re.sub(r"(?m)^(#define\s+HOP_SLOT_SECONDS\s+)30u", r"\g<1>60u", fw), vb),
            ("a non-uniform schedule (FH_SHORT_N 4)", re.sub(r"(?m)^(#define\s+FH_SHORT_N\s+)0u", r"\g<1>4u", fw), vb),
            ("vbert DWELL_S edited", fw, re.sub(r"(?m)^DWELL_S = 8\b", "DWELL_S = 7", vb)),
            ("vbert SLOT_S removed", fw, re.sub(r"(?m)^SLOT_S = 30\b.*$", "", vb))):
        if f2 == fw and v2 == vb:
            print("  vbert mirror: mutant %-40s -> *** DID NOT APPLY ***" % name); bad += 1; continue
        caught = bool(vbert_mirror(f2, v2))
        print("  vbert mirror: mutant %-40s -> %s" % (name, "caught" if caught else "*** MISSED ***"))
        bad += 0 if caught else 1
    # the WIRING: main() itself must fail on a drifted recipe (a rule that exists but is never called is a comment)
    import contextlib, io, tempfile
    keep = VBERT
    with tempfile.TemporaryDirectory() as td:
        VBERT = pathlib.Path(td) / "vbert.py"
        VBERT.write_text(re.sub(r"(?m)^DWELL_S = 8\b", "DWELL_S = 7", vb))
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                r = main()
        finally:
            VBERT = keep
    print("  vbert mirror: main() on a drifted recipe -> %s" % ("caught" if r else "*** MISSED (rule not wired) ***"))
    bad += 0 if r else 1
    return 1 if (rc or bad) else 0


def _prove_main(gateproof):
    return gateproof.prove(__file__, [
        ("HOP_SLOT_SECONDS used OUTSIDE the helper, unmarked", "mode_dmr.inc.c", None,
         "\nstatic uint32_t zz_slot_from_clock(void){ return rtc_read() / HOP_SLOT_SECONDS; }\n"),
        # POSITIVE CONTROL: the gate's own documented exemption. Without this the marker could
        #   rot away and nobody would find out until a legitimate use was blocked.
        # --- the two paths that must stay on the SAME schedule ---
        ("the DMR tick drops off the schedule (wrong key slot under a non-uniform dwell)",
         "mode_dmr.inc.c",
         "    uint32_t net_khz = fh_net_khz_at(t, &ctr, &idx);",
         "    uint32_t net_khz = 0; ctr = t / FH_DWELL_S;"),
        # the "derives the slot elsewhere" mutation is on the HELPER, because that is where the derivation lives.
        #   Mutating mode_dmr.inc.c for it would test nothing.
        ("the helper keeps the dwell but derives the slot elsewhere", "rtc_hop.inc.c",
         "    uint32_t idx = hop_index(fh_slot_of(&dw), dw.ctr, hop_N());",
         "    uint32_t idx = hop_index(hop_slot_for_ctr(dw.ctr, FH_DWELL_S), dw.ctr, hop_N());"),
        # each channel its own net: a direct (root-seed-only) call, a helper without the net, the net without the
        #   colour code, and no re-land on a net change — each must FAIL
        ("a call site bypasses the helper (root seed only)", "engine.inc.c",
         "hop_index(g_hop_slot, g_hop_ctr, hop_N())", "aesfh_hop_index(g_hseed, g_hop_slot, g_hop_ctr, hop_N())"),
        ("hop_index() drops the net", "rtc_hop.inc.c",
         "return aesfh_hop_index_net(ckey(), hop_net(), slot, ctr, n);", "return aesfh_hop_index_net(ckey(), 0u, slot, ctr, n);"),
        ("bfh_index() drops the net", "rtc_hop.inc.c",
         "return aesfh_bfh_index_net(ckey(), hop_net(), slot, iv, burst, every, n);",
         "return aesfh_bfh_index_net(ckey(), 0u, slot, iv, burst, every, n);"),
        # the channel key: a consumer back on the root, a key cached past a new root, the park under each radio's
        # channel
        ("Stage 4 the hop PRF keyed by the root again", "rtc_hop.inc.c",
         "return aesfh_hop_index_net(ckey(), hop_net(), slot, ctr, n);", "return aesfh_hop_index_net(g_hseed, hop_net(), slot, ctr, n);"),
        ("Stage 4 Radio Check sealed with the root", "ping_wire.inc.c",
         "n = aesfh_ping(m, ckey(), g_my_idx,", "n = aesfh_ping(m, g_hseed, g_my_idx,"),
        ("Stage 4 the voice TX keyed by the root", "voice.inc.c",
         "aesfh_voice_tx_start_v3(&g_vtx, ckey(),", "aesfh_voice_tx_start_v3(&g_vtx, g_hseed,"),
        ("Stage 4 a new root keeps the old channel key", "rtc_hop.inc.c",
         "    if(net != g_ckey_net || fp != g_ckey_fp){", "    if(net != g_ckey_net){"),
        ("Stage 4 a new channel keeps the old channel key", "rtc_hop.inc.c",
         "    if(net != g_ckey_net || fp != g_ckey_fp){", "    if(fp != g_ckey_fp){"),
        ("Stage 4 the park keys by each radio's own channel", "pair_wire.inc.c",
         "    if (pair_hop_parked_peek()) return (pair_park_channel() << 4) | (uint32_t)PAIR_TAKE_CC;\n", ""),
        ("the net loses the colour code", "voice.inc.c",
         "return (g_chan_khz << 4) | (uint32_t)(g_dmr_cc & 0x0Fu);", "return (g_chan_khz << 4);"),
        ("no re-land on a net change", "mode_dmr.inc.c",
         "if(net != g_fh_last_net){ g_fh_last_net = net; g_fh_last_ctr = 0xFFFFFFFFu; }", "if(net != g_fh_last_net){ g_fh_last_net = net; }"),
        ("`hop auto` stops following the call schedule (shows what a call never does)",
         "rtc_hop.inc.c",
         "            else { fh_dwell_t dw; fh_dwell_at(t, &dw); ctr = dw.ctr; slot = fh_slot_of(&dw); }",
         "            else { ctr = t/10u; slot = hop_slot_for_ctr(ctr, 10u); }"),
        ("...the same use carrying the exemption marker", "mode_dmr.inc.c", None,
         "\nstatic uint32_t zz_ok(void){ return rtc_read() / HOP_SLOT_SECONDS; }  /* hop-slot-exempt: selftest */\n",
         False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())
