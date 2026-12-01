"""sctquery — exercise stock's TYPE-0x23 READ path (`sct query`) and LOCAL_TONE, on BOTH radios.

Non-keying: no PA, no RF, no TX. This only drives the SCT command/response path.

What it proves: stock reads SCT state with packet type 0x23 (queue the field with a ZERO payload, then read the
answer). sct_query() implements stock's shape; this asks whether the SCT actually answers it. (A getter that waits
without ever writing can never work.)

EXPECTED REPLY SIZES are the LENGTH STOCK ITSELF ASKS FOR -- the third argument of
sct_hpi_query_dispatch(fid, dest, len, timeout) in each stock caller:
    0x30 Q_PRO_VER 11   0x31 Q_HW_VER 9   0x32 Q_SW_VER 11   0x33 9   0x6c 6
That is a CEILING, not an exact size: the SCT answers with what it has. The three version fields are
length-prefixed strings (byte[0] = payload length), so 11 = 1 + "SCT3258TD ", 9 = 1 + "V2.01.02",
11 = 1 + "V2.01.07BA" -- and reading V2.01.07BA back is the strongest possible proof the read worked,
because it independently matches what `sct boot 0` reports.

Note: 0x6c's ceiling is 6, NOT the 13 in `sct_field_len`. They are different numbers: sct_field_len is the OUTBOUND
write length for the field, the query ceiling is how much stock reads back. Scoring against 13 marks a correct
firmware PARTIAL.

A zero/no-reply is a FAILURE; so is 4B from a version field, because the echo buffer used to be
4 bytes and that would mean the truncation fix did not take.

Also fires `sct tone` (SCT LOCAL_TONE, field 0x1f) and checks the SCT answered, since the tone
framework was ported onto that field and the packet TYPE byte is the one part still unverified.

`devfail` is read at the end: a measurement taken while faults are non-zero is suspect (R-C2), so the count is
reported rather than ignored.

PASS (exit 0): every field answered within stock's ceiling on both radios, the identity strings decoded, all four tunes
played and LOCAL_TONE was acknowledged. On each radio it clears the fault ring and turns the UI tones off and on again.
"""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B

RX_REQUIRED = False

WANT = {0x30: 11, 0x31: 9, 0x32: 11, 0x33: 9, 0x6c: 6}   # stock's own read CEILING per field
STRINGS = {0x30: b'SCT3258TD', 0x31: b'V2.01', 0x32: b'V2.01.07BA'}   # must appear verbatim


def _probe(ctx, sid, role):
    ctx.log("-- %s (%s) --" % (role, sid))
    for c, rs in [("rf full", 25), ("sct boot 0", 60)]:
        r = B.mon(sid, c, read_secs=rs, idle_gap=(40 if c.startswith("sct") else 8)) or ""
        ctx.log("  prep %-12s -> %s" % (c, " ".join(r.split())[:70]))

    out = B.mon(sid, "sct query", read_secs=20) or ""
    answered, sized, lines = 0, 0, 0
    for ln in out.splitlines():
        s = " ".join(ln.split())
        if "fld" not in s:
            continue
        lines += 1
        ctx.log("  " + s[:110])
        if "no reply" in s or "no echo" in s:
            continue
        answered += 1
        try:
            fid = int(s.split("fld")[1].split()[0], 16)
            n = int(s.split("->")[1].split("B")[0].strip())
        except (IndexError, ValueError):
            continue
        cap = WANT.get(fid)
        if n == 4 and fid in STRINGS:
            ctx.log("      ^ 4B is the OLD truncating buffer size -- the resize did not take")
        elif cap is not None and 0 < n <= cap:
            sized += 1

    ok_str = 0
    for fid, want in STRINGS.items():
        raw = B.mon(sid, "sct query 0x%x" % fid, read_secs=12) or ""
        try:
            hexs = raw.split("[")[1].split("]")[0].split()
            txt = bytes(int(h, 16) for h in hexs)[1:]      # byte[0] is the length prefix
        except (IndexError, ValueError):
            txt = b""
        hit = want in txt
        ok_str += 1 if hit else 0
        ctx.log("  fld %02x text %-14r %s" % (fid, txt[:14], "OK" if hit else "MISSING %r" % want))

    # The four UI tunes, through the same LOCAL_TONE path the keypad/boot/notify hooks now use.
    # This cannot judge how they SOUND -- that needs an ear -- but it proves each one is accepted
    # and raises no device fault, which is the part a machine can check.
    tunes_ok = 0
    for t in ("boot", "key", "notify", "error"):
        r = B.mon(sid, "tone %s" % t, read_secs=8) or ""
        played = ("playing " + t) in r
        tunes_ok += 1 if played else 0
        ctx.log("  tone %-7s -> %s" % (t, " ".join(r.split())[:70]))
    B.mon(sid, "tone off", read_secs=6)
    B.mon(sid, "tone on", read_secs=6)

    # Attribute ON and OFF separately: read the fault ring after each call, because the two calls are NOT the same
    # descriptor. sct_local_tone(hz,1) sends desc[0]=0xFF, while sct_local_tone(0,0) sends 0x80 (gate SET with level
    # 0). Stock's descriptor builder takes two independent flags, level (0x7f) and gate (0x80), so its "off" is 0x00;
    # ours is a value stock never emits, which makes it the prime suspect for an E-0201 on field 0x1f.
    def _f():
        # the shared parser (benchctl.parse_faults), not a local copy
        n, _ = B.parse_faults(B.mon(sid, "fault", read_secs=10))
        return -1 if n is None else n
    B.mon(sid, "fault clear", read_secs=8)
    f0 = _f()
    tone = B.mon(sid, "sct tone d1000", read_secs=10) or ""
    f_on = _f()
    ctx.log("  sct tone ON  -> %s" % " ".join(tone.split())[:80])
    tone_ok = "ACCEPTED by the SCT" in tone
    off = B.mon(sid, "sct tone off", read_secs=8) or ""
    f_off = _f()
    ctx.log("  sct tone OFF -> %s" % " ".join(off.split())[:80])
    ctx.log("  ON raised %s fault(s); OFF raised %s fault(s)"
            % (f_on - f0 if f_on >= 0 and f0 >= 0 else "?",
               f_off - f_on if f_off >= 0 and f_on >= 0 else "?"))
    if f_on >= 0 and f0 >= 0 and f_off >= 0:
        if f_off > f_on and f_on == f0:
            ctx.log("    => IT IS THE OFF CALL. sct_local_tone(0,0) sends desc[0]=0x80 (gate set, "
                    "level 0) — a combination stock never emits; its off is 0x00. Fix the encoding.")
        elif f_on > f0:
            ctx.log("    => the ON call faults too — not an off-only encoding problem.")
        else:
            ctx.log("    => neither faulted here; the earlier E-0201 came from elsewhere (the tune "
                    "sequence, or a different state). Do NOT assume the off call.")

    df = B.mon(sid, "fault", read_secs=10) or ""
    for l in [" ".join(x.split()) for x in df.splitlines() if x.strip()][:20]:   # the WHOLE ring: the timestamp pattern distinguishes a periodic poll from a one-off event
        ctx.log("  fault: " + l[:110])

    ctx.log("  %s: %d/%d answered, %d within ceiling, %d/3 strings decoded, %d/4 tunes played; tone %s"
            % (role, answered, len(WANT), sized, ok_str, tunes_ok, "ACK" if tone_ok else "NO REPLY"))
    ctx.record(rx_required=False, radio=sid, action="sctquery", relayed=max(lines, 1),
               verified=(sized == len(WANT) and ok_str == len(STRINGS) and tone_ok and tunes_ok == 4),
               note="%s: answered=%d/%d sized=%d strings=%d/3 tunes=%d/4 tone_ack=%s"
                    % (role, answered, len(WANT), sized, ok_str, tunes_ok, tone_ok))
    return answered, sized, tone_ok and ok_str == len(STRINGS) and tunes_ok == 4


def run(ctx, args):
    ctx.log("sctquery: TYPE-0x23 read path + LOCAL_TONE -- non-keying, no PA, no RF")
    tot_a = tot_s = 0
    tone_all = True
    for role, sid in (("tx", B.TX_ID), ("rx", B.RX_ID)):
        a, s, t = _probe(ctx, sid, role)
        tot_a += a; tot_s += s; tone_all = tone_all and t
    n = 2 * len(WANT)
    ctx.log("-- DONE --")
    if tot_s == n and tone_all:
        ctx.log("VERDICT: read path WORKS on both radios -- %d/%d fields within stock's ceiling, "
                "the SCT identity strings decode, and LOCAL_TONE is acknowledged" % (tot_s, n))
        return 0
    if tot_a == 0:
        ctx.log("VERDICT: FAIL -- the SCT answered NOTHING; type 0x23 is not reaching it, or the "
                "field id matcher never saw the reply")
        return 1
    ctx.log("VERDICT: PARTIAL -- %d/%d answered, %d at stock's exact size, tone_ack=%s"
            % (tot_a, n, tot_s, tone_all))
    return 1
