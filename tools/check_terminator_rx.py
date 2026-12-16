#!/usr/bin/env python3
"""check_terminator_rx — pin the inbound-TERMINATOR path: one predicate, two inputs, no latch.

A DMR over ends with a Terminator-with-LC burst. tx_sched.inc.c SENDS one (HW_OP_TERM); the receiver also LISTENS for
one, so it learns a call has ended at the burst instead of from the silence afterwards (up to 400 ms later, a lag the
audio gate, the roger beep and the screen would all inherit). Three things about the listener can rot silently, and none
has a runtime symptom a person would connect to the cause:

  1. THE OP VALUE DRIFTS APART. sct.inc.c must spell the op as a bare `0x02`, because tx_sched.inc.c is #included AFTER
     it in the amalgamation and HW_OP_TERM is not in scope there. Nothing in the compiler ties the two ends together.
     (schedhost.c ties them at RUNTIME — it feeds a burst from the shipped builder to the shipped parser — and this gate
     ties them as TEXT, so a rename that schedhost cannot reach still fails the build.)

  2. ONE INPUT GOES MISSING. The terminator is an EARLY EDGE, never a replacement for the timeout: a terminator can be
     missed — that is why DMR has hang time at all — so a receiver that ended a call only on a burst it might not hear
     would hang until the next one. Equally, deleting the terminator case leaves everything WORKING and merely slow,
     which is the shape of defect that survives for months. Both inputs must be present and must converge on the ONE
     predicate.

  3. THE FLAG LATCHES. `g_radio_call_ended` must be cleared by a delivery AND by a fresh listen. Miss the first and one
     stray terminator mutes the receiver for the rest of the call; miss the second and it mutes it until reboot. The
     failure is a DEAD RADIO with a healthy census.

  6. THE CARRIER-LOST EVENT IS NEVER STARVED BY VOICE FRAMES. If the NEW_EVENT arm of dmr_rx_tick were the last
     `else if` after the delivery and request arms, a 0x0d arriving in the same HPI burst as a CHAN_D frame would be
     skipped; with no PM=0x82 the SCT stays in active decode, every later tick has a frame, and the call never ends (>=
     30 s of junk after the unkey, the radio's own re-injects handed back). The stock firmware handles the event bit
     FIRST and the CHAN_D relay after it, in the same pass. Pinned: the event arm is a plain `if` BEFORE the delivery
     arm; the 0x0d teardown re-inits the re-inject ring (as stock's teardown does) and drops the tick's frame
     (`if(ended_now) g = -1;` ahead of the delivery arm).

  7. ONE NEW_EVENT ROUTE. The event code (g_cd_last_ev / g_cd_ev_n) is written ONLY by cd_new_event() (voice.inc.c), and
     sct_inbound_ctrl() — which EVERY SCT inbound reader calls — calls it for field 0x1b. Written only inside
     chan_d_recv_raw, a 0x0d lifted by sct_send's pre-send drain (0.07 ms after a re-inject request, seen in 4 of 4
     tapes) is counted but its code dropped: the call never ends.

It also pins the SINGLE-PREDICATE rule: nothing may read `g_radio_call_ended` except the predicate itself. A second
reader is a second claim path, and here it would let the speaker and the screen disagree about whether a call is up.

The checks read code with comments stripped, so a commented-out call counts as UNWIRED.
"""
import functools, os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
SCT  = fwsrc.path("sct.inc.c")
DMR  = fwsrc.path("mode_dmr.inc.c")
SCH  = fwsrc.path("tx_sched.inc.c")
SHOST= fwsrc.path("schedhost.c")
TON  = fwsrc.path("tones.inc.c")

err = []


def need(cond, msg):
    if not cond:
        err.append(msg)
    return cond


_LIT = re.compile(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'')   # literals blanked for the writers scan
_TOK = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*.*?(?:\*/|\Z)|//[^\n]*', re.S)


def strip_comments(src):
    """Blank out C comments, keeping length and newlines so offsets and messages stay meaningful.
    String literals are respected so a "/*" inside one cannot start a comment. These checks match CODE, and a
    commented-out call is UNWIRED: without the strip a `/* tone_roger(); */` injection passes.
    One regex pass, not a per-character loop: the selftest runs this per mutant (~70), and a per-character loop's
    0.8 s per run takes it past gateselftests' 180 s limit under make -j8 (output byte-identical)."""
    def _b(m):
        t = m.group(0)
        if t[0] in "\"'":
            return t
        return "".join("\n" if ch == "\n" else " " for ch in t)
    return _TOK.sub(_b, src)


def body_of(code, name):
    """Return the brace-balanced body of `[__attribute__((...))] static <type> name(...)`. None if it is not defined.
    Brace-counting, not a regex: the bodies here contain nested blocks."""
    m = re.search(r"^(?:__attribute__\s*\(\([^)]*\)\)\s*)?static\s+[A-Za-z_][\w \t*]*\b" + re.escape(name) + r"\s*\([^;{]*\)\s*\{",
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


@functools.lru_cache(maxsize=None)
def read(p):
    """comment-stripped text — CACHED per run (the census reads many units; uncached, the 147-case selftest overruns
    gateproof's 180 s budget). A run never sees a file change: gateproof mutates the mirror BEFORE it starts the process."""
    with open(p) as f:
        return strip_comments(f.read())


@functools.lru_cache(maxsize=None)
def _raw(p):
    with open(p) as f:
        return f.read()


def _units_naming(*names):
    """every unit of the one TU (*.inc.c, *.h, main.c) whose RAW text names any of `names` — a cheap prefilter before
    the comment strip; a unit that never names a variable cannot write it."""
    return [f for f in fwsrc.names() if (f.endswith(".inc.c") or f.endswith(".h") or f == "main.c")
            and any(n in _raw(fwsrc.path(f)) for n in names)]


def main():
    sct, dmr, sch = read(SCT), read(DMR), read(SCH)

    # ---- 1. the op value, both ends -------------------------------------------------------------
    m = re.search(r"\bHW_OP_TERM\s*=\s*(0x[0-9A-Fa-f]+|\d+)", sch)
    op = None
    if need(m, "tx_sched.inc.c: HW_OP_TERM is not defined with a literal value — the SENT terminator\n"
               "        op could not be read, so nothing can be pinned against it."):
        op = int(m.group(1), 0)

    hook = body_of(sct, "lc77_note")
    need(hook is not None, "sct.inc.c: lc77_note() not found — that is the inbound chokepoint; without it\n"
                           "        there is no place an inbound terminator could be noticed.")
    if hook is not None and op is not None:
        # Pinned on what the stock decoder does: the TYPE IS THE LOW NIBBLE of b[1] (lc_pi.h's
        # aesfh_lc_is_voice_header — the one masked test that is stock's condition), because the high nibble varies on
        # the wire (0x01 vs 0x11, identical LC payload). Pinning the transmitter's op against the receiver's constant
        # would be circular (both halves are this firmware's, so it could never fail), and the inbound type byte is
        # NOT the transmit op: two byte-identical runs on a call that plainly ended gave lc77-seq 0x01/12 0x00/13
        # 0x11/12 0x1f/5 and term=0. Separate namespaces.
        mm = re.search(r"if\s*\(\s*\(\s*b\[1\]\s*&\s*0x0[Ff]\s*u?\s*\)\s*==\s*"
                       r"(0x[0-9A-Fa-f]+|\d+)\s*u?\s*\)\s*radio_call_end_note\s*\(\s*\)\s*;",
                       hook)
        if need(mm, "sct.inc.c: lc77_note() has no `if((b[1] & 0x0F) == <op>) radio_call_end_note();`.\n"
                    "        THE RECEIVER IS DEAF TO THE END OF AN OVER — it would fall back to the 400 ms\n"
                    "        timeout and nothing else would look wrong.\n"
                    "        ⚠ THE MASK IS REQUIRED, not optional: an unmasked `b[1] == x` compare misses\n"
                    "        the high-nibble variants that arrive on the wire (0x11 is 0x01's twin)."):
            got = int(mm.group(1), 0)
            need(got == op,
                 "sct.inc.c parses low-nibble %#04x but tx_sched.inc.c SENDS HW_OP_TERM = %#04x.\n"
                 "        The two ends are spelled separately BY NECESSITY (tx_sched.inc.c is #included\n"
                 "        after sct.inc.c, so the name is out of scope at the parse site)." % (got, op))

    # ---- 1b. THE WIRE, as a fixture ---------------------------------------------------------------
    # REAL inbound bursts captured on hardware (two byte-identical receive runs, relayed=337, delivered=decoded=441,
    # SLOT_FOUND=1, a call that plainly ended) — not something this firmware built.
    WIRE = [
        (0x01, bytes.fromhex("4301090010400000 09ffb284".replace(" ", "")), "Voice LC Header"),
        (0x00, bytes.fromhex("43000a251001 64bbcef8 00000 9".replace(" ", "")), "PI Header"),
        (0x11, bytes.fromhex("4311090010400000 09ffb284".replace(" ", "")), "0x01's high-nibble twin"),
        (0x1f, bytes.fromhex("431f02000d"), "short trailer"),
    ]
    if hook is not None:
        # Note: what this fixture proves is a NEGATIVE. None of these four has low nibble 2, so the hook does NOT fire
        # on this traffic and the 400 ms fallback still carries the call end. The fixture anchors the claim to bytes
        # rather than to prose, and the day the SCT hands over a nibble-2 burst, adding it here turns this into a
        # POSITIVE test in one line.
        # The two 12-byte bursts must differ ONLY in b[1], and only in its HIGH nibble. That single fact is the whole
        # justification for masking, so it is asserted on the bytes themselves rather than trusted to the comment above.
        a = next(b for t, b, _ in WIRE if t == 0x01)
        c = next(b for t, b, _ in WIRE if t == 0x11)
        need(len(a) == len(c) and a[0] == c[0] and a[2:] == c[2:],
             "the captured 0x01 and 0x11 bursts no longer differ ONLY at b[1] — the fixture has been\n"
             "        edited or replaced. That difference IS the evidence that the high nibble varies,\n"
             "        and therefore the reason the compare must be masked.")
        need((a[1] & 0x0F) == (c[1] & 0x0F) and a[1] != c[1],
             "the captured 0x01/0x11 pair no longer shares a LOW nibble while differing in the high\n"
             "        one. Without that, masking the compare is unjustified — re-derive it from a\n"
             "        fresh capture before changing the firmware predicate.")

    # ---- 2. one predicate, BOTH inputs ----------------------------------------------------------
    pred = body_of(dmr, "radio_rx_call_active")
    if need(pred is not None,
            "mode_dmr.inc.c: radio_rx_call_active() not found. It is THE single call-active predicate —\n"
            "        the audio gate, the roger beep's RX edge and the screen all read it."):
        need(re.search(r"\bradio_call_ended\s*\(\s*\)", pred),
             "radio_rx_call_active() no longer consults radio_call_ended(): THE TERMINATOR INPUT IS GONE.\n"
             "        Everything still works and is merely up to 400 ms late — the defect shape that\n"
             "        survives for months because nothing looks broken.")
        # the hold is NAMED (RADIO_RX_CALL_HOLD_MS) — one value for both evidence sources (deliveries on a relay arm,
        #   the SCT's own edges on a self-decode arm); its value is not pinned (retuning it must still pass).
        #   Note: the EXPRESSION, not the two names: the self-decode branch also names the hold, so "both names present"
        #   would pass with the delivery fallback replaced by `return 1;` (R-C5)
        need(re.search(r"\(uint32_t\)\(k_ticks - g_radio_dlv_ms\) < RADIO_RX_CALL_HOLD_MS;", pred)
             and re.search(r"#define RADIO_RX_CALL_HOLD_MS \d+u?\b", dmr),
             "radio_rx_call_active() no longer has the 400 ms delivery-recency FALLBACK.\n"
             "        A terminator CAN BE MISSED — that is why DMR has hang time. Ending a call only on\n"
             "        a burst we might not hear hangs the receiver until the next call.")

    # ---- 3. the flag must not latch -------------------------------------------------------------
    setter = body_of(dmr, "radio_call_end_note")
    need(setter is not None and re.search(r"g_radio_call_ended\s*=(?!=)\s*1", setter),
         "mode_dmr.inc.c: radio_call_end_note() does not set g_radio_call_ended — the hook is inert.")
    need(setter is not None and re.search(r"\bg_rx_term_seen\s*\+\+", setter),
         "radio_call_end_note() does not count the terminator. `dmr2 stat`'s term= census is how a\n"
         "        bench run tells 'no terminator was sent' from 'we did not notice it'.")

    reset = body_of(dmr, "dmr_rx_state_reset")
    need(reset is not None and re.search(r"g_radio_call_ended\s*=(?!=)\s*0", reset),
         "dmr_rx_state_reset() does not clear g_radio_call_ended. A FRESH LISTEN WOULD START\n"
         "        ALREADY-ENDED: the radio stays mute until something else clears it.")

    # Note: the DECLARATION `static uint8_t g_radio_call_ended = 0;` is an initialiser, NOT a clear site. Counting it
    # inflates the total by one, which would let the delivery clear be deleted with this check still green — the
    # substring-for-token shape again. Exclude it.
    clears = [ln for ln in dmr.splitlines()
              if re.search(r"\bg_radio_call_ended\s*=(?!=)\s*0", ln) and not re.match(r"\s*static\b", ln)]
    need(len(clears) >= 2,
         "g_radio_call_ended is cleared in only %d place(s). It needs TWO: the CHAN_D delivery path\n"
         "        (so a stray or early terminator self-corrects when audio keeps coming) and\n"
         "        dmr_rx_state_reset() (so a new listen starts clean). With only the reset, one bad\n"
         "        burst mutes the rest of the call." % len(clears))
    # the delivery clear must sit next to the delivery STAMP, not somewhere it never runs
    need(re.search(r"g_radio_dlv_ms\s*=\s*k_ticks\s*;(?:[^;]*;){0,3}?\s*g_radio_call_ended\s*=(?!=)\s*0",
                   dmr, re.S),
         "the delivery-path clear of g_radio_call_ended is not beside `g_radio_dlv_ms = k_ticks`.\n"
         "        That stamp IS the delivery event; a clear anywhere else is a clear that may not run.")

    # ---- 3b. THE EARLY EDGE MUST REACH THE THINGS THAT WAIT ON IT ------------------------------
    # tone_rx_call_active() (tones.inc.c) is a SECOND, deliberately broader call-active test — "the SCT found a slot in
    # the last 500 ms" — and it is what tone_poll() gates the roger beep on. Unless it hears the terminator, the early
    # edge buys the beep nothing: the edge fires the request and the 500 ms slot-quiet timer then holds it, so the beep
    # still sounds ~500 ms after the over. An early edge that no consumer can act on is "engine tested, wire missing".
    ton = read(TON)
    tone_pred = body_of(ton, "tone_rx_call_active")
    need(tone_pred is not None,
         "tones.inc.c: tone_rx_call_active() not found — it is what tone_poll() gates the roger beep on.")
    need(tone_pred is not None and re.search(r"\bradio_call_ended\s*\(\s*\)", tone_pred),
         "tone_rx_call_active() does not consult radio_call_ended(). Its 500 ms slot-quiet window then\n"
         "        outlasts the terminator, so the roger beep sounds as late as it did without it and\n"
         "        every other check here still passes. (The terminator burst IS a slot event, so the\n"
         "        timer starts AT the terminator.)")

    # ---- 4. ONE reader. A second is a second claim path. ----------------------------------------
    acc = body_of(dmr, "radio_call_ended")
    need(acc is not None and re.search(r"\bg_radio_call_ended\b", acc),
         "mode_dmr.inc.c: radio_call_ended() is missing or does not read g_radio_call_ended. It is the\n"
         "        ONE accessor every consumer of the terminator fact goes through.")
    # Note: blank the accessor out before scanning, rather than skipping lines that begin with `static`: the accessor is
    # a one-liner that DOES begin with `static`, and skipping it by that rule would make the legitimate reader invisible
    # AND hide a rogue one-line reader beside it.
    scan = dmr
    if acc is not None:
        i = dmr.find(acc)
        scan = dmr[:i] + (" " * len(acc)) + dmr[i + len(acc):]
    readers = []
    # judged per OCCURRENCE, not per line, and a write is `=` NOT followed by `=`: a line rule (`g_radio_call_ended\s*=`
    #   anywhere on the line) also matches `==`, so `if (g_radio_call_ended == 1u)` would be skipped as a "write", and
    #   any reader sharing a line with a real write would be skipped with it.
    for m in re.finditer(r"\bg_radio_call_ended\b", scan):
        after = scan[m.end():m.end() + 4]
        if re.match(r"\s*=(?!=)", after):                                   # this occurrence is assigned to
            continue
        line = scan[scan.rfind("\n", 0, m.start()) + 1: scan.find("\n", m.start())]
        if re.match(r"\s*static\s+\w[\w \t*]*\bg_radio_call_ended\s*(?:=|;)", line):   # the declaration
            continue
        readers.append(line.strip())
    need(not readers,
         "g_radio_call_ended is read %d time(s) OUTSIDE radio_call_ended(). Every one is a SECOND\n"
         "        OPINION about whether a call is up — the shape that lets the speaker and the screen\n"
         "        disagree. Read the accessor, not the flag.\n"
         "        Found: %s" % (len(readers), " | ".join(readers)))

    # ---- 5. the runtime pin must still be armed --------------------------------------------------
    # Note: NOT just "does lc77_note appear" — schedhost calls it several times, so any one of them would satisfy that
    # and the TERM round trip could be deleted with the check still green. Pin the SEQUENCE that carries the meaning:
    # build a TERM burst, feed THAT burst to the parser, and assert the hook fired (the weaker version did not catch its
    # own injection).
    sh = read(SHOST)
    need(re.search(r"hw_burst_build\s*\(\s*HW_OP_TERM\s*,\s*(\w+)\s*\)[^;]*;"
                   r"(?:(?!hw_burst_build).){0,600}?\blc77_note\s*\(\s*\1\s*,", sh, re.S),
         "schedhost.c no longer feeds a HW_OP_TERM burst from the SHIPPED builder into lc77_note().\n"
         "        That round trip is the ONE place the sender's op and the parser's literal meet at\n"
         "        runtime; without it only this gate's text match stands between them.")
    need(re.search(r"\bradio_term_seen\s*\(\s*\)\s*==\s*1", sh),
         "schedhost.c no longer ASSERTS that the terminator hook fired. Driving the parser without\n"
         "        checking the result is a test that cannot fail.")

    # ---- 6. the NEW_EVENT arm runs every tick, before the CHAN_D arms -----------------------------------
    tick = body_of(dmr, "dmr_rx_tick") or ""
    ev = re.search(r"(else\s+)?(?:if|while)\s*\(\s*g_cd_ev_n\s*!=\s*g_rxt_ev_seen\s*\)\s*\{", tick)
    dl = re.search(r"if\s*\(\s*g\s*>=\s*0\s*&&\s*\(\s*pl\s*==\s*0x1b", tick)
    if need(ev and dl, "mode_dmr.inc.c: dmr_rx_tick's NEW_EVENT arm (g_cd_ev_n != g_rxt_ev_seen) or its delivery arm\n"
                       "        (g >= 0 && (pl == 0x1b ...)) not found — the event-before-delivery ordering cannot be checked."):
        need(not ev.group(1) and ev.start() < dl.start(),
             "mode_dmr.inc.c: the NEW_EVENT arm is %s the CHAN_D delivery arm. A carrier-lost 0x0d that arrives\n"
             "        with a voice frame is then never handled and the call never ends. Stock handles the event\n"
             "        bit first, every pass (dmr_new_event_dispatch_1b), then the relay." %
             ("an `else if` after" if ev.group(1) else "after"))
        drop = re.search(r"if\s*\(\s*ended_now\s*\)\s*g\s*=\s*-1\s*;", tick)
        need(drop and ev.start() < drop.start() < dl.start(),
             "mode_dmr.inc.c: the frame popped in the tick that ENDED the call is no longer dropped before the delivery\n"
             "        arm (`if(ended_now) g = -1;`) — a dead call's delivery would refill the ring after the teardown.")
        evb = tick[ev.end():dl.start()]
        # EVERY pending event, in order: the arm is a loop that takes each code from the ring, and nothing in it reads
        #   the latch (g_cd_last_ev) — the latch is the LAST code of a batch, so a 0x0d followed by a 0x0c in one drain
        #   would skip the teardown.
        need(re.match(r"\s*while", tick[ev.start():ev.end()]) and
             re.match(r"\s*uint32_t ev7f = 0;\s*const uint16_t evix = g_rxt_ev_seen;[^\n]*\n"
                      r"\s*const uint8_t ev = cd_ev_take_7f\(&g_rxt_ev_seen, &ev7f\);", tick[ev.end():]),
             "mode_dmr.inc.c: dmr_rx_tick's NEW_EVENT arm no longer takes EACH pending event (while ... cd_ev_take) — a\n"
             "        batched 0x0d then 0x0c loses the teardown.")
        evc = re.sub(r"/\*.*?\*/", "", evb, flags=re.S)
        need(not re.search(r"\bg_cd_last_ev\b", evc),
             "mode_dmr.inc.c: dmr_rx_tick's NEW_EVENT arm reads g_cd_last_ev — the LAST code of a batch, not the one being\n"
             "        handled.")
        svc2 = body_of(dmr, "radio_rx_service") or ""
        need(re.search(r"while\(g_cd_ev_n != g_svc_ev_seen\)\{[^\n]*\n\s*const uint8_t ev = cd_ev_take\(&g_svc_ev_seen\);", svc2),
             "mode_dmr.inc.c: radio_rx_service's carrier logic no longer takes EACH pending event — a loss event before a\n"
             "        carrier event in one batch goes uncounted.")
        # the cursor is radio state: re-baselined ONLY behind the !g_svc_ev_live latch (cleared where the service stands
        #   off), never per pass — events between passes would be skipped
        svc2c = re.sub(r"/\*.*?\*/", "", svc2, flags=re.S)
        rebase = re.findall(r"g_svc_ev_seen\s*=\s*g_cd_ev_n", svc2c)
        # two re-baselines (pass start + under the bus), and EVERY one sits behind the latch
        need(len(rebase) >= 1 and len(rebase) == len(re.findall(r"if\(!g_svc_ev_live\)\{ g_svc_ev_seen = g_cd_ev_n; g_svc_ev_live = 1u; (?:dmr_rxt_ev_rebase\(\); )?\}", svc2c))
             and not re.search(r"\buint16_t\s+\w+\s*=\s*g_cd_ev_n\s*;", svc2c),
             "mode_dmr.inc.c: radio_rx_service re-baselines its NEW_EVENT cursor on every pass — every event that landed\n"
             "        between passes (other polls, a console bus hold) is skipped.")
        # a carrier session that begins inside the re-entry cooldown, with the gate already matching the setting, is
        #   LATCHED (covered by the re-arm that started the cooldown) — never left to fire a full re-arm ~2 s into the
        #   call when the cooldown runs out
        need(re.search(r"if\(carrier_now && !g_svc_reasserted && g_svc_reenter_ms\s*&& \(uint32_t\)\(k_ticks - g_svc_reenter_ms\) < "
                       r"RADIO_RX_REENTER_COOLDOWN_MS\s*&& !dmr_rx_arm_stale\(\(uint8_t\)\(g_enc_on \? 1u : 0u\)\)\)\{\s*"
                       r"(?:#ifndef SVC_FAULT_COOLDOWN_POSTPONES[^\n]*\n\s*)?g_svc_reasserted = 1; g_svc_reenter_covered\+\+;", svc2c),
             "mode_dmr.inc.c: a carrier session inside the re-entry cooldown is not latched as covered — the full re-arm fires\n"
             "        ~2 s into the call when the cooldown expires and the rest of the over mutes.")
        # the 0x0d teardown drops the v3 decrypt's queue and marks the next call's crypto arm owed; the first carrier
        #   event after it (or a cooldown-covered session) makes it due, and it is paid while the latch holds — so
        #   back-to-back calls that never drop the latch still get a fresh crypto session.
        #   Nothing may end radio_rx_call_active() on the 0x0d edge ahead of its 400 ms recency term: that lets every
        #   background keyer into a live call's fade gap
        need("g_radio_dlv_end" not in dmr and not re.search(r"g_radio_dlv_ms\s*=\s*0[u;\s]", evb)
             # ...nor by the call-end note / flag (the most natural way to reintroduce that)
             and not re.search(r"radio_call_end_note\(|g_radio_call_ended\s*=\s*1", evc),
             "mode_dmr.inc.c: the 0x0d teardown ends radio_rx_call_active() ahead of its 400 ms recency ("
             "\n        background keyers then key inside a live call's fade gap)")
        # the crypto arm resets the PI watermark with the PI counter (site 3 arms without the state reset); the function
        #   is found in the BUILT file (an #if 0 correct copy above a weakened live one would match first if only the
        #   span were live_code'd), and the reset is an UNCONDITIONAL statement (guarded_at:
        #   `if(g_never) g_rxt_pi_bursts = 0;`)
        _ppm = __import__("check_tx_pllpoll")
        _arm = re.search(r"static void dmr_rx_crypto_arm\([^)]*\)\s*\{[\s\S]*?\n\}", _ppm.live_code(dmr))
        _pim = _arm and re.search(r"aesfh_lc_pi_reset\(&g_lcpi\);[\s\S]{0,600}?(g_rxt_pi_bursts = 0;)", _arm.group(0))
        # ...not inside a BRACED condition either (conditional_at), never written back later in the arm (`= 1`,
        #   `= g_lcpi.bursts`, `|=`, `++`), and no early `return`/`goto` between the PI reset and it
        _armt = _arm.group(0) if _arm else ""
        _late = _pim and re.search(r"\bg_rxt_pi_bursts\s*(?:(?:[-+|^&*/]|<<|>>)?=(?!=)(?!\s*0u?\s*;)|\+\+|--)", _armt[_pim.end(1):])
        _exit = _pim and re.search(r"\b(?:return|goto)\b", _armt[_pim.start():_pim.start(1)])
        need(_arm is not None and _pim and not _ppm.conditional_at(_armt, _pim.start(1)) and not _late and not _exit,
             "mode_dmr.inc.c: dmr_rx_crypto_arm resets the PI counter but not its watermark — a site-3 arm never seeds the next call's PI")
        # the voice-LC watermark is re-baselined AFTER the census reset that zeroes g_lc77_voice — the last word on it
        #   in the arm (a stale watermark unmutes HPL with no voice LC, or swallows the first one); unconditional,
        #   nothing after it in the arm writes it again, no early exit between the reset and it
        _lcm = _arm and re.search(r"lc77_census_reset\(\);[\s\S]{0,800}?(g_rxt_lcv_seen = g_lc77_voice;)", _armt)
        _lcl = _lcm and re.search(r"\bg_rxt_lcv_seen\s*(?:(?:[-+|^&*/]|<<|>>)?=(?!=)|\+\+|--)", _armt[_lcm.end(1):])
        _lcx = _lcm and re.search(r"\b(?:return|goto)\b", _armt[_lcm.start():_lcm.start(1)])
        need(_lcm and not _ppm.conditional_at(_armt, _lcm.start(1)) and not _lcl and not _lcx,
             "mode_dmr.inc.c: dmr_rx_crypto_arm does not re-baseline the voice-LC watermark after lc77_census_reset — HPL unmutes\n"
             "        with no voice LC heard, or misses the call's first one")
        # the 0x0d teardown empties the delivery stash BEFORE its sends (their drains lift the next call)
        need(re.search(r"rx_callslot_forget\(\);[^\n]*\n\s*(?:/\*.*?\*/\s*)?(?:#ifndef RXT_FAULT_TEARDOWN_KEEPS_STASH[^\n]*\n\s*)?cdstash_reset\(\);\s*(?:#endif\s*)?dmr_rx_pm82_hunt\(\);", evb, re.S),   # the one hunt sender
             "mode_dmr.inc.c: the 0x0d teardown does not empty the delivery stash before its sends — the dead call's queued\n"
             "        deliveries are handed to the next call.")
        need(re.search(r"aesfh_voice_rx_drop_queue\(&g_vrx\); if\(kept != 3u\) g_rx_call_torn = 1u;", evb)
             and re.search(r"const uint8_t ev = cd_ev_take_7f\(&g_rxt_ev_seen, &ev7f\);\s*(?:/\*.*?\*/\s*)?(?:#ifndef RXT_FAULT_ONSET_OTHER_CURSOR[^\n]*\n\s*)?"
                           r"if\(g_rx_call_torn && ev != 0x08u && ev != 0x0Du && ev != 0x11u\) g_svc_torn_onset = 1u;", tick or "", re.S)
             and re.search(r"if\(!g_rx_call_torn\) g_svc_torn_onset = 0u;\s*else if\(g_svc_torn_onset && g_svc_reasserted && carrier_now\)\{\s*"
                           r"k_mutex_lock\(&g_bus\);\s*if\(!\([^\n]*\)\)\{\s*(?:#ifndef SVC_FAULT_TORN_UNPAID[^\n]*\n\s*)?"
                           r"if\(g_rx_call_torn\)\{ g_crypto_arm_site = 3; dmr_rx_crypto_arm\(\); \}", svc2c)
             and re.search(r"g_svc_reenter_covered\+\+;\s*(?:#endif\s*)?(?:#ifndef SVC_FAULT_COVERED_NO_ANCHOR[^\n]*\n\s*)?"
                           r"g_svc_lossev_at_rearm = g_rx_lossev_end;\s*(?:#endif\s*)?(?:(?:#ifndef SVC_FAULT_SESSION_PREV_CALL[^\n]*\n\s*)?g_svc_session_ms = k_ticks \? k_ticks : 1u;\s*(?:#endif\s*)?)?if\(g_rx_call_torn\) g_svc_torn_onset = 1u;\s*\} else\s*"
                           r"if\(carrier_now && !g_svc_reasserted &&", svc2c)
             and re.search(r"static void dmr_rx_crypto_arm\(void\)\s*\{[^}]*?g_rx_call_torn = 0u;", dmr),
             "mode_dmr.inc.c: a call's 0x0d teardown keeps the v3 decrypt queue, or a new call runs on the previous call's crypto\n"
             "        session (covered by the cooldown, or back-to-back inside the carrier hold), or the covered session sets no\n"
             "        anchor, or it is not chained with the full re-arm.")
        # the service's own cursor never decides the torn onset (it can see a batch before the tick that sets
        #   g_rx_call_torn has run): only the tick's event loop sets it, plus the covered latch
        sl = re.search(r"while\(g_cd_ev_n != g_svc_ev_seen\)\{(.*?)\n        \}", svc2c, re.S)
        need(sl and "g_svc_torn_onset" not in sl.group(1),
             "mode_dmr.inc.c: radio_rx_service decides the torn onset on its own event cursor — a 0x0d/0x0c batch taken there before\n"
             "        the tick sets g_rx_call_torn runs the next call on the previous call's crypto session.")
        # the pause bridge counts deliveries since THIS session was latched, stamped in both the covered branch and the
        #   full re-arm — not since the cooldown's (previous call's) re-arm ...OR a self-decoded call is up (it has no
        #   deliveries; its evidence is the SCT's own audio trigger)
        need(re.search(r"\(\(g_radio_dlv_ms && g_svc_session_ms && \(int32_t\)\(g_radio_dlv_ms - g_svc_session_ms\) > 0\) \|\| g_rx_sd_call\) &&", svc2c)
             and re.search(r"(?:#ifndef SVC_FAULT_SESSION_PREV_CALL[^\n]*\n\s*)g_svc_session_ms = k_ticks \? k_ticks : 1u;", svc2c)
             and re.search(r"g_svc_reenter_ms = k_ticks \? k_ticks : 1u;\s*g_svc_session_ms = g_svc_reenter_ms;", svc2c),
             "mode_dmr.inc.c: the pause bridge reads the previous call's deliveries as this session's — an idle false 0x0c\n"
             "        holds the latch 3 s and a real call gets no arm.")
        # the torn payment re-checks the gates under the bus before arming
        need(re.search(r"else if\(g_svc_torn_onset && g_svc_reasserted && carrier_now\)\{\s*k_mutex_lock\(&g_bus\);\s*"
                       r"if\(!\(g_tx_active \|\| g_sctcap \|\| g_mode != MODE_DMR \|\| !g_mode_armed \|\| !sct_in_dmr_valid\(\)\)\)\{", svc2c),
             "mode_dmr.inc.c: the torn crypto payment arms after a wait behind an over / mode change without re-checking.")
        # the SCT's frame sync (SLOT_FOUND) and every LC burst on this radio's slot are carrier evidence: between a
        #   call's last NEW_EVENT and its first delivery they are all that arrives (264-374 ms on 8 tapes), and a
        #   covered call that lapses the 300 ms hold there would be re-armed mid-call at its first delivery — wiping the
        #   PI's v3 clock
        need(re.search(r"\n\s*if\(g_rx_sync_ms && \(int32_t\)\(g_rx_sync_ms - g_svc_carrier_ms\) > 0\)\{ g_svc_carrier_ms = g_rx_sync_ms; "
                       r"g_svc_csrc = 4; \}\s*(?:#endif\s*)?uint8_t carrier_now = ", svc2c),
             "mode_dmr.inc.c: radio_rx_service no longer takes the SCT's SLOT_FOUND / LC bursts (g_rx_sync_ms) as carrier evidence\n"
             "        before carrier_now — a covered call's latch lapses before its first delivery and the full re-arm wipes the\n"
             "        PI-anchored clock mid-call.")
        s7f = re.sub(r"/\*.*?\*/", "", sct, flags=re.S)
        dmc = re.sub(r"/\*.*?\*/", "", dmr, flags=re.S)
        need(re.search(r"if\(f\[0\] == 0x7Fu\)\{ g_ctl_7f\+\+; g_ctl_7f_v = f\[1\]; radio_rx_sync_note\(\); return; \}", s7f)
             and re.search(r"g_lc77_ok\+\+;\s*radio_rx_sync_note\(\);", re.sub(r"/\*.*?\*/", "", hook or "", flags=re.S))
             and re.search(r"static void radio_rx_sync_note\(void\)\{ if\(!g_tx_active\) g_rx_sync_ms = k_ticks \? k_ticks : 1u; \}", dmc),
             "sct.inc.c / mode_dmr.inc.c: the SLOT_FOUND router or lc77_note's accepted-burst arm no longer calls radio_rx_sync_note(),\n"
             "        or its stamp is no longer refused while keyed (our own key reports 0x7f) — the RX service loses the\n"
             "        call-setup evidence.")
        need(len(re.findall(r"\bradio_rx_sync_note\(\);", s7f)) == 2 and len(re.findall(r"\bradio_rx_sync_note\(\);", dmc)) == 0,
             "radio_rx_sync_note() is called from a third place — carrier evidence is SLOT_FOUND and accepted LC bursts only.")
        # A SLOT-LOST THE RE-HUNT KEEPS THE CALL THROUGH IS NOT A CALL END FOR THE PAUSE BRIDGE. The re-hunt outlasts
        #   the 300 ms carrier hold (cross-band FH: lost and re-acquired in 273-355 ms), and a bridge that refused to
        #   hold across ANY loss event would let the re-acquisition take the full per-call re-arm — wiping the v3 clock
        #   the re-hunt keeps, mid-call. So: the tick (ring order, before the bridge reads it) counts only the loss
        #   events that END a call into g_rx_lossev_end, its one writer; the bridge, the same-call instrument and all
        #   three anchors read that, never the service's raw g_svc_lossev (which also sees a kept 0x08).
        _kd = re.search(r"\buint8_t kept = 0u;", evc)
        _kk = re.search(r"g_rx_slotlost_rehunts\+\+;\s*(?:#ifndef RXT_FAULT_SLOTLOST_ENDS_BRIDGE[^\n]*\n\s*)?kept = 1u;", evc)
        _kc = re.search(r"\n\s*if\(!kept && \(ev == 0x08u \|\| ev == 0x0Du \|\| ev == 0x11u\)\) g_rx_lossev_end\+\+;\s*\}", evc)
        _kt = re.search(r"else dmr_rx_call_end_line\(\);", evb)
        need(_kd and _kk and _kc and _kt and _kd.start() < _kk.start() < _kc.start()
             and len(re.findall(r"\bkept = 1u;", evc)) == 1
             and sum(len(re.findall(r"\bg_rx_lossev_end\s*(?:\+\+|--|(?:[-+|^&*/]|<<|>>)?=(?!=))", read(fwsrc.path(_f))))
                     for _f in _units_naming("g_rx_lossev_end")) == 1,   # every unit, not mode_dmr alone
             "mode_dmr.inc.c: dmr_rx_tick no longer counts the call-ending loss events (g_rx_lossev_end) at the end of its event loop,\n"
             "        or counts a 0x08/0x11 the slot-lost re-hunt KEPT the call through, or something else writes the counter —\n"
             "        the pause bridge then lapses across the re-hunt and the re-acquisition re-arms the crypto mid-call.")
        # #70: A LIVE BURST-FH CALL IS KEPT THROUGH A LOSS EVENT WITH NO TERMINATOR HEARD (kept = 3). A fade and an un-key
        #   with its terminator missed read the same at the baseband; the teardown still runs stock's SCT side (the mute,
        #   the PM 0x82 hunt, the re-arm), but the call's v3 clock stays (no torn debt) and the loss is not a call end for
        #   the bridge, so the first burst heard again decrypts at its own position. The arm is owed instead where the
        #   follow ends with nothing heard (bfh_rx_freewheel, BFH_FW_EXPIRED). Exactly one setter: after the echo's
        #   kept = 2 and after stock's 0x0d mute (both stay), before the slot-lost re-hunt (its kept = 1 wins), never
        #   while keyed, and only where the follow will follow — the same bfh_rx_follow decision the free-wheel takes
        #   (bfhtxclkhost proves it): not after a heard terminator. The follow's expiry owes the arm. (Hopping > Carrier
        #   Park, which ended the call here exactly as before, was retired 2026-12-14.)
        _k3 = re.search(r"\n\s*if\(!kept && g_bfh_live && !g_tx_active && \(ev == 0x08u \|\| ev == 0x0Du \|\| ev == 0x11u\) &&\s*"
                        r"bfh_rx_follow\(radio_call_ended\(\), k_ticks - g_bfh_last_dlv_ms\) == BFH_FW_FOLLOW\)\s*kept = 3u;", evc)
        _k2 = re.search(r"\{ kept = 2u; g_rx_rearm_echoes\+\+; \}", evc)
        _mu = re.search(r'if\(ev == 0x0Du && !kept\)\{ dmr_rx_hpl_set\(0, "carrier lost 0x0d"\);', evc)
        _fw = body_of(dmr, "bfh_rx_freewheel") or ""
        _fwc = re.sub(r"/\*.*?\*/", "", _fw, flags=re.S)
        need(_k3 and _k2 and _mu and _kk and _kc and _k2.start() < _mu.start() < _k3.start() < _kk.start() < _kc.start()
             and len(re.findall(r"\bkept = 3u;", evc)) == 1
             and re.search(r"case BFH_FW_EXPIRED:\s*if\(g_bfh_cl\) dmr_rx_call_end_line\(\);\s*g_bfh_fw_expired\+\+; bfh_park\(\);\s*bfh_rx_keep\(\);\s*(?:#ifndef RXT_FAULT_FOLLOW_OWES_NO_ARM[^\n]*\n\s*)?"
                           r"aesfh_voice_rx_drop_queue\(&g_vrx\); g_rx_call_torn = 1u;\s*(?:#endif\s*)?return;", _fwc)
             and re.search(r"switch\(bfh_rx_follow\(radio_call_ended\(\), el\)\)\{", _fwc),
             "mode_dmr.inc.c: #70 — a live burst-FH call is no longer kept through a loss event with no terminator heard (kept = 3,\n"
             "        one setter, after the slot-lost case, not while keyed, not after a terminator), or the follow's expiry\n"
             "        (bfh_rx_freewheel, BFH_FW_EXPIRED) no longer owes the next carrier its crypto arm — a fade costs the call\n"
             "        until the sender's next rendezvous visit (s_f70a: 168 sub-frames for a 300 ms fade), or a call kept\n"
             "        and then lost decrypts the next over on the old clock; or (#189) the expiry no longer keeps the call's\n"
             "        clock (bfh_rx_keep) before that arm resets it — a faded call re-entered late in a rendezvous visit needs two\n"
             "        clean windows and is lost to the next visit (s_r189c PL1080: 4/4, ~280 sub-frames each).")
        # STOCK'S CALL-END CARRIER RE-ARM (#171). Stock's teardown A follows PM 0x82 with CARRIER_READY 0x00 (call-end step)
        #   then fa81 = 0x02 (sct_mode_converge_rx_idle); without it the hunt stays stale while a carrier is up and the
        #   next over's start is lost (m2, s_t171b). One sender, both halves in stock's order, after the PM 0x82 of each of
        #   the three call-end arms. The kept re-hunt's re-arm makes the baseband report carrier lost ~14 ms later with the
        #   carrier up: that 0x0d, if it is the very next event, is the re-arm's echo and must not end the kept call (no
        #   mute, no park, no bridge loss); any other next event cancels the expectation.
        _cr = re.sub(r"/\*.*?\*/", "", body_of(dmr, "dmr_rx_callend_rearm") or "", flags=re.S)
        _scs = re.sub(r"/\*.*?\*/", "", body_of(sct, "sct_rx_carrier_ready") or "", flags=re.S)
        need(re.search(r"sct_rx_carrier_ready\(0x00u\); sct_rx_carrier_ready\(0x02u\);\s*g_rx_callend_rearms\+\+;", _cr)
             and re.fullmatch(r"\s*uint8_t cr\[2\] = \{ 0x19, v \};\s*sct_send\(0x05, cr, 2\);\s*", _scs)
             and re.search(r"if\(g_dmr_rxtrans == 0 && ev != 0x0Cu && ev != 0x10u\)\{\s*sct_rx_carrier_ready\(0x02u\);\s*g_svc_rxrearm\+\+;", evc),
             "mode_dmr.inc.c: dmr_rx_callend_rearm() no longer sends stock's call-end carrier re-arm — CARRIER_READY 0x00 then\n"
             "        0x02, counted — and a lost sync with the carrier up leaves the hunt stale (the next over's start lost, #171).")
        _tk = re.sub(r"/\*.*?\*/", "", tick, flags=re.S)
        need(re.search(r"dmr_rx_pm82_hunt\(\);\s*dmr_rx_callend_rearm\(\);\s*g_dmr_rxtrans = 0;\s*(?:#ifndef RXT_FAULT_REHUNT_SLOT_BASE)", _tk)
             and re.search(r"cdstash_reset\(\);\s*dmr_rx_pm82_hunt\(\);\s*(?:#ifndef RXT_FAULT_SLOTLOST_NO_REARM[^\n]*\n\s*)?"
                           r"dmr_rx_callend_rearm\(\);\s*g_rx_rearm_echo = 1u; g_rx_rearm_echo_ix = g_rxt_ev_seen;\s*(?:#endif\s*)?"
                           r"g_dmr_rxtrans = 0;\s*g_rx_slot_base = g_ctl_7f;\s*dmr_rx_ring_init\(\);", _tk)
             and re.search(r"dmr_rx_pm82_hunt\(\);\s*if\(cur\) sct_rx_callslot\(0u\);\s*dmr_rx_callend_rearm\(\);\s*g_dmr_rxtrans = 0;", _tk)
             and len(re.findall(r"\bdmr_rx_callend_rearm\(\);", _tk)) == 3 == len(re.findall(r"\bdmr_rx_pm82_hunt\(\);", _tk))
             and len(re.findall(r"\bdmr_rx_callend_rearm\(\);", re.sub(r"/\*.*?\*/", "", dmr, flags=re.S))) == 3,
             "mode_dmr.inc.c: a call-end arm of dmr_rx_tick (the state-1 re-hunt, the kept slot-lost re-hunt, the teardown) no\n"
             "        longer follows its PM 0x82 with stock's carrier re-arm, or the kept re-hunt no longer expects its echo, or the\n"
             "        re-arm is sent from somewhere else — the hunt goes stale under a carrier (#171).")
        need(re.search(r"\buint8_t kept = 0u;\s*if\(g_rx_rearm_echo\)\{\s*g_rx_rearm_echo = 0u;\s*(?:#ifndef RXT_FAULT_ECHO_ENDS_CALL[^\n]*\n\s*)?"
                       r"if\(ev == 0x0Du && evix == g_rx_rearm_echo_ix && g_dmr_rxtrans == 0u\)\{ kept = 2u; g_rx_rearm_echoes\+\+; \}", evc)
             and re.search(r'if\(ev == 0x0Du && !kept\)\{ dmr_rx_hpl_set\(0, "carrier lost 0x0d"\); if\(g_bfh_live\)\{ g_bfh_rehunts\+\+; g_bfh_cl = 1u; \} \}', evc)
             and len(re.findall(r"\bg_rx_rearm_echo\s*=(?!=)", _tk)) == 2
             and len(re.findall(r"\bkept = 2u;", evc)) == 1,
             "mode_dmr.inc.c: the kept re-hunt's re-arm echo (the next event, a 0x0d at state 0, at the expected cursor) is no\n"
             "        longer taken as part of the re-hunt — it mutes, parks burst FH or ends the call for the pause bridge — or the\n"
             "        expectation outlives the next event (a later real carrier lost would be swallowed).")
        need(len(re.findall(r"g_rx_lossev_end == g_svc_lossev_at_rearm", svc2c)) == 2
             and len(re.findall(r"g_svc_lossev_at_rearm = g_rx_lossev_end;", svc2c)) == 3
             and not re.search(r"g_svc_lossev_at_rearm = g_svc_lossev\b|g_svc_lossev == g_svc_lossev_at_rearm", svc2c),
             "mode_dmr.inc.c: the pause bridge (or the same-call instrument, or an anchor) reads the service's raw g_svc_lossev —\n"
             "        a kept slot-lost re-hunt ends the bridge and the re-acquisition re-arms the crypto mid-call.")
        # ...and site 1 (the ready edge) re-checks them too before its reset + arm
        need(re.search(r"k_mutex_lock\(&g_bus\);\s*(?:#ifndef SVC_FAULT_SITE1_NO_RECHECK[^\n]*\n\s*)?"
                       r"if\(svc_moved_unlock\(\)\) return 0;\s*(?:#endif\s*)?"
                       r"if\(radio_rx_call_active\(\)\) g_rxready_arm_live\+\+;\s*g_rxready_arm_n\+\+;\s*"   # counted after it
                       r"dmr_rx_state_reset\(\);\s*g_crypto_arm_site = 1;", svc2c)
             and not re.search(r"if\(!g_radio_rx_ready\)\{[^{}]*?g_rxready_arm_n\+\+;[^{}]*?k_mutex_lock\(&g_bus\);", svc2c)
             and len(re.findall(r"g_rxready_arm_n\+\+", svc2c)) == 1   # one count, after the re-check
             and re.search(r"static int svc_moved_unlock\(void\)\{\s*if\(g_tx_active \|\| g_sctcap \|\| g_mode != MODE_DMR \|\| !g_mode_armed\)\{ k_mutex_unlock\(&g_bus\);[^}]*return 1; \}", re.sub(r"/\*.*?\*/", "", dmr, flags=re.S)),
             "mode_dmr.inc.c: the ready-edge crypto arm (site 1) resets the RX state after a wait behind an over / mode change without\n"
             "        re-checking the gates, or counts the arm before the re-check abandons it.")
        # the torn payment anchors the pause bridge like the other two session starts
        need(re.search(r"g_svc_torn_onset = 0u;\s*(?:#ifndef SVC_FAULT_PAID_NO_ANCHOR[^\n]*\n\s*)?"
                       r"g_svc_lossev_at_rearm = g_rx_lossev_end; g_svc_session_ms = k_ticks \? k_ticks : 1u;", svc2c),
             "mode_dmr.inc.c: the torn crypto payment does not re-anchor the pause bridge — a back-to-back call's pause\n"
             "        clears the latch and the full re-arm fires mid-call.")
        # this radio's own key ends a received call AS a teardown (queue dropped, crypto arm owed)
        for kf in ("dmr_drv_tx_key", "dmr_data_key"):
            kb2 = re.sub(r"/\*.*?\*/", "", body_of(dmr, kf) or "", flags=re.S)
            need(re.search(r"dmr_rx_ring_init\(\); if\(g_dmr_rxtrans != 0u \|\| radio_rx_call_active\(\)\)\{ aesfh_voice_rx_drop_queue\(&g_vrx\); g_rx_call_torn = 1u; \}\s*(?:#endif\s*)?(?:dmr_rx_sd_drop\(\);\s*)?g_dmr_rxtrans = 0; g_rx_slot_base = g_ctl_7f;", kb2),
                 "mode_dmr.inc.c: %s() ends a received call without the teardown's queue drop / owed crypto arm — the reply\n"
                 "        after our over decrypts on the previous call's session, re-injects its cleartext, or a stale slot base\n"
                 "        promotes the idle hunt to PM=0x02; the ring resets always and the debt also when rxtrans<2." % kf)
        # the un-key re-snapshots the slot base; the listen leaves it alone
        unk3 = re.sub(r"/\*.*?\*/", "", body_of(dmr, "dmr_drv_tx_unkey") or "", flags=re.S)
        lst = re.sub(r"/\*.*?\*/", "", body_of(dmr, "dmr_listen") or "", flags=re.S)
        need(re.search(r"(?:#ifndef RXT_FAULT_UNKEY_SLOT_BASE[^\n]*\n\s*)g_rx_slot_base = g_ctl_7f;\s*#endif\s*$", unk3)
             and "g_rx_slot_base" not in lst,
             "mode_dmr.inc.c: the un-key leaves the slot base the key snapshotted (a SLOT_FOUND routed during the over promotes an\n"
             "        idle channel), or the listen re-baselines tick state it does not own.")
        # stage 1's slot base is the count AT ITS EVENT (recorded by cd_new_event), and the state-1 re-hunt re-baselines
        #   it as the state-2 teardown does
        vce = re.sub(r"/\*.*?\*/", "", read(fwsrc.path("voice.inc.c")), flags=re.S)
        need(re.search(r"g_cd_evq_7f\[g_cd_ev_n & \(CD_EVQ_N - 1u\)\] = g_ctl_7f;", vce)
             and re.search(r"if \(s7f\) \*s7f = g_cd_evq_7f\[\*seen & \(CD_EVQ_N - 1u\)\];", vce)
             and re.search(r"(?:#ifndef RXT_FAULT_LIVE_SLOT_BASE[^\n]*\n\s*)?g_rx_slot_base = ev7f;", dmr)
             and re.search(r"g_dmr_rxtrans = 0;\s*(?:#ifndef RXT_FAULT_REHUNT_SLOT_BASE[^\n]*\n\s*)?g_rx_slot_base = g_ctl_7f;[^\n]*\n(?:[^\n]*\n)?\s*(?:#endif\s*)?"
                          r"puts_\(\"  \[carrier/slot-lost \(pre-deliver\)", dmr),
             "mode_dmr.inc.c / voice.inc.c: stage 1 baselines SLOT_FOUND on the LIVE counter (a SLOT_FOUND lifted in the same drain as\n"
             "        its 0x0c is inside the baseline and the call never promotes), or the state-1 re-hunt leaves the base\n"
             "        behind (a SLOT_FOUND of the dying burst promotes PM=0x02 on the idle hunt).")
        # the capture / HPI-down stand-offs re-baseline the TICK's cursor too
        need(len(re.findall(r"g_radio_svc_why = [14]; g_svc_ev_live = 0u; dmr_rxt_ev_rebase\(\);", svc2c)) == 3,
             "mode_dmr.inc.c: an SCT-capture / HPI-down stand-off leaves dmr_rx_tick's cursor behind — the stand-off's events are\n"
             "        replayed as a received carrier.")
        # the under-bus re-baseline moves the TICK's cursor too (else a capture's last events are replayed)
        need(re.search(r"if\(!g_svc_ev_live\)\{ g_svc_ev_seen = g_cd_ev_n; g_svc_ev_live = 1u; dmr_rxt_ev_rebase\(\); \}", svc2c),
             "mode_dmr.inc.c: the under-bus cursor re-baseline leaves dmr_rx_tick's cursor behind — a stand-off's last events are\n"
             "        replayed by the tick but not the service.")
        # the stale-lifetime skip, the covered latch and the full re-arm are ONE chain
        need(re.search(r"if\(carrier_now && !g_svc_reasserted && !sct_in_dmr_valid\(\)\)\{[^}]*\}\s*\}\s*else\s*"
                       r"if\(carrier_now && !g_svc_reasserted && g_svc_reenter_ms", svc2c),
             "mode_dmr.inc.c: the stale-lifetime skip no longer governs the covered/full re-arm chain.")
        # every over ends by re-baselining BOTH RX event cursors: the TX path's drains route the over's own NEW_EVENTs,
        #   and a blocked RX pass would replay them as received events
        unk = re.sub(r"/\*.*?\*/", "", body_of(dmr, "dmr_drv_tx_unkey") or "", flags=re.S)
        need(re.search(r"g_rxt_ev_seen = g_cd_ev_n; g_svc_ev_live = 0u;\s*(?:#endif\s*)?(?:#ifndef RXT_FAULT_UNKEY_SLOT_BASE[^\n]*\n\s*g_rx_slot_base = g_ctl_7f;\s*#endif\s*)?$", unk),
             "mode_dmr.inc.c: dmr_drv_tx_unkey no longer re-baselines the RX event cursors at its end — the over's own events\n"
             "        are replayed as received ones (a stale 0x10 unmutes HPL at idle, a stale 0x0c re-arms).")
        td = re.search(r"g_dmr_rxtrans\s*==\s*2\s*&&\s*\(\s*ev\s*==\s*0x0Du(.*?)ended_now\s*=\s*1\s*;", evb, re.S)
        need(td and re.search(r"dmr_rx_ring_init\s*\(\s*\)\s*;", td.group(1)),   # the ONE ring init (as stock's
                                                                                 # teardown does)
             "mode_dmr.inc.c: the 0x0d (state 2) teardown no longer re-inits the re-inject ring and flags ended_now —\n"
             "        stock's teardown A (dmr_rx_teardown_a) runs dmr_rx_decrypt_ring_init_7_9(0); without it the dead call's\n"
             "        decrypted frames are re-injected after the call ended.")

    # ---- 7. ONE NEW_EVENT route: the router calls cd_new_event, nothing else writes the event state ----
    voi = read(fwsrc.path("voice.inc.c"))
    router = body_of(sct, "sct_inbound_ctrl") or ""
    need(re.search(r"if\s*\(\s*f\[0\]\s*==\s*0x1Bu\s*\)\s*\{[^}]*\bcd_new_event\s*\(\s*f\[1\]\s*\)", router),
         "sct.inc.c: sct_inbound_ctrl's NEW_EVENT (0x1B) case no longer calls cd_new_event(f[1]). Every reader that is\n"
         "        not chan_d_recv_raw (sct_send's pre-send drain above all) then DROPS the event code — the #289 carrier-lost\n"
         "        that never ended the call.")
    fn = body_of(voi, "cd_new_event") or ""
    need(re.search(r"\bg_cd_ev_n\s*\+\+", fn) and re.search(r"\bg_cd_last_ev\s*=", fn),
         "voice.inc.c: cd_new_event() no longer records the event (g_cd_last_ev = ..., g_cd_ev_n++).")
    writers = []
    # EVERY UNIT OF THE ONE TU, not a few named files: main.c #includes every .inc.c, so a writer added in another file
    # (tones, ctl_*, ...) would be invisible to a narrower census. A substring prefilter keeps the cost down (the
    # selftest runs this ~70 times) — a file that never names the variables cannot write them.
    for fname in _units_naming("g_cd_ev_n", "g_cd_last_ev"):
        src = read(fwsrc.path(fname))
        if fname == "voice.inc.c":
            src = src.replace(fn, "", 1)   # the ONE real body: a pasted twin (an ISR copy) is deleted with it
        # ONE normalised text, not per-line regex patches: comments gone, literals blanked, ALL whitespace one space (a
        #   statement split anywhere, `g_cd_last_ev\n    = f[1];`, is one run), the variable's own declaration STATEMENT
        #   removed (up to its `;` — the rest of that line is still judged; a one-line static function such as
        #   `static void cd_ev_reset(void){ g_cd_ev_n++; }` is NOT a declaration), parens around the name unwrapped.
        #   Then any assignment (`=`, `+= 1`, `|=`), ++ / --, or address-take (unary & only — `x && g_cd_ev_n` and
        #   `k & g_cd_last_ev` are reads; `return &x`, a cast's `(T)&x`) is a writer. Fails closed on `(a) & x`.
        #   (A per-line `[^\n]*\b(...)` over the whole file backtracks at every offset: 1.45 s per run, x ~70 selftest
        #   mutants = past gateselftests' 180 s limit.)
        _t = _LIT.sub(lambda q: q.group(0)[0] + " " * (len(q.group(0)) - 2) + q.group(0)[-1], strip_comments(src))
        _t = re.sub(r"\s+", " ", _t)
        _t = re.sub(r"\bstatic\b[^;(){}&]*\bg_cd_(?:ev_n|last_ev)\b[^;(){}&]*;", " ", _t)
        while re.search(r"\(\s*(g_cd_(?:ev_n|last_ev))\s*\)", _t):
            _t = re.sub(r"\(\s*(g_cd_(?:ev_n|last_ev))\s*\)", r" \1 ", _t)
        _n = r"\bg_cd_(?:ev_n|last_ev)\b"
        _w = (_n + r"\s*(?:(?:[-+|^&*/]|<<|>>)?=(?!=)|\+\+|--)|(?:\+\+|--)\s*" + _n +
              r"|(?:^|[^&\w)\]\s]|\breturn)\s*&\s*" + _n + r"|\(\s*[A-Za-z_][\w\s\*]*\)\s*&\s*" + _n)
        # a macro naming the state is an alias the scan cannot follow (`#define CDN g_cd_ev_n` then `CDN = 3;`): any
        #   #define whose body names it counts (token pasting / asm outputs stay beyond a text gate — said here, not
        #   hidden). Continuations are joined first (the preprocessor does, before anything else); a macro that only
        #   READS the state is flagged too — fails closed, by design: route a debug print through a function instead
        _d = re.sub(r"\\\s*\n", " ", _LIT.sub(lambda q: q.group(0)[0] + " " * (len(q.group(0)) - 2) + q.group(0)[-1], strip_comments(src)))
        for m in re.finditer(r"#\s*define\b[^\n]*\bg_cd_(?:ev_n|last_ev)\b", _d):
            writers.append("%s: %s" % (fname, m.group(0).strip()))
        for m in re.finditer(_w, _t):
            writers.append("%s: ...%s..." % (fname, _t[max(0, m.start() - 40):m.end() + 20].strip()))
    need(not writers,
         "the NEW_EVENT state is written OUTSIDE cd_new_event() — a second route is how one reader ends up seeing\n"
         "        events another drops. Found: %s" % " | ".join(writers))

    # ---- 9. every key ends a received call: the RX FSM back to hunt at the key, not only when the service polls ----
    dmrsrc = read(fwsrc.path("mode_dmr.inc.c"))
    for kf in ("dmr_drv_tx_key", "dmr_data_key"):
        kb = re.sub(r"/\*.*?\*/", "", body_of(dmrsrc, kf) or "", flags=re.S)
        need(re.search(r"\bg_dmr_rxtrans\s*=\s*0\s*;", kb),
             "mode_dmr.inc.c: %s() no longer resets the RX FSM (g_dmr_rxtrans = 0) — after a short over the FSM can\n"
             "        stay at 2 and the next call's SLOT_FOUND promotion is skipped." % kf)

    # ---- 10. the service re-checks its gates UNDER the bus: the lock may be a wait behind a whole over ----
    svc = re.sub(r"/\*.*?\*/", "", body_of(dmrsrc, "radio_rx_service") or "", flags=re.S)
    m = re.search(r"k_mutex_lock\(&g_bus\);\s*if\(g_tx_active \|\| g_sctcap \|\| g_mode != MODE_DMR \|\| !g_mode_armed\)\{.*?break;\s*\}\s*"
                  r"(?:#ifndef SVC_FAULT_BLOCKED_PASS_REPLAYS[^\n]*\n\s*)if\(!g_svc_ev_live\)\{ g_svc_ev_seen = g_cd_ev_n; g_svc_ev_live = 1u; (?:dmr_rxt_ev_rebase\(\); )?\}\s*(?:#endif\s*)"
                  r"\{ uint32_t _spt = DWT_CYCCNT; dmr_rx_tick\(\);", svc, re.S)
    need(m, "mode_dmr.inc.c: radio_rx_service() ticks without re-checking its gates after taking g_bus — a tick lands on a\n"
            "        radio another thread's over just disarmed.")

    # ---- 10b. and so does the ONSET re-arm: its decision was taken outside the bus, before a wait behind a key,
    #      a mode change, a capture or an SCT reset — the arm tail must not be written into that result ----
    # and NOTHING is recorded or read before the re-check: the lock follows the decision directly, and the stamps
    #   (cooldown anchor, pause-bridge anchor, onset log) + the receive context sit INSIDE !moved — otherwise a dropped
    #   re-arm starts a phantom cooldown, and `ec` is read before a wait that can span an over or a re-tune.
    m = re.search(r"g_svc_reasserted = 1;\s*k_mutex_lock\(&g_bus\);\s*"
                  r"const int moved = \(g_tx_active \|\| g_sctcap \|\| g_mode != MODE_DMR \|\| !g_mode_armed \|\| !sct_in_dmr_valid\(\)\);\s*"
                  r"if\(!moved\)\{[^{}]*?g_svc_rearm_live\+\+;.*?g_svc_reenter_ms = k_ticks \? k_ticks : 1u;\s*(?:g_svc_session_ms = g_svc_reenter_ms;\s*)?"
                  r"engine_ctx ec = dmr_rx_ctx\(g_cur_khz\);.*?run_table\(dmr_rx_armtail\(\)\).*?\}\s*k_mutex_unlock\(&g_bus\);\s*"
                  r"if\(moved\)\{ g_svc_reasserted = 0; g_svc_rearm_moved\+\+; \}", svc, re.S)
    need(m, "mode_dmr.inc.c: radio_rx_service()'s onset re-arm runs the arm tail without re-checking its gates under g_bus —\n"
            "        the DMR tail lands on a key / mode change / capture / SCT reset that took the bus first.")

    # ---- 10c. a STALE decrypt gate is not held by the re-entry cooldown: g_enc_on moves with no arm (a call's
    #      VOICE_START/STOP), so the onset re-arm fires whenever g_arm_ctx.enc disagrees with it ----
    m = re.search(r"if\(carrier_now && !g_svc_reasserted &&\s*\(!g_svc_reenter_ms \|\| \(uint32_t\)\(k_ticks - g_svc_reenter_ms\) "
                  r">= RADIO_RX_REENTER_COOLDOWN_MS\s*(?:#ifndef \w+\s*)?\|\| dmr_rx_arm_stale\(\(uint8_t\)\(g_enc_on \? 1u : 0u\)\)", svc, re.S)
    need(m, "mode_dmr.inc.c: radio_rx_service()'s onset re-arm is held by the cooldown even when the decrypt gate disagrees\n"
            "        with g_enc_on — a private call's first reply plays as the wrong kind of audio.")

    # ---- 11. the ordered decrypt never re-injects bytes it did not fill ----
    tick = re.sub(r"/\*.*?\*/", "", body_of(dmrsrc, "dmr_rx_tick") or "", flags=re.S)
    need(re.search(r"int want = n / AESFH_SUBFRAME_BYTES;\s*if\(want \* AESFH_SUBFRAME_BYTES < n\) memset\(ou \+ want \* AESFH_SUBFRAME_BYTES, 0,", tick),
         "mode_dmr.inc.c: the ordered (v3) decrypt no longer zeroes the bytes past the last whole sub-frame — a delivery\n"
         "        that is not a multiple of 9 re-injects uninitialised stack to the SCT.")

    # ---- 8. the sequence interpreter's drain routes frames (a raw drain bins the 0x1B event, see rule 7) ----
    hrs = body_of(sct, "hw_run_seq") or ""
    dr = re.search(r"if\s*\(\s*pl->flags\s*&\s*SEQ_DRAIN\s*\)\s*\{(.*?)\n        \}", hrs, re.S)
    need(dr and "sct_drain_frames(" in dr.group(1) and "hpi_read_byte" not in re.sub(r"/\*.*?\*/", "", dr.group(1), flags=re.S),
         "sct.inc.c: hw_run_seq's SEQ_DRAIN no longer drains through sct_drain_frames() (or reads raw bytes) — a raw\n"
         "        drain bins whatever follows the record, a NEW_EVENT 0x1B included (class).")

    # ---- 12. a SELF-DECODE arm's call is the SCT's own edges (stock's audio-out gate 1,1 / 1,0) ----
    pred2 = re.sub(r"/\*.*?\*/", "", pred or "", flags=re.S)
    # the WHOLE statement, and BEFORE the delivery test: below `if(!g_radio_dlv_ms) return 0;` a radio on Stock that
    #   never received a delivery since boot would never report a call (a substring anywhere in the body passes that)
    sdb = re.search(r"if\(!g_rx_arm_relay && g_mode == MODE_DMR\)\s*return g_rx_sd_call \|\| \(g_rx_sd_end_ms && "
                    r"\(uint32_t\)\(k_ticks - g_rx_sd_end_ms\) < RADIO_RX_CALL_HOLD_MS\);", pred2)
    dlv0 = pred2.find("if(!g_radio_dlv_ms) return 0;")
    need(sdb and dlv0 >= 0 and sdb.start() < dlv0,
         "mode_dmr.inc.c: radio_rx_call_active() has no self-decode branch BEFORE the delivery test (or it skips the shared hold)\n"
         "        — with Clear RX = Stock and encryption off there are no deliveries, so the amp gate / backlight / roger / screen never\n"
         "        see the call.")
    # the delivery fallback is the RETURNED expression, not a substring of one (`return 1 || (expr);` would pass)
    need(re.search(r"\n\s*return \(uint32_t\)\(k_ticks - g_radio_dlv_ms\) < RADIO_RX_CALL_HOLD_MS;\s*$", pred2.rstrip() + "\n"),
         "mode_dmr.inc.c: radio_rx_call_active() no longer RETURNS the bare delivery-recency test as its last statement.")
    need(re.search(r"if\(ev == 0x0Du && !kept\) dmr_rx_sd_close\(\);\s*else if\(ev == 0x10u\) dmr_rx_sd_open\(\);", tick)
         and re.search(r'dmr_rx_hpl_set\(1, "voice LC"\);\s*dmr_rx_sd_open\(\);', tick),
         "mode_dmr.inc.c: dmr_rx_tick no longer opens a self-decoded call on stock's two unmute triggers (0x10, a voice LC)\n"
         "        or closes it on 0x0d (stock's mute).")
    # the BODIES, not only the call sites: deleting `g_rx_sd_call = 1u;` (no self-decoded call ever opens) or `= 0u;`
    #   (every Stock call held open forever) must fail
    sdo = re.sub(r"/\*.*?\*/", "", body_of(dmr, "dmr_rx_sd_open") or "", flags=re.S)
    need(re.search(r"if\(g_rx_arm_relay\) return;", sdo) and re.search(r"g_radio_call_ended\s*=(?!=)\s*0", sdo)
         and re.search(r"if\(!g_rx_sd_call\)\{ g_rx_sd_call = 1u; g_rx_sd_opens\+\+; \}", sdo)
         and re.search(r"g_rx_sd_gen = g_sct_gen;", sdo),
         "mode_dmr.inc.c: dmr_rx_sd_open() does not raise g_rx_sd_call (counted), stamp the SCT lifetime, or clear the terminator\n"
         "        latch — a self-decode arm has no deliveries to clear it.")
    sdc = re.sub(r"/\*.*?\*/", "", body_of(dmr, "dmr_rx_sd_close") or "", flags=re.S)
    sdd = re.sub(r"/\*.*?\*/", "", body_of(dmr, "dmr_rx_sd_drop") or "", flags=re.S)
    need(re.search(r"if\(!g_rx_sd_call\) return;\s*g_rx_sd_call = 0u; g_rx_sd_closes\+\+; g_rx_sd_end_ms = k_ticks \? k_ticks : 1u;", sdc)
         and re.search(r"dmr_rx_sd_close\(\);\s*g_rx_sd_end_ms = 0u;", sdd),
         "mode_dmr.inc.c: dmr_rx_sd_close() does not lower g_rx_sd_call and start the hold, or dmr_rx_sd_drop() keeps the hold\n"
         "        (a torn-down call — our own over, a reset — must not hold call-active 400 ms).")
    need(re.search(r"dmr_rx_sd_drop\(\);\s*(?:#ifndef RXT_FAULT_OVER_EVENTS_REPLAY\s*)?g_rxt_ev_seen = g_cd_ev_n;", unk)
         and re.search(r"g_rx_arm_relay = g_arm_ctx\.relay;\s*if\(front \|\| g_rx_arm_relay\) dmr_rx_sd_close\(\);",
                       re.sub(r"/\*.*?\*/", "", body_of(dmr, "dmr_rx_arm_note") or "", flags=re.S)),
         "mode_dmr.inc.c: a self-decoded call is not torn down by our own un-key or closed by a full / relay arm (dmr_rx_arm_note) —\n"
         "        a missed 0x0d would then hold the call (and every 'not over a call' keyer) indefinitely.")
    # the ARM's record must run after BOTH run_table sites (one left keeps -Werror quiet): exactly the two calls
    dsrc = re.sub(r"/\*.*?\*/", "", dmr, flags=re.S)
    need(len(re.findall(r"\bdmr_rx_arm_note\(front\);", dsrc)) == 1 and len(re.findall(r"\bdmr_rx_arm_note\(0\);", dsrc)) == 1
         and len(re.findall(r"\bdmr_rx_arm_note\(", dsrc)) == 3,       # + the definition
         "mode_dmr.inc.c: dmr_rx_arm_note() is no longer called after both run_table sites (dmr_drv_arm `(front)` and the service's\n"
         "        per-call tail `(0)`) — g_rx_arm_relay goes stale after a re-arm.")
    # the key-down tears a self-decoded call down (both key paths), not only the un-key
    for kf in ("dmr_drv_tx_key", "dmr_data_key"):
        kb = re.sub(r"/\*.*?\*/", "", body_of(dmr, kf) or "", flags=re.S)
        need("dmr_rx_sd_drop();" in kb,
             "mode_dmr.inc.c: %s() leaves a self-decoded call up through our own over." % kf)
    # a self-decoded call does not outlive the SCT that played it, `dmr2 stop`, or a re-baseline that skipped its 0x0d
    bas = re.sub(r"/\*.*?\*/", "", body_of(dmr, "boot_arm_service") or "", flags=re.S)
    need(re.search(r"if\(g_rx_sd_call && \(g_rx_sd_gen != g_sct_gen \|\| g_sct_rpt_reload \|\| g_sct_rpt_rearm\)\) dmr_rx_sd_drop\(\);", bas)
         and bas.find("dmr_rx_sd_drop();") < bas.find("radio_rx_call_active()"),
         "mode_dmr.inc.c: boot_arm_service() no longer drops a self-decoded call whose SCT was reset or reported a reload / re-arm\n"
         "        BEFORE its recoveries test radio_rx_call_active() — the radio stays deaf until the operator keys.")
    need(re.search(r"DMR_DRIVER\.leave\(&c\);\s*dmr_rx_sd_drop\(\);", dsrc),
         "mode_dmr.inc.c: `dmr2 stop` tears the receiver down but leaves a self-decoded call up.")
    reb = re.sub(r"/\*.*?\*/", "", body_of(dmr, "dmr_rxt_ev_rebase") or "", flags=re.S)
    need(re.search(r"== 0x0Du\)\{ dmr_rx_sd_close\(\);(?: had0d = 1u;)? break; \}", reb) and re.search(r"g_rxt_ev_seen = g_cd_ev_n;", reb)
         and len(re.findall(r"\bdmr_rxt_ev_rebase\(\);", dsrc)) == 5,
         "mode_dmr.inc.c: a cursor re-baseline no longer scans the events it skips for a self-decoded call's 0x0d (or one of the\n"
         "        five re-baselines bypasses dmr_rxt_ev_rebase) — the call is held up indefinitely.")

    # ---- a new call's voice header / PI pays the crypto arm a 0x0d teardown left owed, BEFORE the PI is read ----
    hk = strip_comments(hook or "")
    i_pay = hk.find("if(aesfh_lc_is_voice_header(b, n) || (b[1] & 0x4Fu) == 0x00u) radio_rx_owed_arm_lc();")
    i_slot, i_feed = hk.find("aesfh_lc_slot_ok("), hk.find("aesfh_lc_pi_feed(&g_lcpi, b, n);")
    need(hk.count("radio_rx_owed_arm_lc();") == 1 and i_pay >= 0 and 0 <= i_pay < i_slot < i_feed,
         "sct.inc.c: lc77_note() no longer pays an owed crypto arm ONCE, on a voice header OR a PI, before the slot latch and the PI\n"
         "        feed — the RX service then pays it on the call's next carrier event, after the PI: the anchor is refused on the old\n"
         "        session and the late arm wipes the call (#445, 3 of 3 burst-FH re-key losses).")
    ow = strip_comments(body_of(dmr, "radio_rx_owed_arm_lc") or "")
    need(re.search(r"if\(!\(g_rx_call_torn \|\| g_rx_call_termed\) \|\| g_tx_active\) return;\s*(?:#endif\s*)?"
                   r"const uint8_t site = g_rx_call_torn \? 4u : 5u;\s*"
                   r"if\(k_started && g_bus\.owner != k_current\) ctl_add\('a', site\);\s*"
                   r"if\(k_started && g_bus\.owner != k_current\) return;\s*g_crypto_arm_site = site; dmr_rx_crypto_arm\(\);", ow),
         "mode_dmr.inc.c: radio_rx_owed_arm_lc() does not arm ONLY when an arm is owed (a teardown's: site 4; a terminator's: site 5)\n"
         "        and we are not keyed — unguarded it re-arms (wiping the PI record and census) on every voice header of a live call\n"
         "; without the terminator's debt a re-key with no 0x0d between the overs keeps the first over's session.")

    # ---- the far end's terminator owes the next call's crypto arm, paid ONLY by that call's own header / PI ----
    ce = strip_comments(setter or "")
    need(re.search(r"if\(!g_tx_active\) g_rx_call_termed = 1u;", ce),
         "mode_dmr.inc.c: radio_call_end_note() does not mark the next call's crypto arm owed (and only while not keyed) — a re-key\n"
         "        with no 0x0d between the overs runs on the first over's session: its PI anchor is refused and burst FH loses it.")
    ca = strip_comments(body_of(dmr, "dmr_rx_crypto_arm") or "")
    need(re.search(r"g_rx_call_torn = 0u;\s*(?:#ifndef \w+\s*)?g_rx_call_termed = 0u;", ca),
         "mode_dmr.inc.c: dmr_rx_crypto_arm() no longer clears the terminator's debt with the teardown's — every later voice header\n"
         "        of every later call re-arms the crypto.")
    # the terminator's debt lives in exactly three functions + its two declarations: NEVER the RX service's carrier onset (site 3),
    # which can fire between a terminator and its 0x0d while the old call's last frames are still being decrypted
    spans = []
    for fn in ("radio_call_end_note", "dmr_rx_crypto_arm", "radio_rx_owed_arm_lc"):
        mm = re.search(r"^static\s+[A-Za-z_][\w \t*]*\b" + fn + r"\s*\([^;{]*\)\s*\{", dsrc, re.M)
        b = body_of(dsrc, fn)
        if mm and b is not None:
            spans.append((mm.end(), mm.end() + len(b)))
    stray = [dsrc.count("\n", 0, m.start()) + 1 for m in re.finditer(r"\bg_rx_call_termed\b", dsrc)
             if not any(a <= m.start() < z for a, z in spans)
             and not re.match(r"static uint8_t g_rx_call_termed;", dsrc[m.start() - len("static uint8_t "):m.end() + 1])]
    need(len(spans) == 3 and not stray,
         "mode_dmr.inc.c: g_rx_call_termed is read or written outside radio_call_end_note / dmr_rx_crypto_arm / radio_rx_owed_arm_lc\n"
         "        (stripped-source lines %s) — paid by the carrier onset it cuts the end of every over." % (stray or "?"))

    # ---- a PI of ANOTHER over on a LOCKED session pays the new call's crypto arm — a call that ended in lost sync
    # took the kept slot-lost re-hunt and owes none, so a quick re-key would run on the old session (PI anchor refused)
    ps = strip_comments(body_of(dmr, "dmr_rx_pi_seed") or "")
    need(re.search(r"if\(g_vrx\.v3_locked && !g_tx_active && \(piv & 0xFFFu\) == 0u && piv != \(g_vrx\.v3_iv & 0xFFFFF000u\)\) "
                   r"dmr_rx_pi_newover_arm\(\);", ps)
         and 0 <= ps.find("dmr_rx_pi_newover_arm();") < ps.find("aesfh_voice_rx_pi_anchor("),
         "mode_dmr.inc.c: dmr_rx_pi_seed() does not re-arm a LOCKED session for a PI whose IV_0 is another over's (v3_iv & ~0xFFF),\n"
         "        BEFORE the anchor — a quick re-key after a lost-sync end runs on the previous call's session.")
    na = strip_comments(body_of(dmr, "dmr_rx_pi_newover_arm") or "")
    need("if(k_started && g_bus.owner != k_current) return;" in na
         and re.search(r"const aesfh_lc_pi pi = g_lcpi;\s*g_crypto_arm_site = 6u; dmr_rx_crypto_arm\(\);\s*g_lcpi = pi;", na),
         "mode_dmr.inc.c: dmr_rx_pi_newover_arm() must run under the caller's bus and put back the PI it was paid for (the arm resets\n"
         "        g_lcpi; without it the new call's PI is lost and the fresh session locks blind).")

    if err:
        print("check_terminator_rx: FAILED")
        for e in err:
            print("  - " + e)
        return 1
    print("check_terminator_rx: OK (HW_OP_TERM %#04x parsed at the RX chokepoint, one predicate with\n"
          "                     both inputs, %d clear sites, the flag read only via radio_call_ended(),\n"
          "                     and the tone busy test wired to the same fact)" % (op, len(clears)))
    return 0


def selftest():
    """Fault injection. Each case is a change that leaves the firmware COMPILING and mostly working —
    which is why a machine has to be the thing that notices."""
    import gateproof
    from gateproof import fw, code_mutant          # code-anchored mutants (comments never anchor an injection)
    md, sc, vo = fw("mode_dmr.inc.c"), fw("sct.inc.c"), fw("voice.inc.c")
    UNKEY, KEY, DATA = (r"static void dmr_drv_tx_unkey\s*\(", r"static void dmr_drv_tx_key\s*\(", r"static void dmr_data_key\s*\(")
    BLK = r"if\(!g_svc_ev_live\)\{ g_svc_ev_seen = g_cd_ev_n; g_svc_ev_live = 1u; dmr_rxt_ev_rebase\(\); \}"
    # a twin with the IDENTICAL body (built from the tree, so it stays identical as cd_new_event changes)
    _vs = read(fwsrc.path("voice.inc.c"))
    _fb = body_of(_vs, "cd_new_event") or ""
    _twin = ("a pasted twin of cd_new_event with the identical body", "voice.inc.c",
             "static void cd_new_event(uint8_t code){",
             "static void cd_new_event_isr(uint8_t code){" + _fb + "}\nstatic void cd_new_event(uint8_t code){")
    # #70: the kept = 3 setter moved (whole) ahead of stock's 0x0d mute — the mute's `!kept` then skips a faded call
    _k3s = re.search(r"#ifndef RXT_FAULT_FADE_ENDS_CALL[^\n]*\n.*?kept = 3u;\n#endif\n", md, re.S)
    _mus = md.find('            if(ev == 0x0Du && !kept){ dmr_rx_hpl_set(0, "carrier lost 0x0d");')
    _k3_early = (md[:_mus] + _k3s.group(0) + md[_mus:_k3s.start()] + md[_k3s.end():]) if (_k3s and 0 <= _mus < _k3s.start()) else md
    return gateproof.prove(__file__, [_twin,
        # --- the two ends drifting apart (neither file is wrong on its own) ---
        ("HW_OP_TERM renumbered on the SEND side only", "tx_sched.inc.c",
         "HW_OP_TERM = 0x02", "HW_OP_TERM = 0x03"),
        ("the RX chokepoint's literal changed on its own", "sct.inc.c",
         "if((b[1] & 0x0Fu) == 0x02u) radio_call_end_note();",
         "if((b[1] & 0x0Fu) == 0x03u) radio_call_end_note();"),
        # An UNMASKED compare cannot see the high-nibble variants that arrive on the wire (0x11 is 0x01's twin,
        # byte-identical but for b[1]), so the unmasked form coming back must fail.
        ("the MASK dropped (unmasked whole-byte compare returns)", "sct.inc.c",
         "if((b[1] & 0x0Fu) == 0x02u) radio_call_end_note();", "if(b[1] == 0x02u) radio_call_end_note();"),
        # --- the listener removed: everything still works, just 400 ms late ---
        ("the terminator never noticed (hook call deleted)", "sct.inc.c",
         "        if((b[1] & 0x0Fu) == 0x02u) radio_call_end_note();\n", ""),
        ("the hook call commented out (UNWIRED, not absent)", "sct.inc.c",
         "if((b[1] & 0x0Fu) == 0x02u) radio_call_end_note();",
         "/* if((b[1] & 0x0Fu) == 0x02u) radio_call_end_note(); */"),
        ("the terminator input dropped from the predicate", "mode_dmr.inc.c",
         "    if(radio_call_ended()) return 0;      /* the far end SENT a terminator",
         "    if(0) return 0;      /* the far end SENT a terminator"),
        # --- the fallback removed: a missed terminator now hangs the receiver ---
        ("the 400 ms timeout fallback removed", "mode_dmr.inc.c",
         "    return (uint32_t)(k_ticks - g_radio_dlv_ms) < RADIO_RX_CALL_HOLD_MS;",
         "    return 1;"),
        # --- the self-decoded call ---
        ("the self-decode branch removed (Stock calls never active)", "mode_dmr.inc.c",
         "    if(!g_rx_arm_relay && g_mode == MODE_DMR)\n", "    if(0)\n"),
        ("the self-decode branch skips the shared hold", "mode_dmr.inc.c",
         "return g_rx_sd_call || (g_rx_sd_end_ms && (uint32_t)(k_ticks - g_rx_sd_end_ms) < RADIO_RX_CALL_HOLD_MS);",
         "return g_rx_sd_call;"),
        ("0x0d no longer closes a self-decoded call", "mode_dmr.inc.c",
         "            if(ev == 0x0Du && !kept) dmr_rx_sd_close();", "            if(0) dmr_rx_sd_close();"),
        ("the voice-LC trigger no longer opens it", "mode_dmr.inc.c",
         "            dmr_rx_sd_open();", "            (void)0;"),
        ("our own un-key leaves a self-decoded call up", "mode_dmr.inc.c",
         md, code_mutant(md, r"dmr_rx_sd_drop\(\);", "(void)0;", scope=UNKEY)),
        ("the un-key closes WITH the hold (amp open 400 ms after our own over)", "mode_dmr.inc.c",
         md, code_mutant(md, r"dmr_rx_sd_drop\(\);", "dmr_rx_sd_close();", scope=UNKEY)),
        ("dmr_rx_sd_open never raises the call", "mode_dmr.inc.c",
         "    if(!g_rx_sd_call){ g_rx_sd_call = 1u; g_rx_sd_opens++; }", "    if(!g_rx_sd_call){ g_rx_sd_opens++; }"),
        ("dmr_rx_sd_close never lowers the call (every Stock call held)", "mode_dmr.inc.c",
         "    g_rx_sd_call = 0u; g_rx_sd_closes++;", "    g_rx_sd_closes++;"),
        ("dmr_rx_sd_drop keeps the hold", "mode_dmr.inc.c",
         "    dmr_rx_sd_close();\n    g_rx_sd_end_ms = 0u;", "    dmr_rx_sd_close();"),
        ("the self-decode branch moved below the delivery test", "mode_dmr.inc.c",
         "    if(!g_rx_arm_relay && g_mode == MODE_DMR)\n        return g_rx_sd_call || (g_rx_sd_end_ms && (uint32_t)(k_ticks - g_rx_sd_end_ms) < RADIO_RX_CALL_HOLD_MS);\n    if(!g_radio_dlv_ms) return 0;",
         "    if(!g_radio_dlv_ms) return 0;\n    if(!g_rx_arm_relay && g_mode == MODE_DMR)\n        return g_rx_sd_call || (g_rx_sd_end_ms && (uint32_t)(k_ticks - g_rx_sd_end_ms) < RADIO_RX_CALL_HOLD_MS);"),
        ("the fallback ORed with 1 (the substring still matches)", "mode_dmr.inc.c",
         "    return (uint32_t)(k_ticks - g_radio_dlv_ms) < RADIO_RX_CALL_HOLD_MS;\n}",
         "    return 1 || (uint32_t)(k_ticks - g_radio_dlv_ms) < RADIO_RX_CALL_HOLD_MS;\n}"),
        ("the service tail no longer records its arm", "mode_dmr.inc.c",
         "dmr_rx_arm_note(0);", "(void)0;"),
        ("the voice key leaves a self-decoded call up", "mode_dmr.inc.c",
         md, code_mutant(md, r"dmr_rx_sd_drop\(\);", "(void)0;", scope=KEY)),
        ("the data key leaves a self-decoded call up", "mode_dmr.inc.c",
         md, code_mutant(md, r"dmr_rx_sd_drop\(\);", "(void)0;", scope=DATA)),
        ("an SCT reset leaves a self-decoded call up", "mode_dmr.inc.c",
         "if(g_rx_sd_call && (g_rx_sd_gen != g_sct_gen || g_sct_rpt_reload || g_sct_rpt_rearm)) dmr_rx_sd_drop();",
         "if(g_rx_sd_call && (g_sct_rpt_reload || g_sct_rpt_rearm)) dmr_rx_sd_drop();"),
        ("an SCT self-report leaves a self-decoded call up", "mode_dmr.inc.c",
         "if(g_rx_sd_call && (g_rx_sd_gen != g_sct_gen || g_sct_rpt_reload || g_sct_rpt_rearm)) dmr_rx_sd_drop();",
         "if(g_rx_sd_call && (g_rx_sd_gen != g_sct_gen)) dmr_rx_sd_drop();"),
        ("`dmr2 stop` leaves a self-decoded call up", "mode_dmr.inc.c",
         md, code_mutant(md, r"dmr_rx_sd_drop\(\);", "(void)0;", scope=r"static void cmd_dmr2\s*\(")),
        ("a re-baseline skips the 0x0d", "mode_dmr.inc.c",
         "== 0x0Du){ dmr_rx_sd_close(); had0d = 1u; break; }", "== 0x0Du){ had0d = 1u; break; }"),
        ("one re-baseline bypasses the helper", "mode_dmr.inc.c",
         "    if(!g_hpi_ready)    { g_radio_svc_why = 4; g_svc_ev_live = 0u; dmr_rxt_ev_rebase(); return 0; }",
         "    if(!g_hpi_ready)    { g_radio_svc_why = 4; g_svc_ev_live = 0u; g_rxt_ev_seen = g_cd_ev_n; return 0; }"),
        # --- a kept slot-lost re-hunt is not a call end for the bridge ---
        ("the kept re-hunt counted as a call end (kept never set)", "mode_dmr.inc.c",
         "                kept = 1u;\n#endif", "#endif"),
        ("the count ignores kept", "mode_dmr.inc.c",
         "if(!kept && (ev == 0x08u || ev == 0x0Du || ev == 0x11u)) g_rx_lossev_end++;",
         "if((ev == 0x08u || ev == 0x0Du || ev == 0x11u)) g_rx_lossev_end++;"),
        ("the bridge back on the service's raw counter", "mode_dmr.inc.c",
         "if(g_svc_reasserted && g_rx_lossev_end == g_svc_lossev_at_rearm",
         "if(g_svc_reasserted && g_svc_lossev == g_svc_lossev_at_rearm"),
        ("the full re-arm anchors the raw counter", "mode_dmr.inc.c",
         "            g_svc_lossev_at_rearm = g_rx_lossev_end;\n            { uint8_t i",
         "            g_svc_lossev_at_rearm = g_svc_lossev;\n            { uint8_t i"),
        ("a second writer (the service counts its own kept 0x08)", "mode_dmr.inc.c",
         "                    g_svc_lossev++;\n", "                    g_svc_lossev++; g_rx_lossev_end++;\n"),
        # --- the SCT's call-setup reports are carrier evidence ---
        ("the service ignores SLOT_FOUND / LC (the covered call re-armed mid-call)", "mode_dmr.inc.c",
         "        if(g_rx_sync_ms && (int32_t)(g_rx_sync_ms - g_svc_carrier_ms) > 0){ g_svc_carrier_ms = g_rx_sync_ms; g_svc_csrc = 4; }\n", ""),
        ("the sync stamp read AFTER carrier_now is decided", "mode_dmr.inc.c",
         "        if(g_rx_sync_ms && (int32_t)(g_rx_sync_ms - g_svc_carrier_ms) > 0){ g_svc_carrier_ms = g_rx_sync_ms; g_svc_csrc = 4; }\n#endif\n        uint8_t carrier_now = g_svc_carrier_ms && (uint32_t)(k_ticks - g_svc_carrier_ms) < RADIO_RX_CARRIER_HOLD_MS;",
         "#endif\n        uint8_t carrier_now = g_svc_carrier_ms && (uint32_t)(k_ticks - g_svc_carrier_ms) < RADIO_RX_CARRIER_HOLD_MS;\n        if(g_rx_sync_ms && (int32_t)(g_rx_sync_ms - g_svc_carrier_ms) > 0){ g_svc_carrier_ms = g_rx_sync_ms; g_svc_csrc = 4; }"),
        ("SLOT_FOUND no longer stamped", "sct.inc.c",
         "g_ctl_7f_v = f[1]; radio_rx_sync_note(); return; }", "g_ctl_7f_v = f[1]; return; }"),
        ("an accepted LC burst no longer stamped", "sct.inc.c",
         "        g_lc77_ok++;\n        radio_rx_sync_note();", "        g_lc77_ok++;"),
        ("the stamp taken while keyed (our own 0x7f holds the latch)", "mode_dmr.inc.c",
         "static void radio_rx_sync_note(void){ if(!g_tx_active) g_rx_sync_ms", "static void radio_rx_sync_note(void){ if(1) g_rx_sync_ms"),
        ("a rejected (other-slot) burst stamps too", "sct.inc.c",
         "    g_lc77_seen++;\n", "    g_lc77_seen++; radio_rx_sync_note();\n"),
        ("a relay arm leaves a self-decoded call up", "mode_dmr.inc.c",
         "    if(front || g_rx_arm_relay) dmr_rx_sd_close();", "    if(front) dmr_rx_sd_close();"),
        # --- the latch: a dead radio with a healthy census ---
        ("the delivery clear removed (one stray burst mutes the call)", "mode_dmr.inc.c",
         "            g_radio_call_ended = 0u;\n", ""),
        ("the fresh-listen clear removed (mute survives the listen)", "mode_dmr.inc.c",
         md, code_mutant(md, r"g_radio_call_ended = 0u;", "g_radio_call_ended_x = 0u; (void)0;", scope=r"static void dmr_rx_state_reset\s*\(")),
        ("a self-decoded call's open leaves the previous terminator latched", "mode_dmr.inc.c",
         "    g_radio_call_ended = 0u;   /* a NEW call is live", "    (void)0;   /* a NEW call is live"),
        ("the hook set inert (counts, never ends the call)", "mode_dmr.inc.c",
         "    g_radio_call_ended = 1u; g_rx_term_seen++;",
         "    g_rx_term_seen++;"),
        ("the census counter dropped (a bench run cannot tell deaf from silent)", "mode_dmr.inc.c",
         "    g_radio_call_ended = 1u; g_rx_term_seen++;",
         "    g_radio_call_ended = 1u;"),
        # --- the second claim path ---
        ("a second reader of the flag (speaker and screen can disagree)", "mode_dmr.inc.c",
         "    if(!g_radio_dlv_ms) return 0;",
         "    if(!g_radio_dlv_ms) return 0;\n    if(g_radio_call_ended && g_dmr_rxdlv) return 0;"),
        # --- the runtime pin disarmed ---
        ("schedhost stops feeding the TERM burst to the parser", "schedhost.c",
         "      lc77_note(f, n);\n      ok(\"the receiver calls the end-of-over hook",
         "      ok(\"the receiver calls the end-of-over hook"),
        ("schedhost drives the parser but asserts nothing", "schedhost.c",
         "         radio_term_seen() == 1);", "         g_sh_term_n >= 0);"),
        # --- the early edge swallowed downstream (rule 3b) ---
        ("the tone busy test stops hearing the terminator", "tones.inc.c",
         "    if(radio_call_ended()) return 0;           ",
         "    if(0) return 0;           "),
        ("a `==` reader of the flag", "mode_dmr.inc.c",
         "    if(radio_call_ended()) return 0;      ",
         "    if(g_radio_call_ended == 1u) return 0;      "),
        ("a reader on the same line as a write", "mode_dmr.inc.c",
         "    g_radio_call_ended = 1u; g_rx_term_seen++;",
         "    g_radio_call_ended = 1u; g_rx_term_seen += g_radio_call_ended;"),
        ("the setter compares instead of setting", "mode_dmr.inc.c",
         "    g_radio_call_ended = 1u; g_rx_term_seen++;",
         "    if(g_radio_call_ended == 1u){} g_rx_term_seen++;"),
        ("the flag read directly instead of through the accessor", "mode_dmr.inc.c",
         "    if(radio_call_ended()) return 0;      ",
         "    if(g_radio_call_ended) return 0;      "),
        # --- the carrier-lost event starved by voice frames ---
        ("the NEW_EVENT arm back to an else-if (starved by frames)", "mode_dmr.inc.c",
         "        while(g_cd_ev_n != g_rxt_ev_seen){",
         "        else while(g_cd_ev_n != g_rxt_ev_seen){"),
        ("R6S-2 the tick takes only the latest event of a batch", "mode_dmr.inc.c",
         md, code_mutant(code_mutant(md, r"(?P<x>while)\(g_cd_ev_n != g_rxt_ev_seen\)\{", "if"),
                         r"const uint8_t ev = cd_ev_take_7f\(&g_rxt_ev_seen, &ev7f\);",
                         "g_rxt_ev_seen = g_cd_ev_n; const uint8_t ev = g_cd_last_ev;")),
        ("R6S-2 the teardown reads the latch", "mode_dmr.inc.c",
         "                    (ev == 0x0Du ||", "                    (g_cd_last_ev == 0x0Du ||"),
        ("R6S-2 the service counts only the latest event", "mode_dmr.inc.c",
         "            while(g_cd_ev_n != g_svc_ev_seen){", "            if(g_cd_ev_n != g_svc_ev_seen){ g_svc_ev_seen = (uint16_t)(g_cd_ev_n - 1u);"),
        ("R7S-1 the service re-baselines its cursor every pass", "mode_dmr.inc.c",
         "        if(!g_svc_ev_live){ g_svc_ev_seen = g_cd_ev_n; g_svc_ev_live = 1u; dmr_rxt_ev_rebase(); }", "        g_svc_ev_seen = g_cd_ev_n; g_svc_ev_live = 1u; dmr_rxt_ev_rebase();"),
        ("R8S-1 a cooldown-blocked session left unlatched", "mode_dmr.inc.c",
         "            g_svc_reasserted = 1; g_svc_reenter_covered++;\n", "            g_svc_reenter_covered++;\n"),
        ("R8S-1 the covered latch dropped entirely", "mode_dmr.inc.c",
         md, code_mutant(md, r"(?P<x>&& !dmr_rx_arm_stale\(\(uint8_t\)\(g_enc_on \? 1u : 0u\)\)\)\{)\s*#ifndef SVC_FAULT_COOLDOWN_POSTPONES",
                         "&& !dmr_rx_arm_stale((uint8_t)(g_enc_on ? 1u : 0u)) && 0){")),
        ("the teardown keeps the delivery stash", "mode_dmr.inc.c",
         "                cdstash_reset();\n#endif\n                dmr_rx_pm82_hunt();", "#endif\n                dmr_rx_pm82_hunt();"),
        ("the stash emptied after the sends", "mode_dmr.inc.c",
         "                cdstash_reset();\n#endif\n                dmr_rx_pm82_hunt();", "#endif\n                dmr_rx_pm82_hunt(); cdstash_reset();"),
        ("R8S-3 the teardown keeps the decrypt queue", "mode_dmr.inc.c",
         "                aesfh_voice_rx_drop_queue(&g_vrx); if(kept != 3u) g_rx_call_torn = 1u;\n", ""),
        ("#70 the teardown owes no arm even for a call it ended", "mode_dmr.inc.c",
         "aesfh_voice_rx_drop_queue(&g_vrx); if(kept != 3u) g_rx_call_torn = 1u;", "aesfh_voice_rx_drop_queue(&g_vrx);"),
        ("#70 the fade ends the call (no kept = 3)", "mode_dmr.inc.c",
         "== BFH_FW_FOLLOW)\n                kept = 3u;", "== BFH_FW_FOLLOW)\n                (void)0;"),
        ("#70 the fade kept while keyed", "mode_dmr.inc.c",
         "if(!kept && g_bfh_live && !g_tx_active && (ev == 0x08u", "if(!kept && g_bfh_live && (ev == 0x08u"),
        ("#70 a heard terminator no longer ends the kept call", "mode_dmr.inc.c",
         "bfh_rx_follow(radio_call_ended(), k_ticks", "bfh_rx_follow(0, k_ticks"),
        ("#70 the fade kept past the follow's window (decided on the wrong clock)", "mode_dmr.inc.c",
         "bfh_rx_follow(radio_call_ended(), k_ticks - g_bfh_last_dlv_ms)", "bfh_rx_follow(radio_call_ended(), 0u)"),
        ("#70 the fade kept with burst FH not live (every call, every mode)", "mode_dmr.inc.c",
         "if(!kept && g_bfh_live && !g_tx_active && (ev == 0x08u", "if(!kept && !g_tx_active && (ev == 0x08u"),
        ("#70 the fade kept ahead of stock's 0x0d mute (a faded call plays on, unmuted)", "mode_dmr.inc.c", md, _k3_early),
        ("#70 a kept call's end is never printed (walkie merges two calls)", "mode_dmr.inc.c",
         "        if(g_bfh_cl) dmr_rx_call_end_line();", "        (void)0;"),
        ("#70 the kept call's end printed after the park (its evidence already cleared: never prints)", "mode_dmr.inc.c",
         "        if(g_bfh_cl) dmr_rx_call_end_line();   /* a call kept through its loss ends here, not at the teardown (#70) */\n        g_bfh_fw_expired++; bfh_park();",
         "        g_bfh_fw_expired++; bfh_park();\n        if(g_bfh_cl) dmr_rx_call_end_line();"),
        ("#189 the follow's expiry keeps no clock (a late re-entry needs two windows again)", "mode_dmr.inc.c",
         "        bfh_rx_keep();", "        (void)0;"),
        ("#70 the follow's expiry owes no arm", "mode_dmr.inc.c",
         "        aesfh_voice_rx_drop_queue(&g_vrx); g_rx_call_torn = 1u;\n#endif\n        return;", "#endif\n        return;"),
        ("#70 the free-wheel decides outside bfh_rx_follow", "mode_dmr.inc.c",
         "    switch(bfh_rx_follow(radio_call_ended(), el)){",
         "    switch(el > 1000u ? BFH_FW_EXPIRED : BFH_FW_FOLLOW){"),
        ("R8S-3 a covered new call keeps the old session", "mode_dmr.inc.c",
         "if(g_rx_call_torn){ g_crypto_arm_site = 3; dmr_rx_crypto_arm(); }", "if(g_rx_call_torn){ g_crypto_arm_site = 3; }"),
        ("R9S-5 back-to-back calls never pay the torn arm", "mode_dmr.inc.c",
         "            if(g_rx_call_torn && ev != 0x08u && ev != 0x0Du && ev != 0x11u) g_svc_torn_onset = 1u;\n", "\n"),
        ("R11S-1 the torn payment sets no bridge anchor", "mode_dmr.inc.c",
         "                g_svc_lossev_at_rearm = g_rx_lossev_end; g_svc_session_ms = k_ticks ? k_ticks : 1u;\n#endif", "#endif"),
        ("R11S-2 the voice key ends a call without a teardown", "mode_dmr.inc.c",
         "    dmr_rx_ring_init(); if(g_dmr_rxtrans != 0u || radio_rx_call_active()){ aesfh_voice_rx_drop_queue(&g_vrx); g_rx_call_torn = 1u; }\n#endif", "#endif"),
        ("R11S-2 the data key ends a call without a teardown", "mode_dmr.inc.c",
         md, code_mutant(md, r"dmr_rx_ring_init\(\); if\(g_dmr_rxtrans != 0u \|\| radio_rx_call_active\(\)\)\{ aesfh_voice_rx_drop_queue\(&g_vrx\); g_rx_call_torn = 1u; \}", "", scope=DATA)),
        ("R12S-1 the voice key leaves a stale slot base", "mode_dmr.inc.c",
         md, code_mutant(md, r"g_dmr_rxtrans = 0; (?P<x>g_rx_slot_base = g_ctl_7f;)", "", scope=KEY)),
        ("R12S-1 the data key leaves a stale slot base", "mode_dmr.inc.c",
         md, code_mutant(md, r"g_dmr_rxtrans = 0; (?P<x>g_rx_slot_base = g_ctl_7f;)", "", scope=DATA)),
        ("R12S-2 the voice key keeps the re-inject ring", "mode_dmr.inc.c",
         "    dmr_rx_ring_init(); if(g_dmr_rxtrans != 0u || radio_rx_call_active()){ aesfh_voice_rx_drop_queue(&g_vrx); g_rx_call_torn = 1u; }\n#endif", "    if(g_dmr_rxtrans != 0u || radio_rx_call_active()){ aesfh_voice_rx_drop_queue(&g_vrx); g_rx_call_torn = 1u; }\n#endif"),
        ("R13S-1 the teardown only when rxtrans==2", "mode_dmr.inc.c",
         "dmr_rx_ring_init(); if(g_dmr_rxtrans != 0u || radio_rx_call_active()){ aesfh_voice_rx_drop_queue(&g_vrx); g_rx_call_torn = 1u; }\n#endif", "dmr_rx_ring_init(); if(g_dmr_rxtrans == 2u){ aesfh_voice_rx_drop_queue(&g_vrx); g_rx_call_torn = 1u; }\n#endif"),
        ("stage 1 baselines on the live counter", "mode_dmr.inc.c",
         "                g_rx_slot_base = ev7f;", "                g_rx_slot_base = g_ctl_7f;"),
        ("the event ring records no SLOT_FOUND count", "voice.inc.c",
         "    g_cd_evq_7f[g_cd_ev_n & (CD_EVQ_N - 1u)] = g_ctl_7f;", "   "),
        ("the state-1 re-hunt keeps the old slot base", "mode_dmr.inc.c",
         "#ifndef RXT_FAULT_REHUNT_SLOT_BASE     /* R-C3 */\n                g_rx_slot_base = g_ctl_7f;", "#ifndef RXT_FAULT_REHUNT_SLOT_BASE     /* R-C3 */\n"),
        ("R13S-3 the un-key leaves the key's slot base", "mode_dmr.inc.c",
         "#ifndef RXT_FAULT_UNKEY_SLOT_BASE     /* R-C3 */\n    g_rx_slot_base = g_ctl_7f;\n", "#ifndef RXT_FAULT_UNKEY_SLOT_BASE     /* R-C3 */\n"),
        ("R12S-4 the under-bus re-baseline leaves the tick cursor", "mode_dmr.inc.c",
         md, code_mutant(md, r"#ifndef SVC_FAULT_BLOCKED_PASS_REPLAYS[^\n]*\n\s*if\(!g_svc_ev_live\)\{ g_svc_ev_seen = g_cd_ev_n; g_svc_ev_live = 1u; (?P<x>dmr_rxt_ev_rebase\(\); )\}", "")),
        ("R11S-4 a capture stand-off leaves the tick cursor", "mode_dmr.inc.c",
         "if(g_sctcap){ g_radio_svc_why = 1; g_svc_ev_live = 0u; dmr_rxt_ev_rebase(); break; }", "if(g_sctcap){ g_radio_svc_why = 1; g_svc_ev_live = 0u; break; }"),
        ("R10S-1 the onset decided on the service's cursor", "mode_dmr.inc.c",
         "g_svc_carrier_arm++; g_svc_csrc = 1; g_svc_ccode = ev; }", "g_svc_carrier_arm++; g_svc_csrc = 1; g_svc_ccode = ev; if(g_rx_call_torn) g_svc_torn_onset = 1u; }"),
        ("R10S-2 the bridge anchored on the previous call's re-arm", "mode_dmr.inc.c",
         "g_svc_session_ms && (int32_t)(g_radio_dlv_ms - g_svc_session_ms) > 0)", "g_svc_reenter_ms && (int32_t)(g_radio_dlv_ms - g_svc_reenter_ms) > 0)"),
        ("a self-decoded call no longer bridges the pause (a FULL tail mid-call)", "mode_dmr.inc.c",
         "(int32_t)(g_radio_dlv_ms - g_svc_session_ms) > 0) || g_rx_sd_call) &&", "(int32_t)(g_radio_dlv_ms - g_svc_session_ms) > 0) || 0) &&"),
        ("R10S-2 the covered session not stamped", "mode_dmr.inc.c",
         "            g_svc_session_ms = k_ticks ? k_ticks : 1u;\n#endif", "#endif"),
        ("the call ends on the 0x0d edge again", "mode_dmr.inc.c",
         "                g_dmr_rxtrans = 0;\n                g_rx_slot_base = g_ctl_7f;", "                g_dmr_rxtrans = 0; g_radio_dlv_ms = 0u;\n                g_rx_slot_base = g_ctl_7f;"),
        ("the call ends on the 0x0d edge through the call-end note", "mode_dmr.inc.c",
         "                aesfh_voice_rx_drop_queue(&g_vrx); if(kept != 3u) g_rx_call_torn = 1u;", "                aesfh_voice_rx_drop_queue(&g_vrx); if(kept != 3u) g_rx_call_torn = 1u; radio_call_end_note();"),
        ("the PI watermark survives the crypto arm", "mode_dmr.inc.c",
         "    g_rxt_pi_bursts = 0;\n#endif\n    g_rx_pi_this_arm = 0;", "#endif\n    g_rx_pi_this_arm = 0;"),
        ("the PI watermark reset made conditional", "mode_dmr.inc.c",
         "    g_rxt_pi_bursts = 0;\n#endif\n    g_rx_pi_this_arm = 0;", "    if(g_never) g_rxt_pi_bursts = 0;\n#endif\n    g_rx_pi_this_arm = 0;"),
        ("the PI watermark reset inside a braced condition", "mode_dmr.inc.c",
         "    g_rxt_pi_bursts = 0;\n#endif\n    g_rx_pi_this_arm = 0;", "    if(g_never){ g_rxt_pi_bursts = 0; }\n#endif\n    g_rx_pi_this_arm = 0;"),
        ("a NEW_EVENT writer in a FOURTH unit (tones.inc.c — the census read three files)", "tones.inc.c",
         "static int tone_rx_call_active(void)\n", "static void zz_g5(void){ g_cd_ev_n++; }\nstatic int tone_rx_call_active(void)\n"),
        ("a second loss-event counter writer in another unit (tones.inc.c)", "tones.inc.c",
         "static int tone_rx_call_active(void)\n", "static void zz_g5b(void){ g_rx_lossev_end++; }\nstatic int tone_rx_call_active(void)\n"),
        ("a second NEW_EVENT writer in a one-line static function", "sct.inc.c",
         "static void mon_set_mode(uint8_t m){", "static void cd_ev_reset(void){ g_cd_ev_n++; }\nstatic void mon_set_mode(uint8_t m){"),
        ("a parenthesised NEW_EVENT write", "sct.inc.c",
         "static void mon_set_mode(uint8_t m){", "static void mon_set_mode(uint8_t m){\n    (g_cd_ev_n) = 0;"),
        ("the NEW_EVENT counter's address returned", "sct.inc.c",
         "static void mon_set_mode(uint8_t m){", "static uint16_t *cd_p(void){ return &g_cd_ev_n; }\nstatic void mon_set_mode(uint8_t m){"),
        ("the NEW_EVENT counter's address through an integer cast", "sct.inc.c",
         "static void mon_set_mode(uint8_t m){", "static uintptr_t cd_a = (uintptr_t)&g_cd_ev_n;\nstatic void mon_set_mode(uint8_t m){"),
        ("a pasted twin of cd_new_event", "voice.inc.c",
         "static uint16_t g_cd_ev_n = 0;", "static uint16_t g_cd_ev_n = 0;\nstatic void cd_twin(uint8_t c){ g_cd_last_ev = c; g_cd_ev_n++; }"),
        ("a macro alias continued onto a second line", "sct.inc.c",
         "static void mon_set_mode(uint8_t m){", "#define CDN \\\n    g_cd_ev_n\nstatic void mon_set_mode(uint8_t m){"),
        ("a macro alias over the NEW_EVENT counter", "sct.inc.c",
         "static void mon_set_mode(uint8_t m){", "#define CDN g_cd_ev_n\nstatic void mon_set_mode(uint8_t m){"),
        ("a write on the counter's own declaration line", "voice.inc.c",
         "static uint16_t g_cd_ev_n = 0;", "static uint16_t g_cd_ev_n = 0; static void z_cd(void){ g_cd_ev_n = 9; }"),
        ("a prefix ++ split across lines", "sct.inc.c",
         "static void mon_set_mode(uint8_t m){", "static void mon_set_mode(uint8_t m){\n    ++\n    g_cd_ev_n;"),
        ("a second NEW_EVENT writer beside a local static declaration", "sct.inc.c",
         "static void mon_set_mode(uint8_t m){", "static void mon_set_mode(uint8_t m){\n    static uint8_t s_once; g_cd_ev_n += 1;"),
        ("an aliasing pointer declared over the NEW_EVENT counter", "sct.inc.c",
         "static void mon_set_mode(uint8_t m){", "static uint16_t *const g_ev_alias = &g_cd_ev_n;\nstatic void mon_set_mode(uint8_t m){"),
        ("a second NEW_EVENT writer by +=", "sct.inc.c",
         "static void mon_set_mode(uint8_t m){", "static void mon_set_mode(uint8_t m){\n    g_cd_ev_n += 1;"),
        ("a second NEW_EVENT writer split across two lines", "sct.inc.c",
         "static void mon_set_mode(uint8_t m){", "static void mon_set_mode(uint8_t m){\n    g_cd_last_ev\n        = 0;"),
        ("the PI watermark reset behind a literal brace", "mode_dmr.inc.c",
         "    g_rxt_pi_bursts = 0;\n#endif\n    g_rx_pi_this_arm = 0;", "    if(g_never){ puts_(\"}\"); g_rxt_pi_bursts = 0; }\n#endif\n    g_rx_pi_this_arm = 0;"),
        ("the PI watermark written back after its reset", "mode_dmr.inc.c",
         "    g_rxt_pi_bursts = 0;\n#endif\n    g_rx_pi_this_arm = 0;", "    g_rxt_pi_bursts = 0;\n#endif\n    g_rxt_pi_bursts = g_lcpi.bursts; g_rx_pi_this_arm = 0;"),
        ("the PI watermark reset behind an early return", "mode_dmr.inc.c",
         "    aesfh_lc_pi_reset(&g_lcpi);\n", "    aesfh_lc_pi_reset(&g_lcpi);\n    if(g_never) return;\n"),
        ("the PI watermark reset under #if 0", "mode_dmr.inc.c",
         "    g_rxt_pi_bursts = 0;\n#endif\n    g_rx_pi_this_arm = 0;", "#if 0\n    g_rxt_pi_bursts = 0;\n#endif\n#endif\n    g_rx_pi_this_arm = 0;"),
        ("the voice-LC watermark kept across the census reset", "mode_dmr.inc.c",
         "    g_rxt_lcv_seen = g_lc77_voice;\n#endif\n}", "#endif\n}"),
        ("the voice-LC re-baseline made conditional", "mode_dmr.inc.c",
         "    g_rxt_lcv_seen = g_lc77_voice;\n#endif\n}", "    if(g_never){ g_rxt_lcv_seen = g_lc77_voice; }\n#endif\n}"),
        ("the voice-LC watermark written back after its re-baseline", "mode_dmr.inc.c",
         "    g_rxt_lcv_seen = g_lc77_voice;\n#endif\n}", "    g_rxt_lcv_seen = g_lc77_voice;\n#endif\n    g_rxt_lcv_seen = 1;\n}"),
        ("the voice-LC re-baseline behind an early return", "mode_dmr.inc.c",
         md, code_mutant(md, r"lc77_census_reset\(\);", r"\g<0> if(g_never) return;", scope=r"static void dmr_rx_crypto_arm\s*\(")),
        ("the abandoned arm counted twice", "mode_dmr.inc.c",
         "    if(!g_radio_rx_ready){\n", "    if(!g_radio_rx_ready){ { g_rxready_arm_n++; }\n"),
        ("the arm counted before the re-check", "mode_dmr.inc.c",
         "    if(!g_radio_rx_ready){\n", "    if(!g_radio_rx_ready){ g_rxready_arm_n++;\n"),
        ("site 1 arms without the re-check", "mode_dmr.inc.c",
         "                           if(svc_moved_unlock()) return 0;\n", ""),
        ("R10S-5 the torn payment skips the re-check", "mode_dmr.inc.c",
         "            if(!(g_tx_active || g_sctcap || g_mode != MODE_DMR || !g_mode_armed || !sct_in_dmr_valid())){\n#ifndef SVC_FAULT_TORN_UNPAID",
         "            if(1){\n#ifndef SVC_FAULT_TORN_UNPAID"),
        ("the under-bus re-baseline deleted with its guard", "mode_dmr.inc.c",
         md, code_mutant(code_mutant(code_mutant(md, r"#ifndef SVC_FAULT_BLOCKED_PASS_REPLAYS[^\n]*\n\s*(?P<x>" + BLK + ")", ""),
                                     r"(?P<x>#ifndef SVC_FAULT_BLOCKED_PASS_REPLAYS)", ""), r"(?P<x>#endif)\s*\{ uint32_t _spt", "")),
        ("the covered session sets no pause-bridge anchor", "mode_dmr.inc.c",
         md, code_mutant(md, r"(?P<x>g_svc_lossev_at_rearm = g_rx_lossev_end;)\s*#endif\s*#ifndef SVC_FAULT_SESSION_PREV_CALL", "")),
        ("R9S-4 the full re-arm detached from the stale skip", "mode_dmr.inc.c",
         "            if(g_rx_call_torn) g_svc_torn_onset = 1u;\n        } else\n", "            if(g_rx_call_torn) g_svc_torn_onset = 1u;\n        }\n"),
        ("R9S-2 the blocked pass replays the over's events", "mode_dmr.inc.c",
         md, code_mutant(md, r"(?P<x>" + BLK + r")\s*#endif\s*\{ uint32_t _spt", "")),
        ("R8S-2 the un-key leaves the RX cursors behind", "mode_dmr.inc.c",
         md, code_mutant(md, r"(?P<x>g_rxt_ev_seen = g_cd_ev_n; g_svc_ev_live = 0u;)\s*#endif\s*#ifndef RXT_FAULT_UNKEY_SLOT_BASE", "")),
        ("R8S-2 only one cursor re-baselined", "mode_dmr.inc.c",
         md, code_mutant(md, r"g_rxt_ev_seen = g_cd_ev_n; (?P<x>g_svc_ev_live = 0u;)\s*#endif\s*#ifndef RXT_FAULT_UNKEY_SLOT_BASE", "")),
        ("the 0x0d teardown no longer re-inits the ring", "mode_dmr.inc.c",
         md, code_mutant(md, r"(?P<x>dmr_rx_ring_init\(\);)\s*#ifndef RXT_FAULT_TEARDOWN_KEEPS_VRX", "")),
        ("the dead call's frame no longer dropped", "mode_dmr.inc.c",
         "        if(ended_now) g = -1;", "        if(ended_now) (void)0;"),
        ("the router drops the event code again (count only)", "sct.inc.c",
         "g_ctl_1b++; cd_new_event(f[1]); return; }", "g_ctl_1b++; return; }"),
        ("a second private event writer in the voice reader", "voice.inc.c",
         vo, code_mutant(vo, r"if\(fid==0x1Bu\)\{(?P<x>)\s*\} else \{", " g_cd_last_ev = (uint8_t)len; g_cd_ev_n++;")),
        ("the voice key leaves the RX FSM", "mode_dmr.inc.c",
         md, code_mutant(md, r"(?P<x>g_dmr_rxtrans = 0; )g_rx_slot_base = g_ctl_7f;", "", scope=KEY)),
        ("the data key leaves the RX FSM", "mode_dmr.inc.c",
         md, code_mutant(md, r"(?P<x>g_dmr_rxtrans = 0; )g_rx_slot_base = g_ctl_7f;", "", scope=DATA)),
        ("no gate re-check under the bus", "mode_dmr.inc.c",
         "        if(g_tx_active || g_sctcap || g_mode != MODE_DMR || !g_mode_armed){\n            k_mutex_unlock(&g_bus);",
         "        if(0){\n            k_mutex_unlock(&g_bus);"),
        ("R5S-1 the onset re-arm skips the re-check under the bus", "mode_dmr.inc.c",
         "            const int moved = (g_tx_active || g_sctcap || g_mode != MODE_DMR || !g_mode_armed || !sct_in_dmr_valid());",
         "            const int moved = 0;"),
        ("R6S-1 the cooldown anchor stamped before the re-check", "mode_dmr.inc.c",
         "            g_svc_reasserted = 1;\n            k_mutex_lock(&g_bus);",
         "            g_svc_reasserted = 1;\n            g_svc_reenter_ms = k_ticks ? k_ticks : 1u;\n            k_mutex_lock(&g_bus);"),
        ("the receive context read before the lock", "mode_dmr.inc.c",
         "            g_svc_reasserted = 1;\n            k_mutex_lock(&g_bus);",
         "            g_svc_reasserted = 1;\n            { engine_ctx e0 = dmr_rx_ctx(g_cur_khz); (void)e0; }\n            k_mutex_lock(&g_bus);"),
        ("a stale decrypt gate waits out the cooldown", "mode_dmr.inc.c",
         md, code_mutant(md, r"\|\| dmr_rx_arm_stale\(\(uint8_t\)\(g_enc_on \? 1u : 0u\)\)", "", scope=r"static int radio_rx_service\s*\(")),
        ("the ordered tail left uninitialised", "mode_dmr.inc.c",
         "                if(want * AESFH_SUBFRAME_BYTES < n) memset(ou + want * AESFH_SUBFRAME_BYTES, 0, (unsigned)(n - want * AESFH_SUBFRAME_BYTES));\n", ""),
        ("the sequence drain back to raw bytes", "sct.inc.c",
         "            (void)sct_drain_frames(8);",
         "            for(int g = 0; g < 40 && !(GD_IDR & HPI_RDY); g++) (void)hpi_read_byte();"),
        # --- the owed crypto arm, paid at the call's own header / PI ---
        ("the owed-arm payment removed from lc77_note", "sct.inc.c",
         "        if(aesfh_lc_is_voice_header(b, n) || (b[1] & 0x4Fu) == 0x00u) radio_rx_owed_arm_lc();\n", ""),
        ("the PI no longer pays it (voice header only)", "sct.inc.c",
         "if(aesfh_lc_is_voice_header(b, n) || (b[1] & 0x4Fu) == 0x00u) radio_rx_owed_arm_lc();",
         "if(aesfh_lc_is_voice_header(b, n)) radio_rx_owed_arm_lc();"),
        ("paid AFTER the PI feed", "sct.inc.c",
         sc, code_mutant(sc, r"aesfh_lc_pi_feed\(&g_lcpi, b, n\);",
                         r"\g<0> if(aesfh_lc_is_voice_header(b, n) || (b[1] & 0x4Fu) == 0x00u) radio_rx_owed_arm_lc();")),
        ("the payment unguarded (re-arms every header of a live call)", "mode_dmr.inc.c",
         "    if(!(g_rx_call_torn || g_rx_call_termed) || g_tx_active) return;\n#endif\n",
         "#endif\n"),
        # --- the terminator's debt: set by the far end's terminator, paid only at the next call's header / PI ---
        ("the terminator owes no crypto arm", "mode_dmr.inc.c",
         "if(!g_tx_active) g_rx_call_termed = 1u;", "(void)0;"),
        ("the terminator's debt set while we are keyed", "mode_dmr.inc.c",
         "if(!g_tx_active) g_rx_call_termed = 1u;", "g_rx_call_termed = 1u;"),
        ("the crypto arm keeps the terminator's debt", "mode_dmr.inc.c",
         "    g_rx_call_termed = 0u;", ""),
        ("the header hook ignores the terminator's debt", "mode_dmr.inc.c",
         "if(!(g_rx_call_torn || g_rx_call_termed) || g_tx_active) return;", "if(!g_rx_call_torn || g_tx_active) return;"),
        ("the terminator's debt paid as a teardown's (site 4)", "mode_dmr.inc.c",
         "const uint8_t site = g_rx_call_torn ? 4u : 5u;", "const uint8_t site = 4u;"),
        ("the carrier onset pays the terminator's debt (cuts the end of every over)", "mode_dmr.inc.c",
         "if(g_rx_call_torn){ g_crypto_arm_site = 3; dmr_rx_crypto_arm(); }",
         "if(g_rx_call_torn || g_rx_call_termed){ g_crypto_arm_site = 3; dmr_rx_crypto_arm(); }"),
        # --- a PI of another over on a locked session: the new call's arm ---
        ("a PI of another over is kept on the old session", "mode_dmr.inc.c",
         "piv != (g_vrx.v3_iv & 0xFFFFF000u)) dmr_rx_pi_newover_arm();", "piv != (g_vrx.v3_iv & 0xFFFFF000u)) (void)0;"),
        ("the full IV compared (every superframe a new over)", "mode_dmr.inc.c",
         "piv != (g_vrx.v3_iv & 0xFFFFF000u)) dmr_rx_pi_newover_arm();", "piv != g_vrx.v3_iv) dmr_rx_pi_newover_arm();"),
        ("the PI the arm was paid for is lost", "mode_dmr.inc.c",
         "    g_lcpi = pi; g_rx_pi_newover++;", "    g_rx_pi_newover++;"),
        ("the new-over arm outside the bus", "mode_dmr.inc.c",
         "static void dmr_rx_pi_newover_arm(void){\n    if(k_started && g_bus.owner != k_current) return;", "static void dmr_rx_pi_newover_arm(void){"),
        # --- #171: stock's call-end carrier re-arm, and the kept re-hunt's echo ---
        ("#171 the re-arm sends the 0x02 half only", "mode_dmr.inc.c",
         "    sct_rx_carrier_ready(0x00u); sct_rx_carrier_ready(0x02u);", "    sct_rx_carrier_ready(0x02u);"),
        ("#171 the re-arm's halves swapped", "mode_dmr.inc.c",
         "    sct_rx_carrier_ready(0x00u); sct_rx_carrier_ready(0x02u);", "    sct_rx_carrier_ready(0x02u); sct_rx_carrier_ready(0x00u);"),
        ("#171 the RX CARRIER_READY writer writes another field", "sct.inc.c",
         "    uint8_t cr[2] = { 0x19, v };", "    uint8_t cr[2] = { 0x18, v };"),
        ("#171 the idle re-arm sent around the one writer", "mode_dmr.inc.c",
         "                sct_rx_carrier_ready(0x02u);\n                g_svc_rxrearm++;",
         "                uint8_t cr02[2] = { 0x19, 0x02 }; sct_send(0x05, cr02, 2);\n                g_svc_rxrearm++;"),
        ("#171 the kept slot-lost re-hunt sends no re-arm", "mode_dmr.inc.c",
         "                dmr_rx_callend_rearm();\n                g_rx_rearm_echo = 1u;", "                g_rx_rearm_echo = 1u;"),
        ("#171 the teardown sends no re-arm", "mode_dmr.inc.c",
         "                if(cur) sct_rx_callslot(0u);               /* stock's teardown: `1a 82` then `6f 00` */\n                dmr_rx_callend_rearm();\n",
         "                if(cur) sct_rx_callslot(0u);               /* stock's teardown: `1a 82` then `6f 00` */\n"),
        ("#171 the state-1 re-hunt sends no re-arm", "mode_dmr.inc.c",
         "                dmr_rx_pm82_hunt();\n                dmr_rx_callend_rearm();\n                g_dmr_rxtrans = 0;\n#ifndef RXT_FAULT_REHUNT_SLOT_BASE",
         "                dmr_rx_pm82_hunt();\n                g_dmr_rxtrans = 0;\n#ifndef RXT_FAULT_REHUNT_SLOT_BASE"),
        ("#171 the kept re-hunt expects no echo", "mode_dmr.inc.c",
         " g_rx_rearm_echo = 1u; g_rx_rearm_echo_ix = g_rxt_ev_seen;", " g_rx_rearm_echo_ix = g_rxt_ev_seen;"),
        ("#171 the echo ends the kept call", "mode_dmr.inc.c",
         "{ kept = 2u; g_rx_rearm_echoes++; }", "{ g_rx_rearm_echoes++; }"),
        ("#171 the echo still mutes and parks", "mode_dmr.inc.c",
         'if(ev == 0x0Du && !kept){ dmr_rx_hpl_set(0, "carrier lost 0x0d");', 'if(ev == 0x0Du){ dmr_rx_hpl_set(0, "carrier lost 0x0d");'),
        ("#171 any later 0x0d taken as the echo (no cursor test)", "mode_dmr.inc.c",
         "if(ev == 0x0Du && evix == g_rx_rearm_echo_ix && g_dmr_rxtrans == 0u)", "if(ev == 0x0Du && g_dmr_rxtrans == 0u)"),
        ("#171 the echo expectation never cancelled", "mode_dmr.inc.c",
         "            if(g_rx_rearm_echo){\n                g_rx_rearm_echo = 0u;\n", "            if(g_rx_rearm_echo){\n"),
        # POSITIVE CONTROLS: changes the gate must NOT flag.
        ("a comment reworded (must still PASS)", "mode_dmr.inc.c",
         "/* a new listen never starts already-ended */",
         "/* a fresh listen never starts already-ended */", False),
        ("the fallback window retuned but still present (must still PASS)", "mode_dmr.inc.c",
         "#define RADIO_RX_CALL_HOLD_MS 400u", "#define RADIO_RX_CALL_HOLD_MS 500u", False),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())
