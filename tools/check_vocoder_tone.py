#!/usr/bin/env python3
"""check_vocoder_tone — gate our VOCODER_TONE (0x08) descriptor against the D878 stock builder.

WHY THIS EXISTS. sct_vocoder_tone() in firmware/monitor/src/radio/sct.inc.c is the transmitted half of the
roger beep (#53): it makes the SCT's ENCODER emit a tone frame, so the far end hears it. Its three
payload bytes are hardware constants taken from another binary plus the CT3258 packet-interface
spec, and CLAUDE.md is explicit that such a table ships with its own gate so a drift back to a
guessed value cannot be flashed (the check_rf_init.py / check_local_tone.py pattern).

It matters more than most because THIS ONE HAS NEVER BEEN HEARD. No radio has transmitted it. The
bytes being stock's own bytes is the entire evidence we have, so the thing that keeps them stock's
own is the only thing standing between "designed from the image" and "typed from memory".

HOW. Three independent anchors are decoded straight out of d878uv_v400_stock_raw.bin:
  1. the SENDER   sct_vocoder_tone  @flash 0x080863d4 -- proves the wire TYPE is a hardcoded 0x00
                                                         and the FIELD id is 0x08;
  2. the BUILDER  (unnamed)         @flash 0x0808c68e -- proves the amplitude byte is 0xF6 at
                                                         descriptor offset 2, and that the config
                                                         byte is two 1-bit flags at bits 0 and 1;
  3. the CALLERS  @flash 0x08069b14 (on) / 0x08069ac0 (off) -- prove stock's ON config is 0x03,
                                                         i.e. gate SET **and direction = far end**.
Anchor 3 is the load-bearing one: bit 1 is what makes the tone leave the radio. A build that dropped
it would still key, still ACK, and still be silent at the far end -- the exact failure no host test
can see. Then our C is parsed and required to agree.

The single-tone RANGE (Tone Data 0x05..0x7A) is not in the image -- stock only ever sends DTMF codes
0x80+ -- so it is gated against capture_legend.json instead, which is where CLAUDE.md says device
semantics live once and only once.

THE D878 ANCHOR, stated because this project has shipped another radio's constants before now:
    flash VA = Ghidra ELF VA - 0x10000 (CODE only);  file offset = flash VA - 0x08004000.
Every address below is a FLASH VA. Each site's opening bytes are verified before anything is
decoded, so a wrong address fails loudly instead of decoding whatever happens to live there.
"""
import os, re, sys, json
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE = os.path.dirname(os.path.abspath(__file__))
BIN  = private_ref.D878_IMAGE
MON  = fwsrc.MON
SCT  = fwsrc.path("sct.inc.c")
ENG  = fwsrc.path("engine.inc.c")
DMR  = fwsrc.path("mode_dmr.inc.c")
DTM  = fwsrc.path("dtmf.inc.c")
TON  = fwsrc.path("tones.inc.c")
AUD  = fwsrc.path("audio.inc.c")
LEG  = os.path.join(HERE, "capture_legend.json")

APP_BASE = 0x08004000
SENDER, BUILDER, ON_SITE, OFF_FN = 0x080863d4, 0x0808c68e, 0x08069b14, 0x08069ac0
PLAY = 0x08069ad0          # ★ #118 vocoder_tone_play: stock's key-id -> DTMF index map

err = []


def need(cond, msg):
    if not cond:
        err.append(msg)
    return cond


def rd(blob, va, n):
    o = va - APP_BASE
    return blob[o:o + n]


# ---------------------------------------------------------------- stock, anchor 1: the sender
def stock_sender(blob):
    """-> (wire_type, field_id) that stock uses for VOCODER_TONE."""
    b = rd(blob, SENDER, 0x1c)
    if not need(b[:4] == bytes.fromhex("10b50446"),
                "sender: prologue MISMATCH at flash %#x (got %s, want 10b50446 = push{r4,lr};mov r4,r0)."
                "        Wrong address or wrong binary." % (SENDER, b[:4].hex())):
        return None, None
    # movs r0,#imm ; bl <set_type>      then      mov r1,r4 ; movs r0,#imm ; bl <queue_field>
    ty  = fid = None
    i = 4
    while i < len(b) - 4:
        hw = int.from_bytes(b[i:i + 2], "little")
        if (hw & 0xff00) == 0x2000:                          # movs r0,#imm8
            imm = hw & 0xff
            nxt = int.from_bytes(b[i + 2:i + 4], "little")
            if (nxt & 0xf800) == 0xf000:                     # immediately followed by a bl
                if ty is None:
                    ty = imm                                 # first  bl after movs r0 = set_type
                elif fid is None:
                    fid = imm                                # second bl after movs r0 = queue_field
            i += 2
            continue
        i += 2
    return ty, fid


# ---------------------------------------------------------------- stock, anchor 2: the builder
def stock_builder(blob):
    """-> (amplitude_byte_at_offset_2, set(bfi bit positions in the config byte))."""
    b = rd(blob, BUILDER, 0x3a)
    if not need(b[:6] == bytes.fromhex("7cb50446 0e46".replace(" ", "")),
                "builder: prologue MISMATCH at flash %#x (got %s, want 7cb504460e46)."
                % (BUILDER, b[:6].hex())):
        return None, set()
    bits, amp, i = set(), None, 0
    while i < len(b) - 4:
        w = int.from_bytes(b[i:i + 4], "little")
        hw = w & 0xffff
        hw2 = w >> 16
        # BFI rd,rn,#lsb,#width  ->  f36x xxxx ; lsb = (imm3<<2)|imm2
        if (hw & 0xfff0) == 0xf360:
            lsb = ((hw2 >> 12) & 0x7) << 2 | ((hw2 >> 6) & 0x3)
            bits.add(lsb)
            i += 4
            continue
        # movs r0,#imm8 followed by strb.w r0,[sp,#imm12]  ->  the amplitude constant
        if (hw & 0xff00) == 0x2000 and hw2 == 0xf88d:
            imm12 = int.from_bytes(b[i + 4:i + 6], "little") & 0xfff
            if imm12 == 2:
                amp = hw & 0xff
            i += 2
            continue
        i += 2
    return amp, bits


# ------------------------------------------------- stock, anchor 4 (#118): the DTMF index map
def stock_dtmf_indices(blob):
    """-> the set of DTMF indices stock's key map can produce.

    WHY ONLY THE SET. Stock maps its own KEYPAD SCAN IDS, and we have never independently identified
    which physical key carries which id -- so the image cannot tell us that index 0 is the character
    "0". What it CAN tell us, and does, is that the map is onto exactly sixteen distinct indices:
    that is a keypad, it matches Table 1-13's sixteen DTMF codes, and a misread of the bitfields
    would not produce it. The CHARACTERS come from the vendor table via capture_legend.json, which
    is where CLAUDE.md says device semantics live once. Claiming more from the image than this would
    be exactly the over-reach the 878-is-the-spec rule exists to stop."""
    b = rd(blob, PLAY, 0x4a)
    if not need(b[:4] == bytes.fromhex("10b50446"),
                "dtmf map: prologue MISMATCH at flash %#x (got %s, want 10b50446). Wrong address or\n"
                "        wrong binary -- decoding would return whatever happens to live there."
                % (PLAY, b[:4].hex())):
        return set()
    idx = set()
    i = 0
    while i < len(b) - 2:
        hw = int.from_bytes(b[i:i + 2], "little")
        if (hw & 0xff00) == 0x2400:                  # movs r4,#imm8 -- a literal index
            idx.add(hw & 0xff)
        if hw == 0x1e60:                             # subs r0,r4,#1 -- the 1..10 -> 0..9 arm
            idx |= set(range(0, 10))
        if hw == 0xf104 and int.from_bytes(b[i + 2:i + 4], "little") == 0x0080:
            break                                    # add.w r0,r4,#0x80 -- end of the map
        i += 2
    need(0x80 not in idx, "dtmf map: decode ran past the map at flash %#x." % PLAY)
    return idx


# ---------------------------------------------------------------- stock, anchor 3: the callers
def stock_callers(blob):
    """-> (on_config_byte, off_config_byte) as stock's two call sites build them."""
    on = rd(blob, ON_SITE, 0x14)
    if not need(on[:4] == bytes.fromhex("04f18000"),
                "on-site: MISMATCH at flash %#x (got %s, want 04f18000 = add.w r0,r4,#0x80)."
                % (ON_SITE, on[:4].hex())):
        return None, None
    # ... mov r2,r4 ; movs r2,#1 ; mov r1,r2 ; movs r0,#12 ; bl enqueue
    # arg1 (p2 -> config bit0) and arg2 (p3 -> config bit1) are both the immediate 1 here.
    p2 = p3 = None
    if on[8:14] == bytes.fromhex("012211460c20"):            # movs r2,#1 ; mov r1,r2 ; movs r0,#12
        p2 = p3 = 1
    need(p2 is not None,
         "on-site: could not decode the two flag arguments at flash %#x (bytes %s). The ON descriptor's\n"
         "         config byte is what carries the FAR-END direction bit -- decode it or the gate is blind."
         % (ON_SITE, on[8:14].hex()))
    off = rd(blob, OFF_FN, 0x10)
    need(off[:10] == bytes.fromhex("10b500231a4619460c20"),  # push;movs r3,#0;mov r2,r3;mov r1,r3;movs r0,#12
         "off-fn: MISMATCH at flash %#x (got %s) -- stock's OFF site should pass three zeros."
         % (OFF_FN, off[:10].hex()))
    on_cfg = None if p2 is None else ((p3 << 1) | p2)
    return on_cfg, 0x00


# ---------------------------------------------------------------- ours
def ours():
    s = open(SCT).read()
    # ★ #118: the descriptor moved into ONE builder shared by the single-tone and DTMF entry points.
    # Parse THAT, not either caller — the layout is what is gated, and pinning it to one caller would
    # go green the moment a second caller grew its own copy, which is the exact thing to prevent.
    m = re.search(r"static int sct_vtone_desc\(uint8_t tonedata, int on, const char \*who\)\s*\{(.*?)\n\}", s, re.S)
    if not need(m, "sct.inc.c: sct_vtone_desc() not found -- it is the ONE VOCODER_TONE descriptor\n"
                   "        builder. Renamed, removed, or a caller has grown its own copy?"):
        return {}
    body = m.group(1)
    # both entry points must go through it, and neither may build a descriptor of its own
    for fn, args in (("sct_vocoder_tone", r"uint16_t hz, int on"), ("sct_vocoder_dtmf", r"uint8_t idx, int on")):
        mm = re.search(r"static int " + fn + r"\(" + args + r"\)\s*\{(.*?)\n\}", s, re.S)
        if need(mm, "sct.inc.c: %s() not found." % fn):
            need(re.search(r"\bsct_vtone_desc\s*\(", mm.group(1)),
                 "sct.inc.c: %s() does not go through sct_vtone_desc(). A second copy of a gated\n"
                 "        hardware descriptor is a second thing to drift, and only one of them is pinned." % fn)
            need(not re.search(r"\bd\[\s*\d+\s*\]\s*=", mm.group(1)),
                 "sct.inc.c: %s() builds descriptor bytes of its own. There is ONE builder." % fn)
    o = {}
    for key, pat in (("id",  r"d\[0\]\s*=\s*(0x[0-9A-Fa-f]+)"),
                     ("amp", r"d\[3\]\s*=\s*(0x[0-9A-Fa-f]+)")):
        mm = re.search(pat, body)
        if need(mm, "sct.inc.c: could not read %s from sct_vtone_desc()." % key):
            o[key] = int(mm.group(1), 16)
    mm = re.search(r"d\[1\]\s*=\s*\(uint8_t\)\(on\s*\?\s*(0x[0-9A-Fa-f]+)u?\s*:\s*(0x[0-9A-Fa-f]+)u?\)", body)
    if need(mm, "sct.inc.c: could not read the d[1] config byte (the on/off + direction flags)."):
        o["cfg_on"], o["cfg_off"] = int(mm.group(1), 16), int(mm.group(2), 16)
    mm = re.search(r"uint8_t d\[(\d+)\]", body)
    if need(mm, "sct.inc.c: could not read the descriptor length."):
        o["len"] = int(mm.group(1))
    need(re.search(r"sct_send\(hw_wire_type\(0x08\)", body),
         "sct.inc.c: sct_vtone_desc() must send hw_wire_type(0x08), not a hardcoded type.")
    # the wire type our engine actually returns for 0x08
    e = open(ENG).read()
    need(re.search(r"if\s*\(\s*field\s*==\s*0x08u?\s*\)\s*return\s*0x00u?\s*;", e),
         "engine.inc.c: hw_wire_type() must map field 0x08 to type 0x00 -- stock's sender hardcodes it.")
    # the single-tone range, against the shared legend
    lo = re.search(r"td\s*<\s*(0x[0-9A-Fa-f]+)u?\)\s*td\s*=", s)
    hi = re.search(r"td\s*>\s*(0x[0-9A-Fa-f]+)u?\)\s*td\s*=", s)
    if need(lo and hi, "sct.inc.c: voctone_data() must clamp Tone Data to the single-tone range."):
        o["td_lo"], o["td_hi"] = int(lo.group(1), 16), int(hi.group(1), 16)
    return o


# ------------------------------------------------------------------ ours, #118: the DTMF digit map
def ours_dtmf():
    """-> the character->index map dtmf_idx() implements, read out of the C by evaluating its arms."""
    src = strip_comments(open(DTM).read())
    m = re.search(r"static uint8_t dtmf_idx\(char c\)\s*\{(.*?)\n\}", src, re.S)
    if not need(m, "dtmf.inc.c: dtmf_idx() not found -- it is the whole of the DTMF digit map."):
        return {}, None
    body = m.group(1)
    got = {}
    # ranges:  if (c >= 'X' && c <= 'Y') return (uint8_t)(BASE + (c - 'X'));   / return (uint8_t)(c - '0');
    for mm in re.finditer(r"c\s*>=\s*'(.)'\s*&&\s*c\s*<=\s*'(.)'\s*\)\s*return[^;]*?"
                          r"(?:(\d+)\s*\+\s*)?\(\s*c\s*-\s*'(.)'\s*\)", body):
        lo, hi, base, sub = mm.group(1), mm.group(2), int(mm.group(3) or 0), mm.group(4)
        need(sub == lo, "dtmf.inc.c: the '%s'..'%s' arm subtracts '%s', not its own low bound -- the\n"
                        "        whole range is shifted." % (lo, hi, sub))
        for ch in range(ord(lo), ord(hi) + 1):
            got[chr(ch)] = base + (ch - ord(lo))
    # singles:  if (c == 'X') return N;
    for mm in re.finditer(r"c\s*==\s*'(.)'\s*\)\s*return\s*(\d+)u?\s*;", body):
        got[mm.group(1)] = int(mm.group(2))
    # the reject value
    rej = re.search(r"return\s*(0x[0-9A-Fa-f]+)u?\s*;\s*$", body.strip())
    return got, (int(rej.group(1), 16) if rej else None)


def strip_comments(src):
    """Blank out C comments, keeping length and newlines so offsets and messages stay meaningful.

    WHY: the wiring checks below match CODE, and a commented-out call is UNWIRED. Without this, the
    fault injection "'My Over' unwired" -- which disables the call by wrapping it in /* */ -- sailed
    straight past, because the regex happily matched the call inside the comment. That is the
    text-matching-for-semantics trap this project has now hit in two different shapes; here the honest
    fix is to make the gate read what the compiler reads.
    String literals are respected so a "/*" inside one cannot start a comment."""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c == '"' or c == "'":                      # string / char literal: copy verbatim
            q = c; out.append(c); i += 1
            while i < n:
                out.append(src[i])
                if src[i] == '\\' and i + 1 < n:      # escape: copy the pair
                    i += 1
                    if i < n: out.append(src[i])
                elif src[i] == q:
                    i += 1; break
                i += 1
            continue
        if c == '/' and i + 1 < n and src[i+1] == '*':
            j = src.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append("".join('\n' if ch == '\n' else ' ' for ch in src[i:j]))
            i = j; continue
        if c == '/' and i + 1 < n and src[i+1] == '/':
            j = src.find('\n', i)
            j = n if j < 0 else j
            out.append(' ' * (j - i)); i = j; continue
        out.append(c); i += 1
    return "".join(out)


def body_of(code, name):
    """Brace-balanced body of `static <type> name(...)`, or None.

    ⓘ THIRD COPY. check_terminator_rx.py and check_bandplan.py carry the same helper (and their own
    strip_comments). Three copies of a PARSING UTILITY is untidy but is not the defect class PASS 4
    targets — these are not three sources of truth about the firmware, they are three copies of a
    brace counter, and collapsing them means touching three fault-injection-proven gates at once.
    Named here so the next person tidying the tools directory finds it deliberately, not by surprise."""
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


def check_wiring():
    """★ THE ENGINE-TESTED-WIRE-MISSING CHECK, re-aimed after the roger beep moved to the RX side.

    VOCODER_TONE is now a FACILITY, not a feature: #53 sounds its beep locally on both halves and
    transmits nothing. So the invariants worth pinning changed shape:
      (a) the sender must still have a live caller. A sender with no caller is invisible to every
          check we have bar the unused-symbol detector, and a facility kept "for later" is exactly
          the thing that rots. `sct vtone` is that caller and the bench's only way to exercise it.
      (b) the roger beep must NOT have gone back to transmitting. Re-adding a tone to the un-key
          path is a two-line change that nothing else would notice, and it re-imposes the 180-700 ms
          of extra key-down this design was chosen to avoid.
      (c) the two halves must stay on separate bits, and the RX half must be sampled from tone_poll
          UNCONDITIONALLY — an edge detector that only runs when nothing else is happening misses
          the edge, and the beep then simply never fires."""
    d = strip_comments(open(DMR).read())
    t = strip_comments(open(TON).read())
    c = strip_comments(open(SCT).read())

    # (a) the facility keeps a caller
    need(re.search(r'streq\(argv\[1\],\s*"vtone"\)', c) and re.search(r"\bsct_vocoder_tone\s*\(hz,\s*on\)", c),
         "sct.inc.c: the `sct vtone` diagnostic is gone, so sct_vocoder_tone() has no caller. Either\n"
         "        restore it or delete the sender -- a kept-for-later facility with no way to run it is\n"
         "        dead code that still passes every other check.")

    # (b) the un-key path must not transmit a tone again
    m = re.search(r"static void dmr_drv_tx_unkey\([^)]*\)\s*\{(.*?)\n\}", d, re.S)
    if need(m, "mode_dmr.inc.c: dmr_drv_tx_unkey() not found -- has the un-key path moved?"):
        body = m.group(1)
        need(not re.search(r"\bsct_vocoder_tone\s*\(", body),
             "mode_dmr.inc.c: dmr_drv_tx_unkey() calls sct_vocoder_tone() again.\n"
             "        The roger beep was deliberately moved OFF the air: the receiving radio sounds its\n"
             "        own cue, and airing one cost 180-700 ms of extra key-down on every over, on the\n"
             "        one path whose latency is already an open complaint. If this is intentional, change\n"
             "        this gate and say why -- do not just delete the check.")
        # ★ #53 (2026-10-05) the roger belongs to the VOICE over: background DATA overs share tx_unkey, and each one
        # played a roger (operator). tx_unkey only stamps the un-key; dmr_over queues the roger after tx_unkey.
        need(not re.search(r"\btone_roger\s*\(\s*\)\s*;", body) and re.search(r"\btone_unkey_note\s*\(\s*\)\s*;", body),
             "mode_dmr.inc.c: dmr_drv_tx_unkey() must stamp tone_unkey_note() and must NOT queue tone_roger() --\n"
             "        data overs share tx_unkey, so a roger there plays after every background burst.")
        ov = re.search(r"static void dmr_over\(engine_ctx \*c, const over_policy \*p\)\{([\s\S]*?)\n\}", d)
        # ★ #337 RF3 the roger is skipped for a REFUSED key (nothing aired): `if(keyed_ok) tone_roger();` is the same rule
        need(ov and re.search(r"DMR_DRIVER\.tx_unkey\(c\);\s*(?:if\s*\(\s*keyed_ok\s*\)\s*)?tone_roger\(\);", ov.group(1)),
             "mode_dmr.inc.c: dmr_over() must queue tone_roger() right after tx_unkey -- 'My Over' is dead.")

    # (c) two bits, and the RX edge is sampled unconditionally
    need(re.search(r"\btone_roger\s*\(void\)\s*\{[^}]*ROGER_MINE", t),
         "tones.inc.c: tone_roger() must gate on ROGER_MINE.")
    need(re.search(r"\btone_roger_rx\s*\(void\)[\s\S]{0,400}?ROGER_THEIRS", t),
         "tones.inc.c: tone_roger_rx() must gate on ROGER_THEIRS -- the two halves are separate bits and\n"
         "        collapsing them makes 'Their Over' beep at the wrong time or not at all.")
    need(re.search(r"g_roger_rx_own = \(uint8_t\)\(g_tx_active \|\| \(g_roger_unkey_ms && \(uint32_t\)\(k_ticks - g_roger_unkey_ms\) < ROGER_OWN_TAIL_MS\)\);", t)
         and re.search(r"if\(g_roger_rx_own\) g_roger_theirs_dropped\+\+;", t),
         "tones.inc.c: a received call that rose during/just after MY over must not fire the THEIR-over roger\n"
         "    (a tapped PTT played the roger twice on the sending radio)")
    # the stamp lives in ctlb_route_stamp() and ctlb_rx_route77 calls it for EVERY data burst, a bulk segment's included
    # (#138: the key bracket stands off the same stamp) — the call is anchored as written, not under its fault macro
    cbrx = open(fwsrc.path("ctl_burst_rx.inc.c")).read()
    need(re.search(r"static void ctlb_route_stamp\(void\)\s*\{[^}]*\bg_ctlb_route_tk = now;", cbrx)
         and re.search(r"static void ctlb_rx_route77\([^)]*\)\s*\{[^}]*?\n    if \(ctlb_classify\(b\[1\], 0\) != CTLB_C_OTHER\) ctlb_route_stamp\(\);", cbrx)
         and re.search(r"else if\(data\) g_roger_data_dropped\+\+;", t),
         "tones.inc.c: a received DATA over (a control burst arrived, ctlb_rx_route77 stamps g_ctlb_route_tk) must\n"
         "    not fire the THEIR-over roger (every background burst played it)")
    need(re.search(r"\btone_roger_rx\s*\(void\)[\s\S]{0,400}?radio_rx_call_active\s*\(\s*\)", t),
         "tones.inc.c: tone_roger_rx() must read radio_rx_call_active() -- that falling edge IS the\n"
         "        end-of-received-over signal and there is no other source for it.")
    mp = re.search(r"static void tone_poll\(void\)\s*\{(.*?)\n\}", t, re.S)
    if need(mp, "tones.inc.c: tone_poll() not found."):
        pb = mp.group(1)
        call = re.search(r"\btone_roger_rx\s*\(\s*\)\s*;", pb)
        if need(call, "tones.inc.c: tone_poll() never samples tone_roger_rx() -- the received-over edge is\n"
                      "        never observed, so 'Their Over' can never fire."):
            # #207 (2026-09-26): the early-out is tone_sct_work(), the no-bus "anything to SEND?" test.
            early = re.search(r"if\(!tone_sct_work\(\)\) return;", pb)
            if need(early, "tones.inc.c: tone_poll()'s early-out changed; this gate can no longer tell whether\n"
                           "        the edge is sampled before it."):
                need(call.start() < early.start(),
                     "tones.inc.c: tone_roger_rx() is called AFTER tone_poll()'s early-out, so the edge is\n"
                     "        only sampled when nothing is queued and nothing is playing. An edge detector\n"
                     "        that runs sometimes is not an edge detector: the falling edge will be missed\n"
                     "        whenever a tune happens to be playing, and the beep silently never happens.")
                # ★ #207: the bus is taken only AFTER the decision. Locking first stalled the PTT poll in
                # this loop for up to 8 s whenever a request was queued but blocked (bench-bisected).
                lock = re.search(r"\bk_mutex_lock\s*\(\s*&g_bus\s*\)", pb)
                if need(lock, "tones.inc.c: tone_poll() no longer takes g_bus for its SCT half."):
                    need(early.start() < lock.start(),
                         "tones.inc.c: tone_poll() takes g_bus BEFORE deciding there is anything to send.\n"
                         "        A queued-but-blocked tone then waits for the bus on EVERY idle pass, and the\n"
                         "        PTT poll in the same loop stalls for seconds (#207: poll-gap 8082 ms).")
    mw = re.search(r"static int tone_sct_work\(void\)\s*\{(.*?)\n\}", t, re.S)
    if need(mw, "tones.inc.c: tone_sct_work() not found -- the no-bus send decision."):
        wb = mw.group(1)
        need(not re.search(r"\bk_mutex_lock|\bsct_\w+\s*\(|\btone_(fire|stop|start|play)\s*\(", wb),
             "tones.inc.c: tone_sct_work() touches the bus or the SCT; it must read RAM state only.")
        # ★ B2 (2026-11-20) the block is per request now: tone_req_blocked(kind) — the busy beep's own rule, else
        # tone_busy_blocked(). Either name satisfies #207; tone_req_blocked must itself fall through to tone_busy_blocked().
        rq = re.search(r"static int tone_req_blocked\(uint8_t k\)\{(.*?)\n\}", t, re.S)
        need(re.search(r"\btone_busy_blocked\s*\(\s*\)", wb)
             or (re.search(r"\btone_req_blocked\s*\(\s*g_tone_req\s*\)", wb) and rq
                 and re.search(r"return\s+tone_busy_blocked\s*\(\s*\)\s*;", rq.group(1))),
             "tones.inc.c: tone_sct_work() no longer consults tone_busy_blocked() (directly, or through tone_req_blocked),\n"
             "        so a BLOCKED request reads as work and takes g_bus every pass.")
        need(re.search(r"\btone_note_due\s*\(\s*\)", wb),
             "tones.inc.c: tone_sct_work() does not use tone_note_due(), so a playing tune takes the bus\n"
             "        every pass instead of only when its next step is due.")


def legend_range():
    txt = json.load(open(LEG))["sct_fields"]["0x08"]["layout"]["byte2"]
    m = re.search(r"(0x[0-9A-Fa-f]+)-(0x[0-9A-Fa-f]+)\s*=\s*SINGLE TONE", txt)
    if not need(m, "capture_legend.json: field 0x08 byte2 no longer states the single-tone range."):
        return None, None
    return int(m.group(1), 16), int(m.group(2), 16)


def main():
    blob = open(BIN, "rb").read()
    ty, fid          = stock_sender(blob)
    amp, bits        = stock_builder(blob)
    on_cfg, off_cfg  = stock_callers(blob)
    o                = ours()
    lo, hi           = legend_range()
    check_wiring()

    if fid is not None:
        need(fid == 0x08, "stock queues field %#04x, not 0x08 -- the anchor is wrong." % fid)
    if ty is not None and "id" in o:
        need(ty == 0x00, "stock's sender sets wire type %#04x, not 0x00 -- update engine.inc.c." % ty)
    if "id" in o:
        need(o["id"] == 0x08, "ours sends field %#04x; stock sends 0x08." % o["id"])
    if amp is not None and "amp" in o:
        need(o["amp"] == amp,
             "AMPLITUDE byte differs: ours %#04x, stock's %#04x (CT3258 default -10 dB)." % (o["amp"], amp))
    if bits:
        need(bits == {0, 1},
             "stock's config byte sets bits %s; expected {0,1} (gate + direction)." % sorted(bits))
    if on_cfg is not None and "cfg_on" in o:
        need(o["cfg_on"] == on_cfg,
             "ON CONFIG differs: ours %#04x, stock's %#04x.\n"
             "        bit0 = tone on, bit1 = direction (1 = FAR END). Dropping bit1 makes the tone\n"
             "        NEAR-end only: the radio keys, the SCT ACKs, and the far end hears nothing."
             % (o["cfg_on"], on_cfg))
    if off_cfg is not None and "cfg_off" in o:
        need(o["cfg_off"] == off_cfg,
             "OFF CONFIG differs: ours %#04x, stock's %#04x." % (o["cfg_off"], off_cfg))
    if "len" in o:
        need(o["len"] == 4, "descriptor is %d bytes; field 0x08 is 4 (id + 3), per the legend." % o["len"])
    if lo is not None and "td_lo" in o:
        need((o["td_lo"], o["td_hi"]) == (lo, hi),
             "single-tone range differs: ours %#04x..%#04x, legend %#04x..%#04x."
             % (o["td_lo"], o["td_hi"], lo, hi))

    # ---- #118 THE DTMF DIGIT MAP. A wrong entry sends a repeater a command the operator never typed
    # -- silently, and correctly as far as every other check here is concerned.
    leg08 = json.load(open(LEG))["sct_fields"]["0x08"]
    chars = (leg08.get("dtmf_map") or {}).get("chars")
    need(chars, "capture_legend.json: sct_fields 0x08 has no dtmf_map.chars. The character order is a\n"
                "        DEVICE SEMANTIC and CLAUDE.md says those live in the legend, once.")
    if chars:
        need(len(chars) == 16 and len(set(chars)) == 16,
             "legend dtmf_map.chars must be 16 DISTINCT characters (Table 1-13 has 16 DTMF codes); got %r."
             % chars)
    ourmap, rej = ours_dtmf()
    if chars and ourmap:
        want = {c: i for i, c in enumerate(chars)}
        for c, i in want.items():
            need(ourmap.get(c) == i,
                 "dtmf_idx('%s') is %s, the legend says %d. Tone Data goes out as 0x80|index, so a\n"
                 "        wrong entry DIALS THE WRONG DIGIT on air with nothing else noticing."
                 % (c, ourmap.get(c), i))
        # lower case is ours, not the vendor's: allowed, but only as an ALIAS of the same index
        for c, i in ourmap.items():
            if c in want:
                continue
            need(c.upper() in want and want[c.upper()] == i,
                 "dtmf_idx maps '%s' to %d, which is not in the legend's table and is not an alias of\n"
                 "        its upper case. Every accepted character must be one of the 16 codes." % (c, i))
    need(rej == 0xFF,
         "dtmf_idx()'s fallback is %s, not 0xFF. STOCK FOLDS AN UNKNOWN KEY TO 15 ('#') and we must\n"
         "        NOT: stock is mapping a physical keypad, where the fallback is unreachable, while we\n"
         "        map a TYPED STRING, where it is one slip away. A typo would become a '#' on the air."
         % (hex(rej) if rej is not None else "unreadable"))
    # ...and the image's corroboration: stock's map is onto exactly the sixteen codes
    sidx = stock_dtmf_indices(blob)
    if sidx:
        need(sidx == set(range(16)),
             "stock's key-id map at flash %#x produces indices %s, not 0..15. Either the address is\n"
             "        wrong or the reading of Table 1-13 as a 16-key DTMF pad is wrong -- and that\n"
             "        reading is what the character order rests on." % (PLAY, sorted(sidx)))

    # ---- and the DTMF sender must have a live caller (the facility-rots check, #118's half)
    dt = strip_comments(open(DTM).read())
    # ⚠ NOT "does the name appear": dtmf_send_one calls it TWICE, so a check for the bare name is
    # satisfied by whichever call survives -- and it was, on the first run of this gate's own
    # injection. Pin the two edges by their DISTINCT arguments. (What makes the off edge
    # UNCONDITIONAL is behaviour, not text; dtmfhost drives all three early exits to prove it.)
    need(re.search(r"\bsct_vocoder_dtmf\s*\(\s*idx\s*,\s*1\s*\)", dt),
         "dtmf.inc.c never gates the DTMF tone ON with the digit's index. The DTMF entry point would\n"
         "        be a transmitted-tone facility with no caller -- the exact rot left behind once.")
    need(re.search(r"\bsct_vocoder_dtmf\s*\(\s*0\s*,\s*0\s*\)", dt),
         "dtmf.inc.c never gates the DTMF tone OFF. That is not a missing digit: it is a radio\n"
         "        TRANSMITTING A CONTINUOUS TONE until something else happens to clear it.")
    # ---- #116 the ANALOG half of the roger beep -------------------------------------------------
    # "Their Over" is fired from radio_rx_call_active()'s falling edge. That predicate was built on a
    # CHAN_D DELIVERY stamp, which analog FM RX never touches — so the operator could select the
    # feature, watch the menu show it, and get silence. Both predicates must read the ONE analog
    # accessor: the call-active one (the beep, the screen, the advert hold-off) and the tone BUSY one
    # (may a tone sound at all), or a beep plays over a received analog transmission.
    aud = strip_comments(open(AUD).read())
    need(re.search(r"static int analog_rx_open\(void\)", aud),
         "audio.inc.c: analog_rx_open() is gone. It is the ONE published answer to 'is the analog\n"
         "        squelch gate open', and two predicates depend on it having exactly one definition.")
    # ★ #331 (2026-10-15) THE ACCESSOR'S OWN LINE, not the whole file: audio.inc.c gained another `g_mode == MODE_ANALOG`
    # (sct_replay_init's 0x7a gate), the whole-file search went on passing, and the "!= MODE_DMR" mutant stopped being
    # caught — R-C5, a substring standing in for the token it was meant to check.
    acc = re.search(r"static int analog_rx_open\(void\)\s*\{([^}]*)\}", aud)
    need(acc and re.search(r"g_mode\s*==\s*MODE_ANALOG", acc.group(1)),
         "analog_rx_open() no longer insists on MODE_ANALOG. g_sq_state is only refreshed on\n"
         "        squelch_poll's analog branch, so outside that mode it is STALE — a `!= MODE_DMR`\n"
         "        test would report the last analog session's gate as a live call on an idle radio.")
    dmr_pred = body_of(strip_comments(open(DMR).read()), "radio_rx_call_active")
    need(dmr_pred and re.search(r"\banalog_rx_open\s*\(\s*\)", dmr_pred),
         "radio_rx_call_active() does not consult analog_rx_open(). 'Their Over' then NEVER FIRES on\n"
         "        an analog channel — selectable, shown in the menu, and silent.")
    ton2 = strip_comments(open(TON).read())
    tbusy = body_of(ton2, "tone_rx_call_active")
    need(tbusy and re.search(r"\banalog_rx_open\s*\(\s*\)", tbusy),
         "tone_rx_call_active() does not consult analog_rx_open(). It is built on the SCT's\n"
         "        SLOT_FOUND counter, which never advances on analog — so a key click or a notify beep\n"
         "        plays straight over a received analog transmission.")
    # neither may keep its own copy of the staleness rule
    for who, blob in (("radio_rx_call_active", dmr_pred or ""), ("tone_rx_call_active", tbusy or "")):
        need(not re.search(r"\bg_sq_state\b", blob),
             "%s reads g_sq_state directly instead of analog_rx_open(). That is a second copy of the\n"
             "        MODE_ANALOG staleness rule, and the copy is the one nobody re-reads." % who)

    need(re.search(r"if\s*\(\s*!\s*g_tx_active\s*\)", dt),
         "cmd_dtmf no longer refuses when no call is keyed. This command must NEVER key the PA:\n"
         "        a `dtmf` that keys is the same shape as the menu Pairing entry had to guard.")

    if err:
        print("check_vocoder_tone: %d PROBLEM(S)" % len(err))
        for e in err:
            print("  - %s" % e)
        return 1
    print("check_vocoder_tone: OK (field 0x08, type %#04x, cfg on %#04x / off %#04x, amp %#04x, "
          "tone data %#04x..%#04x)" % (ty, on_cfg, off_cfg, amp, o["td_lo"], o["td_hi"]))
    return 0


def selftest():
    """Fault injection via the shared gateproof harness. Each case reintroduces a fault that would
    make the transmitted roger beep silently WRONG on the air, where no host test can see it."""
    import gateproof
    return gateproof.prove(__file__, [
        # ★ THE ONE THAT MATTERS. Drop the direction bit and everything still looks healthy: the SCT
        # accepts the field, the ACK is clean, the local beep is unaffected -- and the far end hears
        # nothing at all, because a near-end tone never enters the encoder's output.
        ("the FAR-END direction bit dropped from the config byte", "sct.inc.c",
         "d[1] = (uint8_t)(on ? 0x03u : 0x00u);",
         "d[1] = (uint8_t)(on ? 0x01u : 0x00u);"),
        ("the tone left gated ON in the off descriptor", "sct.inc.c",
         "d[1] = (uint8_t)(on ? 0x03u : 0x00u);",
         "d[1] = (uint8_t)(on ? 0x03u : 0x01u);"),
        ("the amplitude byte drifted off stock's -10 dB", "sct.inc.c",
         "d[3] = 0xF6;", "d[3] = 0xFF;"),
        ("the wrong field id", "sct.inc.c",
         "d[0] = 0x08;", "d[0] = 0x1F;"),
        ("the descriptor length changed", "sct.inc.c",
         "uint8_t d[4];", "uint8_t d[5];"),
        ("a hardcoded wire type instead of hw_wire_type", "sct.inc.c",
         "sct_send(hw_wire_type(0x08), d, sizeof d);",
         "sct_send(0x05, d, sizeof d);"),
        ("field 0x08 no longer mapped to type 0x00 in the engine", "engine.inc.c",
         "    if(field == 0x08u) return 0x00u;\n", ""),
        ("the single-tone clamp widened past the vendor range", "sct.inc.c",
         "if(td > 0x7Au) td = 0x7Au;", "if(td > 0x8Fu) td = 0x8Fu;"),
        # --- the WIRING cases: every byte check above still passes under all of these.
        ("the facility lost its only caller (`sct vtone` removed)", "sct.inc.c",
         'streq(argv[1],"vtone")', 'streq(argv[1],"vtone_disabled")'),
        # ★ the regression that matters: putting the tone back on the air. Two lines, no other check
        # notices, and it re-imposes 180-700 ms of extra key-down on every over.
        ("the roger beep put back ON THE AIR in the un-key path", "mode_dmr.inc.c",
         "        uint8_t f[16]; int n = hw_burst_build(HW_OP_TERM, f);",
         "        (void)sct_vocoder_tone(1031u, 1);\n"
         "        uint8_t f[16]; int n = hw_burst_build(HW_OP_TERM, f);"),   # #337 D2-2: inside the g_dmr_tx_armed block
        ("'My Over' unwired from the un-key path", "mode_dmr.inc.c",
         "    tone_roger();", "    /* tone_roger(); */"),
        ("the roger moved back onto the shared un-key (every data burst rogers)", "mode_dmr.inc.c",
         "      tone_unkey_note();", "      tone_unkey_note(); tone_roger();"),
        ("a received DATA over fires the THEIR-over roger", "tones.inc.c",
         "        else if(data) g_roger_data_dropped++;\n", ""),
        ("a data burst no longer stamped on arrival (a received data over rogers; #138's bracket sees an idle channel)",
         "ctl_burst_rx.inc.c",
         "    if (ctlb_classify(b[1], 0) != CTLB_C_OTHER) ctlb_route_stamp();\n", ""),
        ("the RX edge never sampled from tone_poll", "tones.inc.c",
         "    tone_roger_rx();\n", ""),
        # ★ the subtle one: sampling the edge AFTER the early-out. It still compiles, still runs,
        # and silently misses the edge whenever a tune happens to be playing.
        ("the RX edge sampled after tone_poll's early-out", "tones.inc.c",
         "    tone_roger_rx();\n    if(!tone_sct_work()) return;",
         "    if(!tone_sct_work()) return;\n    tone_roger_rx();"),
        # ★ #207: the lock taken BEFORE the send decision -- a queued-but-blocked roger then waits for
        # g_bus every idle pass and the PTT poll in the same loop stalls for seconds (bench-bisected).
        ("g_bus taken before tone_poll decides there is anything to send", "tones.inc.c",
         "    tone_roger_rx();\n    if(!tone_sct_work()) return;",
         "    tone_roger_rx();\n    k_mutex_lock(&g_bus); k_mutex_unlock(&g_bus);\n    if(!tone_sct_work()) return;"),
        ("a BLOCKED request counted as send work (takes the bus every pass)", "tones.inc.c",
         "    if(!tone_sct_ready() || tone_req_blocked(g_tone_req)){  /* queued but cannot sound yet */",
         "    if(!tone_sct_ready()){                                  /* queued but cannot sound yet */"),
        ("B2 tone_req_blocked stops falling through to tone_busy_blocked (every kind talks over voice)", "tones.inc.c",
         "    return tone_busy_blocked();\n}", "    return g_tx_active;\n}"),
        ("a playing tune takes the bus every pass, not only when its step is due", "tones.inc.c",
         "    if(g_tone_seq) return tone_note_due();",
         "    if(g_tone_seq) return 1;"),
        ("own-over tail not excluded (tapped PTT plays the roger twice)", "tones.inc.c",
         "        if(g_roger_rx_own) g_roger_theirs_dropped++;\n",
         "        if(0) g_roger_theirs_dropped++;\n"),
        ("the two roger halves collapsed onto one bit", "tones.inc.c",
         "if(g_roger_rx_was && !now && (g_roger_mode & ROGER_THEIRS))",
         "if(g_roger_rx_was && !now && (g_roger_mode & ROGER_MINE))"),
        ("the RX edge reading something other than the call-active stamp", "tones.inc.c",
         "uint8_t now = radio_rx_call_active() ? 1u : 0u;",
         "uint8_t now = g_sct_loaded ? 1u : 0u;"),
        # --- #118 the DTMF map and its entry point ---
        # ★ THE ONE THAT MATTERS: a wrong digit is a wrong number dialled, or a repeater control code
        # the operator never typed. Nothing else in the build would notice.
        ("two DTMF digits transposed", "dtmf.inc.c",
         "    if (c == '*')             return 14u;\n    if (c == '#')             return 15u;",
         "    if (c == '*')             return 15u;\n    if (c == '#')             return 14u;"),
        ("the digit range shifted by one", "dtmf.inc.c",
         "if (c >= '0' && c <= '9') return (uint8_t)(c - '0');",
         "if (c >= '0' && c <= '9') return (uint8_t)(c - '0' + 1);"),
        ("the letter keys based on the wrong index", "dtmf.inc.c",
         "if (c >= 'A' && c <= 'D') return (uint8_t)(10 + (c - 'A'));",
         "if (c >= 'A' && c <= 'D') return (uint8_t)(11 + (c - 'A'));"),
        ("a range arm subtracting the wrong low bound", "dtmf.inc.c",
         "if (c >= 'a' && c <= 'd') return (uint8_t)(10 + (c - 'a'));",
         "if (c >= 'a' && c <= 'd') return (uint8_t)(10 + (c - 'A'));"),
        ("a character accepted that is not a DTMF code", "dtmf.inc.c",
         "    if (c == '*')             return 14u;",
         "    if (c == '*')             return 14u;\n    if (c == 'E')             return 16u;"),
        # ★ stock's own fallback, adopted by copying it: a typo becomes a '#' on the air.
        ("stock's '#' fallback adopted for an unknown character", "dtmf.inc.c",
         "    return 0xFFu;\n}", "    return 15u;\n}"),
        ("the DTMF sender loses its ON edge (the OFF call still names it)", "dtmf.inc.c",
         "sct_vocoder_dtmf(idx, 1)", "0 /* sct_vocoder_dtmf(idx, 1) */"),
        ("the tone is never gated OFF (a radio stuck transmitting a tone)", "dtmf.inc.c",
         "    if (!sct_vocoder_dtmf(0, 0)) g_dtmf_nak++;", "    /* off edge removed */"),
        # ★ the safety one: a command named "send digits" that keys the transmitter.
        ("cmd_dtmf allowed to run with no call keyed", "dtmf.inc.c",
         "    if (!g_tx_active) {", "    if (0) {"),
        # --- #118 the shared descriptor: a second copy is a second thing to drift ---
        ("the DTMF entry point grows its own descriptor", "sct.inc.c",
         "    return sct_vtone_desc((uint8_t)(0x80u | (idx & 0x0Fu)), on, \"vdtmf\");",
         "    uint8_t d[4]; d[0]=0x08; d[1]=(uint8_t)(on?0x03u:0x00u);\n"
         "    d[2]=(uint8_t)(0x80u|(idx&0x0Fu)); d[3]=0xF6;\n"
         "    sct_send(hw_wire_type(0x08), d, sizeof d);\n"
         "    return (sct_wait_drain_f(\"vdtmf\", SCT_ACK_MS, 4, 0, 0x08) & 1);"),
        ("the legend's DTMF character order edited away from the vendor table",
         "tools/capture_legend.json",
         '"chars": "0123456789ABCD*#"', '"chars": "0123456789ABCD#*"'),
        # --- #116 the ANALOG half: selectable, shown in the menu, and silent ---
        ("'Their Over' unwired on analog (the predicate loses the analog input)", "mode_dmr.inc.c",
         "    if(analog_rx_open()) return 1;", "    if(0) return 1;"),
        ("a beep can talk over a received ANALOG transmission", "tones.inc.c",
         "    if(analog_rx_open()) return 1;\n", ""),
        ("the analog accessor stops insisting on MODE_ANALOG (stale gate reads as a live call)",
         "audio.inc.c",
         # ★ #351 Stage 8 (2026-11-04) re-anchored: the accessor gained the CTC/DCS-squelch term (a carrier without the
         # channel's tone is not a call up, stock tone_squelch_open) — the mutant still breaks only the MODE_ANALOG test
         "    return (g_mode == MODE_ANALOG) && g_sq_state && (!g_sa_sq_tone || g_sa_det.match);",
         "    return (g_mode != MODE_DMR) && g_sq_state && (!g_sa_sq_tone || g_sa_det.match);"),
        ("a predicate keeps its own copy of the staleness rule", "mode_dmr.inc.c",
         "    if(analog_rx_open()) return 1;",
         "    if(g_mode == MODE_ANALOG && g_sq_state) return 1;"),
        ("the accessor deleted outright", "audio.inc.c",
         "static int analog_rx_open(void){\n    return (g_mode == MODE_ANALOG) && g_sq_state && (!g_sa_sq_tone || g_sa_det.match);\n}",
         "/* removed */"),
        # POSITIVE CONTROL: a change the gate must NOT flag, or it is just noticing edits.
        ("a comment reworded (must still PASS)", "sct.inc.c",
         "/* field id: VOCODER_TONE                   */",
         "/* field id: VOCODER_TONE (see the legend)  */", False),
    ])


if __name__ == "__main__":
    private_ref.need(BIN)
    sys.exit(selftest() if "--selftest" in sys.argv else main())
