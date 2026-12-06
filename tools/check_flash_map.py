"""check_flash_map — the persistent-config flash pages must not overlap each other, the app, or DFU staging.

The failure mode is a radio that erases 2 KB of LIVE CODE. A linker ASSERT alone bounds the wrong thing when its reserve
is smaller than the pages in use (a 4K reserve with three 2 KB pages in use passes a page placed on top of another), so
this tool checks the pages themselves.

WHAT IT PROVES:
  1. every config page is 2 KB aligned (bank0 erase granularity; a misaligned page erases a NEIGHBOUR, because
     ramfunc_flash_wrblock erases addr & ~0x7FF);
  2. no two pages overlap — a store silently clobbering another is invisible until a reboot;
  3. every page sits inside the window the linker reserves (_cfg_pages_base .. +_cfg_pages_used), so the reserve is
     proven to cover the actual use rather than merely coexisting with it;
  4. the reserved window clears DFU staging, and the app region ends at or below the window;
  5. dfu.inc.c's DFU_APP / DFU_STAGE / DFU_MAXIMG agree with the linker's own numbers;
  6. the LINKED image, if built, actually ends below the first config page.
  11. the FONT WINDOW (_font_base/_font_size) is 4 KB aligned (bank-1 sectors), above the largest DFU staging span,
     inside the 1 MB part, and font.inc.c's FONT_BASE / FONT_SIZE are the linker's numbers.

PAGES ARE DISCOVERED, NOT LISTED. Any `#define <NAME> 0x080xxxxx` in a monitor unit whose value falls in the reserved
window is treated as a config page. A new store added at a colliding address is therefore caught on the next build even
though the tool has never heard of it — an enumerated list would not notice.

The settings live in the NAND settings store (flash.inc.c nvs_*): the internal pages they once used (CH, RID, RC A/B,
PREFS A/B, BPS, the channel store's four) are RETIRED — erased once by nv_retired_erase_step and never written again.
What is still a config page: the v3 IV lease A/B (it must never roll back) and the NAND arm / seal-key record. Rule 10
proves the retired list is exactly those pages and can never name a live one.

Order-only prerequisite of `make` (target: flashmapcheck).
"""
import os, re, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
MON  = fwsrc.MON
LD   = os.path.join(fwsrc.BLINK, "gd32f303_app.ld")
PAGE = 0x800                                    # bank0 erase granularity


def ld_num(src, name):
    m = re.search(r'^\s*' + name + r'\s*=\s*([0-9]+)\s*([KM]?)\s*;', src, re.M)
    if not m:
        m = re.search(r'^\s*' + name + r'\s*=\s*(0x[0-9a-fA-F]+)\s*;', src, re.M)
        return int(m.group(1), 16) if m else None
    v = int(m.group(1))
    return v * {"": 1, "K": 1024, "M": 1024 * 1024}[m.group(2)]


def c_defines(path):
    """every `#define NAME 0x........` in one file, as {name: value}"""
    out = {}
    for m in re.finditer(r'^\s*#define\s+([A-Za-z_][A-Za-z0-9_]*)\s+(0x[0-9a-fA-F]+)u?\b',
                         open(path, errors="ignore").read(), re.M):
        out[m.group(1)] = int(m.group(2), 16)
    return out


def main():
    errs = []
    ld = open(LD, errors="ignore").read()

    base = ld_num(ld, "_cfg_pages_base")
    used = ld_num(ld, "_cfg_pages_used")
    stage = ld_num(ld, "_dfu_stage_base")
    m = re.search(r'FLASH\s*\(rx\)\s*:\s*ORIGIN\s*=\s*(0x[0-9a-fA-F]+)\s*,\s*LENGTH\s*=\s*(\d+)([KM]?)', ld)
    if None in (base, used, stage) or not m:
        print("check_flash_map FAILED: could not parse the linker script "
              "(_cfg_pages_base/_cfg_pages_used/_dfu_stage_base/FLASH). Format changed?")
        return 1
    app_org = int(m.group(1), 16)
    app_len = int(m.group(2)) * {"": 1, "K": 1024, "M": 1024 * 1024}[m.group(3)]
    win_lo, win_hi = base, base + used

    # ---- 3/4: the reserved window itself -----------------------------------------------------
    if app_org + app_len > base:
        errs.append("app region 0x%08X..0x%08X runs past the first config page 0x%08X"
                    % (app_org, app_org + app_len, base))
    if win_hi > stage:
        errs.append("reserved config window ends 0x%08X, past DFU staging 0x%08X" % (win_hi, stage))

    # ---- discover the pages ------------------------------------------------------------------
    pages = {}                                   # addr -> [ "file:NAME", ... ]
    for fn in fwsrc.names():
        if not fn.endswith(".inc.c"):
            continue
        for name, val in c_defines(fwsrc.path(fn)).items():
            if win_lo <= val < stage:            # deliberately wider than the window: catches a
                pages.setdefault(val, []).append("%s:%s" % (fn, name))   # page that ESCAPED it
    if not pages:
        print("check_flash_map FAILED: discovered ZERO config pages — the #define format changed, "
              "so this gate would pass anything. Fix the parser, do not ignore this.")
        return 1

    for addr in sorted(pages):
        who = ", ".join(pages[addr])
        # 1: alignment
        if addr % PAGE:
            errs.append("0x%08X (%s) is not 2 KB aligned — ramfunc_flash_wrblock erases "
                        "addr & ~0x7FF, so writing it would erase the page BELOW it" % (addr, who))
        # 3: inside the reserved window
        if not (win_lo <= addr and addr + PAGE <= win_hi):
            errs.append("0x%08X (%s) is outside the reserved window 0x%08X..0x%08X — raise "
                        "_cfg_pages_used in the linker script, or move the page"
                        % (addr, who, win_lo, win_hi))
    # 2: overlap. Distinct names at the SAME address are a collision unless they are the same store.
    addrs = sorted(pages)
    for i in range(len(addrs) - 1):
        if addrs[i] + PAGE > addrs[i + 1]:
            errs.append("pages overlap: 0x%08X (%s) and 0x%08X (%s)"
                        % (addrs[i], ", ".join(pages[addrs[i]]),
                           addrs[i + 1], ", ".join(pages[addrs[i + 1]])))
    for a in addrs:
        if len(pages[a]) > 1:
            errs.append("0x%08X is claimed by %d different defines (%s) — two stores sharing one "
                        "page silently clobber each other" % (a, len(pages[a]), ", ".join(pages[a])))

    # ---- 5: dfu.inc.c must agree with the linker ---------------------------------------------
    d = c_defines(fwsrc.path("dfu.inc.c"))
    for nm, want, what in (("DFU_APP", app_org, "app base"),
                           ("DFU_STAGE", stage, "staging base"),
                           ("DFU_MAXIMG", app_len, "app length")):
        if nm in d and d[nm] != want:
            errs.append("dfu.inc.c %s = 0x%X but the linker says %s = 0x%X" % (nm, d[nm], what, want))

    # ---- 5b: the console's raw internal-flash write (`flwr`) is retired: no such command exists. A console write of
    # internal flash coming back would be a new command, gated where it is added.
    mf = re.sub(r"/\*.*?\*/", "", open(fwsrc.path("mcuflash.inc.c"), errors="ignore").read(), flags=re.S)
    if re.search(r"\bcmd_flwr\b|\bramfunc_flash_wr\s*\(", mf):
        errs.append("`flwr` / ramfunc_flash_wr is back in mcuflash.inc.c — it erased any page above the bootloader it was given")

    # ---- 6: the LINKED image must really end below the pages ---------------------------------
    binp = fwsrc.path("monitor.bin")
    if os.path.exists(binp):
        end = app_org + os.path.getsize(binp)
        if end > base:
            errs.append("the LINKED image ends at 0x%08X, past the first config page 0x%08X — "
                        "writing a setting would erase live code" % (end, base))

    # ---- 7: a store that offers a wipe must actually be wiped by `cfg wipe` -------------------
    # Narrow on purpose: only stores that DEFINE a `<x>_wipe` are checked, so this is an invariant
    # about the code that exists rather than an opinion about what wipe ought to clear. It exists
    # because settings_store.inc.c began persisting Encrypt/Squelch/Roger that RC_CFG never held —
    # so `cfg wipe`, whose message promises "defaults apply next boot", silently stopped being true
    # and a handed-on radio kept the previous owner's Encrypt=On with the seed zeroed.
    owner_files = sorted({w.split(":")[0] for lst in pages.values() for w in lst})
    rcw = ""
    rcp = fwsrc.path("radio_cfg.inc.c")
    if os.path.exists(rcp):
        t = open(rcp, errors="ignore").read()
        m2 = re.search(r'radio_cfg_wipe\s*\(void\)\s*\{', t)
        if m2:
            i = t.index("{", m2.end() - 1); depth = 0
            for j in range(i, len(t)):
                if t[j] == "{": depth += 1
                elif t[j] == "}":
                    depth -= 1
                    if depth == 0: rcw = t[i:j]; break
    for fn in owner_files:
        if fn == "radio_cfg.inc.c":
            continue
        src = open(fwsrc.path(fn), errors="ignore").read()
        for w in re.findall(r'^\s*static\s+void\s+(\w+_wipe)\s*\(void\)\s*\{', src, re.M):
            if not rcw:
                errs.append("could not parse radio_cfg_wipe() to check that %s() is reached" % w)
            elif w + "(" not in rcw:
                errs.append("%s defines %s() but `cfg wipe` (radio_cfg_wipe) never calls it — the "
                            "store survives a wipe, so \"defaults apply next boot\" is false and a "
                            "handed-on radio keeps the previous owner's settings" % (fn, w))

    # ---- 8: radio_cfg holds the ROOT SEED. Its record lives in the NAND settings store and is written ONLY sealed
    # (nvs_put_sealed, inside rc_cfg_write) and read ONLY opened (nvs_get_sealed, inside rc_cfg_stored): a plain nvs_put
    # / nvs_get of NVO_RC, or an internal-flash write, would put or look for the seed in the clear. The store's append
    # log keeps the previous record readable (no A/B banks).
    if os.path.exists(rcp):
        t = re.sub(r"/\*.*?\*/", " ", open(rcp, errors="ignore").read(), flags=re.S)
        n_ps, n_gs = len(re.findall(r"\bnvs_put_sealed\s*\(", t)), len(re.findall(r"\bnvs_get_sealed\s*\(", t))
        if n_ps != 1 or n_gs != 1 or re.search(r"\bnvs_(?:put|get)\s*\(\s*NVO_RC\b", t) or "ramfunc_flash_" in t:
            errs.append("radio_cfg.inc.c must write its record ONLY through nvs_put_sealed (once, in rc_cfg_write) and read it "
                        "ONLY through nvs_get_sealed (once, in rc_cfg_stored) — got put_sealed x%d get_sealed x%d, or a plain "
                        "nvs_put/nvs_get of NVO_RC / an internal-flash write" % (n_ps, n_gs))
        m3 = re.search(r"static\s+int\s+rc_cfg_write\s*\(const rc_cfg_t \*c\)\s*\{(.*?)\n\}", t, re.S)
        if not m3 or "nvs_put_sealed(NVO_RC" not in m3.group(1):
            errs.append("rc_cfg_write must be the ONE writer: nvs_put_sealed(NVO_RC, ...)")
        # the WIPE forgets the SEAL KEY FIRST (every sealed copy in every bank becomes unreadable), then deletes the
        # record, the menu store and the channels — each verdict kept, the conjunction returned
        mw = re.search(r"static\s+int\s+radio_cfg_wipe\s*\(void\)\s*\{(.*?)\n\}", t, re.S)
        wb = mw.group(1) if mw else ""
        if not mw or not re.search(r"int ok = nvk_kek_clear\(\);\s*ok &= nvs_del\(NVO_RC\);", wb) \
                or "ok &= prefs_wipe();" not in wb or "ok &= chan_store_wipe();" not in wb or "return ok;" not in wb:
            errs.append("radio_cfg_wipe must erase the seal key FIRST (nvk_kek_clear), then delete the record, the menu store and the "
                        "channels, and return the verdict")
        ctl = re.sub(r"/\*.*?\*/", " ", open(fwsrc.path("control.inc.c"), errors="ignore").read(), flags=re.S)
        if "if(radio_cfg_wipe())" not in ctl:
            errs.append("`cfg wipe` prints WIPED without reading radio_cfg_wipe()'s verdict")
        # a change with NO stored record and no key writes the live fields WITHOUT the seed
        sf = re.search(r"static int radio_cfg_store_fields\(int fh_dis, const uint8_t \*seed, uint8_t raw_role\)\{(.*?)\n\}", t, re.S)
        sb = sf.group(1) if sf else ""
        if not sf or "radio_cfg_save()" in re.sub(r"/\*.*?\*/", "", sb, flags=re.S) or "rc_cfg_fill(&c, 0);" not in sb:
            errs.append("radio_cfg_store_fields with no stored record falls back to the full live save — it persists the LIVE "
                        "seed for an fh-only change (after `cfg wipe` too) and the LIVE frequency for a key save "
                        "(a joiner parked on the pairing rendezvous boots there)")
        if not sf or not re.search(r"rc_cfg_fill\(&c, 0\);\s*if\(seed\)\{ c\.have_seed = RC_SEED_HYBRID; for\(int i=0;i<32;i\+\+\) c\.seed\[i\] = seed\[i\]; \}", sb):
            errs.append("radio_cfg_store_fields with no stored record drops the KEY it was asked to save")
        # the SETTINGS save (store-on-change, menu Save) writes the key AS STORED, never the live one
        ss = re.search(r"static int radio_cfg_save_settings\(void\)\{(.*?)\n\}", t, re.S)
        ssb = re.sub(r"/\*.*?\*/", "", ss.group(1), flags=re.S) if ss else ""
        st = re.sub(r"/\*.*?\*/", " ", open(fwsrc.path("settings_store.inc.c"), errors="ignore").read(), flags=re.S)
        sa = re.search(r"static int settings_save_all\(int live_key\)\s*\{(.*?)\n\}", st, re.S)
        if not ss or "g_hseed" in ssb or not re.search(r"c\.have_seed = 0u; c\.seed_role = 0u;", ssb) \
           or not re.search(r"if\(f && rc_seed_ok\(f\)\)\{\s*c\.have_seed = RC_SEED_HYBRID;\s*for\(int i=0;i<32;i\+\+\) c\.seed\[i\] = f->seed\[i\];", ssb) \
           or not sa or "ok &= live_key ? radio_cfg_save() : radio_cfg_save_settings();" not in sa.group(1):
            errs.append("the settings save (settings_save_all -> radio_cfg_save_settings) persists the LIVE key — `hop seed <test>` "
                        "then any menu change stores the test seed 2 s later")
        # WHO asks for the live key: ONLY the console's provisioning `cfg save` (routing it through the settings save
        # too would stop `hop seed <s>; cfg save` persisting the seed). The autosave and the menu Save ask for the key
        # as stored.
        ap = re.sub(r"/\*.*?\*/", " ", open(fwsrc.path("settings_apply.inc.c"), errors="ignore").read(), flags=re.S)
        cc = re.sub(r"/\*.*?\*/", " ", open(fwsrc.path("control.inc.c"), errors="ignore").read(), flags=re.S)
        calls = re.findall(r"\bsettings_save_request\s*\(\s*(\w+)\s*\)", ap + cc)
        if "int r = settings_save_request(1);" not in cc or sorted(calls) != ["0", "0", "1"] \
           or "int live_key = g_setap_save_held_key;" not in ap:
            errs.append("settings_save_request callers: want `cfg save` = 1 (provisioning persists the LIVE key) and the autosave + menu "
                        "Save = 0, and a held save keeping its flag; got %r" % (calls,))
        # `cfg show`'s FLASH freq/mode/enc/cc/pwr = the CHANNEL IN USE (what boots, through chan_flash_show);
        # radio_cfg's own copies print only with no channel store — they are migration input and go stale at every
        # channel switch (a radio can read FLASH 145500 while its 440.000 channel boots). pairota / provision / vbert
        # read FLASH as "what the radio boots with".
        fsh = re.search(r'puts_\("  FLASH: "\);(.*?)puts_\(" ver="\)', t, re.S)
        fb = fsh.group(1) if fsh else ""
        cf = re.search(r"static int chan_flash_show\(void\)\s*\{(.*?)\n\}",
                       re.sub(r"/\*.*?\*/", " ", open(fwsrc.path("channels.inc.c"), errors="ignore").read(), flags=re.S), re.S)
        cfb = cf.group(1) if cf else ""
        if not fsh or "const int from_chan = chan_flash_show();" not in fb or "if(!from_chan){" not in fb \
           or fb.find("putdec(f->khz)") < fb.find("if(!from_chan){") \
           or not cf or "chan_get(g_chan_idx, &r)" not in cfb or "putdec(r.rx_khz)" not in cfb:
            errs.append("`cfg show` FLASH must print the channel fields from the CHANNEL IN USE (chan_flash_show: chan_get(g_chan_idx) "
                        "-> r.rx_khz), radio_cfg's copies only when there is no store — they are migration input and go stale "
                        "at every channel switch")

    # ---- 9: a flash page erase runs with interrupts OFF for tens of ms — mid-call that is a gap in the CHAN_D relay
    # and the RX service. The two writers that can fire during a call (the debounced channel save on the 1 ms tick, and
    # the FH enable from the menu / `hop on|off`) HOLD while a call is up, like the menu Save, and the held FH write is
    # flushed by settings_drain when the call ends.
    def _fn(path, sig):
        t = re.sub(r"/\*.*?\*/", " ", open(fwsrc.path(path), errors="ignore").read(), flags=re.S)
        m = re.search(sig + r"\s*\{(.*?)\n\}", t, re.S)
        return m.group(1) if m else None
    BUSY = "g_tx_active || radio_rx_call_active()"
    ct = _fn("channels.inc.c", r"static void chan_tick_1ms\(void\)")
    # the channel page is READ BACK like every other page: a failed write must not read as saved
    cs = _fn("channels.inc.c", r"static void chan_state_save\(int idx\)")
    if not cs or not re.search(r"if\(!nvs_put\(NVO_CH, CH_VER, &c, sizeof c\)\) g_chan_save_failed\+\+;", cs):
        errs.append("channels.inc.c chan_state_save does not count a save the store did not commit — a failed channel save reads "
                    "as saved and the next boot is on channel 0 (the store reads every entry back)")
    if ct is None or BUSY not in ct or "chan_state_save(" not in ct or ct.find(BUSY) > ct.find("chan_state_save("):
        errs.append("channels.inc.c chan_tick_1ms must hold the channel save while a call is up (%s) BEFORE "
                    "chan_state_save — an IRQ-off page erase mid-call drops the relay" % BUSY)
    # THERE IS NO RADIO-WIDE FH SWITCH: Freq Hop is a channel field, written back by the ONE settings save, which holds
    # through a call. What must not come back: a save writing the live FH as the radio-wide switch (the next boot would
    # turn EVERY channel off — the migration reads it), a second writer of the switch, fh_set_enabled storing flash, or
    # `hop on|off` around the channel's one path.
    rf_fill = _fn("radio_cfg.inc.c", r"static void rc_cfg_fill\(rc_cfg_t \*c, int with_key\)")
    if rf_fill is None or "c->fh_dis = 0u;" not in rf_fill or "g_fh_enabled" in rf_fill:
        errs.append("radio_cfg.inc.c rc_cfg_fill must write the retired FH switch as 0 — a save that wrote the live Freq Hop there "
                    "turns every channel off at the next boot (Stage 2 migration input)")
    rl = _fn("radio_cfg.inc.c", r"static void radio_cfg_load\(void\)")
    if rl is None or "g_fh_legacy_off = f->fh_dis ? 1u : 0u;" not in rl or re.search(r"g_fh_enabled\s*=", rl):
        errs.append("radio_cfg.inc.c radio_cfg_load must read the retired switch ONLY into g_fh_legacy_off (the channel in use sets "
                    "g_fh_enabled) (Stage 2)")
    callers = []
    for fn in fwsrc.names():
        if fn.endswith(".inc.c") or fn == "main.c":
            t = re.sub(r"/\*.*?\*/", "", open(fwsrc.path(fn)).read(), flags=re.S)
            for m in re.finditer(r"\bradio_cfg_store_fh\s*\(", t):
                line = t[t.rfind("\n", 0, m.start()) + 1: t.find("\n", m.start())]
                if not re.match(r"\s*static int\s+radio_cfg_store_fh", line):
                    callers.append(fn)
    mig = _fn("channels.inc.c", r"static void chan_fh_migrate\(void\)")
    if callers != ["channels.inc.c"] or mig is None or "radio_cfg_store_fh(1u)" not in mig:
        errs.append("radio_cfg_store_fh must have ONE caller, the Stage 2 migration's clear (channels.inc.c chan_fh_migrate) — "
                    "found %s" % (callers or "none"))
    se = _fn("rtc_hop.inc.c", r"static void fh_set_enabled\(uint8_t on\)")
    if se is None or re.search(r"radio_cfg_\w+\s*\(|nvs_put|ramfunc_flash", se):
        errs.append("rtc_hop.inc.c fh_set_enabled stores flash again — Freq Hop is the channel's, stored by the channel save (Stage 2)")
    hc = _fn("rtc_hop.inc.c", r"static void cmd_hop\(int argc, char \*argv\[\]\)")
    if hc is None or "menu_set(SET_FH_EN, on ? 1u : 0u)" not in hc or "fh_set_enabled(" in hc:
        errs.append("rtc_hop.inc.c `hop on|off` must go through the Freq Hop row's one path, menu_set(SET_FH_EN) — around it the "
                    "channel in use is never written back (Stage 2, R-U1)")

    # ---- 10: THE RETIRED SETTINGS PAGES — the one-time erase list (flash.inc.c NV_RETIRED_PAGES) is EXACTLY the pages
    # the internal stores used; no live page (anything a #define still names in the window: the v3 lease, NVK_ADDR) is
    # on it; and the step that erases them holds while a call is up (an IRQ-off erase is a hole in the relay, rule 9).
    RETIRED = {0x08078000, 0x08078800, 0x08079000, 0x08079800, 0x0807A000, 0x0807A800, 0x0807C000,
               0x0807C800, 0x0807D000, 0x0807D800, 0x0807E000}
    ft = re.sub(r"/\*.*?\*/", " ", open(fwsrc.path("flash.inc.c"), errors="ignore").read(), flags=re.S)
    rl = re.search(r"static const uint32_t NV_RETIRED_PAGES\[\]\s*=\s*\{(.*?)\};", ft, re.S)
    got = set(int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{8})u?", rl.group(1))) if rl else set()
    if got != RETIRED:
        errs.append("NV_RETIRED_PAGES is not exactly the retired settings pages (missing %s, extra %s)"
                    % (sorted(hex(x) for x in RETIRED - got), sorted(hex(x) for x in got - RETIRED)))
    live = got & set(pages)
    if live:
        errs.append("the one-time erase list names a LIVE config page %s (%s) — it would erase the v3 lease or the arm record"
                    % (sorted(hex(x) for x in live), ", ".join(pages[a][0] for a in sorted(live))))
    es = re.search(r"static void nv_retired_erase_step\(void\)\s*\{(.*?)\n\}", ft, re.S)
    eb = es.group(1) if es else ""
    if not es or BUSY not in eb or "!k_started" not in eb or eb.find(BUSY) > eb.find("ramfunc_flash_erase1("):
        errs.append("nv_retired_erase_step must return before the erase while a call is up (%s) or before the RTOS runs" % BUSY)
    # the retired pages below the v3 lease are the APP REGION now: the step must skip any page that starts below the
    # image end (_eflash_image) BEFORE it can erase — or the one-time erase would take a page of live code.
    low = sorted(a for a in got if a < base)
    guard = re.search(r"if\s*\(\s*a\s*<\s*\(uint32_t\)\s*_eflash_image\s*\)\s*\{[^}]*return\s*;", eb)
    if low and (not guard or guard.start() > eb.find("ramfunc_flash_erase1(")):
        errs.append("retired pages %s lie inside the app region and nv_retired_erase_step does not skip a page below the image "
                    "end (_eflash_image) before erasing — it would erase LIVE CODE" % ", ".join(hex(a) for a in low))
    if low and "_eflash_image = LOADADDR(.data) + SIZEOF(.data);" not in ld:
        errs.append("the linker no longer defines _eflash_image as the end of the flashed image (.data's load copy)")
    mc = re.sub(r"/\*.*?\*/", " ", open(fwsrc.path("main.c"), errors="ignore").read(), flags=re.S)
    if "nv_retired_erase_step();" not in mc:
        errs.append("nv_retired_erase_step is never called — the retired pages keep the PLAINTEXT seed")
    for fn in ("radio_id.inc.c", "radio_cfg.inc.c", "settings_store.inc.c", "bandplan_store.inc.c", "bandplan_chan.inc.c", "channels.inc.c"):
        u = re.sub(r"/\*.*?\*/", " ", open(fwsrc.path(fn), errors="ignore").read(), flags=re.S)
        if re.search(r"\bramfunc_flash_\w+\s*\(", u):
            errs.append("%s writes internal flash again — the settings live in the NAND store (nvs_*) only" % fn)

    # ---- 11: THE FONT WINDOW — the main screen's font tables, erased + written by `font` (font.inc.c). A window that
    # overlapped DFU staging would be wiped by every self-flash (and a staged image by a font load); one off a 4 KB
    # sector boundary erases a neighbour, because ramfunc_flash_erase1 erases the whole sector its address is in.
    SECT, PART_END = 0x1000, 0x08100000
    fb_, fs_ = ld_num(ld, "_font_base"), ld_num(ld, "_font_size")
    fc = c_defines(fwsrc.path("font.inc.c")) if os.path.exists(fwsrc.path("font.inc.c")) else {}
    if fb_ is None or fs_ is None:
        errs.append("the linker no longer defines _font_base / _font_size (the font window)")
    else:
        if fb_ % SECT or fs_ % SECT or not fs_:
            errs.append("the font window 0x%08X +0x%X is not whole 4 KB bank-1 sectors — an erase would take a neighbour" % (fb_, fs_))
        if stage + app_len > fb_:
            errs.append("DFU staging 0x%08X + 0x%X (the app region) reaches the font window 0x%08X — a self-flash would erase "
                        "the fonts, a font load the staged image" % (stage, app_len, fb_))
        if fb_ + fs_ > PART_END:
            errs.append("the font window ends 0x%08X, past the 1 MB part (0x%08X)" % (fb_ + fs_, PART_END))
        ft_ = re.sub(r"/\*.*?\*/", " ", open(fwsrc.path("font.inc.c"), errors="ignore").read(), flags=re.S) \
            if os.path.exists(fwsrc.path("font.inc.c")) else ""
        if not re.search(r"#define FONT_BASE \(\(uint32_t\)_font_base\)", ft_) or not re.search(r"#define FONT_SIZE \(\(uint32_t\)_font_size\)", ft_) \
                or re.search(r"\b0x080[Ff]|\b0x0810", ft_):
            errs.append("font.inc.c must take the window from the linker (FONT_BASE = _font_base, FONT_SIZE = _font_size) and "
                        "carry no address of its own — a second copy of the window is the one that drifts")
        if fc.get("FONT_SECT") != SECT:
            errs.append("font.inc.c FONT_SECT must be the bank-1 sector (0x1000): a 2 KB step erases each sector twice")

    # ---- 12: THE V3 IV LEASE SURVIVES `cfg wipe`. The lease (v3lease_store.inc.c, internal flash) is one monotonic over
    # counter for the life of the flash, across keys and roles. A wiped member joins its net again under a NEW DMR ID (the
    # registry never admits a known one, net_reg.inc.c), and the lease is the second, independent guarantee that no
    # radio ever draws the same IV twice: the wipe must not reach it. So radio_cfg_wipe, and every function it calls, may
    # not name the lease (its pages, its state, its writers). The same holds for the first boot's removal of a pre-hybrid
    # key (#129, radio_cfg_prehybrid_erase): the key goes, the lease stays.
    LEASE = re.compile(r"\b(?:v3l_\w+|V3L_\w+|g_v3ctr|aesfh_overctr_\w+|v3lease_\w+)\b")
    def fn_body(src, name):
        m = re.search(r"static\s+[\w\s\*]*?\b" + name + r"\s*\([^;{]*\)\s*\{", src)
        if not m:
            return None
        i = m.end() - 1; depth = 0
        for j in range(i, len(src)):
            if src[j] == "{": depth += 1
            elif src[j] == "}":
                depth -= 1
                if depth == 0: return src[i:j + 1]
        return None
    allsrc = ""
    for fn in ("radio_cfg.inc.c", "net_ident.inc.c", "bandplan_chan.inc.c", "settings_store.inc.c", "channels.inc.c",
               "flash.inc.c", "v3lease_store.inc.c"):
        if os.path.exists(fwsrc.path(fn)):
            allsrc += re.sub(r"/\*.*?\*/", " ", open(fwsrc.path(fn), errors="ignore").read(), flags=re.S) + "\n"
    # the callees each eraser may leave unread: library and store calls, none of which can name the lease by itself
    LEAF = {"aesfh_wipe", "rc_cfg_crc", "rc_cfg_write", "puts_", "ui_notify", "nvk_kek_clear", "nvs_del", "nvs_put_sealed"}
    for eraser, least in (("radio_cfg_wipe", 5), ("radio_cfg_prehybrid_erase", 2)):
        wipe = fn_body(allsrc, eraser)
        if wipe is None:
            errs.append("could not find %s() to prove it leaves the v3 IV lease alone" % eraser)
            continue
        bodies = [(eraser, wipe)]
        code = re.sub(r'"(?:\\.|[^"\\])*"', '""', wipe)   # calls, not words in a message that happen to precede "("
        for callee in sorted(set(re.findall(r"\b(\w+)\s*\(", code)) - {eraser, "if", "sizeof"}):
            b = fn_body(allsrc, callee)
            if b is None:
                if eraser == "radio_cfg_wipe" or callee not in LEAF:   # fail closed: a callee it cannot read, it cannot clear
                    errs.append("%s calls %s(), which the lease check cannot find — add its file to rule 12" % (eraser, callee))
            else:
                bodies.append((callee, b))
        if len(bodies) < least:
            errs.append("%s reaches only %d function(s) the lease check could read — the parse is broken, not the eraser"
                        % (eraser, len(bodies)))
        for name, b in bodies:
            hit = LEASE.search(b)
            if hit:
                errs.append("%s reaches the v3 IV lease (%s names %s): a radio could then draw an IV it drew before under the "
                            "same key — the lease must survive the erase" % (eraser, name, hit.group(0)))

    if errs:
        print("check_flash_map FAILED:")
        for e in errs:
            print("   " + e)
        return 1
    print("check_flash_map: PASS — %d config page(s) in 0x%08X..0x%08X, aligned, non-overlapping, "
          "clear of the app and DFU staging" % (len(pages), win_lo, win_hi))
    for a in sorted(pages):
        print("     0x%08X  %s" % (a, ", ".join(pages[a])))
    return 0




def selftest():
    """Fault injection via the shared gateproof harness — the three ways a page kills live code."""
    import gateproof
    return gateproof.prove(__file__, [
        # the v3 IV lease survives `cfg wipe` (rule 12): the wipe, or a function it calls, touching the lease must fail
        ("`cfg wipe` resets the v3 IV lease's role", "radio_cfg.inc.c",
         "    ok &= nid_wipe();\n    return ok;", "    ok &= nid_wipe();\n    ok &= v3lease_put_role(0u);\n    return ok;"),
        ("the pre-hybrid key's removal resets the v3 IV lease's role", "radio_cfg.inc.c",
         "    ok &= nid_wipe();\n    aesfh_wipe(&c, sizeof c);", "    ok &= nid_wipe();\n    ok &= v3lease_put_role(0u);\n    aesfh_wipe(&c, sizeof c);"),
        ("the identity's wipe re-boots the lease log", "net_ident.inc.c",
         "static int nid_wipe(void){ g_nid.valid = 0; g_nid_join.set = 0u; return nvs_del(NID_OBJ); }",
         "static int nid_wipe(void){ g_nid.valid = 0; g_nid_join.set = 0u; aesfh_overctr_boot(&g_v3ctr, &g_v3l_io); "
         "return nvs_del(NID_OBJ); }"),
        ("`flwr` (a console write of any internal page) comes back", "mcuflash.inc.c",
         "/* Program n words with NO erase", "static void cmd_flwr(char *argv[]){ (void)argv; }\n/* Program n words with NO erase"),
        # the v3 lease is the live page these anchors move
        ("a config page that is not 2 KB aligned", "v3lease_store.inc.c",
         "#define V3L_B_ADDR 0x0807B800u", "#define V3L_B_ADDR 0x0807BC00u"),
        ("two stores placed on the SAME page", "v3lease_store.inc.c",
         "#define V3L_B_ADDR 0x0807B800u", "#define V3L_B_ADDR 0x0807B000u"),
        ("a page that ESCAPED the linker's reserved window", "v3lease_store.inc.c",
         "#define V3L_B_ADDR 0x0807B800u", "#define V3L_B_ADDR 0x0807F000u"),   # the 16K window ends at 0x0807EFFF
        # POSITIVE CONTROL: moving a page WITH its reserve must stay clean, or the gate is really just pinning today's
        #   addresses and would block every legitimate layout change.
        #   Note: the anchor tracks the LIVE reserve, so it must be updated whenever a page is added; the selftest then
        #   breaks loudly, which makes the person adding a page re-read what the control is controlling for. (The window
        #   starts at the v3 lease 0x0807B000 — 8 pages, 16K; the pages below it are the app's.)
        ("the window RAISED to cover a 9th page", "../blink/gd32f303_app.ld",
         "_cfg_pages_used = 16K;", "_cfg_pages_used = 18K;", False),
        # And the NEGATIVE of that control: shrinking the reserve below what is in use must FAIL.
        #   Without this the positive control alone would pass even if the gate ignored the reserve.
        ("the seed's record written in the clear", "radio_cfg.inc.c",
         "    if(nvs_put_sealed(NVO_RC, RC_VER, c, sizeof *c)) return 1;", "    if(nvs_put(NVO_RC, RC_VER, c, sizeof *c)) return 1;"),
        ("the seed's record read in the clear", "radio_cfg.inc.c",
         "    if(nvs_get_sealed(NVO_RC, RC_VER, out, sizeof *out) && rc_cfg_ok(out)) return 1;",
         "    if(nvs_get(NVO_RC, RC_VER, out, sizeof *out) && rc_cfg_ok(out)) return 1;"),
        ("the wipe keeps the seal key", "radio_cfg.inc.c",
         "    int ok = nvk_kek_clear();\n    ok &= nvs_del(NVO_RC);", "    int ok = nvs_del(NVO_RC);"),
        ("the wipe forgets the channels", "radio_cfg.inc.c", "    ok &= chan_store_wipe();\n", ""),
        ("the erase list names the v3 lease", "flash.inc.c",
         "    0x0807C000u,", "    0x0807B000u,"),
        ("the erase list misses a retired page", "flash.inc.c",
         "    0x08078800u,   /* RID   name + DMR identity                */\n", ""),
        ("the retired-page erase runs mid-call", "flash.inc.c",
         "    if(!k_started || g_nv_retired_next >= NV_RETIRED_N || g_tx_active || radio_rx_call_active()) return;",
         "    if(!k_started || g_nv_retired_next >= NV_RETIRED_N) return;"),
        ("the retired pages are never erased", "main.c", "            nv_retired_erase_step();\n", ""),
        ("a settings unit writes internal flash again", "bandplan_chan.inc.c",   # the NVO_BPS writer lives here
         "    return nvs_put(NVO_BPS, BPS_VER, &c, sizeof c);",
         "    ramfunc_flash_wrblock(0x0807A800u, (const uint32_t*)&c, 29);\n    return nvs_put(NVO_BPS, BPS_VER, &c, sizeof c);"),
        ("`cfg wipe` ignores the verdict", "control.inc.c", "        if(radio_cfg_wipe()) puts_(", "        radio_cfg_wipe(); if(1) puts_("),
        ("an fh-only change with no record saves the seed", "radio_cfg.inc.c",
         "    if(!f){", "    if(!f) return radio_cfg_save();\n    if(!f){"),
        ("a key save with no record stores the live frequency", "radio_cfg.inc.c",
         "    if(!f){", "    if(!f && seed) return radio_cfg_save();\n    if(!f){"),
        ("the settings save is the full live save again", "settings_store.inc.c",
         "    ok &= live_key ? radio_cfg_save() : radio_cfg_save_settings();", "    ok &= radio_cfg_save();"),
        ("`cfg save` no longer persists the live key (the first M1 regression)", "control.inc.c",
         "int r = settings_save_request(1);", "int r = settings_save_request(0);"),
        ("the autosave persists the live key", "settings_apply.inc.c",
         "        int r = settings_save_request(0);", "        int r = settings_save_request(1);"),
        ("a held provisioning save forgets its flag", "settings_apply.inc.c",
         "        int live_key = g_setap_save_held_key;", "        int live_key = 0;"),
        ("the settings save keeps the live seed", "radio_cfg.inc.c",
         "        for(int i=0;i<32;i++) c.seed[i] = f->seed[i];", "        for(int i=0;i<32;i++) c.seed[i] = g_hseed[i];"),
        ("no stored key, the live one is written", "radio_cfg.inc.c",
         "    c.have_seed = 0u; c.seed_role = 0u;\n", ""),
        ("`cfg show` FLASH prints radio_cfg's stale channel copy again", "radio_cfg.inc.c",
         "        const int from_chan = chan_flash_show();", "        const int from_chan = 0;"),
        ("chan_flash_show prints the LIVE frequency, not the record", "channels.inc.c",
         'puts_("freq="); putdec(r.rx_khz);', 'puts_("freq="); putdec(g_chan_khz);'),
        ("the channel save counts nothing", "channels.inc.c",
         "    if(!nvs_put(NVO_CH, CH_VER, &c, sizeof c)) g_chan_save_failed++;", "    (void)nvs_put(NVO_CH, CH_VER, &c, sizeof c);"),
        ("a key save with no record drops the key", "radio_cfg.inc.c",
         "        if(seed){ c.have_seed = RC_SEED_HYBRID; for(int i=0;i<32;i++) c.seed[i] = seed[i]; }\n", ""),
        ("the channel save erases mid-call", "channels.inc.c",
         "    if(g_tx_active || radio_rx_call_active()){ if(!g_chan_held_noted)", "    if(0){ if(!g_chan_held_noted)"),
        ("Stage 2 a settings save writes the live FH as the radio-wide switch", "radio_cfg.inc.c",
         "    c->fh_dis = 0u;", "    c->fh_dis = g_fh_enabled ? 0u : 1u;"),
        ("Stage 2 the boot restores the retired switch", "radio_cfg.inc.c",
         "    g_fh_legacy_off = f->fh_dis ? 1u : 0u;", "    g_fh_enabled = f->fh_dis ? 0u : 1u;"),
        ("Stage 2 `hop on|off` writes the switch around the channel", "rtc_hop.inc.c",
         "        if(!menu_set(SET_FH_EN, on ? 1u : 0u)){", "        if(!radio_cfg_store_fh((uint8_t)on)){"),
        ("Stage 2 fh_set_enabled stores flash again", "rtc_hop.inc.c",
         "    if(!on) g_chan_retune = 1u;\n", "    if(!on) g_chan_retune = 1u;\n    (void)radio_cfg_save();\n"),
        ("Stage 2 the migration never clears the switch", "channels.inc.c",
         "    if(ok && radio_cfg_store_fh(1u)) g_fh_legacy_off = 0u;", "    if(ok) g_fh_legacy_off = 0u;"),
        ("the window SHRUNK below the pages in use", "../blink/gd32f303_app.ld",
         "_cfg_pages_used = 16K;", "_cfg_pages_used = 14K;"),   # 14K from 0x0807B000 no longer holds NVK_ADDR
                                                                # 0x0807E800
        ("the retired erase no longer skips a page of code", "flash.inc.c",
         "    if(a < (uint32_t)_eflash_image){ g_nv_retired_next++; return; }", "    /* guard removed */"),
        ("the app region grown over the v3 lease", "../blink/gd32f303_app.ld",
         "LENGTH = 476K", "LENGTH = 478K"),
        ("the font window moved into DFU staging's reach", "../blink/gd32f303_app.ld",
         "_font_base = 0x080F8000;", "_font_base = 0x080F6000;"),
        ("the font window not whole 4 KB sectors", "../blink/gd32f303_app.ld",   # 30K: end 0x080FF800 stays in the part
         "_font_size = 32K;", "_font_size = 30K;"),
        ("the font window past the end of the part", "../blink/gd32f303_app.ld",
         "_font_size = 32K;", "_font_size = 36K;"),
        ("font.inc.c carries its own copy of the window", "font.inc.c",
         "#define FONT_BASE ((uint32_t)_font_base)", "#define FONT_BASE 0x080F8000u"),
        ("the font erase steps 2 KB in bank 1", "font.inc.c",
         "#define FONT_SECT 0x1000u", "#define FONT_SECT 0x800u"),
    ])


if __name__ == "__main__":
    sys.exit(selftest() if "--selftest" in sys.argv else main())
