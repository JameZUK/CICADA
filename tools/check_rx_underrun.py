#!/usr/bin/env python3
"""check_rx_underrun — gate: the DMR-RX relay re-inject follows stock's REQUEST LATCH, and the SCT is never left without
a frame for more than one request period.

WHY THIS EXISTS.
  UNDERRUN. In DMR receive the SCT hands each voice frame to the MCU (CHAN_D delivery) and asks for one back to play
  (CHAN_D request); the firmware answers from a ring. On this hardware a relay request left UNANSWERED puts the
  receiving radio's OWN MICROPHONE into its speaker — an acoustic howl, pitch following the operator's hand, volume knob
  no effect. Stock never meets it (it never holds frames); this firmware does: the ~0.25 s head hold and any decrypt
  stall empty the ring while deliveries keep coming (ear A/B: plain clean; AES howls; AES with hold_head=0 clean).
  TIMING. Answering EVERY request on the spot from the ring — with the frame delivered ~19 ms earlier — makes each frame
  reach the vocoder at the request, 0.07 ms AFTER it. Stock LATCHES the request (a latch bit, cleared only by a
  re-inject) and sends one ring frame only when a request is latched (or it is the call's first frame) AND a frame is
  pending: in steady state the latched request is answered by the next DELIVERY, right after it is decrypted (stock
  capture +0.8..5 ms). By ear the on-the-spot answer makes every relayed call "muffled, robotic, lower bitrate" against
  the SCT's own decode.

RULES (mode_dmr.inc.c)
  1. the ONE send (dmr_rx_reinject_one) answers with the silence frame when nothing is decrypted (a held head, a stall):
     `} else if(g_rx_sil_len){ chan_d_send_t(g_rx_sil, g_rx_sil_len,`.
  2. a SECOND request while one is latched (no delivery between: a fade, the call's end) answers the older one at once:
     `if(g_rx_req_latched){ dmr_rx_reinject_one(); g_rx_inj_req++; } g_rx_req_latched = 1u;`.
  3. The silence template is refreshed from every delivery with the AMBE bytes muted (`memset(g_rx_sil + so, 0, 7)`).
  4. the silence frame EXISTS FROM BOOT: `g_rx_sil_len` is initialised to `AMBE_SUPER * AMBE_FRAME`, not 0.
  5. a SELF-DECODE arm answers no request: the request branch opens `if(!g_rx_arm_relay){ g_rx_sd_unans++; } else {`,
     and the delivery half returns at once on `if(!g_rx_arm_relay) return;` (stock's clear channel never re-injects).
  6. stock's latch: the request branch LATCHES (`g_rx_req_latched = 1u;`); the delivery branch ends
     `if(!ordered) dmr_rx_ring_put(ou, n, emit);` + `dmr_rx_reinject_on_delivery();`, which sends only for a latched
     request or the call's first frame and clears both after (`if(!g_rx_req_latched && !g_rx_first) return;
     dmr_rx_reinject_one(); ...`).
  7. ONE send site for a ring frame (`chan_d_send_t(g_rx_ring[`), inside dmr_rx_reinject_one, called from exactly TWO
     places (the delivery half, the rule-2 second-request answer). A request that sends while a delivery is still to
     come — stock's own pending-frame arm, reached only by this firmware's deep ring after a held head — would restore
     the +19 ms timing.
  8. ONE ring init, as stock's: dmr_rx_ring_init() resets the indices AND `g_rx_req_latched = 0u; g_rx_first = 1u;`,
     and no other site writes `g_rx_ring_n = 0` (a hand-rolled reset would leave a stale latch across calls).
  9. a CHAN_D CONTROL frame consumes its own ACK, as stock's (voice.inc.c, arm_table.inc.c, mode_dmr.inc.c). Stock
     queues {ff,n} and waits in mode 3 for 200 ms: the wait takes the ACK (field 0x01, status 0x00) so it never reaches
     the reply parser, which sets the relay-request latch for ANY field-0x01 record that is not a 27-B frame. Sent
     without the wait, the arm's `ff00`/`ff06` ACKs are drained into the CHAN_D stash and read as SCT requests — an
     unsolicited silence frame ~50 ms after every RX arm, and a latch left set until the call (3 of 3 tapes, twice). So:
     chan_d_ctrl() waits `sct_wait_field_echo(g_dmr_relay_fid, 0x00, wait_ms)` after its send; it is the ONLY builder of
     `{g_dmr_relay_fid, 0xffu, n}`; and every caller hands it the arm's budget — ST_CHAND `chan_d_ctrl(s->a, 0x00, w)`
     with `w = arm_expect_ms(g_dmr_relay_fid)`, the TX bracket's two `chan_d_ctrl(.., wait_ms)`, and dmr_s_cryptoinit
     `dmr_crypto_init_bracket(g_arm_ctx.enc, w)` with the same `w`. A zero budget is "send and walk away" again.

`--selftest` removes each leg in memory and requires the gate to FAIL (R-C3).
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = pathlib.Path(__file__).resolve().parent
MON = pathlib.Path(fwsrc.path("mode_dmr.inc.c"))
OTHERS = ("voice.inc.c", "arm_table.inc.c")      # rule 9: the control frame's builder + the arm step that sends it


def strip_comments(s):
    return re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), re.sub(r"//[^\n]*", "", s), flags=re.S)


def body_of(code, name):
    """The brace-balanced body of `static void <name>(...)`, or ''."""
    m = re.search(r"static\s+(?:void|int)\s+%s\s*\([^)]*\)\s*\{" % re.escape(name), code)
    if not m:
        return ""
    i = m.end() - 1; d = 0
    for k in range(i, len(code)):
        if code[k] == "{": d += 1
        elif code[k] == "}":
            d -= 1
            if d == 0: return code[i:k + 1]
    return ""


def check_ctrl_ack(md, vo, at):
    """Rule 9: a CHAN_D control frame waits for and consumes its own ACK, with a real budget at every caller."""
    errs = []
    ctrl = body_of(vo, "chan_d_ctrl")
    if not re.search(r"static\s+int\s+chan_d_ctrl\s*\(\s*uint8_t\s+n\s*,\s*uint8_t\s+type\s*,\s*uint16_t\s+wait_ms\s*\)", vo) \
       or not re.search(r"\bsct_send\s*\(\s*type\s*,\s*f\s*,\s*3u\s*\)", ctrl) \
       or not re.search(r"\bsct_wait_field_echo\s*\(\s*g_dmr_relay_fid\s*,\s*0x00\s*,\s*wait_ms\s*\)", ctrl):
        errs.append("chan_d_ctrl(n, type, wait_ms) must send the 3-B control frame and then WAIT FOR AND CONSUME its ACK — "
                    "`sct_wait_field_echo(g_dmr_relay_fid, 0x00, wait_ms)` (stock sct_hpi_dispatch(3, 200)); an ACK left on the bus "
                    "is drained into the CHAN_D stash and read as an SCT relay REQUEST")
    allc = md + vo + at
    if len(re.findall(r"\{\s*g_dmr_relay_fid\s*,\s*0xffu?\s*,", allc)) != 1:
        errs.append("the control frame `{g_dmr_relay_fid, 0xffu, n}` must be built in ONE place (chan_d_ctrl) — a second "
                    "builder sends a control frame whose ACK nobody consumes")
    calls = re.findall(r"\bchan_d_ctrl\s*\(([^;]*?)\)\s*[;)]", re.sub(r"static\s+int\s+chan_d_ctrl\s*\([^)]*\)", "", allc))
    want = {"s->a, 0x00, w": 1, "(uint8_t)(n | 0x80u), 0x00, wait_ms": 1, "0x00u, 0x00, wait_ms": 1}
    got = {}
    for c in calls:
        k = re.sub(r"\s+", " ", c.strip()); got[k] = got.get(k, 0) + 1
    if got != want:
        errs.append("chan_d_ctrl's callers must be exactly the ST_CHAND step `chan_d_ctrl(s->a, 0x00, w)` and the TX "
                    "bracket's two `chan_d_ctrl(.., wait_ms)` — found %s; a caller with no budget sends and walks away" % got)
    if not re.search(r"uint16_t\s+w\s*=\s*arm_expect_ms\s*\(\s*g_dmr_relay_fid\s*\)\s*;\s*int\s+r\s*=\s*chan_d_ctrl\s*\(\s*s->a\s*,", at):
        errs.append("ST_CHAND must hand chan_d_ctrl the arm's budget — `uint16_t w = arm_expect_ms(g_dmr_relay_fid); "
                    "int r = chan_d_ctrl(s->a, 0x00, w);` (the whole-arm ceiling holds, and arm_note_reply judges the ACK)")
    ci = body_of(md, "dmr_s_cryptoinit")
    if not re.search(r"uint16_t\s+w\s*=\s*arm_expect_ms\s*\(\s*g_dmr_relay_fid\s*\)\s*;\s*int\s+r\s*=\s*dmr_crypto_init_bracket\s*\(\s*g_arm_ctx\.enc\s*,\s*w\s*\)", ci):
        errs.append("dmr_s_cryptoinit must hand the TX bracket the arm's budget — `uint16_t w = arm_expect_ms(g_dmr_relay_fid); "
                    "int r = dmr_crypto_init_bracket(g_arm_ctx.enc, w);`")
    return errs


def check(src, others=None):
    errs = []
    if others is None:
        others = {f: pathlib.Path(fwsrc.path(f)).read_text(errors="replace") for f in OTHERS}
    errs += check_ctrl_ack(strip_comments(src), strip_comments(others["voice.inc.c"]), strip_comments(others["arm_table.inc.c"]))
    code = strip_comments(src)
    one = body_of(code, "dmr_rx_reinject_one")
    dlv = body_of(code, "dmr_rx_reinject_on_delivery")
    init = body_of(code, "dmr_rx_ring_init")
    if not (one and dlv):
        return errs + ["dmr_rx_reinject_one / dmr_rx_reinject_on_delivery (stock's send + consume gate) not found — the gate "
                "cannot see the answer path"]
    if not re.search(r"\}\s*else if\(g_rx_sil_len\)\{\s*chan_d_send_t\(g_rx_sil, g_rx_sil_len,", one):
        errs.append("the one send must answer with the silence frame when nothing is decrypted (held head / stall) — "
                    "`} else if(g_rx_sil_len){ chan_d_send_t(g_rx_sil, g_rx_sil_len, ...)` in dmr_rx_reinject_one")
    if not re.search(r"if\(g_rx_req_latched\)\{\s*dmr_rx_reinject_one\(\);\s*g_rx_inj_req\+\+;\s*\}\s*g_rx_req_latched = 1u;", code):
        errs.append("a SECOND request while one is latched (no delivery between: a fade, the call's end) must answer the "
                    "older one at once — `if(g_rx_req_latched){ dmr_rx_reinject_one(); g_rx_inj_req++; } g_rx_req_latched = 1u;`")
    if not re.search(r"memset\s*\(\s*g_rx_sil\s*\+\s*so\s*,\s*0\s*,\s*7\s*\)", code):
        errs.append("the silence template must be refreshed per delivery with the AMBE bytes muted "
                    "(`memset(g_rx_sil + so, 0, 7)`) — otherwise it has no shape, or carries voice")
    if not re.search(r"static\s+uint8_t\s+g_rx_sil_len\s*=\s*AMBE_SUPER\s*\*\s*AMBE_FRAME\s*;", code):
        errs.append("`g_rx_sil_len` must be initialised to the DMR frame (`= AMBE_SUPER * AMBE_FRAME;`) — at 0, every "
                    "request before the first delivery since boot goes unanswered (the mic-in-speaker condition)")
    if not re.search(r"if\(!g_rx_arm_relay\)\{\s*g_rx_sd_unans\+\+;\s*\}\s*else\s*\{", code):
        errs.append("the request branch must open `if(!g_rx_arm_relay){ g_rx_sd_unans++; } else {` — a self-decode arm "
                    "answers no request (stock's clear channel)")
    if not re.search(r"^\{\s*if\(!g_rx_arm_relay\) return;", dlv):
        errs.append("dmr_rx_reinject_on_delivery must open `if(!g_rx_arm_relay) return;` — a self-decode arm re-injects nothing")
    if not re.search(r"if\(!ordered\) dmr_rx_ring_put\(ou, n, emit\);\s*dmr_rx_reinject_on_delivery\(\);", code):
        errs.append("the delivery branch must end with `dmr_rx_reinject_on_delivery();` after its ring put — the delivery is "
                    "what answers a latched request (stock: +0.8..5 ms after the delivery, not at the next request)")
    if not re.search(r"if\(!g_rx_req_latched && !g_rx_first\) return;\s*dmr_rx_reinject_one\(\);\s*g_rx_req_latched = 0u; g_rx_first = 0u;", dlv):
        errs.append("the delivery half must send only for a latched request or the call's first frame and clear both after "
                    "(`if(!g_rx_req_latched && !g_rx_first) return; dmr_rx_reinject_one(); g_rx_req_latched = 0u; g_rx_first = 0u;`)")
    calls = len(re.findall(r"dmr_rx_reinject_one\(\);", code))
    if calls != 2:
        errs.append("dmr_rx_reinject_one() must be called from exactly two places — the delivery half and the second-request "
                    " answer — found %d; a request that sends while a delivery is still to come is the old +19 ms timing" % calls)
    sends = len(re.findall(r"chan_d_send_t\(\s*g_rx_ring\[", code))
    if sends != 1 or not re.search(r"chan_d_send_t\(\s*g_rx_ring\[", one):
        errs.append("exactly ONE site may send a ring frame (`chan_d_send_t(g_rx_ring[`), inside dmr_rx_reinject_one — found %d"
                    % sends)
    if not (init and re.search(r"g_rx_ring_wr = 0; g_rx_ring_rd = 0; g_rx_ring_n = 0;\s*g_rx_req_latched = 0u; g_rx_first = 1u;", init)):
        errs.append("dmr_rx_ring_init (stock rx_ring_reset) must reset the indices AND `g_rx_req_latched = 0u; g_rx_first = 1u;`")
    stmts = re.sub(r"^static[^\n]*\n", "", code, flags=re.M)          # assignments only, not the declaration's initialiser
    if len(re.findall(r"g_rx_ring_n\s*=\s*0\s*;", stmts)) != 1:
        errs.append("`g_rx_ring_n = 0` may appear only inside dmr_rx_ring_init — a hand-rolled ring reset leaves the request "
                    "latch / first-frame flag from the previous call")
    return errs


def selftest():
    src = MON.read_text(errors="replace")
    oth = {f: pathlib.Path(fwsrc.path(f)).read_text(errors="replace") for f in OTHERS}
    if check(src, oth):
        print("check_rx_underrun --selftest: the real tree must pass first:\n  " + "\n  ".join(check(src))); return 1
    from gateproof import code_mutant              # code-anchored mutants (comments never anchor an injection)
    muts = [
        ("the held-head / stall silence removed (the original howl class)",
         src.replace("    } else if(g_rx_sil_len){", "    } else if(0){", 1)),
        ("the second-request answer removed (a fade leaves the SCT unanswered)",
         src.replace("if(g_rx_req_latched){ dmr_rx_reinject_one(); g_rx_inj_req++; }", "", 1)),
        ("the answer sends NOTHING useful (wrong buffer)",
         src.replace("chan_d_send_t(g_rx_sil, g_rx_sil_len,", "chan_d_send_t(g_rx_ring[0], 0,", 1)),
        ("the template keeps the voice bytes (no mute)",
         src.replace("memset(g_rx_sil + so, 0, 7)", "(void)so", 1)),
        ("the silence frame does not exist until the first delivery (len 0 at boot)",
         src.replace("static uint8_t  g_rx_sil_len = AMBE_SUPER * AMBE_FRAME;", "static uint8_t  g_rx_sil_len = 0;", 1)),
        ("the request-branch self-decode guard inverted (RELAY arms unanswered: the howl)",
         src.replace("            if(!g_rx_arm_relay){\n                g_rx_sd_unans++;", "            if(g_rx_arm_relay){\n                g_rx_sd_unans++;", 1)),
        ("the delivery half's self-decode guard dropped (a Stock call feeds the decoder again)",
         src.replace("    if(!g_rx_arm_relay) return;", "", 1)),
        ("the delivery no longer answers a latched request",
         src.replace("            dmr_rx_reinject_on_delivery();", "", 1)),
        ("the request does not latch",
         src.replace("                g_rx_req_latched = 1u;                         /* stock: the request sets bit 17 */", "", 1)),
        ("the delivery half sends unasked (no latch test)",
         src.replace("    if(!g_rx_req_latched && !g_rx_first) return;         /* nothing asked for yet", "    /* nothing asked for yet", 1)),
        ("the old timing: a first request sends at once (stock's c8 != 0 arm, deep ring)",
         src.replace("                g_rx_req_latched = 1u;                         /* stock: the request sets bit 17 */",
                     "                g_rx_req_latched = 1u;                         /* stock: the request sets bit 17 */\n                if(g_rx_ring_n > 0u){ dmr_rx_reinject_one(); g_rx_req_latched = 0u; }", 1)),
        ("a second ring-frame send site (answer-on-the-spot back)",
         src.replace("                g_rx_req_latched = 1u;                         /* stock: the request sets bit 17 */",
                     "                g_rx_req_latched = 1u;                         /* stock: the request sets bit 17 */\n                if(g_rx_ring_n > 0u) chan_d_send_t(g_rx_ring[g_rx_ring_rd], 27, 0);", 1)),
        ("the ring init leaves the latch / first-frame flag",
         src.replace("    g_rx_req_latched = 0u; g_rx_first = 1u;\n}", "}", 1)),
        ("a hand-rolled ring reset instead of dmr_rx_ring_init()",
         code_mutant(src, r"(?P<x>dmr_rx_ring_init\(\);)\s*#ifndef RXT_FAULT_TEARDOWN_KEEPS_VRX",
                     "g_rx_ring_wr = 0; g_rx_ring_rd = 0; g_rx_ring_n = 0;")),
    ]
    vo, at = oth["voice.inc.c"], oth["arm_table.inc.c"]
    omuts = [   # rule 9: mutants of the other two files
        ("the control frame no longer waits for its ACK (send and walk away)", "voice.inc.c",
         vo.replace("    return sct_wait_field_echo(g_dmr_relay_fid, 0x00, wait_ms) ? 1 : 0;", "    return 1;", 1)),
        ("the wait takes a non-zero status as the ACK", "voice.inc.c",
         vo.replace("sct_wait_field_echo(g_dmr_relay_fid, 0x00, wait_ms)", "sct_wait_field_echo(g_dmr_relay_fid, 0x1b, wait_ms)", 1)),
        ("ST_CHAND passes no budget", "arm_table.inc.c",
         at.replace("int r = chan_d_ctrl(s->a, 0x00, w);", "int r = chan_d_ctrl(s->a, 0x00, 0);", 1)),
        ("the TX bracket's closing ff00 passes no budget", "voice.inc.c",
         vo.replace("if(chan_d_ctrl(0x00u, 0x00, wait_ms)) r |= 2;", "if(chan_d_ctrl(0x00u, 0x00, 0)) r |= 2;", 1)),
        ("a second control-frame builder (its ACK unconsumed)", "voice.inc.c",
         vo.replace("static int chan_d_ctrl(uint8_t n, uint8_t type, uint16_t wait_ms){",
                    "static void chan_d_ctrl_raw(uint8_t n){ uint8_t g[3] = {g_dmr_relay_fid, 0xffu, n}; sct_send(0, g, 3u); }\n"
                    "static int chan_d_ctrl(uint8_t n, uint8_t type, uint16_t wait_ms){", 1)),
    ]
    mmuts = [
        ("dmr_s_cryptoinit passes no budget",
         src.replace("int r = dmr_crypto_init_bracket(g_arm_ctx.enc, w);", "int r = dmr_crypto_init_bracket(g_arm_ctx.enc, 0);", 1)),
    ]
    muts += mmuts
    bad = [d for d, m in muts if m == src or not check(m, oth)]
    for d, f, m in omuts:
        o2 = dict(oth); o2[f] = m
        if m == oth[f] or not check(src, o2):
            bad.append(d)
    muts += [(d, m) for d, f, m in omuts]
    if bad:
        print("check_rx_underrun --selftest: FAULT-INJECT FAILED — not caught (or did not apply): %s" % ", ".join(bad)); return 1
    print("check_rx_underrun --selftest: OK — %d mutants all FAIL" % len(muts))
    return 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    errs = check(MON.read_text(errors="replace"))   # rule 9 reads voice.inc.c + arm_table.inc.c itself
    if errs:
        print("check_rx_underrun: FAIL\n  " + "\n  ".join(errs)); return 1
    print("check_rx_underrun: PASS — the relay re-inject follows stock's request latch (a delivery answers a waiting request); "
          "the SCT is never left without a frame for more than one request; a self-decode arm answers none; a control "
          "frame consumes its own ACK, so no ACK is read as a request")
    return 0


if __name__ == "__main__":
    sys.exit(main())
