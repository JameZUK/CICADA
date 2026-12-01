#!/usr/bin/env python3
"""check_variant — the radio's FACTORY VARIANT is decoded and obeyed as stock D878 does.

Stock reads a 15-byte factory record (NAND 0x02FA0000) and three things in it change RF behaviour: the region variant
(per-variant TX/RX windows; UHF receive-only units), Turbo permission, and — at +0x120 — the RF chip ("1846N" =
AT1846N). (Stock forces the Turbo permission to 1 at every boot, so its stored byte never reaches a reader; the gate
pins THAT, not the stored byte.) Assuming variant 0, Turbo and an AT1846S everywhere is the failure this prevents (an
AT1846N-only 0x0F write applied to an AT1846S, for one). The bench radios are variant 0 / AT1846S, so NO bench test can
ever see the other arms: this gate is their only witness. It checks:
  1. MIRROR: variant.h's tables and literals equal the bytes in the stock image (the gated-mirror rule, R-S1).
  2. WIRING: the TX gate (bp_band_of + the key-up refusal) runs the REGION-0 POLICY AND the unit's own calibration
     coverage (cal_tx_ok); Turbo where its cal exists; the AT1846N 0x13 arm of every map (digital x2, the RX profile
     replay) and the AT1846N PLL-watchdog repair (the chip is hardware — always obeyed).
  3. gpio7: reg 0x1F bits 15:14 = 11 on TX at 165-300 MHz, as stock's key path (thresholds read from the image).
  4. 0x7a DMR_OFFSET re-staged by the DMR RX arm when the power class changes it (as stock does).
    --selftest  reintroduce each fault and prove it is caught
"""
import os, re, struct, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one
import check_rf_init as C

MON = fwsrc.MON
FILES = {n: fwsrc.path(n) for n in ("variant.h", "rf.inc.c", "bandplan.inc.c", "audio.inc.c", "calfmt.h", "batt.h",
                                                    "engine.inc.c", "mode_dmr.inc.c")}

TABLES = {"TXV": (0x080a0db4, 0x080a0dfc), "TXU": (0x080a0c94, 0x080a0cdc),
          "RXV": (0x080a0d24, 0x080a0d6c), "RXU": (0x080a0c04, 0x080a0c4c)}
GPIO7_LIT = 0x08061494   # flash VA of the key path's 165/300 MHz literals (ELF 0x08071494)
LIT = {"model": (0x080a1354, 7), "code": (0x080a135d, 4), "chip": (0x080a1362, 5)}   # flash VAs (DAT_ labels)


def img(addr, n):
    with open(C.IMAGE, "rb") as f:
        f.seek(addr - C.BASE)
        return f.read(n)


def strip(src):
    return re.sub(r"/\*.*?\*/", "", src, flags=re.S)


def body(src, sig):
    """The {...} body of the DEFINITION of sig — a forward declaration (`sig;`) is skipped."""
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


def check(srcs):
    err = []
    v = srcs["variant.h"]
    # 1. mirror
    for name, (lo, hi) in TABLES.items():
        m = re.search(r"VAR_%s_KHZ\[VAR_N\]\[2\]\s*=\s*\{(.*?)\n\};" % name, v, re.S)
        if not m:
            err.append("variant.h: table VAR_%s_KHZ not found" % name); continue
        pairs = [(int(a), int(b)) for a, b in re.findall(r"\{\s*(\d+)u,\s*(\d+)u\}", strip(m.group(1)))]
        L = struct.unpack("<18I", img(lo, 72)); H = struct.unpack("<18I", img(hi, 72))
        want = [(L[i] // 100, H[i] // 100) for i in range(18)]
        if pairs != want:
            bad = [i for i in range(min(len(pairs), 18)) if i >= len(pairs) or pairs[i] != want[i]]
            err.append("VAR_%s_KHZ != stock @0x%08x/0x%08x (rows %s; or count %d != 18)" % (name, lo, hi, bad, len(pairs)))
    for key, (addr, n) in LIT.items():
        b = img(addr, n)
        lit = {"model": r"model\[7\]\s*=\s*\{([^}]*)\}", "code": r"code\[4\]\s*=\s*\{([^}]*)\}"}.get(key)
        if lit is None:
            m = re.search(r"id\[5\]\s*=\s*\{([^}]*)\}", srcs["rf.inc.c"])
        else:
            m = re.search(lit, v)
        if not m:
            err.append("literal %s not found" % key); continue
        toks = [t.strip() for t in m.group(1).split(",") if t.strip()]
        got = bytes((0 if t == "0" else ord(t.strip("'"))) for t in toks)
        if got != b:
            err.append("literal %s %r != stock %r" % (key, got, b))
    vs = strip(v)
    for need, why in [(r"#define VAR_SPLIT_KHZ\s+300000u", "split must be 300000 kHz (stock 0x1c9c381 in 10 Hz)"),
                      (r"if \(idx > 0x11u\) idx = 0u;", "variant clamp >0x11 -> 0 (variant_load)"),
                      (r"if \(!v\.code878 && idx == 0x0Eu\) idx = 0u;", "variant 14 only with 878# (variant_load)"),
                      (r"if \(i == 16u \|\| i == 17u\) return 0;", "variants 16/17: no UHF TX (tx_permit)"),
                      # stock sets the runtime Turbo permission to 1 at every boot (the other arm resets first)
                      (r"v\.turbo_ok = 1u;", "runtime Turbo permission = 1 (variant_load forces a346 at boot)"),
                      (r"radio_variant_t v = \{ 0u, 1u, 0u, 0u, rec15\[3\], rec15\[10\] \};", "stored byte 10 kept for display only"),
                      (r"uint8_t idx = rec15\[3\];", "variant = byte 3 (variant_byte3)")]:
        if not re.search(need, vs):
            err.append("variant.h: missing — " + why)
    # 2. wiring
    bp = body(strip(srcs["bandplan.inc.c"]), "static int bp_band_of(uint32_t khz)")
    if not bp or "if(!var_tx_ok(BP_VARIANT(), khz)) return 0;" not in bp:
        err.append("bp_band_of does not refuse outside var_tx_ok (the plan / rf tx / hop TX gate)")
    rf = strip(srcs["rf.inc.c"])
    # the two refusals live in ONE predicate, rf_tx_refusal(), asked by rf_tx_carrier (every key-up) and radio_over (the
    # press). Checked: the predicate's two tests, and rf_tx_carrier asking it (NEW key = !g_tx_active) and returning
    # before it tunes.
    rp = body(rf, "static uint16_t rf_tx_refusal(uint32_t khz, int new_key)")
    if not rp or not re.search(r"if\(!bp_band_of\(khz\)\)\s*return E_TX_BAND;", rp):
        err.append("rf_tx_refusal must REFUSE (E_TX_BAND) outside the window — the key-up gate")
    if not rp or not re.search(r"if\(new_key && g_batt_cv != 0u && g_batt_cv < BATT_LOW_CV\)\s*return E_TX_BATT;", rp):
        err.append("rf_tx_refusal must REFUSE a NEW key (E_TX_BATT) below BATT_LOW_CV (stock tx_permit: the press only)")
    tx = body(rf, "static int rf_tx_carrier(uint32_t khz, uint32_t apc, int narrow)")
    if not tx or not re.search(r"rf_tx_refusal\(khz,\s*!g_tx_active\);.*?return 0;", tx, re.S) \
            or tx.find("rf_tx_refusal(") < 0 or tx.find("rf_tx_refusal(") > tx.find("rf_tune(khz)"):
        err.append("rf_tx_carrier must ask rf_tx_refusal(khz, !g_tx_active) and return 0 BEFORE tuning/keying")
    if not re.search(r"#define BATT_LOW_CV\s+601u", srcs["batt.h"]):
        err.append("batt.h BATT_LOW_CV must be 601u (stock 0x259 cV)")
    # region 0 for every radio (a policy); the unit's CALIBRATION is the limit.
    if not re.search(r"static const radio_variant_t g_region_policy = \{ 0u, 1u, 0u, 0u, 0u, 1u \};", rf) \
            or "#define BP_VARIANT() (&g_region_policy)" not in rf:
        err.append("rf.inc.c: the TX gate must run the REGION-0 policy (g_region_policy via BP_VARIANT), not the record")
    if "#define BP_CAL_OK(k) cal_tx_ok(k)" not in rf or "if(!BP_CAL_OK(khz)) return 0;" not in (bp or ""):
        err.append("bp_band_of must also require the unit's own calibration (BP_CAL_OK -> cal_tx_ok)")
    clo = body(rf, "static int cal_level_ok(uint32_t khz, int pl)")
    if not clo or "cal_valid() && cf_level_ok(g_calimg, khz, pl)" not in clo:
        err.append("cal_level_ok must be calfmt.h's cf_level_ok on the loaded cal image (one implementation)")
    cfl = body(strip(srcs["calfmt.h"]), "static inline int cf_level_ok(const uint8_t *c, uint32_t khz, int pl)")
    if not cfl or "c[bo] != 0xFFu && c[fo+idx] != 0xFFu && c[fo+mid] != 0xFFu" not in cfl:
        err.append("calfmt.h cf_level_ok must require base, curve entry and anchor all programmed")
    ctx = body(rf, "static int cal_tx_ok(uint32_t khz)")
    if not ctx or "cal_level_ok(khz, 0) && cal_level_ok(khz, 1) && cal_level_ok(khz, 2)" not in ctx:
        err.append("cal_tx_ok must require Low, Mid and High calibrated")
    lv = body(rf, "static uint8_t rf_apc_level(uint32_t khz, uint8_t lvl)")
    if not lv or "if(lvl == PWR_TURBO && !cal_level_ok(khz, 3)) lvl = PWR_HIGH;" not in lv \
            or "cal_apc(khz, cal_level_ok(khz, 3) ? 3u : 2u)" not in lv:
        err.append("rf_apc_level: Turbo must drop to High (and cap at High) where Turbo is uncalibrated")
    cap = body(rf, "static uint8_t rf_apc_turbo_cap(uint32_t khz)")
    if not cap or "cal_level_ok(khz, 3) ? 3u : 2u" not in cap:
        err.append("rf_apc_turbo_cap (the dac0_apc ceiling) must use High where Turbo is uncalibrated")
    w13 = re.findall(r"at1846_write\(0x13,\s*([^;]*)\);", rf)
    for e in w13:
        if "rf_chip_1846n()" not in e:
            err.append("rf.inc.c: a 0x13 write without the AT1846N branch: 0x13 = %s (stock at1846s_map_digital/ee0e/eab0 all branch)" % e.strip())
    if len(w13) < 3:
        err.append("rf.inc.c: expected >= 3 branched 0x13 writes (digital RX, digital TX, analog profile), found %d" % len(w13))
    pw = body(rf, "static void pll_watchdog_poll(void)")
    if not pw or not re.search(r"if\(rf_chip_1846n\(\)\)\{.*?at1846s_vco_cal_reg27\(\);.*?return;", pw, re.S):
        err.append("pll_watchdog_poll: no AT1846N arm (stock pll_watchdog runs the 0x27 triple on an AT1846N)")
    au = strip(srcs["audio.inc.c"])
    rp = body(au, "static void rf_rxaudio_replay(void)")
    if not rp or "if(r == 0x13u && rf_chip_1846n()) v = 0xB100u;" not in rp:
        err.append("rf_rxaudio_replay: missing the AT1846N 0x13 arm of the embedded at1846s_map_wide profile")
    n_loops = len(re.findall(r"at1846_write\(\(uint8_t\)g_stock_rxaudio\[i\]\[0\]", au))
    if n_loops:
        err.append("audio.inc.c: %d direct g_stock_rxaudio loop(s) bypass rf_rxaudio_replay (the chip branch)" % n_loops)
    # 3. gpio7 (0x1F bits 15:14) on TX is frequency-switched: stock's key compares the TX frequency (10 Hz units) to two
    #    literals in the image (GPIO7_LIT) -> |= 0xC000 inside, |= 0x8000 outside.
    lo10, hi10 = struct.unpack("<2I", img(GPIO7_LIT, 8))
    for name, want in (("RF_GPIO7_TX_LO_KHZ", lo10 // 100), ("RF_GPIO7_TX_HI_KHZ", hi10 // 100)):
        m = re.search(r"#define\s+%s\s+(\d+)u" % name, rf)
        if not m or int(m.group(1)) != want:
            err.append("rf.inc.c: %s must be %d kHz (stock literal %d x 10 Hz)" % (name, want, want * 100))
    g7 = body(rf, "static uint16_t rf_gpio7_tx(uint16_t w, uint32_t khz, int tx)")
    if not g7 or "w = (uint16_t)((w & ~0xC000u) | 0x8000u);" not in g7 \
            or "if(tx && khz >= RF_GPIO7_TX_LO_KHZ && khz <= RF_GPIO7_TX_HI_KHZ) w |= 0x4000u;" not in g7:
        err.append("rf_gpio7_tx: must set gpio7=10, and 11 only on TX within [LO,HI] inclusive (stock gpio7_tx_set)")
    bp = body(rf, "static void rf_bandpath(uint32_t khz, int tx)")
    # ONE path: the stock word is the only 0x1F source and it must pass through rf_gpio7_tx before the write.
    if not bp or len(re.findall(r"g_rf1f\s*=\s*rf_gpio7_tx\(g_rf1f,\s*khz,\s*tx\);", bp)) != 1 \
            or not re.search(r"g_rf1f\s*=\s*g_rf1f_stock\[uhf\]\[tx\?1:0\];\s*g_rf1f\s*=\s*rf_gpio7_tx\(g_rf1f,\s*khz,\s*tx\);\s*at1846_write\(0x1F,\s*g_rf1f\);", bp):
        err.append("rf_bandpath: the stock 0x1F word must pass through rf_gpio7_tx, once, before the 0x1F write")
    # 4. 0x7a DMR_OFFSET follows the power class: stock adds +0x14 at PL 0/1 and re-queues on every DMR reload / power
    #    change. Here the DMR RX arm stages it when the bytes differ from what the SCT last saw.
    en = strip(srcs["engine.inc.c"])
    rr = body(en, "static int hw_off7a_refresh(int pl)")
    if not rr or "dmr_offset7a_fill(r, pl)" not in rr or "bp->dirty = 1;" not in rr \
            or "if(bp->populated && !memcmp(bp->buf, r + 1, 8)) return 0;" not in rr:
        err.append("hw_off7a_refresh: must stage the per-unit/per-power-class 0x7a only when it differs from the SCT's copy")
    md = strip(srcs["mode_dmr.inc.c"])
    da = body(md, "static void dmr_drv_arm(const engine_ctx *c, int front)")
    if not da or "(void)hw_off7a_refresh((int)pwr_stock_pl(g_tx_pl));" not in da:
        err.append("dmr_drv_arm: the DMR RX arm (entry + every re-arm) must refresh 0x7a (stock re-sends on reload / power change)")
    if "hw_off7a_refresh" in strip(srcs["rf.inc.c"]):
        err.append("rf.inc.c: 0x7a must not be refreshed from the TX key path (order-sensitive; stock does it off-air)")
    # 5. ...and it must match the level each over ACTUALLY keys at: stock has one level per channel, this firmware keys
    #    data overs at their own level (ctl pwr / Auto / the pairing ladder). Both key functions stage this over's class
    #    BEFORE hw_apply keys the PA (off-air, the SCT still in RX), and the class is the keyed APC against the unit's
    #    High APC.
    ok7 = body(md, "static void off7a_for_key(uint32_t khz, uint8_t apc)")
    if not ok7 or "if(hw_off7a_refresh(apc >= rf_apc_level(khz, PWR_HIGH) ? 2 : 0)) hw_converge_locked();" not in ok7:
        err.append("off7a_for_key: must stage the 0x7a class of the KEYED APC (>= this unit's High APC: PL 2, else 0) and send it now")
    for fn in ("static void dmr_drv_tx_key(const engine_ctx *c)", "static void dmr_data_key(const engine_ctx *c)"):
        kb = body(md, fn)
        if not kb or not re.search(r"off7a_for_key\(c->khz,\s*apc\);\s*(?:/\*.*?\*/\s*)?hw_target tx = \{[^}]*\}; hw_apply\(&tx\);", kb, re.S):
            err.append("%s: must call off7a_for_key(c->khz, apc) immediately BEFORE the hw_apply that keys the PA" % fn)
    return err


def load():
    return {k: open(p, encoding="utf-8", errors="replace").read() for k, p in FILES.items()}


def selftest():
    s = load()
    from gateproof import code_mutant              # code-anchored mutants (comments never anchor an injection)
    rf, md = s["rf.inc.c"], s["mode_dmr.inc.c"]
    muts = [
        ("variant.h", "    {430000u,450000u},   /* 10 */", "    {400000u,480000u},   /* 10 */", "a TX window widened"),
        ("variant.h", "if (i == 16u || i == 17u) return 0;", "if (i == 16u) return 0;", "variant 17 UHF TX allowed"),
        ("variant.h", "#define VAR_SPLIT_KHZ  300000u", "#define VAR_SPLIT_KHZ  200000u", "split moved to 200 MHz"),
        ("variant.h", "if (!v.code878 && idx == 0x0Eu) idx = 0u;", "", "variant 14 without 878#"),
        ("variant.h", "'8','7','8','#'", "'8','7','8','*'", "unlock code literal wrong"),
        ("variant.h", "    v.turbo_ok = 1u;\n", "    v.turbo_ok = rec15[10] ? 1u : 0u;\n", "Turbo from stored byte 10 (stock forces 1)"),
        ("bandplan.inc.c", "    if(!var_tx_ok(BP_VARIANT(), khz)) return 0;\n", "", "plan gate ignores the variant"),
        ("rf.inc.c", "    if(!bp_band_of(khz)) return E_TX_BAND;", "    if(0) return E_TX_BAND;", "key-up refusal disabled"),
        ("rf.inc.c", "if(lvl == PWR_TURBO && !cal_level_ok(khz, 3)) lvl = PWR_HIGH;", "", "Turbo not dropped where uncalibrated"),
        ("rf.inc.c", "    if(new_key && g_batt_cv != 0u && g_batt_cv < BATT_LOW_CV) return E_TX_BATT;", "    if(0) return E_TX_BATT;", "low-battery refusal disabled"),
        ("rf.inc.c", "    { uint16_t why = rf_tx_refusal(khz, !g_tx_active);", "    { uint16_t why = rf_tx_refusal(khz, 1);", "battery refuses a mid-over re-key (stock: the press only)"),
        ("batt.h", "#define BATT_LOW_CV   601u", "#define BATT_LOW_CV   580u", "battery threshold moved off stock's 0x259"),
        ("rf.inc.c", "#define BP_VARIANT() (&g_region_policy)", "#define BP_VARIANT() radio_var()", "gate obeys the record, not region 0"),
        ("rf.inc.c", "#define BP_CAL_OK(k) cal_tx_ok(k)", "#define BP_CAL_OK(k) 1", "calibration gate disabled"),
        ("calfmt.h", "c[bo] != 0xFFu && c[fo+idx] != 0xFFu && c[fo+mid] != 0xFFu", "c[bo] != 0xFFu", "erased curve entry accepted"),
        ("rf.inc.c", "cal_valid() && cf_level_ok(g_calimg, khz, pl)", "cal_valid()", "cal_level_ok bypasses calfmt.h"),
        ("rf.inc.c", "rf_chip_1846n() ? 0xB100u : 0xA100u);   /* DSP band", "0xA100u);   /* DSP band", "digital RX 0x13 S-arm only"),
        ("rf.inc.c", rf, code_mutant(rf, r"(?P<x>if\(rf_chip_1846n\(\)\)\{)\s*const int ov = \(r30 & 0x0040u\) \|\| g_tx_active;", "if(0){"),
         "PLL watchdog N arm removed"),
        ("audio.inc.c", "if(r == 0x13u && rf_chip_1846n()) v = 0xB100u;", "", "RX replay S-arm only"),
        ("rf.inc.c", "#define RF_GPIO7_TX_LO_KHZ 165000u", "#define RF_GPIO7_TX_LO_KHZ 174000u", "gpio7 window moved off stock"),
        ("rf.inc.c", "khz <= RF_GPIO7_TX_HI_KHZ) w |= 0x4000u;", "khz < RF_GPIO7_TX_HI_KHZ) w |= 0x4000u;", "gpio7 window end exclusive"),
        ("rf.inc.c", "if(tx && khz >= RF_GPIO7_TX_LO_KHZ", "if(khz >= RF_GPIO7_TX_LO_KHZ", "gpio7=11 on RX too"),
        ("rf.inc.c", "    g_rf1f = rf_gpio7_tx(g_rf1f, khz, tx);\n    at1846_write(0x1F, g_rf1f);\n}\nstatic void rf_rx_bandpath", "    at1846_write(0x1F, g_rf1f);\n}\nstatic void rf_rx_bandpath", "stock-word path skips gpio7"),
        ("rf.inc.c", "    g_rf1f = rf_gpio7_tx(g_rf1f, khz, tx);\n    at1846_write(0x1F, g_rf1f);\n}\nstatic void rf_rx_bandpath", "    at1846_write(0x1F, g_rf1f);\n    g_rf1f = rf_gpio7_tx(g_rf1f, khz, tx);\n}\nstatic void rf_rx_bandpath", "gpio7 applied AFTER the 0x1F write"),
        ("mode_dmr.inc.c", "    (void)hw_off7a_refresh((int)pwr_stock_pl(g_tx_pl));", "", "0x7a refresh unwired from the RX arm"),
        ("mode_dmr.inc.c", md, code_mutant(md, r"off7a_for_key\(c->khz, apc\);", "", scope=r"static void dmr_data_key\s*\("),
         "data over keys with the radio's class"),
        ("mode_dmr.inc.c", md, code_mutant(md, r"off7a_for_key\(c->khz, apc\);", "", scope=r"static void dmr_drv_tx_key\s*\("),
         "voice over keys with the stale class"),
        ("mode_dmr.inc.c", "    if(hw_off7a_refresh(apc >= rf_apc_level(khz, PWR_HIGH) ? 2 : 0)) hw_converge_locked();", "    (void)hw_off7a_refresh(2);", "class not from the keyed APC / not sent"),
        ("engine.inc.c", "    bp->populated = 1; bp->dirty = 1;", "    bp->populated = 1;", "0x7a refresh stages nothing"),
        ("engine.inc.c", "    if(bp->populated && !memcmp(bp->buf, r + 1, 8)) return 0;\n", "", "0x7a re-sent every arm"),
        # anchored on the remaining rf_rxaudio_replay call site
        ("audio.inc.c", "        rf_rxaudio_replay();   /* channel-entry regs overlaid on the full init */",
         "        for(unsigned i=0;i<sizeof(g_stock_rxaudio)/sizeof(g_stock_rxaudio[0]);i++)\n            at1846_write((uint8_t)g_stock_rxaudio[i][0], g_stock_rxaudio[i][1]);",
         "a direct replay loop bypasses the branch"),
    ]
    bad = 0
    for f, a, b, why in muts:
        if a not in s[f]:
            print("  SELFTEST BROKEN: anchor for '%s' not found in %s" % (why, f)); bad += 1; continue
        m = dict(s); m[f] = s[f].replace(a, b, 1)
        e = check(m)
        print("  %-42s -> %s" % (why, "caught" if e else "*** NOT CAUGHT ***"))
        bad += 0 if e else 1
    e = check(s)
    print("  %-42s -> %s" % ("unmutated source", "clean" if not e else "*** FAILS *** %s" % e))
    return 1 if bad or e else 0


def main():
    private_ref.need(C.IMAGE)
    if "--selftest" in sys.argv:
        return selftest()
    e = check(load())
    if e:
        print("check_variant FAILED:")
        for x in e:
            print("  " + x)
        return 1
    print("check_variant: variant tables/literals = stock image; region-0 policy + calibration gate wired; Turbo by cal; "
          "AT1846N 0x13 arms (x%d) and PLL repair branch as stock" % len(re.findall(r"at1846_write\(0x13", load()["rf.inc.c"])))
    return 0


if __name__ == "__main__":
    sys.exit(main())
