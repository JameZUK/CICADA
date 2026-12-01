#!/usr/bin/env python3
"""check_rx_ctx — gate: every return to RECEIVE builds its context with dmr_rx_ctx(), which decrypts per the config.

The decrypt gate in the delivery path is `if(!g_arm_ctx.enc)` -> play the frame VERBATIM. g_arm_ctx is copied from
whatever engine_ctx the last arm was given; a control-message over (ctl_burst_tx) that re-arms RX with its own DATA
context (enc = 0) makes encrypted voice after it play as ciphertext — a tone over the voice — whenever the per-call
onset re-arm (which uses g_enc_on) is skipped (cooldown, latch). It is partial and intermittent, on the radio that last
sent a control message; on a time-sync slave (it asks at every boot) or with Auto Power (it probes every 2 min) it is
permanent and survives reboots.

RULES
  1. dmr_rx_ctx() sets .enc from g_enc_on — the radio's CONFIGURATION, the one source.
  2. Every dmr_drv_rearm(&X) call passes a context X built by `engine_ctx X = dmr_rx_ctx(` within the 20 lines above it —
     EXCEPT a call whose line carries the marker `rx-ctx-prekey:` (the data over's arm BEFORE it keys, which must stay
     plain: data bursts are never voice-encrypted, and it is followed by a dmr_rx_ctx re-arm after the over).
  3. Every pre-key call is followed, in the same function, by a dmr_rx_ctx re-arm — a pre-key arm left as the last arm
     is exactly the defect.

  4. wherever the per-call tail runs (`run_table(dmr_rx_armtail())`), every dmr_rx_state_reset() and
     dmr_rx_crypto_arm() in the same function comes BEFORE it. The tail's own sends drain the HPI and route what they
     lift; a reset after it would wipe a call-start PI/LC decoded during the tail.

  5. in dmr_rx_tick, dmr_rx_pi_seed() runs AFTER the receive (chan_d_recv) and BEFORE the delivery is fed to the decrypt
     (aesfh_voice_rx_feed): a PI parsed by the same receive must anchor before its first voice frame advances sf_total,
     or the anchor is refused and the call locks blind.

  6. in radio_rx_service the per-call tail (`run_table(dmr_rx_armtail())`) runs ONLY behind `if(onset_stale)`, and
     `onset_stale = dmr_rx_arm_stale(` is taken BEFORE `g_arm_ctx.enc = ec.enc` (after it, the test always reads "not
     stale"). Stock writes NOTHING to the SCT at call start; the re-hunt is the call END's (dmr_rx_tick). An
     unconditional onset tail writes PROCESS_MODE=0x82 HUNT and the arm 19 ms into an arriving transmission, and its
     data headers are lost.

`--selftest` reintroduces each fault in memory and requires the gate to FAIL (R-C3).
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = pathlib.Path(__file__).resolve().parent
MON = pathlib.Path(fwsrc.MON)
MARK = "rx-ctx-prekey:"   # the reviewed pre-key arm marker, in a comment on the call line


def strip_comments(s):
    """Blank C comments, keeping line structure and the marker comments' TEXT out of code matches."""
    return re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), s, flags=re.S)


def check(files):
    errs = []
    body = None
    for name, src in files.items():
        m = re.search(r"static engine_ctx dmr_rx_ctx\([^)]*\)\s*\{(.*?)\n\}", src, re.S)
        if m:
            body = m.group(1)
    if body is None:
        errs.append("dmr_rx_ctx() not found — the ONE receive context is gone")
    elif not re.search(r"\.enc\s*=\s*\(uint8_t\)\(\s*g_enc_on\s*\?", body):
        errs.append("dmr_rx_ctx() does not set .enc from g_enc_on — the receiver would not decrypt per the config")
    for name, src in files.items():
        lines = src.split("\n")
        code = strip_comments(src).split("\n")
        prekeys = []
        for i, ln in enumerate(code):
            m = re.search(r"\bdmr_drv_rearm\(\s*(&?)(\w+)\s*\)", ln)
            if not m or re.search(r"static\s+void\s+dmr_drv_rearm", ln):
                continue
            if MARK in lines[i]:
                prekeys.append(i)
                continue
            var = m.group(2)
            if not m.group(1):
                errs.append("%s:%d dmr_drv_rearm(%s) — a pointer passed through; build the context with dmr_rx_ctx() here"
                            % (name, i + 1, var))
                continue
            win = "\n".join(code[max(0, i - 20):i + 1])
            if not re.search(r"engine_ctx\s+%s\s*=\s*dmr_rx_ctx\(" % re.escape(var), win):
                errs.append("%s:%d dmr_drv_rearm(&%s) — %s is not built by dmr_rx_ctx() just above: the receiver would "
                            "inherit a TRANSMIT context's encryption" % (name, i + 1, var, var))
        for i in prekeys:
            rest = "\n".join(code[i + 1:i + 60])
            if not re.search(r"engine_ctx\s+\w+\s*=\s*dmr_rx_ctx\(", rest):
                errs.append("%s:%d a `%s` arm is not followed by a dmr_rx_ctx() re-arm — it would be the radio's last arm"
                            % (name, i + 1, MARK))
    for name, src in files.items():
        code = strip_comments(src)
        for m in re.finditer(r"run_table\(\s*dmr_rx_armtail\(\)\s*\)", code):
            fs = code.rfind("\nstatic ", 0, m.start()); fe = code.find("\nstatic ", m.end())
            fn = code[fs: fe if fe > 0 else len(code)]
            tail = m.start() - fs
            for call in ("dmr_rx_state_reset()", "dmr_rx_crypto_arm("):
                for c in re.finditer(re.escape(call), fn):
                    if c.start() > tail:
                        errs.append("%s:%d %s runs AFTER the per-call arm tail — it wipes a PI/LC the tail's drains "
                                    "already parsed" % (name, code.count("\n", 0, fs + c.start()) + 1, call))
    # every crypto arm runs INSIDE a g_bus region (its resets — g_lcpi, the LC census, the CALL_SLOT latch — are state
    # the console thread's drains fill under the bus)
    for name, src in files.items():
        code = strip_comments(src)
        for c in re.finditer(r"\bdmr_rx_crypto_arm\(\s*\)\s*;", code):
            # the NEAREST bus operation before the call must be a lock (early-return unlocks make a count meaningless)
            lk, ul = code.rfind("k_mutex_lock(&g_bus)", 0, c.start()), code.rfind("k_mutex_unlock(&g_bus)", 0, c.start())
            fs = code.rfind("\nstatic ", 0, c.start())
            # OR the function refuses unless THIS thread holds the bus (a hook called inside a frame read, which the HPI
            # chokepoint already requires to be under g_bus; the mutex is not recursive, so it cannot lock again)
            owned = code.find("if(k_started && g_bus.owner != k_current) return;", fs if fs >= 0 else 0, c.start()) >= 0
            if (lk < 0 or lk < ul or lk < fs) and not owned:
                errs.append("%s:%d dmr_rx_crypto_arm() runs OUTSIDE g_bus — it resets g_lcpi / the LC census / the "
                            "CALL_SLOT latch while a drain may be writing them"
                            % (name, code.count("\n", 0, c.start()) + 1))
    md = strip_comments(files.get("mode_dmr.inc.c", ""))
    m = re.search(r"static void dmr_rx_tick\(void\)\{", md)
    if not m:
        errs.append("dmr_rx_tick() not found in mode_dmr.inc.c")
    else:
        fe = md.find("\nstatic ", m.end()); fn = md[m.end(): fe if fe > 0 else len(md)]
        rv = fn.find("chan_d_recv("); fd = fn.find("aesfh_voice_rx_feed(")
        if rv < 0 or fd < 0:
            errs.append("dmr_rx_tick: chan_d_recv / aesfh_voice_rx_feed not found — did the tick change shape?")
        elif "dmr_rx_pi_seed()" not in fn[rv:fd]:
            errs.append("dmr_rx_tick: no dmr_rx_pi_seed() between the receive and the decrypt feed — a PI parsed by "
                        "that receive is anchored a tick late and refused")
    # rule 6: the onset tail only when the arm is stale, the staleness read before g_arm_ctx moves
    m = re.search(r"static int radio_rx_service\(void\)\{", md)
    if not m:
        errs.append("radio_rx_service() not found in mode_dmr.inc.c")
    else:
        fe = md.find("\nstatic ", m.end()); fn = md[m.end(): fe if fe > 0 else len(md)]
        tails = [t.start() for t in re.finditer(r"run_table\(\s*dmr_rx_armtail\(\)\s*\)", fn)]
        st = re.search(r"\bonset_stale\s*=\s*dmr_rx_arm_stale\(", fn)
        asg = re.search(r"g_arm_ctx\.enc\s*=\s*ec\.enc", fn)
        if not tails:
            errs.append("radio_rx_service: no per-call tail at all — a stale arm (encryption / Clear RX / CC changed) "
                        "would never be re-armed at the next call (rule 6)")
        for t in tails:
            gate = fn.rfind("if(onset_stale)", 0, t)
            if gate < 0 or fn.count("{", gate, t) - fn.count("}", gate, t) != 1:
                errs.append("radio_rx_service: the per-call tail runs at EVERY carrier onset — stock writes nothing to the "
                            "SCT at call start; only a STALE arm runs it (rule 6)")
        if not st or not asg or st.start() > asg.start():
            errs.append("radio_rx_service: onset_stale is not taken from dmr_rx_arm_stale() BEFORE g_arm_ctx.enc = ec.enc "
                        "— after the assignment it always reads 'not stale' and a changed arm is never re-armed (rule 6)")
    return errs


def load():
    return {p.name: p.read_text(errors="replace") for p in sorted((pathlib.Path(_p) for _p in fwsrc.glob("*.inc.c")))}


def selftest():
    files = load()
    base = check(files)
    if base:
        print("check_rx_ctx --selftest: the real tree must pass first:\n  " + "\n  ".join(base))
        return 1
    muts = []
    def mut(desc, fname, a, b):
        f = dict(files)
        if a not in f[fname]:
            print("check_rx_ctx --selftest: mutant '%s' did not apply (%s)" % (desc, fname)); return
        f[fname] = f[fname].replace(a, b, 1)
        muts.append((desc, f))
    mut("ctl over re-arms with its data ctx", "ctl_burst_tx.inc.c",
        "{ engine_ctx rc = dmr_rx_ctx(c.khz);\n        dmr_drv_rearm(&rc); }", "dmr_drv_rearm(&c);")
    mut("dmr_rx_ctx ignores g_enc_on", "mode_dmr.inc.c",
        ".enc = (uint8_t)(g_enc_on ? 1u : 0u),\n                     .nonce = DMR_RX_BOOTSTRAP_NONCE", ".enc = 0,\n                     .nonce = DMR_RX_BOOTSTRAP_NONCE")
    mut("voice over re-arms with the over's ctx", "mode_dmr.inc.c",
        "{ engine_ctx rc = dmr_rx_ctx(c->khz);", "{ engine_ctx rc = *c;")
    mut("pre-key arm with no re-arm after", "ctl_burst_tx.inc.c",
        "{ engine_ctx rc = dmr_rx_ctx(c.khz);\n        dmr_drv_rearm(&rc); }", "{ }")
    mut("state reset back after the tail", "mode_dmr.inc.c",
        "            dmr_rx_state_reset();          /* fresh FSM for this call, mirroring the console prologue */\n", "")
    if "state reset back after the tail" in muts[-1][0]:
        f = muts[-1][1]
        f["mode_dmr.inc.c"] = f["mode_dmr.inc.c"].replace(
            "                g_svc_onset_tail++;\n", "                g_svc_onset_tail++;\n                dmr_rx_state_reset();\n", 1)
        assert "g_svc_onset_tail++;\n                dmr_rx_state_reset();" in f["mode_dmr.inc.c"], "SELFTEST BROKEN: S4 re-insert anchor"
    mut("crypto arm back after the tail", "mode_dmr.inc.c",
        "            g_crypto_arm_site = 2; dmr_rx_crypto_arm();\n#ifndef SVC_FAULT_ONSET_TAIL_ALWAYS",
        "#ifndef SVC_FAULT_ONSET_TAIL_ALWAYS")
    if "crypto arm back after the tail" in muts[-1][0]:
        f = muts[-1][1]
        f["mode_dmr.inc.c"] = f["mode_dmr.inc.c"].replace(
            "                g_svc_reenter++;",
            "                g_crypto_arm_site = 2; dmr_rx_crypto_arm();\n                g_svc_reenter++;", 1)
        assert "dmr_rx_crypto_arm();\n                g_svc_reenter++;" in f["mode_dmr.inc.c"], "SELFTEST BROKEN: S4 crypto re-insert anchor"
    mut("no PI seed before the feed", "mode_dmr.inc.c",
        "                dmr_rx_pi_seed();", "")
    mut("R4S-3 the first-arm crypto reset back outside the bus", "mode_dmr.inc.c",
        "                           g_crypto_arm_site = 1; dmr_rx_crypto_arm(); k_mutex_unlock(&g_bus);",
        "                           k_mutex_unlock(&g_bus); g_crypto_arm_site = 1; dmr_rx_crypto_arm();")
    from gateproof import code_mutant              # code-anchored: the guard inside radio_rx_owed_arm_lc
    mut("the header-paid crypto arm without its bus-owner guard", "mode_dmr.inc.c", files["mode_dmr.inc.c"],
        code_mutant(files["mode_dmr.inc.c"], r"if\(k_started && g_bus\.owner != k_current\) return;", "",
                    scope=r"static void radio_rx_owed_arm_lc\s*\("))
    mut("the per-call tail at EVERY carrier onset (no stale test)", "mode_dmr.inc.c",
        "            if(onset_stale)\n#else", "            if(1)\n#else")
    mut("the staleness read AFTER g_arm_ctx took the new context", "mode_dmr.inc.c",
        "            const int onset_stale = dmr_rx_arm_stale(ec.enc);   /* BEFORE g_arm_ctx takes this context, or it always reads 0 */\n"
        "            g_arm_ctx.enc = ec.enc; g_arm_ctx.cc = ec.cc; g_arm_ctx.khz = ec.khz;",
        "            g_arm_ctx.enc = ec.enc; g_arm_ctx.cc = ec.cc; g_arm_ctx.khz = ec.khz;\n"
        "            const int onset_stale = dmr_rx_arm_stale(ec.enc);")
    if len(muts) != 11:
        return 1
    bad = [d for d, f in muts if not check(f)]
    if bad:
        print("check_rx_ctx --selftest: FAULT-INJECT FAILED — the gate passed: %s" % ", ".join(bad)); return 1
    print("check_rx_ctx --selftest: OK — %d mutants all FAIL" % len(muts))
    return 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    errs = check(load())
    if errs:
        print("check_rx_ctx: FAIL\n  " + "\n  ".join(errs)); return 1
    print("check_rx_ctx: PASS — every return to receive decrypts per the config (dmr_rx_ctx)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
