#!/usr/bin/env python3
"""check_tbst — gate the #117 repeater tone burst (TBST) against the D878 stock image and stock's decompiled sequence.

WHY. rf_tbst_start / rf_tbst_stop (firmware/monitor/src/radio/rf.inc.c) are stock's register sequence copied from
tone_tx_prep + at1846s_tx_gpio + tbst_send (start) and at1846s_tx_gpio(0) + tone_tx_stop + deviation_band_offset(0) (stop), D878 ELF
addresses (flash + 0x10000). They key the PA on an analog channel, and nothing
on the bench hears a wrong bit as anything but "a tone that sounds a bit off" — so the constants are gated:
  1. the STOCK IMAGE (R4_878_backup/d878uv_v400_stock_raw.bin, base 0x08004000): the tone table @flash 0x080af1f6 must
     be {1000, 1450, 1750, 2100} and equal our TBST_HZ[]; tbst_send @flash 0x08060bcc must carry the 0x8fff / 0x1000 /
     0x8000 immediates (movw / orr) we copy;
  2. our START, in stock's order: 0x59 dev 0x21 (+band off), 0x58=0x808D, 0x44=0x08FF, gpio3 high, 0x35=Hz*10,
     0x3A (& 0x8FFF | 0x1000), 0x7A | 0x8000, 0x79 | 0xC000 — and NOT 0x7A bit 14 (stock relies on 0x79's selectors);
  3. our STOP: 0x3A (& 0x8FFF | 0x4000), 0x7A & 0x7FFF, 0x79 & 0x3FFF (stock's tone_tx_stop), then — ONLY while still
     keyed — the over's own saved 0x1F gpio3 / 0x59 / 0x58 / 0x44 (a recorded R-R2 deviation, #314: stock leaves
     0x58/0x44 at the tone values, which would strip pre-emphasis from the voice after a burst);
  4. the analog over STOPS the burst before it un-keys, and reads the key Key Func binds to TBST Send — PF1 (PE1) or
     PF2 (PA14) (#351 stage 5, 2026-10-20; was PF1 hard-wired, the operator's binding 2026-10-12).

  check_tbst.py             gate the tree
  check_tbst.py --selftest  every rule, broken in turn, must FAIL
"""
import os, re, struct, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

HERE = os.path.dirname(os.path.abspath(__file__))
MON = fwsrc.MON
IMG = private_ref.D878_IMAGE
BASE = 0x08004000


def fn(src, name):
    m = re.search(r"static void %s\(uint32_t khz\)\{(.*?)\n\}" % name, src, re.S)
    return re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S) if m else None


def in_order(body, pats):
    pos = 0
    for p in pats:
        m = re.search(p, body[pos:], re.S)
        if not m:
            return p
        pos += m.end()
    return None


START = [r"0x21\s*\+\s*rf_dev_band_off\(khz\)", r"at1846_write\(0x59,\s*\(uint16_t\)\(\(r & 0x3Fu\) \| \(\(uint16_t\)dev << 6\)\)\)",
         r"at1846_write\(0x58, 0x808Du\)", r"at1846_write\(0x44, 0x08FFu\)", r"rf_tbst_gpio3\(1\)",
         r"at1846_write\(0x35, \(uint16_t\)\(TBST_HZ\[g_tbst_idx & 3u\] \* 10u\)\)",
         r"at1846_write\(0x3A, \(uint16_t\)\(\(r & 0x8FFFu\) \| 0x1000u\)\)",
         r"at1846_write\(0x7A, \(uint16_t\)\(r \| 0x8000u\)\)", r"at1846_write\(0x79, \(uint16_t\)\(r \| 0xC000u\)\)"]
STOP = [r"at1846_write\(0x3A, \(uint16_t\)\(\(r & 0x8FFFu\) \| 0x4000u\)\)",
        r"at1846_write\(0x7A, \(uint16_t\)\(r & 0x7FFFu\)\)", r"at1846_write\(0x79, \(uint16_t\)\(r & 0x3FFFu\)\)",
        r"if\(g_tx_active\)\{", r"at1846_write\(0x1F, g_rf1f\)", r"at1846_write\(0x59, g_tbst_sv59\)",
        r"at1846_write\(0x58, g_tbst_sv58\)", r"at1846_write\(0x44, g_tbst_sv44\)"]


def check(rf, fm, img):
    bad = []
    if img is not None:
        o = 0x080af1f6 - BASE
        tbl = struct.unpack("<4H", img[o:o + 8])
        if tbl != (1000, 1450, 1750, 2100):
            bad.append("stock table @0x080af1f6 is %s — not the TBST table (wrong image?)" % (tbl,))
        code = img[0x08060bcc - BASE:0x08060bcc - BASE + 64].hex()
        for imm, hexs in (("movw #0x8fff", "48f6ff70"), ("orr #0x1000", "44f48054"), ("orr #0x8000", "44f40044")):
            if hexs not in code:
                bad.append("stock tbst_send @0x08060bcc lacks %s (%s)" % (imm, hexs))
        m = re.search(r"TBST_HZ\[4\] = \{ ?(\d+)u, (\d+)u, (\d+)u, (\d+)u ?\}", rf)
        if not m or tuple(int(x) for x in m.groups()) != tbl:
            bad.append("TBST_HZ[] differs from stock's table %s" % (tbl,))
    st, sp, se = fn(rf, "rf_tbst_start"), fn(rf, "rf_tbst_stop"), fn(rf, "rf_tbst_send")
    if st is None or sp is None or se is None:
        return bad + ["rf_tbst_start / rf_tbst_send / rf_tbst_stop not found in rf.inc.c"]
    if not re.search(r"g_tbst_sv59 = at1846_read\(0x59\);\s*rf_tbst_send\(khz\);", st):
        bad.append("rf_tbst_start must save the keyed 0x59 (with 0x58/0x44/0x1F) BEFORE rf_tbst_send changes it")
    miss = in_order(se, START)
    if miss:
        bad.append("rf_tbst_start is not stock's sequence (missing or out of order: %s)" % miss)
    if "0x4000u" in se:                                       # the START list pins `r | 0x8000u` exactly too
        bad.append("rf_tbst_start sets 0x7A bit 14 (single_tone) — stock does not; it relies on 0x79's two selectors")
    miss = in_order(sp, STOP)
    if miss:
        bad.append("rf_tbst_stop is not stock's sequence (missing or out of order: %s)" % miss)
    # ★ #314 the keyed state is put back ONLY while still keyed (an interlock/cap un-key comes first), and start keys nothing
    # unless the over is live — both found in the 2026-10-12 review (TBST stop wrote TX bits onto the RX word)
    pre = sp.split("if(g_tx_active){", 1)[0]
    if re.search(r"at1846_write\(0x(1F|59|58|44)", pre):
        bad.append("rf_tbst_stop writes keyed registers (0x1F/0x59/0x58/0x44) outside `if(g_tx_active)` — after an "
                   "interlock un-key that corrupts the receive state")
    if not re.search(r"if\(!g_tx_active\) return;", st):
        bad.append("rf_tbst_start does not refuse an un-keyed chip")
    # ★ #316 RF6 the keyed PLL re-key (mode 3) re-runs the per-mode map, whose analog table writes 0x35/0x3A — a live
    # burst must be re-sent after it, or the re-key silently ends the tone while g_tbst_on still says 1
    m = re.search(r"static void pll_repair_keyed\(uint16_t r30\)\{(.*?)\n\}", rf, re.S)
    pk = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S) if m else ""
    if in_order(pk, [r"if\(g_pllwd_txcal == 3u\)\{", r"rf_tx_map\(", r"rf_tbst_reassert\(khz\);", r"return;"]):
        bad.append("pll_repair_keyed (mode 3) does not re-send a live tone burst after rf_tx_map")
    ra = re.search(r"static void rf_tbst_reassert\(uint32_t khz\)\{(.*?)\}\s*\}", rf, re.S)
    if not ra or not re.search(r"if\(g_tbst_on && g_tx_active\)\{ ?rf_tbst_send\(khz\);", ra.group(1) + "}"):
        bad.append("rf_tbst_reassert must re-send only a LIVE burst on a keyed chip (g_tbst_on && g_tx_active)")
    body = re.sub(r"/\*.*?\*/", "", fm, flags=re.S)
    i_stop = body.find("if(g_tbst_on) rf_tbst_stop(khz);")
    i_rx = body.find("hw_set(F_WORKMODE, 0x01); hw_converge();")
    if i_stop < 0 or i_rx < 0 or i_stop > i_rx:
        bad.append("fm_over_impl must stop the burst (if(g_tbst_on) rf_tbst_stop) BEFORE the un-key")
    # ★ #351 stage 5 the key is the one Key Func binds to TBST Send: PF1 (PE1) or PF2 (PA14), each behind its own binding
    if not re.search(r"kf_tbst_bound\(KFK_PF1\) && !gpio_read\(4u, 1u\)", body):
        bad.append("fm_over_impl does not read PF1 (PE1 = gpio_read(4u, 1u)) behind its Key Func TBST binding")
    if not re.search(r"kf_tbst_bound\(KFK_PF2\) && !gpio_read\(0u, 14u\)", body):
        bad.append("fm_over_impl does not read PF2 (PA14 = gpio_read(0u, 14u)) behind its Key Func TBST binding")
    return bad


def load():
    rf = open(fwsrc.path("rf.inc.c")).read()
    fm = open(fwsrc.path("mode_fm.inc.c")).read()
    img = open(IMG, "rb").read() if private_ref.find(IMG) else None     # a public tree: the source rules alone
    return rf, fm, img


NEEDS_IMAGE = {"table drifts"}     # mutants only the stock-table comparison can catch


def selftest():
    rf, fm, img = load()
    if check(rf, fm, img):
        print("check_tbst selftest: the tree itself fails — fix that first"); return 1
    muts = [
        ("0x79 set to 0x4000 (one selector)", "rf", "r | 0xC000u", "r | 0x4000u"),
        ("0x3A voice_sel 011 (tone1+tone2) instead of stock's 001", "rf", "(r & 0x8FFFu) | 0x1000u", "(r & 0x8FFFu) | 0x3000u"),
        ("0x7A bit 14 'tidied' in", "rf", "at1846_write(0x7A, (uint16_t)(r | 0x8000u));", "at1846_write(0x7A, (uint16_t)(r | 0x8000u | 0x4000u));"),
        ("deviation 0x20 instead of 0x21", "rf", "0x21 + rf_dev_band_off(khz)", "0x20 + rf_dev_band_off(khz)"),
        ("stop leaves the tone engine on", "rf", "at1846_write(0x7A, (uint16_t)(r & 0x7FFFu));", ""),
        ("stop no longer restores the keyed 0x58 (pre-emphasis lost)", "rf", "        at1846_write(0x58, g_tbst_sv58);\n", ""),
        ("stop writes 0x59 even when un-keyed", "rf", "    if(g_tx_active){                                     /* still keyed", "    if(1){                                     /* still keyed"),
        ("start keys an un-keyed chip", "rf", "    if(!g_tx_active) return;                                                         /* only ever on a live key */\n", ""),
        ("re-key no longer re-sends the burst", "rf", "        rf_tbst_reassert(khz);", "        (void)khz;"),
        ("reassert on an idle burst", "rf", "if(g_tbst_on && g_tx_active){ rf_tbst_send(khz);", "if(g_tx_active){ rf_tbst_send(khz);"),
        ("start saves 0x59 after the send", "rf", "g_tbst_sv59 = at1846_read(0x59);\n    rf_tbst_send(khz);", "rf_tbst_send(khz);\n    g_tbst_sv59 = at1846_read(0x59);"),
        ("table drifts", "rf", "1000u, 1450u, 1750u, 2100u", "1000u, 1450u, 1800u, 2100u"),
        ("over un-keys with the tone on", "fm", "    if(g_tbst_on) rf_tbst_stop(khz);", "    /* gone */"),
        ("PF1 not read", "fm", "gpio_read(4u, 1u)", "gpio_read(4u, 2u)"),
        ("PF2 not read", "fm", "gpio_read(0u, 14u)", "gpio_read(0u, 13u)"),
        ("PF1 read whatever it is bound to", "fm", "kf_tbst_bound(KFK_PF1) && ", ""),
    ]
    bad = skipped = 0
    for name, which, a, b in muts:
        if img is None and name in NEEDS_IMAGE:
            print("  %-60s -> SKIPPED (needs the stock image)" % name); skipped += 1; continue
        r2, f2 = (rf.replace(a, b, 1), fm) if which == "rf" else (rf, fm.replace(a, b, 1))
        if (r2, f2) == (rf, fm):
            print("  %-60s -> MUTANT DID NOT APPLY" % name); bad += 1; continue
        ok = bool(check(r2, f2, img))
        print("  %-60s -> %s" % (name, "caught" if ok else "*** MISSED ***")); bad += 0 if ok else 1
    print("check_tbst selftest: %s" % ("PASS (%d mutants caught%s)" % (len(muts) - skipped, ", %d SKIPPED" % skipped if skipped else "")
                                       if not bad else "%d FAILED" % bad))
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    b = check(*load())
    for x in b:
        print("  " + x)
    print("check_tbst: %s" % ("PASS — TBST = stock's table + start/stop sequence; the analog over reads the TBST-bound key and stops it before un-key" if not b else "FAIL"))
    sys.exit(1 if b else 0)
