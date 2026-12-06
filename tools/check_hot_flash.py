#!/usr/bin/env python3
"""check_hot_flash — every REAL-TIME function must run from the first 256 KB of flash, where the GD32F30x fetches with no wait.

GD32F30x user manual §2.1/§2.2: "No waiting time within first 256K bytes when CPU executes instructions. A long delay
when CPU fetches the instructions out of the range." Left to link order, ~103 KB of code lands past 0x08040000.
MEASURED on two radios (a throwaway flash benchmark, n=6 per arm): aes256_encrypt_block 450-456 us per block past the
line, 67.4 us below it (6.7x); hmac_sha256 718 -> 466 us; a 20-byte loop and data reads 1.00x.

A HAND-WRITTEN LIST OF NAME PREFIXES CANNOT BE COMPLETE BY INSPECTION. The call-graph closure of an image pinned that
way showed 351 real-time functions the prefixes did not match, 41 of them STILL past the line: every peripheral
interrupt handler (`*(.text.*_Handler)` does not match `EXTI0_IRQHandler` — no `_` before `Handler`), so the PD0
slot-edge ISR, the beep-synth timer, the UARTs; the ed25519/x25519 field arithmetic (`M`, `A`, `Z`, `car25519`,
`pack25519`, …) that pairing's SPAKE2 runs; the per-frame v3 RX helpers (`crypt49`, `interleave`, `window`, `crc4_iv`);
libgcc's 64-bit divide in the beep ISR. A gate can only check what its list names.

WHAT IS REAL-TIME — defined HERE, once (P1). The call-graph CLOSURE of
  ROOTS      the entry points of radio work, each with its reason (below), and
  every function whose ADDRESS is stored anywhere in the flashed image — the vector table, literal pools, const tables,
             .data's load copy. An indirect call can only reach such a function, so treating them all as roots means
             indirect calls (xch_spec callbacks, the arm tables, the driver struct, hooks) need no per-site resolution
             and none can be missed — minus EXCLUDE, each naming the only code that uses its pointer;
followed through every direct call and tail call in `objdump -d`, but NOT into CUT (work whose time is not instruction
fetch: NAND storage, end-of-run console reports, the console, the panel painters — each pattern with its reason).

THE PIN LIST IS GENERATED from that closure into firmware/blink/hot_path.ld (`make hotpath-update`), one exact input
section per function (taken from monitor.map, so an alias such as TIMER2_IRQHandler pins Default_Handler's section and a
libgcc helper pins its archive member). gd32f303_app.ld INCLUDEs it at the top of .text, before *(.text*). Post-link
(`make hotflashcheck`, gating monitor.bin), this FAILS if:
  - gd32f303_app.ld does not INCLUDE hot_path.ld inside its HOT-PATH block, ahead of the *(.text*) catch-all;
  - the closure differs from hot_path.ld: a real-time function NOT listed (printed with the call path that makes it
    real-time), or a STALE entry no longer reachable — regenerate with `make hotpath-update` and commit the file;
  - any real-time function ENDS past 0x08040000 (the fast region overflowed);
  - a ROOT is absent from the image (renamed, or inlined into its caller — root the caller), or an ANCHOR is not in the
    closure (the call-graph parse lost something it must find: the crypto, the RX loop, control delivery, the ISRs);
  - a real-time function sits in an input section that cannot be named alone (a plain `.text` outside an archive);
  - monitor.map does not describe this monitor.elf (a function's section does not start where its symbol is).
`--selftest` builds a synthetic image (symbols, disassembly, map, pointer words, linker scripts), injects each fault and
requires a failure, and proves the clean shape passes — including cold code past the line, a CUT callee, an alias, a
libgcc member, and a function reachable only through a pointer.
"""
import bisect
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import collections
import os
import re
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
LD = os.path.join(fwsrc.BLINK, "gd32f303_app.ld")
HOTLD = os.path.join(fwsrc.BLINK, "hot_path.ld")
ELF = fwsrc.path("monitor.elf")
FAST_END = 0x08040000          # GD32F30x: instructions fetch with no wait state below this (UM §2.1)
FLASH_LO, FLASH_HI = 0x08000000, 0x08100000

# The entry points of radio work. Each must be a function in the image: a root the compiler inlined has no symbol, and
# then its CALLER is the root (dmr_drv_tx_sustain / dmr_drv_tx_key live inside dmr_over; radio_rx_service and
# ana_rx_service inside t_service).
ROOTS = {
    "t_service":     "the RX service thread: radio_rx_service, ana_rx_service, call_service (inlined) — every pass under g_bus",
    "dmr_over":      "the DMR over: tx_key, the tx_relay RADIO-LOOP (dmr_drv_tx_sustain, inlined), the un-key and re-arm",
    "fm_over_impl":  "the FM over: the fm_tx RADIO-LOOP",
    "dmr_listen":    "the listen loop: RX delivery, control and pairing delivery (ctlm_deliver), the hop engine",
    "dmr_rx_tick":   "one RX tick: drain, decrypt, deliver, hop",
    "xch_service":   "control exchanges: pairing, time sync, ping, adverts, calls",
    "ctlb_tx_over":  "a control-burst over (data TX)",
}
# Address-taken, but the pointer is used only by code that is not radio work.
EXCLUDE = {
    "Reset_Handler": "runs once at boot (vector [1])",
    "t_console":     "the console thread entry (repl -> wait_key -> dispatch), the development surface; the overs and "
                     "listens it starts are rooted at dmr_over / fm_over_impl / dmr_listen",
    "t_ui":          "the panel thread (kernel_go stores it): painting is not radio work (R-U3)",
    "fh_q":          "a menu painter callback (only menu_paint_now, on t_ui, takes it)",
    "hv_khz_of":     "a menu painter callback (only menu_paint_now, on t_ui, takes it)",
}
# Not followed, and not required to be pinned: their time is not the instruction fetch.
CUT = (
    (r"^(nvs|nv|nand|fl)_", "NAND storage: every call waits milliseconds on the NAND; the fetch is noise"),
    # the v3 IV lease's page erase / word program on the INTERNAL flash (v3lease_store.inc.c): IRQs off, the CPU stalled
    # on the flash controller for the page erase, the work itself in RAM (ramfunc_flash_erase1 / ramfunc_flash_program,
    # reached through a linker veneer) — the same class as NAND storage.
    (r"^v3l_(erase|program)$", "internal-flash erase/program (the v3 IV lease): IRQs off, stalled on the flash controller, run from RAM"),
    (r"_(report|print|show)(\.|$)", "a console report, printed after the radio work and bound by the USB drain"),
    (r"^(lcd|menu|home|pairwiz)_|^ui_paint", "a panel painter: runs on t_ui (R-U3)"),
    (r"^(cmd_|dispatch$|repl$|wait_key$|main$)", "the console"),
    # ML-KEM-1024 (#129): once per pairing, on the console thread (pair_wire.inc.c pq_arm: keygen; pq_try: encaps /
    # decaps), between the listen's polls, with no radio deadline — the RX service runs on its own thread. Its vendored
    # assembly keeps two routines per plain .text (matacc_asm.S, poly_asm.S), which no script line can pin alone.
    (r"^aesfh_mlkem_(keygen|encaps|decaps)$", "ML-KEM-1024: once per pairing, console thread, no radio deadline"),
)
# Must be IN the closure — each is a place the old prefix list or a broken call-graph parse would lose.
ANCHORS = ("aes256_encrypt_block", "hmac_sha256", "dmr_listen", "v3_rx_subframe", "ctlm_deliver", "pair_complete",
           "chan_d_recv", "SysTick_Handler", "EXTI0_IRQHandler", "TIMER4_IRQHandler", "ed25519_scalarmult", "crypt49",
           "tsw_build_resp")
HDR_INCLUDE = "INCLUDE hot_path.ld"


def _cut_reason(name):
    for pat, why in CUT:
        if re.search(pat, name):
            return why
    return None


def _named(names, want):
    """`want` matches a symbol exactly or with a compiler suffix (foo.isra.0, foo.part.0, foo.constprop.1)."""
    return [n for n in names if n == want or n.startswith(want + ".")]


def functions(sym_text):
    """-> {addr: [(name, size, weak)]} for every sized FUNC symbol in `readelf -sW` output (the Thumb bit cleared). Not nm:
    const tables linked into .text read as `t` there (sct_boot_blob, the arm tables) and are not code."""
    out = collections.defaultdict(list)
    for ln in sym_text.splitlines():
        f = ln.split()
        # Num: Value Size Type Bind Vis Ndx Name
        if len(f) >= 8 and f[3] == "FUNC" and f[6] != "UND":
            try:
                a, sz = int(f[1], 16) & ~1, int(f[2], 0)
            except ValueError:
                continue
            if sz:
                out[a].append((f[7], sz, f[4] == "WEAK"))
    return out


BR = re.compile(r"\t(?:bl|blx|b(?:\.[nw])?|b(?:eq|ne|cs|hs|cc|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le)(?:\.[nw])?|cbn?z)"
                r"\s+(?:r\d+,\s*)?[0-9a-f]+ <([^>+]+)>")
HDR = re.compile(r"^([0-9a-f]{8}) <([^>]+)>:$")


def call_graph(dis_text):
    """-> {caller_addr: set(callee_name)} from `objdump -d`: bl / blx <imm> / b.w and conditional tail calls whose target is
    a function START (an offset target is a branch inside a function)."""
    edges = collections.defaultdict(set)
    cur = None
    for ln in dis_text.splitlines():
        m = HDR.match(ln)
        if m:
            cur = int(m.group(1), 16) & ~1
            continue
        if cur is None:
            continue
        m = BR.search(ln)
        if m:
            edges[cur].add(m.group(1))
    return edges


def map_sections(map_text):
    """-> sorted [(start, size, secname, file)] for every input section of the .text output section in monitor.map."""
    out = []
    in_text = False
    pend = None
    for ln in map_text.splitlines():
        if re.match(r"^\.text\s", ln):
            in_text = True
            continue
        if in_text and re.match(r"^\.\S", ln):
            break
        if not in_text:
            continue
        m = re.match(r"^ (\.\S+)\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S.*)$", ln)
        if m:
            out.append((int(m.group(2), 16), int(m.group(3), 16), m.group(1), m.group(4).strip()))
            pend = None
            continue
        m = re.match(r"^ (\.\S+)\s*$", ln)
        if m:
            pend = m.group(1)
            continue
        m = re.match(r"^\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S.*)$", ln)
        if m and pend:
            out.append((int(m.group(1), 16), int(m.group(2), 16), pend, m.group(3).strip()))
        pend = None
    out = [s for s in out if s[1]]
    out.sort()
    return out


def image_words(elf_bytes):
    """-> the set of every 4-byte-aligned little-endian word in the ELF's loaded PROGBITS sections (the flashed image:
    code and literal pools, const tables, the vector table, .data's initial values)."""
    words = set()
    if elf_bytes[:4] != b"\x7fELF" or elf_bytes[4] != 1:
        raise ValueError("not an ELF32 file")
    shoff, = struct.unpack_from("<I", elf_bytes, 0x20)
    shentsize, shnum = struct.unpack_from("<HH", elf_bytes, 0x2E)
    for i in range(shnum):
        _, typ, flags, addr, off, size = struct.unpack_from("<IIIIII", elf_bytes, shoff + i * shentsize)
        if typ != 1 or not (flags & 2):          # SHT_PROGBITS, SHF_ALLOC
            continue
        b = elf_bytes[off:off + size]
        for j in range((-addr) % 4, len(b) - 3, 4):
            words.add(struct.unpack_from("<I", b, j)[0])
    return words


def _linker_made(sec):
    """a section the LINKER creates (long-branch veneers, ARM/Thumb interworking glue). The map lists it like an input
    section (` .text.__stub 0x08052620 0x20 linker stubs`), so pinning it would generate `*(.text.__stub)` — a line that
    pins nothing — and a second veneer in the same stub would read as "the map does not describe this elf"."""
    return sec[3] == "linker stubs" or sec[2].endswith(".__stub") or sec[2] in (".glue_7", ".glue_7t", ".vfp11_veneer", ".v4_bx")


def pin_spec(sec):
    """-> the linker input-section spec that places exactly this input section, or None when it cannot be named alone."""
    _, _, name, f = sec
    if name.startswith(".text."):
        return "*(%s)" % name
    m = re.search(r"([^/\\]+\.a)\(([^)]+)\)$", f)
    if name == ".text" and m:
        return "*%s:%s(.text)" % (m.group(1), m.group(2))
    return None


def closure(fns, edges, words):
    """-> (problems, rt {addr: reason-path}, cut_hits Counter) — the real-time closure."""
    bad = []
    names_at = {a: [n for (n, _, _) in v] for a, v in fns.items()}
    addr_of = {}
    for a, ns in names_at.items():
        for n in ns:
            addr_of.setdefault(n, a)
    allnames = list(addr_of)
    flash = lambda a: FLASH_LO <= a < FLASH_HI
    roots = []
    for r, why in ROOTS.items():
        hit = _named(allnames, r)
        if not hit:
            bad.append("ROOT %s is not a function in the image — renamed, or inlined into its caller (then root the "
                       "caller) — %s" % (r, why))
        roots += [(addr_of[h], "ROOT " + h) for h in hit]
    for a, ns in names_at.items():
        if flash(a) and (a | 1) in words and not any(n in EXCLUDE or _cut_reason(n) for n in ns):
            roots.append((a, "address-taken " + ns[0]))
    parent = {}
    cut_hits = collections.Counter()
    q = collections.deque()
    for a, why in roots:
        if a not in parent:
            parent[a] = (None, why)
            q.append(a)
    while q:
        a = q.popleft()
        for callee in sorted(set().union(*[edges.get(a, set())])):
            b = addr_of.get(callee)
            if b is None or b in parent or not flash(b):
                continue
            if any(_cut_reason(n) for n in names_at[b]):
                cut_hits[callee] += 1
                continue
            parent[b] = (a, None)
            q.append(b)
    def path(a):
        p = []
        while a is not None and len(p) < 8:
            pa, why = parent[a]
            p.append(names_at[a][0] if why is None else "%s [%s]" % (names_at[a][0], why))
            a = pa
        return " <- ".join(p)
    rt = {a: path(a) for a in parent}
    for an in ANCHORS:
        if not any(any(n == an or n.startswith(an + ".") for n in names_at[a]) for a in rt):
            bad.append("ANCHOR %s is not in the real-time closure — renamed, or the call-graph parse lost it" % an)
    return bad, rt, cut_hits


def expected_list(fns, rt, secs):
    """-> (problems, {spec: (fn name, path)}) — the pin list the closure needs."""
    bad = []
    starts = [s[0] for s in secs]
    specs = {}
    for a, why in rt.items():
        name, size, _ = fns[a][0]
        i = bisect.bisect_right(starts, a) - 1
        if i < 0 or not (secs[i][0] <= a < secs[i][0] + secs[i][1]):
            bad.append("real-time %s at 0x%08x is in no input section of monitor.map — the map does not describe this "
                       "elf (rebuild)" % (name, a))
            continue
        sec = secs[i]
        if sec[2] == ".text.dfu_crit":
            continue                                  # placed first of all by gd32f303_app.ld already
        if _linker_made(sec):
            bad.append("real-time %s at 0x%08x is a LINKER VENEER in %s (%s): ld makes it AFTER placing the input sections, at "
                       "the end of .text, and no script line can pin it. Declare its target `__attribute__((long_call))` so "
                       "the caller branches through a register, or CUT the caller if its work is not instruction-fetch bound "
                       "— path: %s" % (name, a, sec[2], sec[3], why))
            continue
        if sec[2].startswith(".text.") and sec[0] != a and not any(
                sec[2] == ".text." + n for (n, _, _) in fns[a]):
            bad.append("real-time %s at 0x%08x lies inside %s at 0x%08x — the map does not describe this elf "
                       "(rebuild)" % (name, a, sec[2], sec[0]))
            continue
        sp = pin_spec(sec)
        if sp is None:
            bad.append("real-time %s is in %s of %s, which cannot be pinned alone — build it with -ffunction-sections"
                       % (name, sec[2], sec[3]))
            continue
        specs.setdefault(sp, (name, why))
    return bad, specs


def render(specs):
    head = ("/* GENERATED by tools/check_hot_flash.py --update — DO NOT EDIT BY HAND.\n"
            " * The REAL-TIME CLOSURE of monitor.elf: every function reachable from the radio roots in that tool (ROOTS + every\n"
            " * address-taken function, minus EXCLUDE; never into CUT). gd32f303_app.ld INCLUDEs this at the top of .text so all\n"
            " * of it runs from the first 256 KB, where the GD32F30x fetches with no wait state. To change WHAT is real-time,\n"
            " * edit ROOTS / EXCLUDE / CUT there; then `make -C firmware/monitor hotpath-update` and commit this file with the\n"
            " * change. `hotflashcheck` fails any build whose closure differs from this list. */\n")
    return head + "".join("%s\n" % s for s in sorted(specs))


def listed(hot_text):
    body = re.sub(r"/\*.*?\*/", "", hot_text, flags=re.S)
    return set(ln.strip() for ln in body.splitlines() if ln.strip().startswith("*"))


def ld_problems(ld_text):
    m = re.search(r"HOT-PATH-BEGIN(.*?)HOT-PATH-END", ld_text, re.S)
    if not m:
        return ["gd32f303_app.ld has no HOT-PATH-BEGIN / HOT-PATH-END block — nothing is pinned into the first 256 KB"]
    block = re.sub(r"/\*.*?\*/", "", m.group(1).split("*/", 1)[-1], flags=re.S)
    if HDR_INCLUDE not in block:
        return ["gd32f303_app.ld's HOT-PATH block does not `%s` — the generated pin list is not linked" % HDR_INCLUDE]
    rest = re.sub(r"/\*.*?\*/", "", ld_text[:m.start()], flags=re.S)
    if "*(.text*)" in rest:
        return ["a *(.text*) catch-all comes BEFORE the HOT-PATH block — it takes every section first, nothing is pinned"]
    return []


def check(ld_text, hot_text, sym_text, dis_text, map_text, words):
    """-> (problems, summary, expected hot_path.ld text)"""
    bad = list(ld_problems(ld_text))
    fns = functions(sym_text)
    edges = call_graph(dis_text)
    secs = map_sections(map_text)
    b2, rt, cut_hits = closure(fns, edges, words)
    bad += b2
    b3, specs = expected_list(fns, rt, secs)
    bad += b3
    have = listed(hot_text) if hot_text is not None else set()
    if hot_text is None:
        bad.append("firmware/blink/hot_path.ld is missing — run `make -C firmware/monitor hotpath-update`")
    else:
        miss = sorted(set(specs) - have)
        stale = sorted(have - set(specs))
        for sp in miss:
            bad.append("NOT PINNED: %s is real-time (%s) — run `make hotpath-update` and commit hot_path.ld"
                       % (sp, specs[sp][1]))
        for sp in stale:
            bad.append("STALE: hot_path.ld pins %s, which is no longer real-time — run `make hotpath-update`" % sp)
    over = [(a, fns[a][0]) for a in rt if a + fns[a][0][1] > FAST_END]
    for a, (n, s, _) in sorted(over):
        bad.append("real-time %s at 0x%08x+%d ends past 0x%08x — it runs from the slow flash region (%s)"
                   % (n, a, s, FAST_END, rt[a]))
    tot = sum(fns[a][0][1] for a in rt)
    top = max((a + fns[a][0][1] for a in rt), default=0)
    summ = ("hot flash: %d real-time functions (%d B, %d pinned sections) all below 0x%08x (highest end 0x%08x, %d B to "
            "spare); %d CUT callees not followed" % (len(rt), tot, len(specs), FAST_END, top, FAST_END - top,
                                                    len(cut_hits)))
    return bad, summ, render(specs)


def _run(tool, *args):
    return subprocess.run([tool] + list(args), capture_output=True, text=True, check=True).stdout


def main(argv):
    pos = [a for a in argv[1:] if not a.startswith("-")]
    elf = pos[0] if pos else ELF
    mapf = os.path.splitext(elf)[0] + ".map"
    cross = os.environ.get("CROSS", "arm-none-eabi-")
    try:
        sym_text = _run(cross + "readelf", "-sW", elf)
        dis_text = _run(cross + "objdump", "-d", "--no-show-raw-insn", elf)
        map_text = open(mapf, encoding="utf-8", errors="replace").read()
        words = image_words(open(elf, "rb").read())
    except (OSError, subprocess.CalledProcessError, ValueError) as e:
        print("check_hot_flash: FAIL — cannot read %s / %s (%s)" % (elf, mapf, e))
        return 1
    ld_text = open(LD, encoding="utf-8", errors="replace").read()
    hot_text = open(HOTLD, encoding="utf-8").read() if os.path.exists(HOTLD) else None
    bad, summ, want = check(ld_text, hot_text, sym_text, dis_text, map_text, words)
    if "--update" in argv:
        for b in bad:
            if not b.startswith(("NOT PINNED", "STALE", "firmware/blink/hot_path.ld is missing", "real-time ")):
                print("check_hot_flash: WARNING " + b)
        if hot_text != want:
            open(HOTLD, "w", encoding="utf-8").write(want)
            print("check_hot_flash: wrote %s (%d sections) — relink, then commit it" % (HOTLD, len(listed(want))))
        else:
            print("check_hot_flash: %s is current" % HOTLD)
        return 0
    for b in bad:
        print("check_hot_flash: FAIL " + b)
    if bad:
        return 1
    print(summ)
    return 0


def selftest():
    """Synthetic image: each function is (name, addr, size, section, file, calls). Faults are injected into the MODEL, then
    rendered into readelf / objdump / map text, so every input stays mutually consistent except for the one fault."""
    LD_OK = ("/* HOT-PATH-BEGIN header */\n    INCLUDE hot_path.ld\n    /* HOT-PATH-END */\n    *(.text*) *(.rodata*)\n")
    TMP = "/var/tmp/cc1.o"
    GCC = "/usr/lib/gcc/arm-none-eabi/16/libgcc.a(_udivmoddi4.o)"
    base = [  # name, addr, size, section, file, calls, weak
        ("Default_Handler", 0x080048b8, 2, ".text.Default_Handler", TMP, [], False),
        ("TIMER2_IRQHandler", 0x080048b8, 2, None, TMP, [], True),        # an alias: pins Default_Handler's section
        ("SysTick_Handler", 0x08004900, 64, ".text.SysTick_Handler", TMP, ["usb_cdc_poll"], False),
        ("EXTI0_IRQHandler", 0x08004940, 64, ".text.EXTI0_IRQHandler", TMP, ["dac0_apc"], False),
        ("TIMER4_IRQHandler", 0x08004980, 64, ".text.TIMER4_IRQHandler", TMP, ["__udivmoddi4"], False),
        ("Reset_Handler", 0x080049c0, 64, ".text.Reset_Handler", TMP, ["main"], False),
        ("usb_cdc_poll", 0x08004a00, 64, ".text.usb_cdc_poll", TMP, [], False),
        ("dac0_apc", 0x08004a40, 32, ".text.dac0_apc", TMP, [], False),
        ("__udivmoddi4", 0x08004a60, 64, ".text", GCC, [], False),
        ("t_service", 0x08004b00, 128, ".text.t_service", TMP, ["dmr_rx_tick", "nvs_put"], False),
        ("dmr_rx_tick", 0x08004b80, 128, ".text.dmr_rx_tick", TMP, ["v3_rx_subframe"], False),
        ("v3_rx_subframe", 0x08004c00, 128, ".text.v3_rx_subframe", TMP, ["crypt49", "aes256_encrypt_block"], False),
        ("crypt49", 0x08004c80, 64, ".text.crypt49", TMP, [], False),
        ("aes256_encrypt_block", 0x08004cc0, 128, ".text.aes256_encrypt_block", TMP, [], False),
        ("dmr_over", 0x08004d40, 128, ".text.dmr_over", TMP, ["hmac_sha256"], False),
        ("hmac_sha256", 0x08004dc0, 32, ".text.hmac_sha256", TMP, [], False),
        ("fm_over_impl", 0x08004de0, 64, ".text.fm_over_impl", TMP, [], False),
        ("dmr_listen", 0x08004e20, 128, ".text.dmr_listen", TMP, ["ctlm_deliver.isra.0", "dmr_rx_decrypt_report"], False),
        ("ctlm_deliver.isra.0", 0x08004ea0, 128, ".text.ctlm_deliver.isra.0", TMP, ["pair_complete"], False),
        ("pair_complete", 0x08004f20, 64, ".text.pair_complete", TMP, ["ed25519_scalarmult"], False),
        ("ed25519_scalarmult", 0x08004f60, 64, ".text.ed25519_scalarmult", TMP, ["M"], False),
        ("M", 0x08004fa0, 64, ".text.M", TMP, [], False),
        ("chan_d_recv.constprop.0", 0x08004fe0, 64, ".text.chan_d_recv.constprop.0", TMP, [], False),
        ("xch_service", 0x08005020, 64, ".text.xch_service", TMP, ["chan_d_recv.constprop.0"], False),
        ("ctlb_tx_over", 0x08005060, 64, ".text.ctlb_tx_over", TMP, [], False),
        ("tsw_build_resp", 0x080050a0, 64, ".text.tsw_build_resp", TMP, [], False),     # reached only by a pointer
        ("t_ui", 0x080050e0, 64, ".text.t_ui", TMP, ["menu_paint_now", "km_tick_1ms"], False),
        ("km_tick_1ms", 0x08051400, 900, ".text.km_tick_1ms", TMP, [], False),           # only t_ui reaches it
        ("nvs_put", 0x08050000, 900, ".text.nvs_put", TMP, [], False),                  # CUT: past the line is fine
        ("dmr_rx_decrypt_report", 0x08050400, 900, ".text.dmr_rx_decrypt_report", TMP, [], False),
        ("main", 0x08050800, 512, ".text.startup.main", TMP, [], False),
        ("menu_paint_now", 0x08051000, 900, ".text.menu_paint_now", TMP, [], False),
        ("cmd_rf", 0x08052000, 900, ".text.cmd_rf", TMP, ["dmr_over"], False),
        # the internal-flash lease writer (address-taken through its io table) and the linker veneers to its RAM code:
        # one stub section holding two veneers, the second INSIDE it (as ld lays them out)
        ("v3l_program", 0x08051800, 84, ".text.v3l_program", TMP, ["__ramfunc_flash_program_veneer"], False),
        ("__ramfunc_flash_program_veneer", 0x08052620, 16, ".text.__stub", "linker stubs", [], False),
        ("__ramfunc_flash_erase1_veneer", 0x08052628, 8, None, "linker stubs", [], False),
    ]
    PTR = {"Default_Handler", "SysTick_Handler", "EXTI0_IRQHandler", "TIMER4_IRQHandler", "Reset_Handler",
           "t_service", "t_ui", "tsw_build_resp", "v3l_program"}

    def render_model(model, ptr):
        sym = "\n".join("   1: %08x %5d FUNC    %-6s DEFAULT    2 %s" % (a | 1, s, "WEAK" if w else "LOCAL", n)
                        for (n, a, s, _, _, _, w) in model)
        dis = []
        for (n, a, s, sec, f, calls, w) in sorted(model, key=lambda t: t[1]):
            if w:
                continue
            dis.append("%08x <%s>:" % (a, n))
            for c in calls:
                t = next((m for m in model if m[0] == c), None)
                ta = t[1] if t else 0x08000000
                dis.append(" %x:\tbl\t%x <%s>" % (a + 4, ta, c))
            dis.append(" %x:\tbx\tlr" % (a + 8))
        mp = [".text           0x08004130    0x50000"]
        for (n, a, s, sec, f, calls, w) in sorted(model, key=lambda t: t[1]):
            if sec is None:
                continue
            if len(sec) > 14:
                mp += [" %s" % sec, "                0x%08x %#10x %s" % (a, s, f)]
            else:
                mp.append(" %-14s 0x%08x %#10x %s" % (sec, a, s, f))
        mp.append(".data           0x20000000      0x938")
        words = set(next(m[1] for m in model if m[0] == p) | 1 for p in ptr if any(m[0] == p for m in model))
        return sym, "\n".join(dis), "\n".join(mp), words

    sym0, dis0, map0, w0 = render_model(base, PTR)
    _, _, hot_ok = check(LD_OK, "", sym0, dis0, map0, w0)
    ok = True

    MISSING = object()

    def case(name, want_fail, model=base, ptr=PTR, ld=LD_OK, hot=None, expect=None):
        nonlocal ok
        sym, dis, mp, words = render_model(model, ptr)
        bad, _, _ = check(ld, hot_ok if hot is None else (None if hot is MISSING else hot), sym, dis, mp, words)
        got = bool(bad)
        hit = (expect is None) or any(expect in b for b in bad)
        print("  %-74s -> %s" % (name, ("caught" if got and hit else "<<< NOT CAUGHT%s" % (
            "" if not got else " (wrong reason: %s)" % bad[:1])) if want_fail
                                       else ("clean" if not got else "<<< FLAGGED: %s" % bad[:1])))
        ok &= (got == want_fail) and (hit or not want_fail)

    def edit(model, name, **kw):
        out = []
        found = False
        for m in model:
            if m[0] == name:
                found = True
                d = dict(zip(("n", "a", "s", "sec", "f", "calls", "w"), m))
                d.update(kw)
                m = (d["n"], d["a"], d["s"], d["sec"], d["f"], d["calls"], d["w"])
            out.append(m)
        if not found:
            nonlocal ok
            print("  !! mutant target %r not in the model — the mutant would not apply" % name)
            ok = False
        return out

    def drop(model, name):
        return [m for m in model if m[0] != name]

    print("  generated list: %d sections" % len(listed(hot_ok)))
    case("the shipped shape (alias, libgcc member, pointer-only fn, CUT and cold code past the line)", False)
    case("a peripheral ISR (address-taken via the vector table) dropped from the list", True,
         hot=hot_ok.replace("*(.text.EXTI0_IRQHandler)\n", ""), expect="NOT PINNED")
    case("a NEW real-time helper (crypt49 now calls window) not in the list", True,
         model=edit(base, "crypt49", calls=["window"]) + [("window", 0x08005120, 38, ".text.window", TMP, [], False)],
         expect="NOT PINNED")
    case("a function reached ONLY through a pointer, dropped from the list", True,
         hot=hot_ok.replace("*(.text.tsw_build_resp)\n", ""), expect="NOT PINNED")
    case("a STALE entry (a function no longer reachable)", True, hot=hot_ok + "*(.text.gone_fn)\n", expect="STALE")
    case("the libgcc divide (archive member) dropped from the list", True,
         hot="\n".join(l for l in hot_ok.splitlines() if "libgcc" not in l) + "\n", expect="NOT PINNED")
    case("a real-time function past 0x08040000", True, model=edit(base, "crypt49", a=0x08050c00), expect="ends past")
    case("a real-time function STRADDLING the line", True, model=edit(base, "M", a=0x0803ffd0), expect="ends past")
    case("hot_path.ld missing", True, hot=MISSING, expect="missing")
    case("hot_path.ld emptied", True, hot="/* nothing */\n", expect="NOT PINNED")
    case("the INCLUDE removed from the HOT-PATH block", True, ld=LD_OK.replace(HDR_INCLUDE, ""), expect="INCLUDE")
    case("the HOT-PATH markers removed", True, ld=LD_OK.replace("HOT-PATH-BEGIN", "HOT-PATH"), expect="HOT-PATH")
    case("a *(.text*) catch-all placed BEFORE the HOT-PATH block", True, ld="*(.text*)\n" + LD_OK, expect="catch-all")
    case("a ROOT renamed out of the image (dmr_over -> dmr_over_v2)", True,
         model=edit(edit(base, "dmr_over", n="dmr_over_v2", sec=".text.dmr_over_v2"), "cmd_rf", calls=["dmr_over_v2"]),
         expect="ROOT dmr_over")
    case("an ANCHOR lost from the closure (the RX tick no longer calls v3_rx_subframe)", True,
         model=edit(base, "dmr_rx_tick", calls=[]), expect="ANCHOR v3_rx_subframe")
    case("a real-time function in a plain .text of a non-archive object", True,
         model=edit(base, "crypt49", sec=".text", f="/var/tmp/asm.o"), expect="cannot be pinned")
    case("a map that does not describe this elf (crypt49 moved, map stale)", True,
         model=[m if m[0] != "crypt49" else (m[0], m[1], m[2], None, m[4], m[5], m[6]) for m in base],
         expect="no input section")
    case("an EXCLUDEd pointer (t_ui) stays out: what only it reaches may sit past the line", False)
    case("a CUT callee (nvs_put) past the line, not in the list", False)
    case("a CUT, address-taken flash writer (v3l_program) and its veneer past the line", False)
    case("a real-time function (crypt49) calling RAM code through the FIRST veneer of a stub", True,
         model=edit(base, "crypt49", calls=["__ramfunc_flash_program_veneer"]), expect="LINKER VENEER")
    case("...through a SECOND veneer, inside the stub (not 'the map does not describe this elf')", True,
         model=edit(base, "crypt49", calls=["__ramfunc_flash_erase1_veneer"]), expect="LINKER VENEER")
    sym, dis, mp, words = render_model(edit(base, "crypt49", calls=["__ramfunc_flash_program_veneer"]), PTR)
    _, _, vlist = check(LD_OK, hot_ok, sym, dis, mp, words)
    print("  %-74s -> %s" % ("...and the veneer never becomes a pin line (the first list had *(.text.__stub))",
                             "clean" if "__stub" not in vlist else "<<< PINNED %s" % "*(.text.__stub)"))
    ok &= "__stub" not in vlist
    saved = EXCLUDE.pop("t_ui")
    case("...and WITHOUT that EXCLUDE entry the same image fails (the clean case is not vacuous)", True, expect="ends past")
    EXCLUDE["t_ui"] = saved
    global CUT
    saved_cut = CUT
    CUT = tuple(c for c in CUT if "nvs" not in c[0])
    case("...and WITHOUT the NAND CUT the same image fails (nvs_put becomes real-time)", True, expect="nvs_put")
    CUT = tuple(c for c in saved_cut if "v3l" not in c[0])
    case("...and WITHOUT the v3l CUT the same image fails (its veneer becomes real-time)", True, expect="LINKER VENEER")
    CUT = saved_cut
    sym, dis, mp, words = render_model(base, PTR)
    _, _, again = check(LD_OK, hot_ok, sym, dis, mp, words)
    print("  %-74s -> %s" % ("--update is a fixpoint (regenerating the shipped list changes nothing)",
                             "clean" if again == hot_ok else "<<< CHANGED"))
    ok &= again == hot_ok
    if os.path.exists(LD):
        lp = ld_problems(open(LD, encoding="utf-8", errors="replace").read())
        print("  the real gd32f303_app.ld HOT-PATH block -> %s" % ("INCLUDEs %s" % "hot_path.ld" if not lp else "<<< %s" % lp[0]))
        ok &= not lp
    print("SELFTEST", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    sys.exit(main(sys.argv))
