#!/usr/bin/env python3
"""check_dmr_entry — the dmr_rx_enter table vs STOCK'S OWN CAPTURED DMR CHANNEL ENTRY.

A field stock does not send during a CALL may still belong to the CHANNEL ENTRY. Deleting 0x70 EQUALIZER_FILTER x6, 0x1c
DEMOD_GAIN and 0x10 = 0x04 from the RX entry on the grounds that "stock never sends it during an encrypted RX" — true of
the call window, false of the channel entry — removes an audio equaliser and the demod gain from a receiver, and nothing
else notices. This gate derives the reference from stock ITSELF and diffs it against the shipped table, as an
order-only prerequisite of `make`, so a drift cannot be flashed (the check_rf_init.py pattern).

THE REFERENCE: a capture of a stock D878 cold DMR channel entry (RAW + TXT). Note: PAYLOADS COME FROM THE .RAW: the .txt
decode TRUNCATES records (0x70 declares LEN=0x0c but stores 5 data bytes), and building anything from it ships half a
filter block. The .txt is used ONLY for the direction/order of each record, which the raw does not carry.

DECLARED DEVIATIONS are listed below WITH REASONS. A deviation that is not declared fails the gate; adding one costs a
line and a sentence, which is the point.
"""
import re, sys, pathlib
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE = pathlib.Path(__file__).resolve().parents[1]
RAW  = pathlib.Path(private_ref.path("captures/streams/stock_dmr_coldentry_20260825.raw"))
TXT  = pathlib.Path(private_ref.path("captures/streams/stock_dmr_coldentry_20260825.txt"))
MON  = pathlib.Path(fwsrc.path("mode_dmr.inc.c"))
INIT = pathlib.Path(fwsrc.path("dmr_init.h"))   # DMR_REC_* records the entry sends by name

# (type, field) -> (ours, why). Anything here is allowed to differ from stock; everything else must match.
DEVIATIONS = {
    ("05", "79"):
        ("ours 0x01.., stock 0x41.. — SQ DETECTION (bit 6) OFF. Stock's byte is correct on stock's RF "
         "front end; on our free-space-coupled bench it makes the SCT gate a call its own demodulator "
         "is decoding cleanly (LC 4/4 + PI header both arrive). Evidence: the last build that "
         "delivered (622a68d2, rx-delivered=344) sent NO 0x79; adding it took delivery 301 -> 0; "
         "clearing bit 6 restored 315. Every other byte of the record is stock's."),
    ("40", "00.0110"):
        ("P1/R0x10 HPL unmute: ours = the OPERATOR'S VOLUME gain (engine hw_hpl_unmute_locked; "
         "the model uses the engine's power-on g_out_gain), stock's capture = 0x19. Stock's entry item 0xd is "
         "codec_hpl_unmute(1, hpl_gain) — unmute at ITS volume gain; 0x19 is where the captured radio's pot sat. "
         "Same mechanism, the value is the operator's. Writing the literal reset the volume on every over."),
}

def stock_records():
    """(type, field, payload) for every OUTBOUND record. Order+direction from the .txt, bytes from the .raw."""
    dirs = [m.group(1) for m in re.finditer(r'HPI-(TX|RX)\s+len=\d+\s+type=[0-9a-f]{2}', TXT.read_text(errors="replace"))]
    d = RAW.read_bytes(); recs = []; i = 0
    while True:
        i = d.find(b"\x84\xa9\x61\x00", i)
        if i < 0: break
        ln = d[i+4]; typ = d[i+5]; body = d[i+6:i+6+ln]
        if body: recs.append(("%02x" % typ, body))
        i += 4
    if len(recs) != len(dirs):
        print("check_dmr_entry: raw/txt record counts disagree (%d vs %d) — the capture pair is "
              "inconsistent; fix that before trusting this gate" % (len(recs), len(dirs)))
        sys.exit(1)
    return [(t, b[0:1].hex(), b[1:].hex()) for (t, b), dr in zip(recs, dirs) if dr == "TX"]

ENG = pathlib.Path(fwsrc.path("engine.inc.c"))

def codec_fields():
    """F_NAME -> (page, reg) for every HW_CODEC field, read from the ENGINE'S OWN descriptor table.

    The DMR entry drives engine fields, not S_RAW literals, so a gate that could see only S_RAW would lose seven of
    stock's records and mis-align everything after them by seven. The map is derived from engine.inc.c rather than
    duplicated here ON PURPOSE (P1): a second copy of the page/reg table would let the gate certify a wire it had made
    up."""
    out = {}
    for m in re.finditer(r"\[(F_\w+)\]\s*=\s*\{\s*HW_CODEC\s*,\s*HW_T_U8\s*,\s*"
                         r"(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)", ENG.read_text()):
        out[m.group(1)] = (int(m.group(2), 16), int(m.group(3), 16))
    if not out:
        print("check_dmr_entry: could not read ANY HW_CODEC field from engine.inc.c — the descriptor "
              "table moved or changed shape. Fix the parser; a gate that silently sees no codec "
              "fields would pass a table with every codec write deleted.")
        sys.exit(1)
    return out

def ours():
    src = MON.read_text()
    i = src.index("ARM_TABLE(dmr_rx_enter,"); j = src.index("\n);", i)
    cf, out = codec_fields(), []
    for ln in src[i:j].splitlines()[1:]:
        m = re.match(r'\s*S_RAW\s*\(\s*0x([0-9a-f]{2})\s*,\s*0x([0-9a-f]{2})\s*,([^)]*)\)', ln)
        if m:
            out.append((m.group(1), m.group(2), "".join(re.findall(r'0x([0-9a-f]{2})', m.group(3)))))
            continue
        # S_RAW(type, DMR_REC_xx): the record is sent BY NAME from its one definition in dmr_init.h (first byte = field
        # id, rest = payload). Without this the step goes invisible and every later step mis-aligns by one — the same
        # failure the S_FIELD form below is for.
        m = re.match(r'\s*S_RAW\s*\(\s*0x([0-9a-f]{2})\s*,\s*(DMR_REC_\w+)\s*\)', ln)
        if m:
            d = re.search(r'#define\s+%s\s+([0-9a-fx, ]+)' % m.group(2), INIT.read_text())
            b = re.findall(r'0x([0-9a-f]{2})', d.group(1)) if d else []
            out.append((m.group(1), b[0] if b else "??", "".join(b[1:])))
            continue
        # EQ_STEPS: the six 0x70 EQUALIZER_FILTER blocks are sent from the RAM image g_eq_blk (the Enhance Sound profile
        # in force), not six inline S_RAW literals. The image boots with Mic Enhance as the default, while the stock
        # capture this gate compares with was taken with Normal, so the six are expanded here from PROFILE 0 (Normal),
        # read through check_enh_sound's parser of the live table (one parser, no second copy): this gate holds the
        # blocks' place, order and count in the entry, and that with Normal in force the entry equals stock's captured
        # one byte for byte. Which profile the image boots with, and that every profile equals stock's own, is
        # check_enh_sound.py's (it pins the default and derives all four from the stock image). Without this the six
        # records go invisible and every later step mis-aligns.
        if re.match(r'\s*EQ_STEPS\s*,', ln):
            import check_enh_sound
            profs, _blk, errs = check_enh_sound.ours()      # sct.inc.c's profile table, through that gate's own reader
            if errs or not profs or len(profs[0]) != 6 or any(c is None or len(c) != 10 for _i, c in profs[0]):
                print("  ✘ EQ_STEPS: g_eq_prof's Normal row could not be read as six { index, 10-byte set } blocks %s" % (errs or ""))
                sys.exit(1)
            for i_, c in profs[0]:
                out.append(("00", "70", "%02x" % i_ + "".join("%02x" % x for x in c)))
            continue
        # S_CALL(hw_mic_gain_stage_locked): the menu Mic Gain level staged exactly as stock does — F_MICL=v,
        # F_ADCAGC=v|0x80, F_ADCAGCMX=v, in that order, each its own relay record. v comes from engine.inc.c's OWN table
        # and default level (no second copy here), so the gate checks what ships.
        if re.match(r'\s*S_CALL\s*\(\s*hw_mic_gain_stage_locked\s*\)', ln):
            eng = pathlib.Path(fwsrc.path("engine.inc.c")).read_text()
            tab = re.search(r'k_mic_gain_tab\[5\]\s*=\s*\{([^}]*)\}', eng)
            lvl = re.search(r'static uint8_t g_mic_gain_lvl\s*=\s*(\d+)', eng)
            if tab and lvl:
                v = [int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]{2})', tab.group(1))][int(lvl.group(1)) - 1]
                for f, val in (("F_MICL", v), ("F_ADCAGC", v | 0x80), ("F_ADCAGCMX", v)):
                    page, reg = cf[f]
                    out.append(("40", "00", "%02x%02x%02x0000" % (page, reg, val)))
            continue
        # S_CALL(hw_codec_cal_stage_locked): LOL/LOR/R-MICPGA from THIS unit's cal 0x92/0x93/0x94 (as stock), three
        # relay records in that order. Modelled with rf.inc.c's no-cal literal (04/08/0C, which is also what the stock
        # capture's unit carried) — read from cal_codec_gain, no second copy here.
        if re.match(r'\s*S_CALL\s*\(\s*hw_codec_cal_stage_locked\s*\)', ln):
            rf = pathlib.Path(fwsrc.path("rf.inc.c")).read_text()
            lit = re.search(r'static const uint8_t lit\[3\] = \{([^}]*)\}', rf)
            vals = [int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]{2})', lit.group(1))] if lit else [0xFF] * 3
            for f, val in zip(("F_LOL", "F_LOR", "F_MICR"), vals):
                page, reg = cf[f]
                out.append(("40", "00", "%02x%02x%02x0000" % (page, reg, val)))
            continue
        # S_CALL(hw_hpl_unmute_locked): ONE relay record, P1/R0x10 = the operator's volume gain (hw_out_refresh:
        # `g_muted ? 0x40 : g_out_gain`). Modelled at the engine's own power-on g_out_gain, read from engine.inc.c (no
        # second copy here); on the radio it is whatever the volume pot says. Declared below.
        if re.match(r'\s*S_CALL\s*\(\s*hw_hpl_unmute_locked\s*\)', ln):
            eng = pathlib.Path(fwsrc.path("engine.inc.c")).read_text()
            g = re.search(r'static uint8_t g_out_gain\s*=\s*(0x[0-9a-fA-F]+)\s*;', eng)
            page, reg = cf["F_HPL"]
            out.append(("40", "00", "%02x%02x%02x0000" % (page, reg, (int(g.group(1), 16) & 0x3F) if g else 0xFF)))
            continue
        # S_FIELD(F_X, 0xNN) on a CODEC field emits the identical six-byte relay record that the
        # S_RAW form did: codec_relay_wr sends { 0, page, reg, val, 0x00, 0x00 } at type 0x40
        # (voice.inc.c:252). Same bytes, same position — so it lands in this list the same way.
        m = re.match(r'\s*S_FIELD\s*\(\s*(F_\w+)\s*,\s*(0x[0-9a-fA-F]{2})\s*\)', ln)
        if m and m.group(1) in cf:
            page, reg = cf[m.group(1)]
            out.append(("40", "00", "%02x%02x%02x0000" % (page, reg, int(m.group(2), 16))))
    return out

def check_tail_boundary():
    """dmr_rx_armtail starts the per-over tail at the FIRST ST_FIELD/ST_CALL step of dmr_rx_enter. That step must be
    the codec-gain call, or the per-over arm silently drops the codec gains (and the HPL unmute after them)."""
    src = MON.read_text()
    i = src.index("ARM_TABLE(dmr_rx_enter,"); j = src.index("\n);", i)
    for ln in src[i:j].splitlines()[1:]:
        t = re.sub(r"/\*.*?\*/", "", ln).strip()
        if t.startswith("S_FIELD") or t.startswith("S_CALL"):
            return None if t.startswith("S_CALL(hw_codec_cal_stage_locked)") else \
                "dmr_rx_enter's first managed step is `%s`, not S_CALL(hw_codec_cal_stage_locked) — dmr_rx_armtail would start there" % t
    return "dmr_rx_enter has no managed step"

def check_rx_relay_cond():
    """the RX arm's relay engage (02=18, ff 06, 3e=0c) is the ONLY step group under S_IF(COND_RXRELAY, 3), and the
    predicate keeps stock's rule: an ENCRYPTED context always relays, a clear one relays unless Clear RX = Stock. A
    predicate that drops `enc` would leave an encrypted call undecryptable; one that drops the setting ships Stock."""
    # BOTH comment forms stripped, in both files: `//    S_IF(COND_RXRELAY, 3),` would keep the count at 1 and a
    #   commented copy of the predicate would pass while the real one changed
    strip = lambda t: re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", t, flags=re.S))
    src = MON.read_text()
    i = src.index("ARM_TABLE(dmr_rx_enter,"); j = src.index("\n);", i)
    body = strip(src[i:j])
    m = re.search(r"S_IF\(COND_RXRELAY,\s*3\),\s*S_RAW\s*\(0x00,\s*0x02,\s*0x18\),\s*S_CHAND\(0x06\),\s*S_RAW\s*\(0x00,\s*0x3e,\s*0x0c\),", body)
    if not m or body.count("COND_RXRELAY") != 1:
        return "dmr_rx_enter: the relay engage (02=18, ff 06, 3e=0c) is not exactly the 3 steps under S_IF(COND_RXRELAY, 3)"
    at = strip(pathlib.Path(fwsrc.path("arm_table.inc.c")).read_text())
    if not re.search(r"return \(uint8_t\)\(\(enc \|\| !g_rx_clear_stock\) \? 1u : 0u\);", at) \
       or not re.search(r"static uint8_t g_rx_clear_stock = 0u;", at) \
       or not re.search(r"case COND_RXRELAY: return g_arm_ctx\.relay != 0u;", at) \
       or not re.search(r"static void dmr_rx_arm_latch\(void\)\{ g_arm_ctx\.relay = dmr_rx_relay_wanted\(g_arm_ctx\.enc\); \}", at):
        return ("arm_table.inc.c: COND_RXRELAY must read the arm's LATCHED decision (dmr_rx_arm_latch = `enc || !g_rx_clear_stock`) and "
                "Clear RX must default to 0 (Always relay) — an encrypted call always relays; only an encryption-off arm may "
                "self-decode; #361 R3: the table and the record read ONE decision")
    md = strip(src)
    lat = len(re.findall(r"dmr_rx_arm_latch\(\);\s*run_table\(", md))
    if lat != 2 or len(re.findall(r"\bdmr_rx_arm_latch\(\);", md)) != 2 \
       or not re.search(r"g_rx_arm_relay = g_arm_ctx\.relay;", md):
        return ("mode_dmr.inc.c: the two RX arm sites must latch the Clear RX decision IMMEDIATELY before their run_table, and "
                "dmr_rx_arm_note must record that latch (a toggle mid-arm recorded an arm that never ran)")
    return None

def key(t, f, data):
    """codec relays all share type 40 field 00 — disambiguate them by page+register."""
    return (t, "%s.%s" % (f, data[:4])) if (t, f) == ("40", "00") else (t, f)

def main():
    st, ou = stock_records(), ours()
    bad, k = [], 0
    for si, (t, f, data) in enumerate(st):
        if si >= len(ou):
            bad.append("MISSING at %d: stock sends t%s:f%s %s and our table ends" % (si, t, f, data)); continue
        ot, of, od = ou[si]
        if (t, f) != (ot, of):
            bad.append("ORDER at %d: stock t%s:f%s, ours t%s:f%s — stock's entry order is not a "
                       "suggestion; the SCT is a state machine" % (si, t, f, ot, of)); continue
        if data != od:
            why = DEVIATIONS.get(key(t, f, data))
            if why is None:
                bad.append("VALUE at %d t%s:f%s: stock %s, ours %s — declare it in check_dmr_entry.py "
                           "WITH A REASON, or fix it" % (si, t, f, data, od))
            else:
                k += 1
    extra = len(ou) - len(st)
    tb = check_tail_boundary()
    if tb: bad.append(tb)
    rc = check_rx_relay_cond()
    if rc: bad.append(rc)
    if bad:
        print("DMR entry gate FAILED (%d):" % len(bad))
        for b in bad: print("  " + b)
        return 1
    print("DMR entry gate: %d stock records matched in order; %d declared deviation(s); "
          "%d further step(s) of ours beyond stock's capture window (the RX arm — stock arms "
          "separately, in its receive-call lifecycle)" % (len(st), k, extra))
    return 0

# GUARDED so this module can be IMPORTED for its parser without running the gate. A module-level sys.exit(main())
# makes `from check_dmr_entry import stock_records` run the entry gate and terminate the importing process — the
# importer (check_rx_postsync.py) would print this gate's verdict and exit 0 without running its own checks. A gate
# that silently reports someone else's result is worse than no gate.


def selftest():
    """Fault injection via the shared gateproof harness — the entry deletions, re-created."""
    import gateproof
    return gateproof.prove(__file__, [
        # THE defect: fields deleted from the RX ENTRY on the (true but irrelevant) grounds that stock does not send
        # them during a CALL — an audio equaliser and the demod gain removed from a receiver. The EQ_STEPS form (the six
        # equaliser blocks from the RAM image) is this gate's own path, proven here; the four profiles' content against
        # the stock image is check_enh_sound.py's job.
        ("the six equaliser blocks DELETED from the entry", "mode_dmr.inc.c",
         "    EQ_STEPS,", "    "),
        ("the Normal profile's row changed (index 0x21 -> 0x31: not what stock's captured cold entry sends)", "sct.inc.c",
         "    { {0x01,EQS_A1}, {0x21,EQS_A1}, {0x02,EQS_A2}, {0x22,EQS_A2}, {0x03,EQS_A3}, {0x23,EQS_A3} },   /* 0 Normal      */",
         "    { {0x01,EQS_A1}, {0x31,EQS_A1}, {0x02,EQS_A2}, {0x22,EQS_A2}, {0x03,EQS_A3}, {0x23,EQS_A3} },   /* 0 Normal      */"),
        ("a coefficient of the Normal profile changed (EQ_A3)", "sct.inc.c",
         "#define EQ_A3 0x98,0x67,0x37,0xe6,0x3e,0xc2,", "#define EQ_A3 0x98,0x67,0x37,0xe6,0x3e,0xc3,"),
        ("the equaliser blocks MOVED in the entry (after SYNC_MISS_COUNT)", "mode_dmr.inc.c",
         ["    EQ_STEPS,", "    S_RAW(0x05, 0x2f, 0x01),"], ["    ", "    S_RAW(0x05, 0x2f, 0x01),\n    EQ_STEPS,"]),
        ("an entry step DELETED from our table", "mode_dmr.inc.c",
         "S_RAW(0x05, 0x2f, 0x01),", ""),
        ("an entry step's VALUE changed", "mode_dmr.inc.c",
         "S_RAW(0x05, 0x1d, 0xff),", "S_RAW(0x05, 0x1d, 0xfe),"),
        ("an entry step stock never sends, ADDED", "mode_dmr.inc.c",
         "S_RAW(0x05, 0x2f, 0x01),", "S_RAW(0x05, 0x2f, 0x01),\n    S_RAW(0x05, 0x66, 0x01),"),
        # THE THREE ABOVE ALL MUTATE S_RAW STEPS, so none of them exercises the engine-field resolution. New code in a
        # gate is as capable of failing open as new code anywhere else, and a gate that cannot see a form cannot check
        # it. These prove the engine-field path (anchored on F_MICR / F_MICROUTE, the remaining literal codec fields:
        # the HPL step and the codec gains are engine calls).
        ("a CODEC step's value changed, via the ENGINE FIELD form", "mode_dmr.inc.c",
         "S_FIELD(F_MICROUTE, 0x80),", "S_FIELD(F_MICROUTE, 0x81),"),
        ("the cal-sourced codec-gain call DELETED", "mode_dmr.inc.c",
         "    S_CALL(hw_codec_cal_stage_locked),", ""),
        ("the engine HPL unmute DELETED from the entry", "mode_dmr.inc.c",
         "    S_CALL(hw_hpl_unmute_locked),", ""),
        ("a CODEC step DELETED, via the ENGINE FIELD form", "mode_dmr.inc.c",
         "S_FIELD(F_MICROUTE, 0x80),", ""),
        # the mic-gain STAGE: a changed default level (or table entry) must still be caught.
        ("the mic-gain default level moved off stock's cold-entry value (3 -> 4)", "engine.inc.c",
         "static uint8_t g_mic_gain_lvl = 3;", "static uint8_t g_mic_gain_lvl = 4;"),
        # the BY-NAME form: a value changed in the one definition must still be caught.
        # the Clear RX condition
        ("the relay engage left unconditional (Stock would still relay)", "mode_dmr.inc.c",
         "    S_IF(COND_RXRELAY, 3),\n", ""),
        ("the predicate drops the encryption term (an encrypted call would self-decode)", "arm_table.inc.c",
         "return (uint8_t)((enc || !g_rx_clear_stock) ? 1u : 0u);", "return (uint8_t)((!g_rx_clear_stock) ? 1u : 0u);"),
        ("Clear RX ships Stock", "arm_table.inc.c",
         "static uint8_t g_rx_clear_stock = 0u;", "static uint8_t g_rx_clear_stock = 1u;"),
        # comments are not code
        ("the relay condition only in a // comment", "mode_dmr.inc.c",
         "    S_IF(COND_RXRELAY, 3),\n", "    //    S_IF(COND_RXRELAY, 3),\n"),
        ("the predicate changed with a // copy of the old one left behind", "arm_table.inc.c",
         "static uint8_t dmr_rx_relay_wanted(uint8_t enc){ return (uint8_t)((enc || !g_rx_clear_stock) ? 1u : 0u); }",
         "// static uint8_t dmr_rx_relay_wanted(uint8_t enc){ return (uint8_t)((enc || !g_rx_clear_stock) ? 1u : 0u); }\n"
         "static uint8_t dmr_rx_relay_wanted(uint8_t enc){ return (uint8_t)((!g_rx_clear_stock) ? 1u : 0u); }"),
        # one latched decision per arm
        ("COND_RXRELAY re-reads the setting mid-table", "arm_table.inc.c",
         "case COND_RXRELAY: return g_arm_ctx.relay != 0u;", "case COND_RXRELAY: return dmr_rx_relay_wanted(g_arm_ctx.enc) != 0u;"),
        ("the per-call tail runs without the latch", "mode_dmr.inc.c",
         gateproof.fw("mode_dmr.inc.c"), gateproof.code_mutant(gateproof.fw("mode_dmr.inc.c"), r"dmr_rx_arm_latch\(\);", "",
                                                                 scope=r"static int radio_rx_service\s*\(")),
        ("the record re-reads the setting", "mode_dmr.inc.c",
         "    g_rx_arm_relay = g_arm_ctx.relay;", "    g_rx_arm_relay = dmr_rx_relay_wanted(g_arm_ctx.enc);"),
        ("a BY-NAME record's value changed (DMR_REC_6C OOBE_HI -> 0x2000)", "dmr_init.h",
         "#define DMR_REC_6C  0x6c,0x00,0x00,0x00,0x3c,0x0f,0x3c,", "#define DMR_REC_6C  0x6c,0x00,0x00,0x00,0x3c,0x20,0x00,"),
    ])


if __name__ == "__main__":
    private_ref.need(RAW, private_ref.STOCK_CAPTURE)
    private_ref.need(TXT, private_ref.STOCK_CAPTURE)
    sys.exit(selftest() if "--selftest" in sys.argv else main())
