#!/usr/bin/env python3
"""check_sq_level — the DMR SQ_LEVEL (0x6c) record is ONE record, and it is stock's OPERATING record.

Two traps this gate closes:
  - a guarded copy nobody ships: if the live DMR entry carries its OWN copy of the record while a separate table (sent
    only by a console command) is the one pinned, the gate guards a copy nobody ships and leaves the shipped one
    unguarded (P1: a second implementation is worse than none);
  - the CALIBRATION PROBE values: OOBE_HI = 0x2000 digital / 0x4000 analog belong to stock's factory squelch
    calibration only. Stock's OPERATING producer (24 call sites) writes the immediates 00 00 00 3c / 0f3c 0a8c / 0f3c
    0a8c into the SQ_LEVEL shadow, and its converge sends that; stock's captured wire carries exactly that record.

WHAT IT CHECKS
  1. DMR_REC_6C (dmr_init.h) == stock's operating record, byte for byte.
  2. The live entry (mode_dmr.inc.c dmr_rx_enter) sends it BY NAME: S_RAW(0x05, DMR_REC_6C).
  3. `sq measure`'s record (voice_paths.inc.c sq_rec6c) is BY NAME: { DMR_REC_6C }.
  4. esp_6c (dmr_entry_stock.h, the stock-entry trace table: 12 B, no id) mirrors DMR_REC_6C exactly.
  5. No OTHER SQ_LEVEL-shaped literal (0x6c, a GAIN_ADJUST/EXT_LNA byte pair, ...) exists in the firmware, except the
     named analog tables below — so a second copy cannot quietly reappear.
  6. `sq measure` SAMPLES through sct_query(0x6C, …) — stock's matched TYPE 0x23 query with a bounded wait (0x6c, 6
     bytes, 200 ms) — never sct_cfg_read(), whose fixed 4 ms raw read mis-pairs bunched replies and turns 6-7 of 20
     samples into 0x40 sentinels.
  7. sct_cfg_read() — that unmatched 4 ms raw read — is not DEFINED or CALLED anywhere in the firmware (comments are
     ignored): ONE SCT read primitive, sct_query(). It also truncated the SCT version string (V2.01.07 for 07BA).

  8. ANA_REC_6C (dmr_init.h) == the ANALOG-channel branch of stock's operating producer (analog pair forced 0xFFFF), and
     BOTH analog tables (audio.inc.c g_sct_init, g_audio_mute_burst) send it BY NAME, not the 868 capture's
     `6c 00 02 00 5a …`. Stock's operating producer is its only writer of the leading 00 00 00 3c.

  9. STOCK'S ORDER: digital_rx_dsp_block MUST end with rf_apply_squelch() (guarded by !g_tx_active), after its last
     register write. Stock's channel setup runs the digital map (0x48 = 0x203E) THEN the squelch (0x49 per-unit,
     0x48 = 0x192F). The opposite order is not even one state: rf_tune also squelch-loads, so the live 0x48 is whichever
     writer ran last (two radios read 0x192F and 0x203E after identical commands).
 10. cal_sql49 is calfmt.h's cf_sql49 (whose UHF reference entry 12 / index to 24 calhost proves) — stock reads the UHF
     row with a reference entry of 12, a 25-entry row from NAND 0x520 (not 8, capped at 16).
 12. rf_tx_off (the ONE unkey) and `pa safe` restore the receive band word: rf_rx_bandpath(g_cur_khz). 0x1F is the
     external-LNA select + T/R switch; without it the radio receives with the TX word until its next hop (4 of 25
     samples read 0x9EB2).
 11. ONE receive value for reg 0x0A, rf_rx_0a(): 0x4381 digital (stock's digital map), 0x43A0 wide analog, 0x4380 narrow
     analog. rf_tx_off (the unkey) and `pa safe` (benchctl's teardown, after EVERY run) both use it; no flat 0x4380
     (stock's NARROW-analog value) write may exist — it would leave every over and every bench run one bit off stock.

Prove it: `--selftest` (gateproof). Order-only prerequisite of the build.
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
# stock D878's operating SQ_LEVEL producer: id + 00 00 00 3c + HI_D LO_D HI_A LO_A
STOCK = [0x6c, 0x00, 0x00, 0x00, 0x3c, 0x0f, 0x3c, 0x0a, 0x8c, 0x0f, 0x3c, 0x0a, 0x8c]
# the same producer on an analog channel ((chan[8]&3)==0): the analog pair is forced to 0xFFFF
STOCK_ANA = STOCK[:9] + [0xff, 0xff, 0xff, 0xff]

SHAPE = re.compile(r"0x6c\s*,\s*0x0[0-3]\s*,(\s*0x[0-9a-fA-F]{2}\s*,){3}\s*0x[0-9a-fA-F]{2}")
ANA_TABLES = ("g_sct_init", "g_audio_mute_burst")   # audio.inc.c — the analog init replay and the legacy mute burst


def rd(name):
    with open(fwsrc.path(name), encoding="utf-8") as f:
        return f.read()


def hexes(s):
    return [int(v, 16) for v in re.findall(r"0x([0-9a-fA-F]{2})", s)]


def check():
    bad = []
    init = rd("dmr_init.h")
    m = re.search(r"#define\s+DMR_REC_6C\s+([0-9a-fA-Fx, ]+)", init)
    rec = hexes(m.group(1)) if m else None
    if rec is None:
        bad.append("DMR_REC_6C not found in dmr_init.h — the one SQ_LEVEL record is gone or renamed.")
    elif rec != STOCK:
        bad.append("DMR_REC_6C = %s, stock sct_sq_level_6c = %s. 0x2000/0x4000 are stock's CALIBRATION probe "
                   "(sq_cal_probe, factory cal only), not its operating threshold."
                   % (" ".join("%02x" % b for b in rec), " ".join("%02x" % b for b in STOCK)))

    md = rd("mode_dmr.inc.c")
    i = md.find("ARM_TABLE(dmr_rx_enter,")
    j = md.find("\n);", i)
    body = md[i:j] if i >= 0 and j > i else ""
    if not re.search(r"S_RAW\s*\(\s*0x05\s*,\s*DMR_REC_6C\s*\)", body):
        bad.append("dmr_rx_enter does not send S_RAW(0x05, DMR_REC_6C) — the live entry must send the ONE "
                   "record by name, not its own copy of the bytes.")

    vp = rd("voice_paths.inc.c")
    if not re.search(r"sq_rec6c\s*\[\s*13\s*\]\s*=\s*\{\s*DMR_REC_6C\s*\}", vp):
        bad.append("voice_paths.inc.c sq_rec6c is not { DMR_REC_6C } — `sq measure` opens from and RESTORES "
                   "this record; a private copy is how it once left radios on the 868 bytes.")

    m = re.search(r"#define\s+ANA_REC_6C\s+([0-9a-fA-Fx, ]+)", init)
    ana = hexes(m.group(1)) if m else None
    if ana is None:
        bad.append("ANA_REC_6C not found in dmr_init.h — the analog SQ_LEVEL record is gone or renamed.")
    elif ana != STOCK_ANA:
        bad.append("ANA_REC_6C = %s, stock sct_sq_level_6c analog branch = %s."
                   % (" ".join("%02x" % b for b in ana), " ".join("%02x" % b for b in STOCK_ANA)))
    au = rd("audio.inc.c")
    for t in ANA_TABLES:
        m = re.search(r"static const uint8_t\s+%s\[\]\s*=\s*\{(.*?)\n\};" % t, au, re.S)
        if not m:
            bad.append("%s not found in audio.inc.c — this gate can no longer judge the analog record." % t)
        elif not re.search(r"0x05\s*,\s*0x0d\s*,\s*ANA_REC_6C\b", m.group(1)):
            bad.append("%s does not send ANA_REC_6C by name (0x05,0x0d,ANA_REC_6C)." % t)

    es = rd("dmr_entry_stock.h")
    m = re.search(r"esp_6c\[\]\s*=\s*\{([^}]*)\}", es)
    if not m:
        bad.append("esp_6c not found in dmr_entry_stock.h.")
    elif rec is not None and hexes(m.group(1)) != rec[1:]:
        bad.append("esp_6c (the stock-entry trace mirror) differs from DMR_REC_6C minus its id.")

    m = re.search(r"static uint16_t sq_sample_oobe\(void\)\s*\{(.*?)\n\}", vp, re.S)
    if not m:
        bad.append("sq_sample_oobe() not found in voice_paths.inc.c — `sq measure`'s sampler moved; this gate "
                   "can no longer judge how it reads.")
    else:
        body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
        if "sct_cfg_read" in body or not re.search(r"\bsct_query\s*\(\s*0x6[cC]\s*,", body):
            bad.append("sq_sample_oobe() must read through sct_query(0x6C, …) — stock's matched, bounded query — "
                       "not sct_cfg_read() (a fixed 4 ms raw read: replies bunch, samples mis-pair).")

    vo = rd("rf.inc.c")                                   # the DSP block lives in rf.inc.c, with the fork
    # the block is digital_rx_dsp_block_at(vhf, khz) — FOR a frequency (a crossing writes the landing channel's map
    #   before rf_tune moves g_cur_khz); digital_rx_dsp_block / digital_rx_at1846_fork are the current channel's
    #   wrappers and must pass g_cur_khz (a wrapper squelching another frequency loads the wrong per-unit 0x49)
    m = re.search(r"static void digital_rx_dsp_block_at\(int vhf, uint32_t khz\)\{(.*?)\n\}", vo, re.S)
    if "static void digital_rx_dsp_block(int vhf){ digital_rx_dsp_block_at(vhf, g_cur_khz); }" not in vo \
            or "static void digital_rx_at1846_fork(int dsp_on){ digital_rx_at1846_fork_at(dsp_on, g_cur_khz); }" not in vo:
        bad.append("digital_rx_dsp_block / digital_rx_at1846_fork must be the CURRENT channel's wrappers: "
                   "digital_rx_dsp_block_at(vhf, g_cur_khz) / digital_rx_at1846_fork_at(dsp_on, g_cur_khz).")
    if not m:
        bad.append("digital_rx_dsp_block_at() not found in rf.inc.c — the squelch order can no longer be judged.")
    else:
        stmts = [l.strip() for l in re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S).splitlines() if l.strip()]
        last_wr = max((i for i, l in enumerate(stmts) if "at1846_write" in l), default=-1)
        sq = [i for i, l in enumerate(stmts) if re.search(r"\brf_apply_squelch\s*\(\s*khz\s*\)", l)]
        if not sq or sq[-1] < last_wr or "!g_tx_active" not in stmts[sq[-1]]:
            bad.append("digital_rx_dsp_block_at() must END with `if(!g_tx_active) rf_apply_squelch(khz);` after its last "
                       "register write — stock's order: the map at1846s_map_digital THEN squelch_apply (0x48 = 0x192F, 0x49 "
                       "per-unit). Without it the live 0x48 is whichever writer ran last.")
    rf = rd("rf.inc.c")
    m = re.search(r"static uint16_t rf_rx_0a\(void\)\{(.*?)\}", rf, re.S)
    if not m or not re.search(r"MODE_DMR", m.group(1)) or "0x4381" not in m.group(1) or "0x43A0" not in m.group(1) \
            or "(g_ana_wide ? 0x43A0u : 0x4380u)" not in m.group(1):
        bad.append("rf_rx_0a() must return the mode's receive 0x0A — 0x4381 DMR/dPMR (stock map at1846s_map_digital), else "
                   "0x43A0 (wide analog at1846s_map_flat), 0x4380 for a NARROW analog channel (at1846s_map_narrow).")
    for fn, src, pat in (("rf_tx_off", rf, r"static void rf_tx_off\(void\)\{(.*?)\n\}"),
                         ("cmd_pa (`pa safe`)", rd("misc_cmds.inc.c"), r"static void cmd_pa\(int argc, char \*argv\[\]\)\s*\{(.*?)\n\}")):
        m = re.search(pat, src, re.S)
        if not m:
            bad.append("%s not found — its 0x0A restore can no longer be judged." % fn)
        elif not re.search(r"at1846_write\(\s*0x0A\s*,\s*rf_rx_0a\(\)\s*\)", re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)):
            bad.append("%s must restore 0x0A through rf_rx_0a() — the ONE receive value." % fn)
    for fn, src, pat in (("rf_tx_off", rf, r"static void rf_tx_off\(void\)\{(.*?)\n\}"),
                         ("cmd_pa (`pa safe`)", rd("misc_cmds.inc.c"), r"static void cmd_pa\(int argc, char \*argv\[\]\)\s*\{(.*?)\n\}")):
        m = re.search(pat, src, re.S)
        if not m or not re.search(r"\brf_rx_bandpath\(\s*g_cur_khz\s*\)\s*;", re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)):
            bad.append("%s must restore the RECEIVE band word — rf_rx_bandpath(g_cur_khz) — as stock's post-TX channel "
                       "setup does; 0x1F is the external-LNA select + T/R switch." % fn)
    for name in fwsrc.names():
        if name.endswith((".inc.c", ".c", ".h")):
            code = re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", rd(name), flags=re.S))
            if re.search(r"at1846_write\(\s*0x0A\s*,\s*0x4380u?\s*\)", code):
                bad.append("%s writes a flat 0x0A = 0x4380 (stock's NARROW-analog value) — use rf_rx_0a()." % name)
    # the UHF reference numbers (entry 12, index to 24) are PROVEN against stock by `make calhost` (calfmt.h vs a
    # literal transcription of stock's routine, mutants included). This gate holds the wiring: cal_sql49 must BE
    # calfmt.h's cf_sql49 on the loaded cal, not a second copy of the formula.
    m = re.search(r"static uint16_t cal_sql49\(.*?\n\}", rf, re.S)
    if not m or not re.search(r"cal_valid\(\)\s*\?\s*cf_sql49\(g_calimg,\s*khz,\s*sql,\s*g_mode\s*==\s*MODE_ANALOG\)", m.group(0)):
        bad.append("cal_sql49() must return calfmt.h's cf_sql49(g_calimg, khz, sql, g_mode == MODE_ANALOG) — the ONE "
                   "squelch formula, proven against stock squelch_apply by `make calhost`.")

    for name in fwsrc.names():
        if name.endswith((".inc.c", ".c", ".h")):
            code = re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", rd(name), flags=re.S))
            if re.search(r"\bsct_cfg_read\s*\(", code):
                bad.append("%s uses or defines sct_cfg_read() — deleted; read through sct_query() "
                           "(stock's matched TYPE 0x23 query), the ONE SCT read primitive." % name)

        if not (name.endswith(".inc.c") or name.endswith(".h") or name.endswith(".c")):
            continue
        for n, line in enumerate(rd(name).splitlines(), 1):
            if not SHAPE.search(line):
                continue
            st = line.strip()
            if name == "dmr_init.h" and (st.startswith("#define DMR_REC_6C") or st.startswith("#define ANA_REC_6C")):
                continue
            bad.append("%s:%d carries its own SQ_LEVEL record — use DMR_REC_6C:\n     %s" % (name, n, st[:120]))
    return bad


def selftest():
    import gateproof
    from gateproof import fw, code_mutant          # code-anchored mutants (comments never anchor an injection)
    au, rf = fw("audio.inc.c"), fw("rf.inc.c")
    return gateproof.prove(__file__, [
        ("the one record reverted to the calibration-probe HI (0x2000)", "dmr_init.h",
         "#define DMR_REC_6C  0x6c,0x00,0x00,0x00,0x3c,0x0f,0x3c,", "#define DMR_REC_6C  0x6c,0x00,0x00,0x00,0x3c,0x20,0x00,"),
        ("the live entry sends its OWN literal copy again", "mode_dmr.inc.c",
         "S_RAW(0x05, DMR_REC_6C),",
         "S_RAW(0x05, 0x6c, 0x00,0x00,0x00,0x3c,0x0f,0x3c,0x0a,0x8c,0x0f,0x3c,0x0a,0x8c),"),
        ("`sq measure` gets a private record again (the rxs_sq6c defect)", "voice_paths.inc.c",
         "static const uint8_t sq_rec6c[13] = { DMR_REC_6C };",
         "static const uint8_t sq_rec6c[13] = {0x6c,0x00,0x02,0x00,0x5a,0x20,0x00,0x0a,0x8c,0x40,0x00,0x0a,0x8c};"),
        ("the stock-trace mirror esp_6c drifts", "dmr_entry_stock.h",
         "esp_6c[]  ={0x00,0x00,0x00,0x3c,0x0f,0x3c,", "esp_6c[]  ={0x00,0x00,0x00,0x3c,0x20,0x00,"),
        ("`sq measure` samples through the unmatched 4 ms raw read again", "voice_paths.inc.c",
         "    int n = sct_query(0x6C, pl, 6, 200);", "    int n = sct_cfg_read(0x6C, pl);"),
        ("the unmatched raw read primitive comes back", "sct.inc.c",
         "static int sct_query(uint8_t fid, uint8_t *out, uint8_t outmax, int wait_ms)",
         "static int sct_cfg_read(uint8_t field, uint8_t *buf){ (void)field; (void)buf; return 0; }\n"
         "static int sct_query(uint8_t fid, uint8_t *out, uint8_t outmax, int wait_ms)"),
        ("the analog init replays the 868 record again", "audio.inc.c",
         au, code_mutant(au, r"(?P<x>0x05,0x0d,ANA_REC_6C,)\s*0x05,0x03,0x1c",
                         "0x05,0x0d,0x6c,0x00,0x02,0x00,0x5a,0x0f,0x3c,0x0a,0x8c,0xff,0xff,0xff,0xff,")),
        ("ANA_REC_6C drifts to the 868 leading bytes", "dmr_init.h",
         "#define ANA_REC_6C  0x6c,0x00,0x00,0x00,0x3c,", "#define ANA_REC_6C  0x6c,0x00,0x02,0x00,0x5a,"),
        ("the map no longer ends with stock's squelch (0x48 left at whichever writer ran last)", "rf.inc.c",
         "    if(!g_tx_active) rf_apply_squelch(khz);", "    /* squelch dropped */"),
        ("a map write lands AFTER the squelch (0x203E is last again)", "rf.inc.c",
         "    if(!g_tx_active) rf_apply_squelch(khz);",
         "    if(!g_tx_active) rf_apply_squelch(khz);\n    at1846_write(0x48, 0x203E);"),
        ("the squelch also runs while keyed (no TX guard)", "rf.inc.c",
         "    if(!g_tx_active) rf_apply_squelch(khz);", "    rf_apply_squelch(khz);"),
        ("the map squelches the current channel, not the one it is FOR", "rf.inc.c",
         "    if(!g_tx_active) rf_apply_squelch(khz);", "    if(!g_tx_active) rf_apply_squelch(g_cur_khz);"),
        ("the DSP block's wrapper is not the current channel", "rf.inc.c",
         "digital_rx_dsp_block_at(vhf, g_cur_khz); }", "digital_rx_dsp_block_at(vhf, 0u); }"),
        ("the fork's wrapper is not the current channel", "rf.inc.c",
         "digital_rx_at1846_fork_at(dsp_on, g_cur_khz); }", "digital_rx_at1846_fork_at(dsp_on, 0u); }"),
        ("the unkey goes back to the flat 0x4380", "rf.inc.c",
         rf, code_mutant(rf, r"at1846_write\(0x0A, rf_rx_0a\(\)\);", "at1846_write(0x0A, 0x4380);", scope=r"static void rf_tx_off\s*\(")),
        ("`pa safe` (the bench teardown) goes back to the flat 0x4380", "misc_cmds.inc.c",
         "        at1846_write(0x0A, rf_rx_0a());", "        at1846_write(0x0A, 0x4380);"),
        ("the unkey leaves the TX band word on 0x1F again", "rf.inc.c",
         "    rf_rx_bandpath(g_cur_khz);\n    pin_pe5_ext_pa(0);", "    pin_pe5_ext_pa(0);"),
        ("`pa safe` leaves the chip's T/R on TX", "misc_cmds.inc.c",
         "        rf_rx_bandpath(g_cur_khz);", "        /* band word left */"),
        ("rf_rx_0a gives the narrow-analog 0x4380 for DMR", "rf.inc.c",
         "? 0x4381u : (g_ana_wide ? 0x43A0u : 0x4380u); }", "? 0x4380u : (g_ana_wide ? 0x43A0u : 0x4380u); }"),
        ("a narrow analog channel keeps the wide 0x0A", "rf.inc.c",
         "(g_ana_wide ? 0x43A0u : 0x4380u)", "(g_ana_wide ? 0x43A0u : 0x43A0u)"),
        ("cal_sql49 grows its own formula again (a second implementation)", "rf.inc.c",
         "return cal_valid() ? cf_sql49(g_calimg, khz, sql, g_mode == MODE_ANALOG) : 0u;",
         "return cal_valid() ? (uint16_t)(cal_u8(0x09u) << 7) : 0u;"),
    ])


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad = check()
    if bad:
        print("check_sq_level: FAIL")
        for b in bad:
            print("  " + b)
        return 1
    print("check_sq_level: PASS — DMR SQ_LEVEL is ONE record (DMR_REC_6C) = stock sct_sq_level_6c; sent by name from "
          "dmr_rx_enter and `sq measure`; esp_6c mirrors it; analog = ANA_REC_6C by name in both analog tables; DMR map ends with stock's squelch (0x48 = 0x192F); unkey 0x0A = mode's RX value; UHF ref entry 12")
    return 0


if __name__ == "__main__":
    sys.exit(main())
