#!/usr/bin/env python3
"""check_analog_stock — the analog FM over and the analog receive state follow stock D878, and so does the DMR TX slot.

Each rule below is a sequence fact read from the stock D878 firmware, and each is one edit away from regressing, because
every one of them still "works" on the bench without it: the analog receive state after an FM over left as the transmit
map (0x58 0x8405, 0x44 0x09FF, 0x48 = the map's 0x1E3B, no STE detector), a mode entry that zeroes 0x60/0x62/0x65/0x66
(an 868-lineage claim), a key that writes no sub-audio (0x4e), no 0x59=0x0C50 and two unexplained tone registers
(0x35/0x36), no squelch-tail tone at all, an SCT 0x3c leading with the DMR byte in analog, an analog init that sends the
DMR-only 0x7a, and a literal DMR TX slot. This gate pins them:
  1. MIRROR: g_ana_rx44 == the u16 table at RX44_FLASH, read from the stock image.
  2. RX ENTRY (stock's receive entry, default branch): rf_ana_rx_entry writes stock's order — 0x30=0x4006, the
     tone-engine RMWs, gpio3, 0x64, 0x58=0x8085, 0x40=0x0030, 0x44 (RX table), gpio7, the tune, the STE detector, the 25
     kHz map, the squelch, 0x30=0x7006/0x7026 — and is run by EVERY analog receive path: the FM over's un-key, the mode
     entry (console and button), a channel change, and an analog boot. The mode entry zeroes nothing.
  3. KEY (stock's analog key arm): ... 0x0A twice (stock's two RMWs on the profile's value), 0x44, 0x41, 0x59=0x0C50,
     0x64, the sub-audio (0x4e=0x2002), 0x59=dev; no 0x35/0x36; the key's tune idles at 0x4006 and writes no squelch.
  4. STE: the release (the receive entry's reason 0x0a) turns the encoder on (0x4e=0x2602) for STE_TAIL_MS=250 while
     keyed, BEFORE the un-key; the tone values are 55.2/259.2 Hz (0x1590/0x6540); the detector is 7 hits / 15 misses and
     mutes the audio.
  5. SCT: 0x3c byte 0 = 0xC2 in analog, 0x7a withheld from the analog init and the engine converge (as stock's converge
     gates it) — and the withheld record stays OWED (dirty) so the first DMR converge sends it (stock never resets the
     SCT on a mode change, so its 0x7a is never lost; this firmware's FM entry loses it).
  6. DMR TX SLOT: 0x6f = 0x80|0x40|slot from the setting, no literal in either arm.
  7. MIC GAIN: k_mic_gain_tab == the stock table at MICGAIN_FLASH; the analog entry stages it (hw_mic_gain_stage_locked:
     P1/R0x3B + AGC 0x56/0x58) AFTER its SCT init, as stock's mode-common companion step 0xe/0xf; the analog mode fields
     load mic_gain_val(), not 0x00; the menu apply reaches analog (stock's menu apply has no mode check).
  8b. BAND WIDTH: the analog squelch base is stock's (wide 0x3E / narrow 0x34) and every 0x30 band choice goes through
      rf_bw_base (as stock: 25 kHz only for a wide analog channel); the squelch quick-open is 10 Wide / 6 Narrow
      (stock's). The 12.5 kHz profile itself is mirrored against stock by check_rxaudio_table.py.
  8. ANAMIC: the AnaMic-indexed tables are stock's bytes — g_ana_tx44_hi == TX44_FLASH and g_r64_b == the 31 bytes at
     R64_FLASH — and rf_reg64 indexes them as stock does (analog B[AnaMic*3+col] / B[15+...], digital B[9+col] /
     B[24+col]; no 868-style "-1", which skips AnaMic 0's write).
  9. SUB-AUDIO: subaudio.h's tables are the image's bytes — the nominal CTCSS list (TX encoder, stride 4, pad 0), the RX
     detect list, the RX thresholds and the DCS Golay rows (addresses in SA_TABLES) — and its constants are stock's
     (0x5b bias 0x404, DCS threshold 0x403, 134.4 Hz = 0x3480).
    --selftest  reintroduce each fault and prove it is caught
"""
import os, re, struct, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one
import check_rf_init as C

MON = fwsrc.MON
NAMES = ("rf.inc.c", "audio.inc.c", "mode_fm.inc.c", "engine.inc.c", "channels.inc.c", "main.c", "voice.inc.c",
         "mode_dmr.inc.c", "tx_sched.inc.c", "sct.inc.c", "settings_apply.inc.c", "subaudio.h")
RX44_FLASH = 0x080af1c8      # stock's analog RX 0x44 table (a flash VA)
MICGAIN_FLASH = 0x080ddbac   # stock's Mic Gain table, levels 1..5
TX44_FLASH = 0x080af1d2      # stock's analog TX 0x44 high bytes, by AnaMic
R64_FLASH = 0x080af1d6       # stock's 0x64 bytes, indexed from here
# the stock sub-audio tables (flash VAs)
SA_TABLES = (("SA_CTC_NOM", "SA_CTC_N", 51, 0x0809f53c, 4, "analog_key -> ctcss_tx_set (TX encoder)"),
             ("SA_CTC_DET", "SA_CTC_N", 51, 0x0809f608, 2, "subaudio_rx_setup -> ctcss_rx_set (RX detector)"),
             ("SA_CTC_THR", "SA_CTC_N", 51, 0x080aeee8, 2, "subaudio_rx_setup -> subaudio_threshold_set (RX thresholds)"),
             ("SA_DCS_GOLAY", "11", 11, 0x0809f524, 2, "dcs_parity (the DCS word's parity rows)"))


def img(addr, n):
    with open(C.IMAGE, "rb") as f:
        f.seek(addr - C.BASE)
        return f.read(n)


def strip(src):
    return re.sub(r"/\*.*?\*/", "", src, flags=re.S)


def body(src, sig):
    m = re.search(re.escape(sig) + r"\s*\{", src)
    if not m:
        return None
    j = m.end() - 1
    d = 0
    for k in range(j, len(src)):
        d += src[k] == "{"
        d -= src[k] == "}"
        if d == 0:
            return src[j:k + 1]
    return None


def in_order(text, toks):
    """index of each token in turn, each searched AFTER the previous; None where one is missing or out of order."""
    pos, out = 0, []
    for t in toks:
        i = text.find(t, pos)
        if i < 0:
            return t
        out.append(i); pos = i + len(t)
    return None


def load():
    return {n: strip(open(fwsrc.path(n), encoding="utf-8").read()) for n in NAMES}


def check(s):
    err = []
    rf, aud, fm, eng, ch, mn, vo, dm, ts, sc, sa = (s[n] for n in NAMES[:11])
    su = s["subaudio.h"]
    # 9. the sub-audio tables are stock's bytes (gated mirror, R-S1)
    for name, dim, n, addr, stride, fn in SA_TABLES:
        m = re.search(r"%s\[%s\]\s*=\s*\{([^}]*)\}" % (name, dim), su)
        got = [int(x, 0) for x in re.findall(r"(0x[0-9A-Fa-f]+|\d+)u?", m.group(1))] if m else None
        raw = img(addr, n * stride)
        want = [struct.unpack_from("<H", raw, i * stride)[0] for i in range(n)]
        if got != want:
            err.append("subaudio.h %s != stock %s @flash 0x%08x" % (name, fn, addr))
        if stride == 4 and any(struct.unpack_from("<H", raw, i * 4 + 2)[0] for i in range(n)):
            err.append("stock's %s pad half-words are not all 0 — the stride-4 reading is wrong" % name)
    for tok, why in ((r"#define SA_THR_BIAS\s+0x404u", "0x5b = thr + 0x404 (subaudio_threshold_set)"),
                     (r"#define SA_DCS_THR\s+0x403u", "DCS threshold 0x403 (subaudio_rx_setup's DCS arm)"),
                     (r"#define SA_DCS_HZ100\s+0x3480u", "134.4 Hz = 0x3480 (dcs_tx_set / dcs_rx_set 0x4a/0x4d)"),
                     (r"#define SA_CTC_N 51u", "51 standard tones (ctcss_index's `< 0x33`)")):
        if not re.search(tok, su):
            err.append("subaudio.h: " + why)
    # 1. mirror
    want = list(struct.unpack("<5H", img(RX44_FLASH, 10)))
    m = re.search(r"g_ana_rx44\[5\]\s*=\s*\{([^}]*)\}", rf)
    got = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]+)", m.group(1))] if m else None
    if got != want:
        err.append("g_ana_rx44 %s != stock at1846s_rx_volume table @0x%08x %s" % (got, RX44_FLASH, [hex(w) for w in want]))
    # 8. AnaMic tables
    for name, n, addr, fn in (("g_ana_tx44_hi", 5, TX44_FLASH, "at1846s_tx_volume"), ("g_r64_b", 31, R64_FLASH, "at1846s_set_64")):
        m = re.search(r"%s\[%d\]\s*=\s*\{([^}]*)\}" % (name, n), rf)
        got = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]+)", m.group(1))] if m else None
        want = list(img(addr, n))
        if got != want:
            err.append("%s %s != stock %s bytes @0x%08x %s" % (name, got, fn, addr, [hex(w) for w in want]))
    b = body(rf, "static uint16_t rf_reg64(int digital)")
    if not b:
        err.append("rf_reg64() is gone")
    else:
        for tok in ("digital ? 9u + g_r64_col : (unsigned)g_ana_mic * 3u + g_r64_col;", "unsigned lo = hi + 15u;",
                    "g_r64_b[hi] << 7) | g_r64_b[lo]"):
            if tok not in b:
                err.append("rf_reg64 does not index as stock at1846s_set_64 (missing `%s`)" % tok)
    # 8b. Band width: stock's narrow squelch base 0x34 and its nibble rule. Each rule IN ITS FUNCTION, not anywhere in
    # rf.inc.c (a dead copy elsewhere would pass), and the bypass check in BOTH polarities (`? 0x4000u : 0x7000u` and a
    # new `analog ? 0x7000u : 0x4000u` site).
    sq = body(rf, "static void rf_apply_squelch(uint32_t khz)") or ""
    if "s = (g_ana_wide ? 0x3e : 0x34) - 2*(int)g_sql_lvl;" not in sq:
        err.append("rf_apply_squelch: the analog base is not stock squelch_write's (wide 0x3E / narrow 0x34) - 2*level")
    bw = re.search(r"static\s+uint16_t\s+rf_bw_base\s*\(\s*void\s*\)\s*\{(.*?)\}", rf, re.S)
    if not bw or "return (g_mode != MODE_DMR && g_mode != MODE_DPMR && g_ana_wide) ? 0x7000u : 0x4000u;" not in bw.group(1):
        err.append("rf_bw_base: 0x30 bits 13:12 are not stock's at1846s_ctl30 rule (25 kHz only for a WIDE analog channel)")
    rest = rf.replace(bw.group(0), "") if bw else rf
    if re.search(r"\?\s*0x[47]000u\s*:\s*0x[47]000u", rest):
        err.append("a 0x30 band choice bypasses rf_bw_base (a `? 0x4000u : 0x7000u` / `? 0x7000u : 0x4000u` outside it)")
    # 2. RX entry order + callers
    b = body(rf, "static void rf_ana_rx_entry(uint32_t khz)")
    if not b:
        err.append("rf_ana_rx_entry() is gone")
    else:
        miss = in_order(b, ["at1846_write(0x30, 0x4006u)", "at1846_write(0x3A", "at1846_write(0x7A", "at1846_write(0x79",
                            "| 0x00C0u); at1846_write(0x1F", "at1846_write(0x64", "at1846_write(0x3A",
                            "at1846_write(0x58, 0x8085u)", "at1846_write(0x40, 0x0030u)", "at1846_write(0x44, rf_ana_rx_gain44())",
                            "| 0x8000u); at1846_write(0x1F", "rf_tune(khz)", "rf_ana_subaudio_rx()", "rf_ana_profile(khz)",
                            "rf_apply_squelch(khz)", "at1846_write(0x30, (uint16_t)(rf_bw_base() | 0x0006u)); at1846_write(0x30, (uint16_t)(rf_bw_base() | 0x0026u))", "rf_bandpath(khz, 0)"])
        if miss:
            err.append("rf_ana_rx_entry: stock chan_setup order broken at `%s`" % miss)
    fb = body(fm, "static int fm_over_impl(uint32_t khz, uint32_t hold_ms, const over_policy *p)")
    if not fb or in_order(fb, ["rf_ana_release(khz)", "hw_apply(&ht)", "rf_ana_rx_entry(rx)"]):
        err.append("fm_over_impl: the FM over must release (STE tail) BEFORE the un-key and run rf_ana_rx_entry AFTER it")
    # rule 10 THE FM SPLIT: stock's key tunes the channel's TX (TX = RX + the stored offset) and its receive entry the
    # RX. The over keys cs_tx_of(...) — the ONE rule, shared with the Tx Freq row and the record — BEFORE the key, and
    # comes back on rx, never on the TX frequency.
    if not fb or in_order(fb, ["const uint32_t rx = khz;", "khz = cs_tx_of(rx, g_chan_khz, g_chan_txoff_khz);", "hw_apply(&ht)",
                               "rf_ana_rx_entry(rx)"]):
        err.append("fm_over_impl: the over must key the channel's TX (khz = cs_tx_of(rx, ...)) and re-enter receive on rx")
    if fb and "rf_ana_rx_entry(khz)" in fb:
        err.append("fm_over_impl: rf_ana_rx_entry(khz) re-enters receive on the TX frequency of a split channel")
    # rule 11 THE WARM DMR->FM SWITCH = stock's converge on a RUNNING SCT: stop, PROCESS_MODE 0x80, restart, the receive
    # entry, then 6c 3d 39 3c 6b 2c and the restart — in that order — and the warm branch of analog_rx_entry touches NO
    # reset / blob / full AT1846S init / rails / 868 replay. Warm = a DMR arm in THIS SCT lifetime, decided before the
    # mode changes.
    wt = re.search(r"ARM_TABLE\(fm_warm_switch_tbl,(.*?)\n\);", fm, re.S)
    wt = wt.group(1) if wt else ""
    miss = in_order(wt, ["S_RAW(0x05, 0x19, 0x00)", "S_RAW(0x05, 0x18, 0x00, 0x00, 0x00)", "S_RAW(0x05, 0x1a, 0x80)",
                         "S_RAW(0x05, 0x18, 0x01, 0x00, 0x00)", "S_RAW(0x05, 0x19, 0x02)", "S_CALL(fm_s_rx_entry)",
                         "S_RAW(0x05, ANA_REC_6C)", "S_RAW(0x00, DMR_REC_3D)", "S_RAW(0x00, 0x39,", "S_RAW(0x00, 0x3c,0xc2,",
                         "S_RAW(0x00, DMR_REC_6B)", "S_RAW(0x05, 0x2c,", "S_RAW(0x05, 0x19, 0x00)", "S_RAW(0x05, 0x18, 0x01, 0x00, 0x00)",
                         "S_RAW(0x05, 0x19, 0x02)"]) if wt else "fm_warm_switch_tbl"
    if miss:
        err.append("fm_warm_switch_tbl: stock's DMR->FM converge order broken at `%s`" % miss)
    # NO HPL STEP IN THE SWITCH. Stock's switch has none: its HPL unmute is the answer to the SCT's 0x10
    # (ana_rx_service). An explicit unmute here would mask an event service that cannot read the SCT (chip select high,
    # check_burst_route RULE 9) (R-R6).
    if re.search(r"hw_hpl_unmute_locked|hw_hpl_mute_locked|F_HPL", wt):
        err.append("fm_warm_switch_tbl: the warm switch writes HPL itself — stock's has no HPL step; the unmute is the "
                   "answer to the SCT's 0x10 (ana_rx_service). A step here hides a dead event read")
    fsv = body(fm, "static void ana_rx_service(void)") or ""
    if not re.search(r"GD_BRR = HPI_CS;\s*\(void\)sct_drain_frames\(16\);\s*GD_BSRR = HPI_CS; hpi_data_in\(\);", fsv):
        err.append("ana_rx_service: the FM event read is not inside chip select (GD_BRR = HPI_CS ... GD_BSRR = HPI_CS; "
                   "hpi_data_in()) — with CS high every read returns the pull-ups and the SCT's 0x0c/0x10 are never lifted")
    if wt.count("S_CALL(fm_s_modes_fresh)") < 3:
        err.append("fm_warm_switch_tbl: stock's repeated PROCESS_MODE / WORK_MODE writes need fm_s_modes_fresh before each "
                   "(the dirty-field gate drops a repeat)")
    rxb = body(fm, "static void fm_s_rx_entry(void)")
    if not rxb or "rf_ana_rx_entry(g_cur_khz)" not in rxb:
        err.append("fm_s_rx_entry: the channel apply between the converges must be the receive entry rf_ana_rx_entry")
    wok = body(fm, "static int fm_warm_ok(void)")
    if not wok or "return sct_in_dmr_valid();" not in wok or "g_sct_loaded" in wok:
        err.append("fm_warm_ok: warm must be the DMR fast re-arm's own test, `return sct_in_dmr_valid();` (spec §7.1) — "
                   "not g_sct_loaded, which a power-up never sets (sct_boot_stream), so a booted radio always went cold (HW 2026-11-04)")
    ab = body(aud, "static void analog_rx_entry(void)")
    if ab:
        if in_order(ab, ["const int warm = fm_warm_ok();", "mon_set_mode(MODE_ANALOG);", "if(warm){", "fm_warm_switch();", "} else {"]):
            err.append("analog_rx_entry: warm/cold must be decided BEFORE the mode changes, then the warm branch runs fm_warm_switch")
        wb = re.search(r"if\(warm\)\{(.*?)\} else \{", ab, re.S)
        wb = wb.group(1) if wb else ""
        for tok in ("sct_reset_stock", "sct_boot", "sct_replay_init", "rf_init(", "rf_rails_on", "hpi_ensure", "rf_rxaudio_replay"):
            if tok in wb:
                err.append("analog_rx_entry: the WARM branch calls %s — the warm switch runs on the live SCT and AT1846S" % tok)
    if not ab or "rf_ana_rx_entry(" not in ab:
        err.append("analog_rx_entry (the button's analog mode entry) does not run rf_ana_rx_entry")
    if ab and re.search(r"at1846_write\(0x6[0256],\s*0\)", ab):
        err.append("analog_rx_entry zeroes 0x60/0x62/0x65/0x66 again — stock's map writes 203E/2346/248A/FF2E")
    # 12. FM -> DMR on a chip that still holds the DMR front: the tail + the records FM changed (stock's 6c 3d 39 3c 6b
    # 2c), never the cold front's 2d / 79 / VOCODER_SEL load / EQ; only from FM, and only while the arm that loaded the
    # front belongs to this SCT lifetime.
    rt = re.search(r"ARM_TABLE\(dmr_fm_return_front,(.*?)\n\);", dm, re.S)
    rt = rt.group(1) if rt else ""
    miss = in_order(rt, ["S_RAW(0x05, DMR_REC_6C)", "S_RAW(0x00, DMR_REC_3D)", "S_RAW(0x00, 0x39,", "S_RAW(0x00, DMR_REC_3C)",
                         "S_RAW(0x00, DMR_REC_6B)", "S_RAW(0x05, 0x2c,"]) if rt else "dmr_fm_return_front"
    if miss:
        err.append("dmr_fm_return_front: stock's FM->DMR records (6c 3d 39 3c 6b 2c) broken at `%s`" % miss)
    for tok in ("0x2d", "0x79", "0x10,", "0x70", "0x1c", "0x69", "0x68"):
        if re.search(r"S_RAW\(0x0[05],\s*" + re.escape(tok), rt):
            err.append("dmr_fm_return_front sends %s — a cold-front field stock's FM->DMR does not touch" % tok.rstrip(","))
    fh = body(dm, "static int dmr_front_held(void)")
    if not fh or "g_radio_arm_gen != 0u" not in fh or "g_radio_arm_gen == g_sct_gen" not in fh:
        err.append("dmr_front_held: the front is held only while a DMR arm of THIS SCT lifetime loaded it "
                   "(g_radio_arm_gen != 0u && g_radio_arm_gen == g_sct_gen) — any reset (the cold FM entry's included) voids it")
    da = body(dm, "static void dmr_drv_arm(const engine_ctx *c, int front)")
    if not da or in_order(da, ["const int fm_return = front && from_analog && dmr_front_held();", "if(fm_return) front = 0;",
                               "if(from_analog) dmr_drv_rx_leave();", "if(fm_return) run_table(dmr_fm_return_front);",
                               "run_table(front ? dmr_rx_enter : dmr_rx_armtail());"]):
        err.append("dmr_drv_arm: from FM with the front held -> receiver idle, the FM-changed records, then the TAIL "
                   "(whose CARRIER_READY 02 commits them); decided only on a full entry FROM analog")
    # #159: "from analog" is the CHIP's receiver as well as g_mode. A DMR boot runs the analog channel entry
    # (sct_replay_init: PROCESS_MODE 80, WORK_MODE 01, CARRIER_READY 02) while g_mode already reads DMR from the settings;
    # asking g_mode alone sent the cold table onto that running receiver (the SCT silent ~1.94 s on 00 10 04, then 17 01:
    # 23 of ~571 flash boots). The stamp is bound to the SCT lifetime and cleared by the receiver idle.
    if not da or in_order(da, ["const int from_fm = (g_mode == MODE_ANALOG);",
                               "const int from_analog = from_fm || sct_ana_rx_live();"]):
        err.append("dmr_drv_arm: from_analog asks only g_mode — a DMR boot's arm skips the receiver idle and sends the "
                   "cold table onto the analog receiver the boot's channel entry left running (#159)")
    # ...but the FM-return counters (`audio ste` FM->DMR fast=/full=, the #389/#352 measurement) count the operator's FM
    # switch only: keyed on the chip's state they would add one "full FM return" per boot that nobody made.
    if not da or "if(from_fm){ if(fm_return) g_fmret_fast++; else g_fmret_full++;" not in da:
        err.append("dmr_drv_arm: the FM->DMR counters must count FM switches (from_fm), not every arm that idles an "
                   "analog receiver — each boot would read as a full FM return (#159)")
    sri = body(aud, "static void sct_replay_init(void)")
    if not sri or "g_sct_ana_rx = 1u; g_sct_ana_rx_gen = g_sct_gen;" not in sri:
        err.append("sct_replay_init does not stamp the running analog receiver (g_sct_ana_rx / g_sct_ana_rx_gen) — #159")
    live = body(sc, "static int sct_ana_rx_live(void)")
    if not live or "g_sct_ana_rx && g_sct_ana_rx_gen == g_sct_gen" not in live:
        err.append("sct_ana_rx_live: the analog-receiver stamp must be bound to the SCT lifetime (g_sct_gen) — a reset "
                   "leaves no receiver running")
    lv = body(dm, "static void dmr_drv_rx_leave(void)")
    if not lv or in_order(lv, ["run_table(dmr_rx_leave_tbl);", "g_sct_ana_rx = 0u;"]):
        err.append("dmr_drv_rx_leave: the receiver idle must clear the analog-receiver stamp after its table (#159)")
    # `hw mode analog|dmr` is not a second entry: it calls radio_mode_entry, whose analog case is analog_rx_entry
    # (checked above to run rf_ana_rx_entry) — the console and the button share ONE function (R-U1).
    hb = body(eng, "static int hw_set_mode(uint8_t mode)")
    if not hb or not re.search(r"if\(mode == MODE_ANALOG \|\| mode == MODE_DMR\)\{[^}]*radio_mode_entry\(mode\)", hb):
        err.append("hw_set_mode (the console's mode switch) does not route analog/dmr through radio_mode_entry — R-U1")
    rm = body(eng, "static int radio_mode_entry(uint8_t mode)")
    if not rm or not re.search(r"case MODE_ANALOG:\s*analog_rx_entry\(\);", rm):
        err.append("radio_mode_entry's analog case is not analog_rx_entry — R-U1")
    # a channel change goes through THE channel setter (radio_set_channel_khz), which owns the analog branch. The memory
    # channels: chan_select (the knob, the menu, the Channels list, `chan <n>`) applies the channel's Rx Freq as the
    # menu's own SET_FREQ, which settings_service performs through that setter — one path (R-U1).
    cb = body(ch, "static int chan_select(int slot)")
    sb = body(ch, "static int radio_set_channel_khz(uint32_t khz, int tune_now)")
    sv = body(sa, "static void settings_service(void)")
    # the SAME-MODE retune branch, by its condition: the FM->DMR branch also applies SET_FREQ, so a bare substring would pass
    # with this one rewritten to tune behind the service (R-C5)
    if not cb or not re.search(r"else if\(r\.rx_khz != g_chan_khz\)\{\s*\(void\)chan_apply_field\(SET_FREQ, r\.rx_khz\);", cb) or not sv or \
            not re.search(r"case SET_FREQ:\s*if \(!radio_set_channel_khz\(v, 0\)\)", sv) or not sb or \
            not re.search(r"if\(g_mode == MODE_ANALOG\)\{\s*rf_ana_rx_entry\(khz\);", sb):
        err.append("chan_select: an analog channel change does not run stock's receive entry (SET_FREQ -> radio_set_channel_khz)")
    # a power-up into FM is a DMR boot, then the warm switch: the analog boot branch queues the DMR boot arm in DMR mode
    # under the quiet window, flagged for FM; the arm's success ends in the ONE mode switch, hw_set_mode(MODE_ANALOG)
    # (warm). The receive entry is the switch's fm_s_rx_entry, checked above — not a bare call in main().
    ab = mn[mn.find("} else if(g_mode == MODE_ANALOG && g_rf_final == 0x1846){"):] if "} else if(g_mode == MODE_ANALOG && g_rf_final == 0x1846){" in mn else ""
    ab = ab[:ab.find("\n    }\n")] if "\n    }\n" in ab else ab
    miss = in_order(ab, ["mon_set_mode(MODE_DMR);", "audio_quiet_begin();", "g_boot_arm_to_fm = 1;", "g_boot_arm_pending = 1;"])
    if not ab or miss or "rf_ana_rx_entry(" in ab:
        err.append("main(): the FM boot must be the DMR boot arm (mon_set_mode(MODE_DMR), audio_quiet_begin(), g_boot_arm_to_fm = 1, "
                   "g_boot_arm_pending = 1) and nothing analog of its own%s" % ((" — missing: %s" % miss) if miss else ""))
    pre = mn[:mn.find("audio_boot_seq();")] if "audio_boot_seq();" in mn else ""
    if re.search(r"mon_set_mode\(MODE_ANALOG\)", pre[pre.rfind("if(g_boot_audio){"):] if "if(g_boot_audio){" in pre else pre):
        err.append("main(): the boot SCT init runs in analog again (every boot inits as DMR)")
    fd = body(dm, "static void boot_arm_fm_done(int armed)") or ""
    if "hw_set_mode(MODE_ANALOG)" not in fd or "g_boot_arm_to_fm = 0;" not in fd:
        err.append("boot_arm_fm_done: must clear g_boot_arm_to_fm and enter the channel through the ONE switch, hw_set_mode(MODE_ANALOG)")
    bs = body(dm, "static void boot_arm_service(void)") or ""
    # the ok verdict may record itself (g_boot_arm_done, the tone hold) AFTER the FM switch — nothing else may follow it
    # (check_local_tone owns the flag itself)
    if not re.search(r"dmr_status_post\(\);\s*boot_arm_fm_done\(1\);\s*(g_boot_arm_done = 1u;\s*)?\}\s*$", bs) or bs.count("boot_arm_fm_done(0);") < 3:
        err.append("boot_arm_service: a landed arm must end with boot_arm_fm_done(1) and each give-up (dead / silent / refused) "
                   "with boot_arm_fm_done(0) — or an FM power-up is left in DMR")
    # 3. key map
    tb = body(rf, "static void rf_tx_map(uint32_t khz, int narrow)")
    ana = tb[tb.find("} else {"):] if tb and "} else {" in tb else ""
    miss = in_order(ana, ["at1846_write(0x58, 0x8405)", "at1846_write(0x40, 0x0030)", "rf_ana_profile(khz)",
                          "uint16_t a0a = rf_0a_padrv(rf_rx_0a());", "(void)at1846_read(0x0A); at1846_write(0x0A, a0a);",
                          "(void)at1846_read(0x0A); at1846_write(0x0A, rf_0a_pabias(a0a));", "at1846_write(0x44, rf_ana_tx_gain44())",
                          "at1846_write(0x41, 0x070F)", "at1846_write(0x59, 0x0C50)", "at1846_write(0x64",
                          "rf_ana_subaudio_tx()", "at1846_write(0x59, rf_tx_dev59_khz(khz, rf_sa_tx_dcs()))"])
    if miss:
        err.append("rf_tx_map analog arm: stock analog_key order broken at `%s`" % miss)
    # the two 0x0A modifies are stock's arithmetic on the profile's value — wide 0x43A0 -> 3BA0/3BA0, narrow
    # 0x4380 -> 3B80/3BA0 — not the wide result as a literal on every channel
    if "static inline uint16_t rf_0a_padrv(uint16_t r){ return (uint16_t)((r & 0x87FFu) | (7u << 11)); }" not in rf \
            or "static inline uint16_t rf_0a_pabias(uint16_t r){ return (uint16_t)((r & 0x780Fu) | 0x03A0u); }" not in rf:
        err.append("rf_0a_padrv / rf_0a_pabias are not stock's at1846s_pa_drive(7) = (r & 0x87FF) | 7<<11 and at1846s_pa_bias = "
                   "(r & 0x780F) | 0x3A0")
    if re.search(r"at1846_write\(0x0A,\s*0x3B[0-9A-Fa-f]{2}u?\)", ana):
        err.append("rf_tx_map's analog arm writes 0x0A as a literal — stock computes both writes from the profile's 0x0A, so a "
                   "NARROW key's first write is 0x3B80")
    if re.search(r"at1846_write\(0x3[56],", ana):
        err.append("rf_tx_map analog arm writes 0x35/0x36 — stock's analog key writes neither")
    # the key's sub-audio is ONE C function per stock function, dispatched by the TX type: the no-tone arm is the plain
    # key arm (rules 3-4); CTCSS encodes the NOMINAL list, DCS the reversed word.
    sb = body(rf, "static void rf_ana_ste_park(void)")
    if not sb or in_order(sb, ["at1846_write(0x4A, rf_ste_hz100())", "at1846_write(0x4D, rf_ste_hz100())", "at1846_write(0x4E, 0x2002u)"]):
        err.append("rf_ana_ste_park != ste_park (STE park 0x4a/0x4d, then 0x4e=0x2002)")
    db = body(rf, "static void rf_ana_subaudio_tx(void)")
    if not db or in_order(db, ["switch(sa_type(g_sa_tx))", "case SA_T_CTC: rf_sa_ctc_tx(g_sa_tx);", "case SA_T_DCS: rf_sa_dcs_tx(g_sa_tx);",
                               "default:       rf_ana_ste_park();"]):
        err.append("rf_ana_subaudio_tx is not analog_key's dispatch by the channel's TX type (CTCSS / DCS / none)")
    cb = body(rf, "static void rf_sa_ctc_tx(uint16_t v)")
    if not cb or "SA_CTC_NOM[sa_ctc_idx(v)] * 10u" not in cb or "SA_CTC_DET" in cb or "0x2602u | sa_shift(SA_CTC_STE)" not in cb:
        err.append("rf_sa_ctc_tx != ctcss_tx_set (0x4a/0x4d = the NOMINAL tone x 10, 0x4e = 0x2602 | shift) — TX must not use the detect list")
    tb2 = body(rf, "static void rf_sa_dcs_tx(uint16_t v)")
    if not tb2 or in_order(tb2, ["sa_dcs_reg(sa_dcs_code(v))", "at1846_write(0x4A, SA_DCS_HZ100)", "at1846_write(0x4D, SA_DCS_HZ100)",
                                 "at1846_write(0x4B,", "at1846_write(0x4C,", "sa_dcs_inv(v) ? 0x2582u : 0x2482u"]):
        err.append("rf_sa_dcs_tx != dcs_tx_set (0x4a/0x4d 134.4 Hz, 0x4b/0x4c the reversed word, 0x4e 0x2482/0x2582)")
    tu = body(rf, "static int rf_tune_run(uint32_t khz)")
    if not tu or "uint16_t idle = 0x4006u;" not in tu:
        err.append("rf_tune: the idle write must be 0x4006 in every mode (at1846s_idle)")
    if not tu or "if(!g_tx_active && !g_tune_from_tx) rf_apply_squelch(khz);" not in tu:
        err.append("rf_tune: the KEY's tune writes squelch — stock's key (analog_key) writes none")
    # 4. STE
    if not re.search(r"return \(g_ste == 1u\) \? 0x1590u : 0x6540u;", rf):
        err.append("STE tone values moved off stock's 0x1590 (55.2 Hz) / 0x6540 (259.2 Hz)")
    if not re.search(r"#define STE_TAIL_MS 250u", rf):
        err.append("STE tail is not stock's ste_tail = 25 x 10 ms = 250 ms")
    rb = body(rf, "static void rf_ana_release(uint32_t khz)")
    # reason 0x0a by the TX type: CTCSS (CTC Ste 0) no tail; DCS always the 134.4 Hz tail; none = the STE tail (rule 4)
    if not rb or in_order(rb, ["| 0x00C0u); at1846_write(0x1F", "pin_pa7_audio(0)", "if(!g_tx_active) return;",
                               "if(t == SA_T_CTC) return;", "if(t != SA_T_DCS && !g_ste) return;",
                               "at1846_write(0x59, rf_tx_dev59_khz(khz, rf_sa_tx_dcs()))", "at1846_write(0x4E, 0x2602u)", "STE_TAIL_MS"]):
        err.append("rf_ana_release != stock reason 0x0a (gpio3, PA7, by TX type: CTCSS no tail / DCS + none the 0x4e=0x2602 tail)")
    xb = body(rf, "static void rf_ana_ste_rx(void)")
    if not xb or in_order(xb, ["at1846_write(0x4A, f)", "at1846_write(0x4D, f)", "at1846_write(0x4E", "at1846_write(0x58",
                               "| 0x21u)", "at1846_write(0x5B, (uint16_t)(k + 0x404u))", "at1846_write(0x4D, f)", "| 0x28u)"]) \
            or "(g_ste == 1u) ? 0x2220u : 0x0200u" not in xb:
        err.append("rf_ana_ste_rx != ste_rx_set (the STE detector setup)")
    # stock's dispatch by the RX type; CTCSS detects with the DETECT list + thresholds, DCS with its own detector
    ub = body(rf, "static void rf_ana_subaudio_rx(void)")
    if not ub or in_order(ub, ["sa_det_reset(&g_sa_det);", "g_sa_rx_cfg = g_sa_rx;", "switch(sa_type(g_sa_rx))",
                               "case SA_T_CTC: rf_sa_ctc_rx(g_sa_rx);", "case SA_T_DCS: rf_sa_dcs_rx(g_sa_rx);", "default:       rf_ana_ste_rx();"]):
        err.append("rf_ana_subaudio_rx is not subaudio_rx_setup's dispatch (detector reset, configured tone recorded, CTCSS / DCS / STE)")
    rb2 = body(rf, "static void rf_sa_ctc_rx(uint16_t v)")
    if not rb2 or "SA_CTC_DET[i] * 10u" not in rb2 or "SA_CTC_NOM" in rb2 or in_order(rb2, [
            "at1846_write(0x5B, (uint16_t)(SA_CTC_THR[i] + SA_THR_BIAS))", "at1846_write(0x4A, f)", "at1846_write(0x4D, f)",
            "(r & 0x3FFFu) | sa_shift(SA_CTC_STE)", "(uint16_t)(r & 0xFFF7u)", "(r & 0xFFC0u) | 0x21u"]):
        err.append("rf_sa_ctc_rx != subaudio_threshold_set + ctcss_rx_set (0x5b thr, 0x4a/0x4d the DETECT list x 10, 0x4e, 0x58 &~8, 0x3a |0x21)")
    rb3 = body(rf, "static void rf_sa_dcs_rx(uint16_t v)")
    if not rb3 or in_order(rb3, ["at1846_write(0x5B, (uint16_t)(SA_DCS_THR + SA_THR_BIAS))", "at1846_write(0x4B,", "at1846_write(0x4C,",
                                 "at1846_write(0x4A, SA_DCS_HZ100)", "at1846_write(0x4D, SA_DCS_HZ100)", "sa_dcs_inv(v) ? 0x2582u : 0x2482u",
                                 "(uint16_t)(r & 0xFFF7u)", "sa_dcs_inv(v) ? 0x2Cu : 0x2Au"]):
        err.append("rf_sa_dcs_rx != subaudio_threshold_set(0x403) + dcs_rx_set (0x5b, the word, 134.4 Hz, 0x4e, 0x58 &~8, 0x3a 0x2a/0x2c)")
    # stock's quick-open threshold follows the Band width: (0x21 & 0xF) < (wide ? 10 : 6), where wide = analog AND
    # chan[8] bits 5:4 != 0 (a WIDE analog channel)
    if "#define SQ_QUAL_TH_WIDE   10u" not in aud or "#define SQ_QUAL_TH_NARROW  6u" not in aud \
            or "static uint8_t sq_qual_th(void){ return g_ana_wide ? SQ_QUAL_TH_WIDE : SQ_QUAL_TH_NARROW; }" not in aud:
        err.append("sq_qual_th is not stock's sq_quality_threshold choice (Wide 10, Narrow 6, on g_ana_wide = chan_is_wide)")
    qb = body(aud, "static void squelch_poll(void)")
    if not qb or "g_sq_good = (uint8_t)(g_sq_q < sq_qual_th());" not in strip(qb) or "SQ_QUAL_TH_" in strip(qb):
        err.append("squelch_poll's quality verdict does not use sq_qual_th() — a Narrow channel would open on stock's "
                   "Wide threshold")
    # the tail detector's 7 / 15, the CTCSS 5 / 15 and the DCS 5 / 90 are subaudio.h's (subaudiohost, 14 mutants); what
    # this pins is the WIRING: the poll steps the ONE detector state from this poll's 0x1c and the RX tone the entry
    # CONFIGURED (not the live setting), with the armed rule, and the speaker follows stock's decision.
    if not qb or in_order(qb, ["g_sq_cmp  = at1846_read(0x1C);", "const uint8_t rt = sa_type(g_sa_rx_cfg);",
                               "(rt == SA_T_DCS) || (rt == SA_T_OFF && g_ste_rx_armed && g_ste_rx_armed == g_ste)",
                               "sa_poll(&g_sa_det, g_sq_cmp, rt, sa_dcs_inv(g_sa_rx_cfg), g_sa_sq_tone, g_ste != 0u, SA_CTC_STE, armed);",
                               "stock_indicator_update(1, g_kf_monitor || sa_audio_open(&g_sa_det, g_sq_state, g_sa_sq_tone), 0)"]):
        err.append("squelch_poll: the sub-audio detector (subaudio.h sa_poll from the configured RX tone) does not gate the audio "
                   "as stock's sq_flags_poll / tone_squelch_open")
    # 5. SCT
    cf = body(rf, "static int analog_cfg3c_fill(uint8_t *out12)")
    if not cf or "out12[1]=(g_mode == MODE_ANALOG && g_ana_wide) ? 0xC2u : 0xC0u;" not in strip(cf).split("#else")[0]:
        err.append("0x3c byte 0 is not 0xC2 on a WIDE analog channel only (sct_analog_cfg_3c sets sct_3c_flags bit 1 only when "
                   "chan[8] bits5:4 == 1, a 25 kHz analog channel; narrow and DMR = 0xC0)")
    # a Band width change in FM re-sends the 0x3c record (stock marks the record dirty and its converge sends it)
    if not re.search(r"static void rf_bandwidth_live\(void\)\{ if\(g_mode == MODE_ANALOG && !g_tx_active\)\{ analog_cfg3c_resend\(\);", rf):
        err.append("rf_bandwidth_live does not re-send the SCT 0x3c record on a Band width change in FM (stock sct_analog_cfg_3c "
                   "marks state 0x0d dirty)")
    rb3 = body(aud, "static void analog_cfg3c_resend(void)") or ""
    if "c.pay[0] != 0x3Cu" not in rb3 or "sct_field_send(c.t, c.pay, c.n, MODE_ANALOG" not in rb3:
        err.append("analog_cfg3c_resend does not send the init table's 0x3c record through sct_field_send")
    ib = body(aud, "static void sct_replay_init(void)")
    if not ib or not re.search(r"if\(g_mode == MODE_ANALOG && t == 0x05u && fld == 0x7Au\)\{ g_init_7a_withheld\+\+; continue; \}", ib):
        err.append("the analog init sends DMR_OFFSET 0x7a (stock: DMR only, sct_mode_init case 0x12)")
    if "if(i == HW_B_OFFSET && g_mode != MODE_DMR){ g_init_7a_withheld++; continue; }" not in eng:
        err.append("the engine converge re-sends DMR_OFFSET 0x7a outside DMR after an SCT reboot (`hw mode analog`)")
    # ...and the withheld record STAYS OWED: clearing `dirty` there makes the shadow believe the SCT holds a 0x7a it was
    # never sent, so FM->DMR (no SCT reboot) keys DMR on the reset-default DMR_OFFSET until an MCU reboot (measured on
    # air: every data over 0/5 without the record, 5/5 with it).
    if re.search(r"if\(i == HW_B_OFFSET && g_mode != MODE_DMR\)\{[^}]*dirty\s*=\s*0", eng):
        err.append("the converge's 0x7a withhold clears `dirty`: the record is then believed sent and FM->DMR never sends it")
    # 6. DMR TX slot
    if not re.search(r"return \(uint8_t\)\(0x80u \| 0x40u \| \(\(g_dmr_ts == 2u\) \? 2u : 1u\)\);", vo):
        err.append("dmr_tx_callslot != stock call_slot_encode (0x80 | 0x40 | slot)")
    if re.search(r"S_FIELD\(F_CALLSLOT,\s*0x[0-9a-fA-F]+\)", dm):
        err.append("a DMR arm keys with a LITERAL call slot — the slot must come from the setting (dmr_s_callslot)")
    if dm.count("S_CALL (dmr_s_callslot)") < 2:
        err.append("dmr_tx_arm and dmr_data_arm must both key with dmr_s_callslot")
    # every other TX CALL_SLOT writer takes the key's value too (not a literal 0x80). RX's 0x00 is not written through
    # these.
    for name, src in (("engine.inc.c", eng), ("mode_dmr.inc.c", dm)):
        if re.search(r"hw_set\(F_CALLSLOT,\s*0x[0-9a-fA-F]+", src):
            err.append("%s writes F_CALLSLOT as a literal — use dmr_tx_callslot()" % name)
    # 7. the digital RX entry runs stock's RX sub-audio (every mode) FIRST and writes no 0x4E literal (0x2002 belongs to
    #    the KEY, not the receive entry)
    m = re.search(r"static void digital_rx_at1846_fork_at\(int dsp_on, uint32_t khz\)\{(.*?)\n\}", rf, re.S)   # the implementation
    code = re.sub(r"/\*.*?\*/", "", m.group(1) if m else "", flags=re.S)
    i_sub, i_map = code.find("rf_ana_subaudio_rx();"), code.find("digital_rx_dsp_block_at(")
    if not m or i_sub < 0 or (i_map >= 0 and i_map < i_sub):
        err.append("digital_rx_at1846_fork does not run rf_ana_subaudio_rx() before the receive map — stock's RX entry "
                   "chan_setup runs subaudio_rx_setup on a digital channel too, ahead of at1846s_map_digital")
    if re.search(r"at1846_write\(0x4E,", code):
        err.append("digital_rx_at1846_fork writes 0x4E — no stock RX path does on a digital channel; 0x2002 is the "
                   "digital KEY's (analog_key -> at1846s_set_4e)")
    # 8. stock's RX CALL_SLOT answer: voice-LC burst -> 6f = its slot, the 0x0d teardown -> 6f = 00; one driver-layer
    #    writer
    vh = re.search(r"if\(aesfh_lc_is_voice_header\(b, n\)\)\{(.*?)\n        \}\n", sc, re.S)
    vb = vh.group(1) if vh else ""
    if "g_rx_cslot_owed = sl;" not in vb:
        err.append("lc77_note does not owe the CALL_SLOT answer to a voice-LC burst (stock dmr_call_slot_answer(2|0x13))")
    # stock answers once per call and again after a non-header event; its talker compare is a no-op (the value is copied
    # before it runs), so there is no slot/talker rule.
    if not re.search(r"if\(!g_rx_cslot_ans \|\| g_rx_cslot_nonhdr\)\{\s*g_rx_cslot_owed = sl; g_rx_cslot_ans = sl; g_rx_cslot_nonhdr = 0u;", vb):
        err.append("lc77_note does not answer a voice-LC header ONCE per call + after a non-header event, as stock "
                   "(canonical capture: two identical `77 43 01` headers, one `6f 01`)")
    if "g_rx_cslot_src" in sc:
        err.append("lc77_note compares the talker — stock's talker compare is a no-op")
    if not re.search(r"else if\(\(b\[1\] & 0x4Fu\) == 0x00u\) g_rx_cslot_nonhdr = 1u;", sc):
        err.append("a PI header (event 0x24) does not re-open the CALL_SLOT answer, as stock's dmr_call_slot_answer")
    if not re.search(r"if\(\(b\[1\] & 0x4Fu\) == 0x02u\)\{ g_rx_cslot_owed = RX_CSLOT_OWE_ZERO;", sc) \
            or "sct_rx_callslot(v == RX_CSLOT_OWE_ZERO ? 0u : v)" not in dm:
        err.append("a Terminator LC is not answered with `6f 00` (stock dmr_lc_decode_and_apply, fa52 = 1)")
    if not re.search(r"if\(\(b\[1\] & 0x4Fu\) == 0x02u\)\{ g_rx_cslot_owed = RX_CSLOT_OWE_ZERO; g_rx_cslot_ans = 0u; \}", sc):
        err.append("a Terminator LC does not end the CALL_SLOT latch (stock dmr_rx_terminator clears 263f/640): a re-key's next "
                   "header goes unanswered")
    if "g_rx_cslot_nonhdr = 0u;" not in (re.search(r"static void rx_callslot_forget\(void\)\{[^\n]*", sc) or [""])[0]:
        err.append("rx_callslot_forget() leaves the non-header latch set")
    for site, txt in (("lc77_census_reset (the crypto arm)", sc), ("sct_new_lifetime", sc), ("dmr_drv_tx_key", dm),
                      ("dmr_data_key", dm)):   # the data over's key ends the received call too
        fn = {"lc77_census_reset (the crypto arm)": r"static void lc77_census_reset\(void\)\{(.*?)\n\}",
              "sct_new_lifetime": r"static void sct_new_lifetime\(const char \*why\)\s*\{(.*?)\n\}",
              "dmr_drv_tx_key": r"static void dmr_drv_tx_key\(const engine_ctx \*c\)\{(.*?)\n\}",
              "dmr_data_key": r"static void dmr_data_key\(const engine_ctx \*c\)\{(.*?)\n\}"}[site]
        mm = re.search(fn, txt, re.S)
        if not mm or "rx_callslot_forget();" not in mm.group(1):
            err.append("%s does not forget the RX CALL_SLOT state — an owed answer leaks into the next hunt as `6f 01` "
                       "" % site)
    if "if(g_rx_cslot_owed){ uint8_t v = g_rx_cslot_owed; g_rx_cslot_owed = 0u; sct_rx_callslot(" not in dm:
        err.append("dmr_rx_tick does not send the owed RX CALL_SLOT")
    # the teardown forgets the ended call's latch BEFORE its own sends' drains, keeping the 6f 00 verdict
    td = dm.find("uint8_t cur = g_rx_cslot_cur;")
    if td < 0 or not (td < dm.find("rx_callslot_forget();", td) < dm.find("dmr_rx_pm82_hunt();", td) < dm.find("if(cur) sct_rx_callslot(0u);", td)):
        err.append("the 0x0d teardown forgets the CALL_SLOT latch AFTER its own drains — a fast re-key's header lifted by them "
                   "is erased and never answered")
    if "if(cur) sct_rx_callslot(0u);" not in dm:
        err.append("the 0x0d teardown does not put RX CALL_SLOT back to 00 (stock: `1a 82` then `6f 00`)")
    # 7. the mic gain, stock's in analog as in DMR
    mt = re.search(r"k_mic_gain_tab\[5\]\s*=\s*\{([^}]*)\}", eng)
    if not mt or [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", mt.group(1))] != list(img(MICGAIN_FLASH, 5)):
        err.append("k_mic_gain_tab is not stock's Mic Gain table at flash 0x080ddbac (mic_gain_apply)")
    ab = body(aud, "static void analog_rx_entry(void)") or ""
    if in_order(ab, ("sct_replay_init();", "hw_mic_gain_stage_locked();")) is not None:
        err.append("the analog entry does not stage the Mic Gain (hw_mic_gain_stage_locked) after its SCT init — stock's companion "
                   "step 0xe/0xf runs on every mode load; the FM over's mic sat at 0 dB")
    lm = body(eng, "static void hw_load_mode_fields(uint8_t mode)") or ""
    ca = lm[lm.find("case MODE_ANALOG:"):lm.find("case MODE_DMR:")] if "case MODE_ANALOG:" in lm else ""
    if "hw_set(F_MICL,     mic_gain_val());" not in ca:
        err.append("the analog mode fields do not load F_MICL = mic_gain_val() (stock: the Mic Gain level, not 0x00)")
    ap = body(eng, "static void hw_mic_gain_apply(uint8_t lvl)") or ""
    if "g_mode != MODE_DMR && g_mode != MODE_ANALOG" not in ap:
        err.append("the menu Mic Gain apply skips analog (stock menu_apply case 0xc stages it with no mode check)")
    if re.search(r"f\[0\]\s*=\s*0x6[fF];\s*f\[1\]\s*=\s*0x[0-9a-fA-F]+", ts):
        err.append("tx_sched.inc.c's per-cycle converge sends CALL_SLOT as a literal — use dmr_tx_callslot()")
    return err


def selftest():
    s = load()
    muts = [
        ("subaudio.h", "     630,  671,  693", "     630,  670,  693", "RX detect table = the nominal list"),
        ("subaudio.h", "     625,  670,  693", "     625,  671,  693", "TX encoder table = the detect list"),
        ("subaudio.h", "0x809u, 0x809u, 0x808u", "0x809u, 0x808u, 0x808u", "an RX threshold off stock"),
        ("subaudio.h", "#define SA_THR_BIAS  0x404u", "#define SA_THR_BIAS  0x400u", "0x5b bias off stock"),
        ("rf.inc.c", "{0x07F9,0x08F9,0x09F9,0x0AF9,0x0CF9}", "{0x07F9,0x08F9,0x09FF,0x0AF9,0x0CF9}", "RX 0x44 table off stock"),
        ("rf.inc.c", "    at1846_write(0x58, 0x8085u);", "    at1846_write(0x58, 0x8405u);", "RX keeps the TX pre-emphasis"),
        ("rf.inc.c", "    rf_ana_subaudio_rx();", "", "no STE detector at RX entry"),
        ("rf.inc.c", "    rf_ana_profile(khz);                                                                  \n    rf_apply_squelch(khz);", "    rf_ana_profile(khz);", "RX entry leaves the map's 0x48"),
        ("mode_fm.inc.c", "    rf_ana_rx_entry(rx); ", "    ", "FM over un-keys into the TX state"),
        ("mode_fm.inc.c", "    khz = cs_tx_of(rx, g_chan_khz, g_chan_txoff_khz);", "", "the split channel keys its RX (no Tx Freq)"),
        ("mode_fm.inc.c", "    rf_ana_rx_entry(rx); ", "    rf_ana_rx_entry(khz); ", "a split over comes back on the TX frequency"),
        ("mode_fm.inc.c", "    rf_ana_release(khz);", "", "no release / no STE tail"),
        ("audio.inc.c", "    rf_ana_rx_entry(g_cur_khz);\n", "    at1846_write(0x60, 0);\n", "mode entry zeroes 0x60 again"),
        ("mode_fm.inc.c", "    S_RAW(0x05, 0x2c, 0x0d, 0xac),", "", "warm switch drops MOD_GAIN"),
        ("mode_fm.inc.c", "    S_RAW(0x05, 0x1a, 0x80),", "    S_RAW(0x05, 0x1a, 0x82),", "warm switch sets the DMR PROCESS_MODE"),
        ("mode_fm.inc.c", "    S_CALL(fm_s_modes_fresh),", "", "a stock repeat left to the dirty-field gate"),
        ("mode_fm.inc.c", "    S_RAW(0x05, 0x19, 0x02)\n", "    S_RAW(0x05, 0x19, 0x02),\n    S_CALL(hw_hpl_unmute_locked)\n", "an HPL unmute back in the warm switch (masks the dead read)"),
        ("mode_fm.inc.c", "            GD_BRR = HPI_CS;\n            (void)sct_drain_frames(16);", "            (void)sct_drain_frames(16);", "the FM event read with chip select high"),
        ("mode_fm.inc.c", "return sct_in_dmr_valid();", "return g_sct_loaded && g_radio_arm_gen == g_sct_gen;", "the boot-blind latch (a booted radio always cold)"),
        ("mode_fm.inc.c", "return sct_in_dmr_valid();", "return g_sct_in_dmr;", "warm across an SCT reset (no generation bound)"),
        ("audio.inc.c", "        fm_warm_switch(); g_fm_warm_n++;", "        sct_replay_init(); fm_warm_switch(); g_fm_warm_n++;", "the warm branch replays the 868 init"),
        ("audio.inc.c", "        fm_warm_switch(); g_fm_warm_n++;", "        rf_rails_on(); fm_warm_switch(); g_fm_warm_n++;", "the warm branch re-modes PD6/PC12"),
        ("audio.inc.c", "    const int warm = fm_warm_ok();\n", "    int warm = 0;\n", "warm never decided (always cold)"),
        ("mode_dmr.inc.c", "    S_RAW(0x00, DMR_REC_3C),", "", "FM->DMR leaves the analog 3c flag on"),
        ("mode_dmr.inc.c", "    S_RAW(0x00, DMR_REC_3D),", "    S_RAW(0x00, 0x10, 0x04),\n    S_RAW(0x00, DMR_REC_3D),", "the return reloads the vocoder"),
        ("mode_dmr.inc.c", "return g_radio_arm_gen != 0u && g_radio_arm_gen == g_sct_gen;", "return g_radio_arm_gen != 0u;", "front trusted across a reset"),
        ("mode_dmr.inc.c", "const int fm_return = front && from_analog && dmr_front_held();", "const int fm_return = front && dmr_front_held();", "every DMR entry skips the front"),
        ("mode_dmr.inc.c", "    if(fm_return) run_table(dmr_fm_return_front);", "", "tail without the FM-changed records"),
        ("mode_dmr.inc.c", "const int from_analog = from_fm || sct_ana_rx_live();",
         "const int from_analog = from_fm;", "#159: boot arm asks only g_mode"),
        ("mode_dmr.inc.c", "if(from_fm){ if(fm_return) g_fmret_fast++;", "if(from_analog){ if(fm_return) g_fmret_fast++;",
         "#159: every boot counted as an FM return"),
        ("audio.inc.c", "    g_sct_ana_rx = 1u; g_sct_ana_rx_gen = g_sct_gen;", "", "#159: analog init leaves no stamp"),
        ("sct.inc.c", "return g_sct_ana_rx && g_sct_ana_rx_gen == g_sct_gen;", "return g_sct_ana_rx;",
         "#159: stamp trusted across an SCT reset"),
        ("mode_dmr.inc.c", "    g_sct_ana_rx = 0u;", "", "#159: receiver idle leaves the stamp set"),
        ("engine.inc.c", "    if(mode == MODE_ANALOG || mode == MODE_DMR){ k_mutex_lock(&g_bus); r = radio_mode_entry(mode);", "    if(0){ k_mutex_lock(&g_bus); r = radio_mode_entry(mode);", "console mode switch is a second entry again"),
        ("engine.inc.c", "        case MODE_ANALOG: analog_rx_entry(); return g_sct_boot_status;", "        case MODE_ANALOG: return 1;", "radio_mode_entry's analog case skips the entry"),
        ("channels.inc.c", "if(g_mode == MODE_ANALOG){ rf_ana_rx_entry(khz);", "if(0){ rf_ana_rx_entry(khz);", "analog channel change skips the RX entry"),
        ("channels.inc.c", "    } else if(r.rx_khz != g_chan_khz){\n        (void)chan_apply_field(SET_FREQ, r.rx_khz);", "    } else if(r.rx_khz != g_chan_khz){\n        g_chan_khz = r.rx_khz;", "a channel select retunes behind the settings service"),
        ("settings_apply.inc.c", "        case SET_FREQ:     if (!radio_set_channel_khz(v, 0))", "        case SET_FREQ:     if (!rf_tune(v))", "the deferred SET_FREQ bypasses the channel setter"),
        ("main.c", "        mon_set_mode(MODE_DMR);\n        audio_quiet_begin();\n        g_boot_arm_to_fm = 1;",
         "        rf_ana_rx_entry(g_cur_khz);\n        audio_quiet_begin();\n        g_boot_arm_to_fm = 1;", "FM boot stays analog (no DMR arm first)"),
        ("main.c", "        g_boot_arm_to_fm = 1;\n", "", "FM boot arm without the switch to FM"),
        ("main.c", "        mon_set_mode(MODE_DMR);\n        audio_quiet_begin();", "        mon_set_mode(MODE_DMR);", "FM boot arm outside the quiet window"),
        ("main.c", "        audio_boot_seq();", "        mon_set_mode(MODE_ANALOG);\n        audio_boot_seq();", "E2's analog boot init restored"),
        ("mode_dmr.inc.c", "    dmr_status_post();\n    boot_arm_fm_done(1);", "    dmr_status_post();", "a landed arm never takes the FM switch"),
        ("mode_dmr.inc.c", "        ui_notify(UI_INFO, \"SCT NOT READY - NOT ARMED\");\n        boot_arm_fm_done(0);", "        ui_notify(UI_INFO, \"SCT NOT READY - NOT ARMED\");", "a silent SCT leaves an FM power-up in DMR"),
        ("mode_dmr.inc.c", "    (void)hw_set_mode(MODE_ANALOG);", "", "boot_arm_fm_done enters nothing"),
        ("rf.inc.c", "        at1846_write(0x41, 0x070F);                    \n        at1846_write(0x59, 0x0C50);", "        at1846_write(0x41, 0x070F);", "key without 0x59=0x0C50"),
        ("rf.inc.c", "        rf_ana_subaudio_tx();", "", "key without the sub-audio (0x4e)"),
        ("rf.inc.c", "        rf_ana_profile(khz);                           \n", "        rf_ana_profile(khz); at1846_write(0x35, 0x51EC);\n", "0x35 written on the key again"),
        ("rf.inc.c", "        uint16_t idle = 0x4006u;", "        uint16_t idle = 0x7006u;", "analog tune idles at 0x7006"),
        ("rf.inc.c", "if(!g_tx_active && !g_tune_from_tx) rf_apply_squelch(khz);", "if(!g_tx_active) rf_apply_squelch(khz);", "key's tune writes squelch"),
        ("rf.inc.c", "return (g_ste == 1u) ? 0x1590u : 0x6540u;", "return (g_ste == 1u) ? 0x1590u : 0x6400u;", "STE tone off stock"),
        ("rf.inc.c", "#define STE_TAIL_MS 250u", "#define STE_TAIL_MS 150u", "STE tail shortened"),
        ("audio.inc.c", "g_sq_good = (uint8_t)(g_sq_q < sq_qual_th());", "g_sq_good = (uint8_t)(g_sq_q < SQ_QUAL_TH_WIDE);", "Narrow opens on the Wide threshold"),
        ("audio.inc.c", "#define SQ_QUAL_TH_NARROW  6u", "#define SQ_QUAL_TH_NARROW 10u", "Narrow threshold off stock"),
        ("audio.inc.c", "return g_ana_wide ? SQ_QUAL_TH_WIDE : SQ_QUAL_TH_NARROW; }", "return SQ_QUAL_TH_WIDE; }", "threshold ignores Band width"),
        ("rf.inc.c", "uint16_t a0a = rf_0a_padrv(rf_rx_0a());", "uint16_t a0a = rf_0a_padrv(0x43A0u);", "0x0A from the wide value always"),
        ("rf.inc.c", "(void)at1846_read(0x0A); at1846_write(0x0A, a0a);", "(void)at1846_read(0x0A); at1846_write(0x0A, 0x3BA0u);", "first 0x0A write back to a literal"),
        ("rf.inc.c", "return (uint16_t)((r & 0x87FFu) | (7u << 11)); }", "return (uint16_t)((r & 0x87FFu) | (6u << 11)); }", "padrv arg off stock's 7"),
        ("rf.inc.c", "return (uint16_t)((r & 0x780Fu) | 0x03A0u); }", "return (uint16_t)((r & 0x7FFFu) | 0x03A0u); }", "pabias mask off stock"),
        ("rf.inc.c", "    rf_ana_subaudio_rx();\n    if(dsp_on)", "    if(dsp_on)", "digital entry skips stock's RX sub-audio"),
        ("rf.inc.c", "    at1846_write(0x30, 0x4026);   \n    if(!dsp_on){", "    at1846_write(0x4E, 0x2002u);\n    at1846_write(0x30, 0x4026);   \n    if(!dsp_on){", "RF10's key value back in the RX entry"),
        ("sct.inc.c", "                g_rx_cslot_owed = sl; g_rx_cslot_ans = sl;", "                g_rx_cslot_ans = sl;", "voice-LC burst owes no CALL_SLOT answer"),
        ("mode_dmr.inc.c", "                if(cur) sct_rx_callslot(0u);", "", "teardown leaves the RX CALL_SLOT set"),
        ("mode_dmr.inc.c", "uint8_t cur = g_rx_cslot_cur;\n                rx_callslot_forget();",
         "uint8_t cur = g_rx_cslot_cur;\n                (void)0;", "R4S-4 the teardown forgets after its drains"),
        ("sct.inc.c", "            if(!g_rx_cslot_ans || g_rx_cslot_nonhdr){", "            if(1){", "every header answered"),
        ("sct.inc.c", "            if(!g_rx_cslot_ans || g_rx_cslot_nonhdr){", "            if(!g_rx_cslot_ans){", "no re-answer after a PI header"),
        ("sct.inc.c", "        } else if((b[1] & 0x4Fu) == 0x00u) g_rx_cslot_nonhdr = 1u;", "        }", "the PI header not noted"),
        ("sct.inc.c", "        if((b[1] & 0x4Fu) == 0x02u){ g_rx_cslot_owed = RX_CSLOT_OWE_ZERO; g_rx_cslot_ans = 0u; }", "", "terminator owes no 6f 00"),
        ("sct.inc.c", " g_rx_cslot_owed = RX_CSLOT_OWE_ZERO; g_rx_cslot_ans = 0u; }", " g_rx_cslot_owed = RX_CSLOT_OWE_ZERO; }", "R4S-1 terminator keeps the call latch"),
        ("mode_dmr.inc.c", "sct_rx_callslot(v == RX_CSLOT_OWE_ZERO ? 0u : v)", "sct_rx_callslot(v)", "the owed zero sent as 0x80"),
        ("sct.inc.c", "g_rx_cslot_cur = 0u; g_rx_cslot_nonhdr = 0u; }", "g_rx_cslot_cur = 0u; }", "forget keeps the non-header latch"),
        ("sct.inc.c", "g_sct_dead = 0;   \n    rx_callslot_forget();", "g_sct_dead = 0;   \n", "a new SCT lifetime keeps an owed answer"),
        ("mode_dmr.inc.c", "    g_dmr_rxtrans = 0; g_rx_slot_base = g_ctl_7f;  \n    rx_callslot_forget();   \n", "    g_dmr_rxtrans = 0; g_rx_slot_base = g_ctl_7f;  \n", "the key keeps an owed answer"),
        ("mode_dmr.inc.c", "    g_dmr_rxtrans = 0; g_rx_slot_base = g_ctl_7f;         \n    rx_callslot_forget();                                 \n",
         "    g_dmr_rxtrans = 0; g_rx_slot_base = g_ctl_7f;         \n", "the data key keeps an owed answer"),
        ("rf.inc.c", "    at1846_write(0x4E, 0x2602u);", "", "tail without the tone"),
        # the STE counts (7 / 15) live in subaudio.h, mutated by subaudiohost; this mutates the poll's WIRING
        ("audio.inc.c", "const uint8_t rt = sa_type(g_sa_rx_cfg);", "const uint8_t rt = sa_type(g_sa_rx);", "poll reads the LIVE tone, not the configured"),
        ("audio.inc.c", "g_kf_monitor || sa_audio_open(&g_sa_det, g_sq_state, g_sa_sq_tone)", "g_kf_monitor || g_sq_state", "STE / tone match does not gate the audio"),
        ("rf.inc.c", "SA_CTC_NOM[sa_ctc_idx(v)] * 10u", "SA_CTC_DET[sa_ctc_idx(v)] * 10u", "TX encodes the DETECT list"),
        ("rf.inc.c", "SA_CTC_DET[i] * 10u", "SA_CTC_NOM[i] * 10u", "RX detects with the NOMINAL list"),
        ("rf.inc.c", "      if(t == SA_T_CTC) return;", "", "CTCSS release sends a tail at CTC Ste 0"),
        ("rf.inc.c", "    case SA_T_DCS: rf_sa_dcs_rx(g_sa_rx); break;", "", "DCS RX falls to the STE detector"),
        ("rf.inc.c", "at1846_write(0x59, rf_tx_dev59_khz(khz, rf_sa_tx_dcs()));", "at1846_write(0x59, rf_tx_dev59_khz(khz, 0));", "the key's c_dev ignores a DCS tone"),
        ("rf.inc.c", "(r & 0xFFC0u) | (sa_dcs_inv(v) ? 0x2Cu : 0x2Au)", "(r & 0xFFC0u) | 0x2Au", "inverted DCS detected as normal"),
        ("rf.inc.c", "out12[1]=(g_mode == MODE_ANALOG && g_ana_wide) ? 0xC2u : 0xC0u;\n#else", "out12[1]=0xC0u;\n#else", "0x3c byte 0 forced to 0xC0"),
        ("rf.inc.c", "out12[1]=(g_mode == MODE_ANALOG && g_ana_wide) ? 0xC2u : 0xC0u;\n#else", "out12[1]=(g_mode == MODE_ANALOG) ? 0xC2u : 0xC0u;\n#else", "0x3c flag ignores Band width"),
        ("rf.inc.c", "{ analog_cfg3c_resend(); rf_ana_rx_entry(g_cur_khz); }", "{ rf_ana_rx_entry(g_cur_khz); }", "Band width change keeps the old 0x3c flag"),
        ("audio.inc.c", "if(c.n < 1u || c.pay[0] != 0x3Cu) continue;", "if(c.n < 1u || c.pay[0] != 0x3Du) continue;", "the resend picks the wrong record"),
        ("audio.inc.c", "if(g_mode == MODE_ANALOG && t == 0x05u && fld == 0x7Au){ g_init_7a_withheld++; continue; }", "", "analog init sends 0x7a"),
        ("engine.inc.c", "if(i == HW_B_OFFSET && g_mode != MODE_DMR){ g_init_7a_withheld++; continue; }", "", "converge re-sends 0x7a in analog"),
        ("engine.inc.c", "if(i == HW_B_OFFSET && g_mode != MODE_DMR){ g_init_7a_withheld++; continue; }",
         "if(i == HW_B_OFFSET && g_mode != MODE_DMR){ bp->dirty = 0; g_init_7a_withheld++; continue; }", "withheld 0x7a believed sent"),
        ("voice.inc.c", "0x80u | 0x40u | ((g_dmr_ts == 2u) ? 2u : 1u)", "0x80u | 0x40u | 1u", "slot setting ignored"),
        ("mode_dmr.inc.c", "    S_CALL (dmr_s_callslot),", "    S_FIELD(F_CALLSLOT, 0xc1),", "voice arm back to a literal slot"),
        ("engine.inc.c", "hw_set(F_CALLSLOT, dmr_tx_callslot());", "hw_set(F_CALLSLOT, 0x80);", "ambecap back to 0x80"),
        ("tx_sched.inc.c", "f[1]=dmr_tx_callslot();", "f[1]=0x80;", "per-cycle converge back to 0x80"),
        ("engine.inc.c", "{ 0x18, 0x1c, 0x20, 0x24, 0x2a }", "{ 0x18, 0x1c, 0x20, 0x24, 0x28 }", "Mic Gain table off stock"),
        ("audio.inc.c", "k_mutex_lock(&g_bus); hw_mic_gain_stage_locked(); k_mutex_unlock(&g_bus);", "", "analog entry skips the Mic Gain"),
        ("engine.inc.c", "hw_set(F_MICL,     mic_gain_val());", "hw_set(F_MICL,     0x00);", "analog mode fields mic at 0 dB"),
        ("engine.inc.c", "g_mode != MODE_DMR && g_mode != MODE_ANALOG", "g_mode != MODE_DMR", "menu Mic Gain skips analog"),
        ("rf.inc.c", "{0x07,0x08,0x09,0x0A,0x0C}", "{0x07,0x08,0x09,0x0A,0x0B}", "AnaMic TX 0x44 table off stock"),
        ("rf.inc.c", "0x4D,0x50,0x52,0x4E,0x52,0x55,0x4F,0x53", "0x4D,0x50,0x52,0x4E,0x52,0x56,0x4F,0x53", "0x64 lo byte off stock"),
        ("rf.inc.c", "(unsigned)g_ana_mic * 3u + g_r64_col;", "(unsigned)g_ana_mic * 3u + g_r64_col - 1u;", "868-style -1 back in the 0x64 index"),
        ("rf.inc.c", "(g_ana_wide ? 0x3e : 0x34)", "(g_ana_wide ? 0x3e : 0x3e)", "narrow squelch keeps the wide base"),
        ("rf.inc.c", "&& g_ana_wide) ? 0x7000u : 0x4000u;", ") ? 0x7000u : 0x4000u;", "0x30 nibble ignores Band width"),
        ("rf.inc.c", "    uint16_t txbw = rf_bw_base();", "    uint16_t txbw = (g_mode==MODE_DMR) ? 0x4000u : 0x7000u;", "a 0x30 site bypasses rf_bw_base"),
        ("rf.inc.c", "    uint16_t txbw = rf_bw_base();", "    uint16_t txbw = (g_mode==MODE_ANALOG) ? 0x7000u : 0x4000u;", "bypass in the other polarity"),
        ("rf.inc.c", "    else { s = (g_ana_wide ? 0x3e : 0x34) - 2*(int)g_sql_lvl; if(s<0) s=0; }",
         "    else { s = 0x3e - 2*(int)g_sql_lvl; if(s<0) s=0; }", "squelch rule only in a dead copy",
         "static void rf_squelch_live(void){ rf_apply_squelch(g_cur_khz); }",
         "static void rf_squelch_live(void){ rf_apply_squelch(g_cur_khz); }\n"
         "static void zz_dead(void){ int s; s = (g_ana_wide ? 0x3e : 0x34) - 2*(int)g_sql_lvl; (void)s; }"),
    ]
    bad = 0
    for mu in muts:
        f, a, b, why = mu[:4]
        if a not in s[f] or (len(mu) > 4 and mu[4] not in s[f]):
            print("  SELFTEST BROKEN: anchor for '%s' not found in %s" % (why, f)); bad += 1; continue
        m = dict(s); m[f] = s[f].replace(a, b, 1)
        if len(mu) > 4:                                   # an optional SECOND edit in the same file (a, b, a2, b2)
            m[f] = m[f].replace(mu[4], mu[5], 1)
        e = check(m)
        print("  %-46s -> %s" % (why, "caught" if e else "*** NOT CAUGHT ***"))
        bad += 0 if e else 1
    e = check(s)
    print("  %-46s -> %s" % ("unmutated tree", "clean" if not e else "*** FALSE POSITIVE: %s ***" % e))
    bad += 1 if e else 0
    print("SELFTEST %s" % ("PASSED" if not bad else "FAILED"))
    return 1 if bad else 0


if __name__ == "__main__":
    private_ref.need(C.IMAGE)
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    e = check(load())
    for x in e:
        print("FAIL: " + x)
    if e:
        print("check_analog_stock: %d FAILURE(S)" % len(e)); sys.exit(1)
    print("check_analog_stock: PASS — analog RX entry/key/STE/SCT and the DMR TX slot and the analog Mic Gain and the AnaMic tables and the sub-audio tables and the warm DMR->FM switch and the FM->DMR return follow stock D878")
