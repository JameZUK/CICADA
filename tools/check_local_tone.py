#!/usr/bin/env python3
"""check_local_tone — gate our LOCAL_TONE descriptor against the D878 stock builder.

WHY THIS EXISTS. sct_local_tone() in firmware/monitor/src/radio/sct.inc.c reproduces the descriptor that
stock's local_tone_desc builds for SCT field 0x1f. That is a table of hardware constants derived from
another binary, and CLAUDE.md is explicit that such a table ships with its own gate, so a drift back
to a guessed or mistyped value cannot be flashed (the check_rf_init.py pattern).

HOW. It decodes stock's builder straight out of d878uv_v400_stock_raw.bin -- not out of a doc, and
not out of a decompiler transcript -- recovering which descriptor offsets it writes and with what.
Then it parses our C and demands the same map.

THE D878 ANCHOR, stated because this project has shipped another radio's constants before now:
    Ghidra ELF VA 0x0809c28e  ->  flash VA 0x0808c28e  (CODE is ELF - 0x10000)
    file offset               =   flash VA - 0x08004000 (the app base)
The decoder verifies the prologue bytes at that offset before believing anything else, so a wrong
address fails loudly instead of decoding whatever happens to live there.
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE  = os.path.dirname(os.path.abspath(__file__))
BIN   = private_ref.D878_IMAGE
SRC   = fwsrc.path("sct.inc.c")
TONES = fwsrc.path("tones.inc.c")

ELF_VA, APP_BASE = 0x0809c28e, 0x08004000
PROLOGUE = bytes.fromhex("f0b585b0")          # push {r4,r5,r6,r7,lr} ; sub sp,#0x14

FREQ_HI, FREQ_LO, FLAGS = "FREQ_HI", "FREQ_LO", "FLAGS"


def decode_stock():
    """Return {descriptor_offset: constant-int | FREQ_HI | FREQ_LO | FLAGS} from the stock image."""
    blob = open(BIN, "rb").read()
    off = (ELF_VA - 0x10000) - APP_BASE
    if blob[off:off + 4] != PROLOGUE:
        raise SystemExit("local tone: prologue MISMATCH at file offset %#x -- wrong address or wrong\n"
                         "            binary. Expected %s, got %s."
                         % (off, PROLOGUE.hex(), blob[off:off + 4].hex()))
    reg, out, i = {}, {}, off + 4
    while i < off + 0x60:
        hw = int.from_bytes(blob[i:i + 2], "little")
        if hw == 0x4770 or hw == 0xbdf0:                       # bx lr / pop {...,pc}
            break
        if (hw & 0xf800) == 0x2000:                            # movs rd,#imm8
            reg[(hw >> 8) & 7] = hw & 0xff; i += 2; continue
        if (hw & 0xf800) == 0x1000:                            # asrs rd,rm,#imm5  -> freq >> 8
            reg[hw & 7] = FREQ_HI; i += 2; continue
        if (hw & 0xffc0) == 0xb2c0:                            # uxtb rd,rm        -> freq & 0xff
            reg[hw & 7] = FREQ_LO; i += 2; continue
        if hw == 0xf047:                                       # orr r7,r7,#0x80   -> the gate bit
            reg[7] = FLAGS; i += 4; continue
        if hw == 0xf88d:                                       # strb.w rt,[sp,#imm12]
            hw2 = int.from_bytes(blob[i + 2:i + 4], "little")
            rt, imm = (hw2 >> 12) & 0xf, hw2 & 0xfff
            if rt not in reg:
                raise SystemExit("local tone: strb of an untracked register r%d at %#x" % (rt, i))
            out[imm] = reg[rt]; i += 4; continue
        if (hw & 0xf800) in (0xf000, 0xf800):                  # any other 32-bit encoding (bl, ...)
            i += 4; continue
        i += 2
    if not out:
        raise SystemExit("local tone: decoded no descriptor stores -- decoder is broken")
    return out


def parse_ours():
    """Return {descriptor_offset: ...} from sct_local_tone() in sct.inc.c. d[0] is the field id, so
    descriptor offset = buffer index - 1."""
    txt = open(SRC).read()
    m = re.search(r"static int sct_local_tone\(.*?\n\{(.*?)\n\}", txt, re.S)
    if not m:
        raise SystemExit("local tone: sct_local_tone() not found in %s" % SRC)
    body, out = m.group(1), {}
    if not re.search(r"for\s*\(.*?\)\s*d\[i\]\s*=\s*0;", body):
        raise SystemExit("local tone: the zero-fill of the descriptor is gone -- unwritten bytes\n"
                         "            would become whatever the stack held.")
    for idx, rhs in re.findall(r"d\[\s*(\d+)\s*\]\s*=\s*([^;]+);", body):
        idx = int(idx)
        if idx == 0:
            continue                                            # the field id, not the descriptor
        rhs = rhs.strip()
        if "0x1F" in rhs.upper() and idx == 0:
            continue
        if ">>" in rhs and "hz" in rhs:      val = FREQ_HI
        elif "hz" in rhs:                    val = FREQ_LO
        elif "0x80" in rhs or "0x7F" in rhs.upper(): val = FLAGS
        else:
            c = re.search(r"0[xX][0-9a-fA-F]+", rhs)
            if not c:
                raise SystemExit("local tone: cannot classify d[%d] = %s" % (idx, rhs))
            val = int(c.group(0), 16)
        out[idx - 1] = val
    return out


def check_tone_volume():
    """Refuse a hardcoded output gain in the tone path.

    WHY: there are two gains in the tone chain. The SCT's own tone amplitude is a FIXED constant in
    the LOCAL_TONE descriptor (checked above), but final loudness is the HP driver gain P1/R0x10,
    which IS the volume control -- engine.inc.c runs the panel pot through stock's curve onto exactly
    that register. A tone that writes P1/R0x10 itself therefore OVERRIDES the volume knob, and the
    first version did: a hardcoded 0x18 (+24 dB) for the tune's duration, so a bleep on a quietly-set
    radio would have arrived at full blast. It also desynced the engine's F_HPL shadow.

    The rule: tones.inc.c changes loudness ONLY through the engine (hw_mute/hw_unmute), never by
    writing the gain register directly. Comments may still mention it -- they are stripped first."""
    src = open(TONES).read()
    code = re.sub(r"/\*.*?\*/", "", src, flags=re.S)          # strip block comments
    code = re.sub(r"//[^\n]*", "", code)
    hits = re.findall(r"codec_wr_p\s*\(\s*0x0*1\s*,\s*0x0*10\s*,[^)]*\)", code, re.I)
    if hits:
        print("local tone: tone path writes the HP DRIVER GAIN directly -- that register IS the")
        print("            volume control, so this overrides the operator's setting:")
        for h in hits:
            print("   " + " ".join(h.split()))
        print("            use hw_unmute()/hw_mute() so the tone rides g_out_gain instead.")
        return 1
    if "hw_unmute()" not in code or "hw_mute()" not in code:
        print("local tone: tones.inc.c no longer routes loudness through the engine "
              "(hw_unmute/hw_mute missing) -- volume safety is unverified.")
        return 1
    return 0


def check_tone_type():
    """★ 2026-09-02 (#51) THE WIRE TYPE MUST BE PER-MODE, NEVER A CONSTANT.

    sct_local_tone() used `#define SCT_LOCAL_TONE_TYPE 0x00` and sent field 0x1f as type 0x00 always.
    That is right in ANALOG/idle -- which is why `sct tone` from the console always reported ACCEPTED
    -- and WRONG in DMR, where the type is 0x05. Our radios boot-arm into DMR, so every beep from the
    tone framework was refused with errcode 0x04 "unknown command error". Silent beeps, no clue.

    STOCK (D878): sct_send_local_tone_1f @0x08095f26 does sct_hpi_set_type(sct_type) -- a RAM
    variable shared by 37 field senders, set to 5 by sct_type_init. Our hw_wire_type()/hw_sct_type()
    already model that (0x05 in DMR, 0x00 otherwise); the tone path just bypassed them, giving TWO
    sources of truth for the wire type. This gate keeps it at one.
    """
    src = open(SRC, encoding="utf-8", errors="replace").read()
    m = re.search(r"static int sct_local_tone\(.*?\n\}", src, re.S)
    if not m:
        print("local tone: sct_local_tone() not found in sct.inc.c")
        return 1
    body = m.group(0)
    send = re.search(r"sct_send\(\s*([^,]+),", body)
    if not send:
        print("local tone: sct_local_tone() no longer calls sct_send() -- cannot check the wire type")
        return 1
    arg = send.group(1).strip()
    if re.fullmatch(r"0[xX][0-9a-fA-F]+|\d+", arg) or "SCT_LOCAL_TONE_TYPE" in arg:
        print("LOCAL_TONE wire type is a CONSTANT (%s) -- it MUST be per-mode." % arg)
        print("   Stock takes it from a shared RAM variable (=5 in DMR); a constant 0x00 is accepted")
        print("   in analog and REJECTED in DMR with errcode 0x04 (silent beeps).")
        print("   Use hw_wire_type(0x1F) so there is ONE source of truth for the wire type.")
        return 1
    if "hw_wire_type" not in arg:
        print("LOCAL_TONE wire type comes from %s, not hw_wire_type() -- that is a SECOND source of "
              "truth for the packet type. Use hw_wire_type(0x1F)." % arg)
        return 1
    return 0


AUDIO = fwsrc.path("audio.inc.c")


def check_tone_amp():
    """★ #270/#53 (2026-10-05) A PLAYING TONE MUST OPEN THE AMP.

    #249 made PE3 (the audio amp) follow the receive gate, and nothing told the gate about tones, so every
    key click / roger / boot tune at idle went to a switched-off amplifier — the firmware said "playing",
    the operator heard nothing. Stock's tone_poll raises led_green_set(1) = PE3 when its tone
    starts. Rules: the ONE pin writer (stock_indicator_update) opens PA7 and PE3 on `carrier || g_tone_amp`;
    tone_start sets g_tone_amp; tone_stop clears it; both refresh the writer."""
    strip = lambda t: re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", t, flags=re.S))
    a = strip(open(AUDIO, encoding="utf-8", errors="replace").read())
    t = strip(open(TONES, encoding="utf-8", errors="replace").read())
    bad = []
    m = re.search(r"static void stock_indicator_update\(.*?\n\}", a, re.S)
    body = m.group(0) if m else ""
    if not re.search(r"pin_pa7_audio\(\s*carrier\s*\|\|\s*g_tone_amp\s*\)", body):
        bad.append("stock_indicator_update must drive pin_pa7_audio(carrier || g_tone_amp) — stock's beep runs with PA7 HIGH")
    if re.search(r"pin_pe3_amp\([^)]*g_tone_amp", body):
        bad.append("a tone must NOT raise PE3 — stock's audible beep runs with PE3 LOW (GPIOE ODR 0x7f86, oracle capture)")
    st = re.search(r"static void tone_start\(.*?\n\}", t, re.S)
    sp = re.search(r"static void tone_stop\(.*?\n\}", t, re.S)
    if not st or not re.search(r"g_tone_amp\s*=\s*1u?\s*;\s*stock_indicator_update\(", st.group(0)):
        bad.append("tone_start must set g_tone_amp = 1 and refresh stock_indicator_update() (stock tone_poll -> led_green_set(1))")
    if not sp or not re.search(r"g_tone_amp\s*=\s*0u?\s*;\s*stock_indicator_update\(", sp.group(0)):
        bad.append("tone_stop must clear g_tone_amp and refresh stock_indicator_update() — or the amp stays open after the tone")
    for b in bad:
        print("local tone: amp + DMR open " + b)
    return 1 if bad else 0


MON = fwsrc.MON
MUTE_WRITERS = ("hw_mute", "hw_unmute", "hw_hpl_unmute_locked", "hw_hpl_mute_locked")


def check_tone_restore():
    """★ #394 (2026-11-05) A TONE PUTS THE MUTE BACK ONLY IF NOTHING ELSE WROTE THE OUTPUT DURING IT.

    tone_start unmutes HPL for a tune that starts muted and tone_stop used to re-mute it unconditionally. On a power-up into
    FM the boot jingle snapshotted the boot-time mute, the SCT's 0x10 event (stock's FM unmute) arrived 15 ms into the tune,
    and the jingle's end re-muted HPL for the whole boot: no receive audio on either radio. Wire-timed: unmute 2954.4 ms,
    mute 4976.6 ms = the tune's 2,020 ms (run 20261105T133809Z).
    Rules: (1) g_muted is assigned ONLY inside the engine's four mute/unmute functions, and each bumps g_out_writes — so
    the counter sees every writer (a direct `g_muted = 0` elsewhere, as the FM 0x10 site had, would be invisible to it);
    (2) tone_start snapshots g_tone_out_writes AFTER its own hw_unmute(); (3) tone_stop's hw_mute() is guarded by
    g_out_writes == g_tone_out_writes."""
    strip = lambda t: re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", t, flags=re.S))
    bad = []
    eng = strip(open(fwsrc.path("engine.inc.c"), encoding="utf-8", errors="replace").read())
    for fn in MUTE_WRITERS:
        m = re.search(r"static void %s\(void\)\s*\{([^}]*)\}" % fn, eng)
        if not m:
            bad.append("%s() not found in engine.inc.c" % fn); continue
        if not re.search(r"\bg_muted\s*=\s*[01]\s*;", m.group(1)) or "g_out_writes++" not in m.group(1):
            bad.append("%s() must set g_muted AND bump g_out_writes" % fn)
    n = 0
    for name in fwsrc.names():
        if not (name.endswith(".inc.c") or name == "main.c"):
            continue
        code = strip(open(fwsrc.path(name), encoding="utf-8", errors="replace").read())
        for line in code.split("\n"):
            for mm in re.finditer(r"(?<![\w.>])g_muted\s*=(?!=)", line):
                if re.search(r"\buint8_t\s+g_muted\b", line):
                    continue                                   # the declaration
                n += 1
                if name != "engine.inc.c" or not any(re.search(r"static void %s\(void\)" % fn, line) for fn in MUTE_WRITERS):
                    bad.append("%s writes g_muted outside the engine's mute/unmute functions: %s" % (name, " ".join(line.split())))
    if n != len(MUTE_WRITERS):
        bad.append("expected exactly %d g_muted writes (the engine's mute/unmute functions), found %d" % (len(MUTE_WRITERS), n))
    t = strip(open(TONES, encoding="utf-8", errors="replace").read())
    st = re.search(r"static void tone_start\(.*?\n\}", t, re.S)
    sp = re.search(r"static void tone_stop\(.*?\n\}", t, re.S)
    if not st or not re.search(r"if\(g_muted\)\s*hw_unmute\(\);\s*g_tone_out_writes\s*=\s*g_out_writes\s*;", st.group(0)):
        bad.append("tone_start must snapshot g_tone_out_writes = g_out_writes right AFTER its own hw_unmute()")
    if not sp or not re.search(r"if\(\s*g_out_writes\s*==\s*g_tone_out_writes\s*\)\s*hw_mute\(\)", sp.group(0)):
        bad.append("tone_stop's hw_mute() must be guarded by g_out_writes == g_tone_out_writes")
    elif len(re.findall(r"hw_mute\(\)", sp.group(0))) != 1:
        bad.append("tone_stop must call hw_mute() exactly once, under its open-call guard")
    for b in bad:
        print("local tone: mute guard " + b)
    return 1 if bad else 0


def check_busy_beep():
    """★ B2 (2026-11-20, #35) THE BUSY BEEP IS THE ONE TONE THAT TALKS OVER A RECEIVED CALL — and only while that call's audio is
    already playing. Rules: (1) tone_req_blocked() blocks TONE_REQ_BUSY while keyed AND while the output is MUTED (never unmute
    for it: a muted call may be one the nibble guard is holding back) — in the shipped branch; (2) a blocked busy beep is DROPPED
    (momentary, like the click), not queued, at both dispatch gates; (3) tone_start lets ONLY the busy beep past the received-call
    block (g_tone_over_voice), every other tune still asks tone_busy_blocked()."""
    strip = lambda t: re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", t, flags=re.S))
    raw = open(TONES, encoding="utf-8", errors="replace").read()
    t = strip(raw)
    bad = []
    rb = re.search(r"static int tone_req_blocked\(uint8_t k\)\{(.*?)\n\}", t, re.S)
    if not rb:
        bad.append("tone_req_blocked() not found")
    else:
        live = re.sub(r"#else.*?#endif", "", rb.group(1), flags=re.S)
        if not re.search(r"if\(k == TONE_REQ_BUSY\) return g_tx_active \|\| g_muted;", live):
            bad.append("tone_req_blocked(): the busy beep is no longer blocked while MUTED (it would unmute a held-back call)")
    drops = len(re.findall(r"if\(g_tone_req == TONE_REQ_BUSY \|\| g_tone_req == TONE_REQ_PERMIT\)\{ g_tone_req = TONE_REQ_NONE; g_tone_refused\+\+; return", t))
    if drops != 2:
        bad.append("a blocked busy beep / talk permit must be DROPPED at both dispatch gates (found %d drops, want 2)" % drops)
    st = re.search(r"static void tone_start\(.*?\n\}", t, re.S)
    if not st or "if(g_tone_over_voice ? tone_req_blocked(g_tone_over_voice) : tone_busy_blocked())" not in st.group(0):
        bad.append("tone_start must let ONLY the busy beep / talk permit (g_tone_over_voice) past the received-call block")
    for k, tn in (("BUSY", "TUNE_IDX_BUSY"), ("PERMIT", "TUNE_IDX_PERMIT")):
        if not re.search(r"case TONE_REQ_%s:\s+g_tone_over_voice = TONE_REQ_%s; tone_play\(%s\); g_tone_over_voice = 0u; break;" % (k, k, tn), t):
            bad.append("the %s tone must set g_tone_over_voice around its own tone_play only" % k.lower())
    if rb and not re.search(r"if\(k == TONE_REQ_PERMIT\) return g_tx_active \|\| \(g_muted && tone_rx_call_active\(\)\);",
                            re.sub(r"#else.*?#endif", "", rb.group(1), flags=re.S)):
        bad.append("tone_req_blocked(): the talk permit may sound through a MUTED received call (B3: never unmute into a call)")
    # ★ #38 A1 (2026-11-21) "a call is up" for the tones is the age of the LAST SLOT EVENT, stamped at the event — never a private
    # sampler of g_ctl_7f advanced only when a tone asks (it read a long-ended call as live for 500 ms: the permit dropped)
    ta = re.search(r"static int tone_rx_call_active\(void\)\s*\{(.*?)\n\}", t, re.S)
    tal = re.sub(r"#else.*?#endif", "", re.sub(r"/\*.*?\*/", "", ta.group(1), flags=re.S), flags=re.S) if ta else ""
    if not re.search(r"return radio_rx_sync_within\(TONE_CALL_QUIET_MS\);", tal) or re.search(r"\bg_ctl_7f\b", tal):
        bad.append("tone_rx_call_active(): not the event-stamped slot age (radio_rx_sync_within) — a private sampler of g_ctl_7f reads "
                   "a long-ended call as live for 500 ms and drops the talk permit")
    for b in bad:
        print("local tone: B2 busy beep: " + b)
    return 1 if bad else 0


BEEP = fwsrc.path("beep.inc.c")


def check_boot_arm_hold():
    """#48 (2026-11-22) no tone starts before the boot arm's first verdict, nor while an arm is queued: a tone's hw_unmute()
    converges the engine shadow, and the boot chime's sent the receive front into the SCT AHEAD of the cold entry's AMBE load
    (stock's converge stops at VOCODER_SEL until the load echoes). Rules: (1) tone_req_blocked() returns 1 for EVERY kind while
    !g_boot_arm_done || g_boot_arm_pending, before any per-kind rule; (2) boot_arm_service() sets g_boot_arm_done at every end
    of the first attempt (SCT dead, not ready, the FAILED verdict, the ok verdict after the FM switch); (3) main() sets it when
    no boot arm is queued."""
    bad = []
    strip = lambda x: re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", x, flags=re.S))
    t = strip(open(TONES).read())
    rb = re.search(r"static int tone_req_blocked\(uint8_t k\)\{(.*?)\n\}", t, re.S)
    first = rb.group(1).strip().splitlines()[0].strip() if rb and rb.group(1).strip() else ""
    if first != "if(!g_boot_arm_done || g_boot_arm_pending) return 1;":
        bad.append("tone_req_blocked(): a tone may start before the boot arm's verdict or while an arm is queued — its "
                   "hw_unmute() converges the receive front ahead of the AMBE load")
    md = strip(open(fwsrc.path("mode_dmr.inc.c")).read())
    i = md.find("static void boot_arm_service(void)\n{")
    ba = md[i:md.find("\n}\n", i) + 2] if i >= 0 else ""
    for anchor, what in (('"SCT FAILED - POWER CYCLE"', "the SCT-dead give-up"), ('"SCT NOT READY - NOT ARMED"', "the not-ready give-up"),
                         ("plog_add(PLOG_ARM, 0,", "the FAILED verdict"), ("boot_arm_fm_done(1);", "the ok verdict")):
        k = ba.find(anchor)
        if k < 0:
            bad.append("boot_arm_service(): %s not found" % what); continue
        j = ba.find("return;", k)
        if "g_boot_arm_done = 1u;" not in ba[k:j if j >= 0 else len(ba)]:
            bad.append("boot_arm_service(): %s does not set g_boot_arm_done — every tone waits for good" % what)
    if "if(!g_boot_arm_pending) g_boot_arm_done = 1u;" not in strip(open(fwsrc.path("main.c")).read()):
        bad.append("main.c: a boot with no boot arm queued never releases the tones")
    for b in bad:
        print("  " + b)
    return 1 if bad else 0


def check_beep_hw():
    """★ #274 (2026-10-05) THE BEEP IS STOCK'S MCU PWM, NOT THE SCT — and its hardware set-up is stock's, byte for byte.

    Stock's key beep never reaches the SCT (oracle capture: 0 HPI field-0x1f writes across audible key beeps); it is
    TIMER3 CH3 PWM on PB9 sampled by the TIMER4 interrupt (D878 beep_start(0xff,0) / beep_tick / ISR 0x08010000).
    Rules: TIMER3 ARR 0xFF, PSC 0, CH3 PWM1 + compare shadow (CHCTL1 0x7800); TIMER4 PSC 9 (12 MHz); PB9 alternate
    function (0xB) to play and analog (0x0) to stop; the ISR never touches the pin mode (GPIOB_CTL1 is a shared RMW
    register); and tones.inc.c plays through beep_play/beep_stop and never sends LOCAL_TONE again."""
    strip = lambda t: re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", t, flags=re.S))
    b = strip(open(BEEP, encoding="utf-8", errors="replace").read())
    t = strip(open(TONES, encoding="utf-8", errors="replace").read())
    bad = []
    need = [
        (r"BEEP_TIM_CAR\(BEEP_T3\)\s*=\s*0xFFu;", "TIMER3 ARR must be stock's 0xFF (469 kHz carrier)"),
        (r"BEEP_TIM_PSC\(BEEP_T3\)\s*=\s*0;", "TIMER3 PSC must be stock's 0"),
        (r"BEEP_TIM_CHCTL1\(BEEP_T3\)\s*=\s*\(BEEP_TIM_CHCTL1\(BEEP_T3\)\s*&\s*0x00FFu\)\s*\|\s*0x7800u;",
         "TIMER3 CH3 must be stock's PWM1 + compare shadow (0x7800)"),
        (r"BEEP_TIM_PSC\(BEEP_T4\)\s*=\s*9u;", "TIMER4 PSC must be stock's 9 (12 MHz sample clock)"),
        (r"#define\s+BEEP_PB9_AF_PP\s+0xBu", "PB9 play mode must be stock's alternate push-pull (0xB)"),
        (r"#define\s+BEEP_PB9_ANALOG\s+0x0u", "PB9 idle mode must be stock's analog (0x0)"),
        (r"void\s+TIMER4_IRQHandler\s*\(void\)", "the TIMER4 sample interrupt must exist (it overrides the weak vector)"),
    ]
    for pat, why in need:
        if not re.search(pat, b):
            bad.append(why)
    isr = re.search(r"void\s+TIMER4_IRQHandler\s*\(void\)\s*\{.*?\n\}", b, re.S)
    if isr and "beep_pb9_mode" in isr.group(0):
        bad.append("the ISR must NOT switch PB9's pin mode (GPIOB_CTL1 is a read-modify-write shared with the LCD lines)")
    stop = re.search(r"static void beep_stop\(void\)\s*\{.*?\n\}", b, re.S)
    if not stop or "beep_pb9_mode(BEEP_PB9_ANALOG)" not in stop.group(0):
        bad.append("beep_stop must return PB9 to analog (stock's end-of-sound state)")
    if re.search(r"\bsct_local_tone\s*\(\s*g_tone_notes", t) or re.search(r"\bsct_local_tone\s*\([^)]*,\s*1\s*\)", t):
        bad.append("tones.inc.c plays through LOCAL_TONE again — stock's key beep does not use the SCT; it is never heard")
    # ★ #274 the readiness test: a tone waits for the SCT APP (g_sct_boot_status), never the sct_boot() latch
    # g_sct_loaded — a standalone power-up never sets the latch, so testing it silenced every tone off the bench.
    rdy = re.search(r"static int tone_sct_ready\(void\)\s*\{(.*?)\}", t, re.S)
    if not rdy or "g_sct_boot_status" not in rdy.group(1) or re.search(r"\bg_sct_loaded\b", rdy.group(1)):
        bad.append("tone_sct_ready() must test g_sct_boot_status (the SCT app), not the g_sct_loaded latch")
    for fn in ("tone_sct_work", "tone_poll_locked"):
        body = re.search(r"static (?:int|void) " + fn + r"\(void\)\s*\{(.*?)\n\}", t, re.S)
        if not body or re.search(r"!\s*g_sct_loaded\s*\|\|\s*tone_busy_blocked", body.group(1)):
            bad.append(fn + "() gates a tone START on the g_sct_loaded latch (never set on a standalone boot)")
        # ★ #314 the #270 CLOSE gates too: a tone left sounding must be closed on any booted radio, not only a bench one
        if body and re.search(r"\bg_sct_loaded\b", re.sub(r"/\*.*?\*/", "", body.group(1), flags=re.S)):
            bad.append(fn + "() gates on the g_sct_loaded latch (a CLOSE included) — standalone radios never set it")
    # ★ #274 the key click is capped at the knob's 15 % (operator 2026-10-05); other tunes follow the knob
    if not re.search(r"#define\s+TONE_KEY_MAX_PCT\s+15u", t) or not re.search(
            r"if\(seq == TUNE_KEY && pct > TONE_KEY_MAX_PCT\) pct = TONE_KEY_MAX_PCT;\s*beep_play\(seq, n, hw_vol_level\(pct\)\)", t):
        bad.append("the key click must be capped at TONE_KEY_MAX_PCT (15 %) of the volume knob, right before beep_play")
    if "beep_play(" not in t or "beep_stop()" not in t:
        bad.append("tones.inc.c must play through beep_play() and stop through beep_stop()")
    for x in bad:
        print("local tone: PWM beep " + x)
    return 1 if bad else 0


def _or_const(expr):
    """A C constant expression of literals joined by `|` (parens and u-suffixes allowed) -> int, else None. No eval."""
    terms = expr.replace("(", " ").replace(")", " ").split("|")
    v = 0
    for t in terms:
        m = re.fullmatch(r"\s*(0[xX][0-9a-fA-F]+|\d+)[uU]?\s*", t)
        if not m:
            return None
        v |= int(m.group(1), 0)
    return v & 0xFF


def check_desc0_law():
    """★ #323 G-1 (2026-11-04) desc[0]'s LAW, not just its class. decode_stock() files desc[0] as FLAGS, and parse_ours()
    files ANY expression mentioning 0x80/0x7F as FLAGS — so an INVERTED byte (on ? 0x80 : 0xFF) passed. Stock local_tone_desc
    builds desc[0] = (p0 ? 0x7F : 0) | (p1 ? 0x80 : 0): `movs r7,#0 ; cbz r5 ; movs r7,#0x7f ; cbz r6 ; orr r7,#0x80`
    (verified here byte-for-byte). Ours: the d[1] expression's two arms for on = 1 / on = 0 must follow that law with
    p0 = on (level follows the request) and p1 = 1 (the gate bit always set — the reading the existing "gate bit dropped"
    case already encodes). ⓘ NOT traced: which p0/p1 stock's own callers pass through sct_cmd_dispatch."""
    blob = open(BIN, "rb").read()
    off = (ELF_VA - 0x10000) - APP_BASE
    want = {0x0a: bytes.fromhex("0027"), 0x0e: bytes.fromhex("7f27"), 0x12: bytes.fromhex("47f08007")}
    for rel, b in want.items():
        if blob[off + rel: off + rel + len(b)] != b:
            print("local tone: G-1 stock desc[0] structure not where expected (+%#x: want %s, got %s)"
                  % (rel, b.hex(), blob[off + rel: off + rel + len(b)].hex()))
            return 1
    txt = re.sub(r"/\*.*?\*/", " ", open(SRC).read(), flags=re.S)
    m = re.search(r"d\[\s*1\s*\]\s*=\s*\(uint8_t\)\(\s*on\s*\?\s*(.+?)\s*:\s*(.+?)\s*\);", txt)
    got = (_or_const(m.group(1)), _or_const(m.group(2))) if m else (None, None)
    law = lambda p0, p1: (0x7F if p0 else 0) | (0x80 if p1 else 0)
    if got != (law(1, 1), law(0, 1)):
        print("local tone: G-1 desc[0] is on=%s off=%s; stock's law (p0=on, p1=1) gives on=0x%02x off=0x%02x "
              "(d[1] must be `(uint8_t)(on ? <consts> : <consts>)`)"
              % (got[0] if got[0] is None else "0x%02x" % got[0], got[1] if got[1] is None else "0x%02x" % got[1],
                 law(1, 1), law(0, 1)))
        return 1
    return 0


def main():
    if check_desc0_law():
        return 1
    stock, ours = decode_stock(), parse_ours()
    names = {FREQ_HI: "freq>>8", FREQ_LO: "freq&0xff", FLAGS: "level|gate"}
    bad = []
    for off in sorted(set(stock) | set(ours)):
        s, o = stock.get(off), ours.get(off)
        if s != o:
            bad.append((off, s, o))
    if bad:
        print("LOCAL_TONE descriptor DIFFERS from D878 stock (local_tone_desc):")
        for off, s, o in bad:
            f = lambda v: "-- (not written)" if v is None else (names.get(v) or "0x%02x" % v)
            print("   desc[%2d]  stock=%-16s ours=%s" % (off, f(s), f(o)))
        print("   fix firmware/monitor/src/radio/sct.inc.c:sct_local_tone(), or re-derive from the image.")
        return 1
    rc = check_tone_volume()
    if rc:
        return rc
    rc = check_tone_type()
    if rc:
        return rc
    rc = check_tone_amp()
    if rc:
        return rc
    rc = check_beep_hw()
    if rc:
        return rc
    rc = check_tone_restore()
    if rc:
        return rc
    rc = check_busy_beep()
    if rc:
        return rc
    rc = check_boot_arm_hold()
    if rc:
        return rc
    print("local tone: descriptor matches D878 stock (%d fields: %s); loudness rides the volume "
          "setting; wire type is per-mode via hw_wire_type (never a constant); a tone re-mutes only "
          "if no other writer touched the output; the busy beep alone talks over a call, never through a mute (B2); "
          "no tone before the boot arm's verdict"
          % (len(stock), ", ".join("desc[%d]" % o for o in sorted(stock))))
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — the descriptor drifting off local_tone_desc."""
    import gateproof
    from gateproof import fw, code_mutant          # code-anchored mutants (comments never anchor an injection)
    md = fw("mode_dmr.inc.c")
    return gateproof.prove(__file__, [
        ("the tone written LITTLE-endian instead of big", "sct.inc.c",
         "d[2]  = (uint8_t)(hz >> 8); d[3] = (uint8_t)hz;",
         "d[2]  = (uint8_t)hz; d[3] = (uint8_t)(hz >> 8);"),
        ("a descriptor level byte changed", "sct.inc.c",
         "d[10] = 0x20; d[11] = 0x20;", "d[10] = 0x20; d[11] = 0x30;"),
        ("the gate bit dropped from desc[0]", "sct.inc.c",
         "d[1]  = (uint8_t)(on ? (0x7Fu | 0x80u) : 0x80u);",
         "d[1]  = (uint8_t)(on ? 0x7Fu : 0x00u);"),
        ("desc[0] INVERTED (on <-> off)", "sct.inc.c",
         "d[1]  = (uint8_t)(on ? (0x7Fu | 0x80u) : 0x80u);",
         "d[1]  = (uint8_t)(on ? 0x80u : (0x7Fu | 0x80u));"),
        ("the duration byte cleared", "sct.inc.c",
         "d[14] = 0xFF;", "d[14] = 0x7F;"),
        ("not opened for a tone", "audio.inc.c",
         "pin_pa7_audio(carrier || g_tone_amp);", "pin_pa7_audio(carrier);"),
        ("raised for a tone (stock beeps with PE3 LOW)", "audio.inc.c",
         "    pin_pe3_amp(carrier);    ", "    pin_pe3_amp(carrier || g_tone_amp);    "),
        ("tone_start no longer opens the amp", "tones.inc.c",
         "g_tone_amp = 1u; stock_indicator_update(1, radio_rx_call_active(), 0);", "stock_indicator_update(1, radio_rx_call_active(), 0);"),
        ("TIMER3 carrier ARR changed (the retired 868 'bias' 427)", "beep.inc.c",
         "BEEP_TIM_CAR(BEEP_T3)     = 0xFFu;", "BEEP_TIM_CAR(BEEP_T3)     = 0x01ABu;"),
        ("TIMER4 sample clock prescaler changed", "beep.inc.c",
         "BEEP_TIM_PSC(BEEP_T4)     = 9u;", "BEEP_TIM_PSC(BEEP_T4)     = 0u;"),
        ("the ISR switches PB9's pin mode", "beep.inc.c",
         "    g_beep_isr++;", "    g_beep_isr++; beep_pb9_mode(BEEP_PB9_AF_PP);"),
        ("beep_stop leaves PB9 driven", "beep.inc.c",
         "    g_beep.done = 1;\n    beep_pb9_mode(BEEP_PB9_ANALOG);", "    g_beep.done = 1;"),
        ("tones routed back through the SCT's LOCAL_TONE", "tones.inc.c",
         "    beep_play(seq, n, hw_vol_level(pct));", "    sct_local_tone(g_tone_notes[seq[0].note].hz, 1);"),
        ("tone readiness tests the sct_boot() latch (silent on every standalone boot)", "tones.inc.c",
         "static int tone_sct_ready(void){ return g_sct_boot_status == 0x01 || g_sct_boot_status == 0x0a; }",
         "static int tone_sct_ready(void){ return g_sct_loaded != 0; }"),
        ("tone_poll_locked gates the start on the latch again", "tones.inc.c",
         "    if(!tone_sct_ready() || tone_req_blocked(g_tone_req)){\n",
         "    if(!g_sct_loaded || tone_req_blocked(g_tone_req)){\n"),
        ("B2 the busy beep sounds through a muted call", "tones.inc.c",
         "    if(k == TONE_REQ_BUSY) return g_tx_active || g_muted;", "    if(k == TONE_REQ_BUSY) return g_tx_active;"),
        ("B2 a blocked busy beep is queued, not dropped", "tones.inc.c",
         "        if(g_tone_req == TONE_REQ_BUSY || g_tone_req == TONE_REQ_PERMIT){ g_tone_req = TONE_REQ_NONE; g_tone_refused++; return; }",
         ""),
        ("B2 every tone talks over a received call", "tones.inc.c",
         "if(g_tone_over_voice ? tone_req_blocked(g_tone_over_voice) : tone_busy_blocked())", "if(tone_req_blocked(TONE_REQ_BUSY))"),
        ("the tone call test samples the slot counter again", "tones.inc.c",
         "    return radio_rx_sync_within(TONE_CALL_QUIET_MS);\n#else",
         "    { static uint32_t s0; if(g_ctl_7f != s0){ s0 = g_ctl_7f; return 1; } } return 0;\n#else"),
        ("the tone call test ignores the slot age", "tones.inc.c",
         "    return radio_rx_sync_within(TONE_CALL_QUIET_MS);\n#else", "    return 0;\n#else"),
        ("B3 the talk permit sounds through a muted received call", "tones.inc.c",
         "    if(k == TONE_REQ_PERMIT) return g_tx_active || (g_muted && tone_rx_call_active());",
         "    if(k == TONE_REQ_PERMIT) return g_tx_active;"),
        ("the close in tone_sct_work tests the latch again", "tones.inc.c",
         "    if(tone_sct_ready() && tone_gate_due()) return 1;", "    if(g_sct_loaded && tone_gate_due()) return 1;"),
        ("the close in tone_poll_locked tests the latch again", "tones.inc.c",
         "    uint8_t d = tone_sct_ready() ? tone_gate_due() : 0u;", "    uint8_t d = g_sct_loaded ? tone_gate_due() : 0u;"),
        ("key click not capped (plays at full knob level)", "tones.inc.c",
         "    if(seq == TUNE_KEY && pct > TONE_KEY_MAX_PCT) pct = TONE_KEY_MAX_PCT;\n", ""),
        ("key cap raised above 15 %", "tones.inc.c",
         "#define TONE_KEY_MAX_PCT 15u", "#define TONE_KEY_MAX_PCT 50u"),
        ("tone_stop leaves the amp open", "tones.inc.c",
         "if(g_tone_amp){ g_tone_amp = 0u; stock_indicator_update(1, radio_rx_call_active(), 0); }", ""),
        ("tone_stop re-mutes unconditionally (the FM boot silence)", "tones.inc.c",
         "if(g_out_writes == g_tone_out_writes) hw_mute(); else g_tone_remute_yielded++;", "hw_mute();"),
        ("tone_start snapshots the counter BEFORE its own unmute", "tones.inc.c",
         "    if(g_muted) hw_unmute();\n    g_tone_out_writes = g_out_writes;",
         "    g_tone_out_writes = g_out_writes;\n    if(g_muted) hw_unmute();"),
        ("the FM 0x10 unmute writes g_muted behind the counter again", "mode_fm.inc.c",
         "                hw_hpl_unmute_locked();                                                  /* sct_audio_out_gate(1)",
         "                g_muted = 0; hw_out_refresh(); hw_converge_locked();   /* sct_audio_out_gate(1)"),
        ("a tone starts before the boot arm's verdict", "tones.inc.c",
         "    if(!g_boot_arm_done || g_boot_arm_pending) return 1;\n", ""),
        ("the tone hold only while an arm is queued", "tones.inc.c",
         "    if(!g_boot_arm_done || g_boot_arm_pending) return 1;", "    if(g_boot_arm_pending) return 1;"),
        ("the tone hold only until the arm starts", "tones.inc.c",
         "    if(!g_boot_arm_done || g_boot_arm_pending) return 1;", "    if(!g_boot_arm_done) return 1;"),
        ("the tone hold commented out", "tones.inc.c",
         "    if(!g_boot_arm_done || g_boot_arm_pending) return 1;", "    // if(!g_boot_arm_done || g_boot_arm_pending) return 1;"),
        ("the ok verdict never releases the tones", "mode_dmr.inc.c",
         md, code_mutant(md, r"boot_arm_fm_done\(1\);\s*(?P<x>g_boot_arm_done = 1u;)", "")),
        ("the failed verdict never releases them", "mode_dmr.inc.c",
         md, code_mutant(md, r"boot_arm_fm_done\(0\);\s*\}\s*(?P<x>g_boot_arm_done = 1u;)", "")),
        ("the SCT-dead give-up never releases them", "mode_dmr.inc.c",
         md, code_mutant(md, r'"SCT FAILED - POWER CYCLE"\);\s*boot_arm_fm_done\(0\);\s*(?P<x>g_boot_arm_done = 1u;)', "")),
        ("the not-ready give-up never releases them", "mode_dmr.inc.c",
         md, code_mutant(md, r'"SCT NOT READY - NOT ARMED"\);\s*boot_arm_fm_done\(0\);\s*(?P<x>g_boot_arm_done = 1u;)', "")),
        ("a boot with no arm never releases them", "main.c",
         "    if(!g_boot_arm_pending) g_boot_arm_done = 1u;", ""),
        ("an engine unmute stops bumping the counter", "engine.inc.c",
         "static void hw_hpl_unmute_locked(void){ g_muted = 0; g_out_writes++;",
         "static void hw_hpl_unmute_locked(void){ g_muted = 0;"),
    ])


if __name__ == "__main__":
    private_ref.need(BIN)
    sys.exit(selftest() if "--selftest" in sys.argv else main())
