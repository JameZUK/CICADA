"""check_data_burst — gate the DMR burst table against the D878 image itself (FrameProperty + DataLength + the preamble).

Extracts each burst builder's two constants straight from the stock D878 binary and diffs them
against the table we document and will ship. Same pattern as check_rf_init.py: a hardware constant
that came out of an image must be re-derived from that image on every build, or it silently rots.

WHY THIS GATE EXISTS. The model we had was 868-derived (written from
the AT-D868UV v2.40 image) and its addresses do not resolve in the D878 at all. The values
happened to match — but "happened to match" is not a method, and the standing rule is that the 878
is the spec. This check makes the 878 the source on every build.

⚠ ADDRESSING. Ghidra shows these functions at flash+0x10000; objdump on the ELF shows the true
FLASH VA. This file uses FLASH VAs, which is what objdump and the radio agree on.

★ 2026-09-12 THE PREAMBLE, too. A control train aired without preambles left the receiver's demod
with nothing (run 20260912T150138Z-ctlqual); stock's data call airs FIVE Preamble CSBKs first. Two
more immediates are now read out of the image and diffed against ctl_burst.inc.c:
  * the CSBKO, 0x3D — csbk_build (flash 0x0808d13a) case 0xc: `cmp r4,#12 ; beq -> movs r0,#0x3d`
  * the count, 5   — data_tx_start (flash 0x08091fba): `cmp r0,#7 ... movs r0,#12 ; bl push ; cmp r4,#5`
"""
import os, re, subprocess, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # a reference that is not distributed: required in the maintainer's tree, SKIPPED in a public one

ELF    = private_ref.path("re/d878uv_v400_20250725.elf")

# name -> (flash addr, FrameProperty, DataLength). FLASH VAs (Ghidra's shown address minus 0x10000).
TABLE = {
    "voice_lc_header": (0x08087cc6, 0x01,  9),
    "terminator_lc":   (0x08087d6a, 0x02,  9),
    "voice_burst":     (0x08087e10, 0x11,  9),   # 0x01 | 0x10 voice-class bit
    "csbk":            (0x08087f1e, 0x03, 10),
    "data_header":     (0x08087fc2, 0x06, 10),
}

def disasm(addr, n=0x40):
    out = subprocess.run(
        ["arm-none-eabi-objdump", "-d", "--start-address", hex(addr),
         "--stop-address", hex(addr + n), "-M", "force-thumb", ELF],
        capture_output=True, text=True)
    return out.stdout

def extract(addr):
    """-> (frameproperty, datalength) rebuilt from the instruction stream, or (None, None)."""
    d = disasm(addr)
    if "push" not in d:                        # a real prologue must be here, or we are mis-anchored
        return (None, None)
    fp, dl = 0, None
    # the builders do: bic #0x0f ; adds #TYPE ; [bic #0x30 ; adds #0x10]? ; bic #0x80 ; movs #LEN
    ops = re.findall(r"\b(bic\.w|adds|movs)\b[^\n]*?#(\d+)", d)
    seen_bic0f = False
    for op, val in ops:
        v = int(val)
        if op == "bic.w" and v == 15:
            seen_bic0f = True
            continue
        if not seen_bic0f:
            continue
        if op == "adds":
            fp += v                            # the type nibble, then optionally the 0x10 voice bit
        elif op == "bic.w" and v in (48, 128):
            fp &= ~v & 0xFF                    # bic #0x30 / bic #0x80
        elif op == "movs":
            dl = v                             # the FIRST movs after the mask dance is DataLength
            break
    return (fp, dl)

CSBK_BUILDER = 0x0808d13a     # csbk_build: the CSBK body builder; case 0xc is the preamble
DATA_START   = 0x08091fba     # data_tx_start: stock's packet-data TX start (queues the preambles)

def extract_preamble():
    """-> (csbko, count) read out of the image, or (None, None) if either anchor fails."""
    d = disasm(CSBK_BUILDER, 0x260)
    m = re.search(r"cmp\s+r\d+, #12\n\s*[0-9a-f]+:\s+[0-9a-f]+\s+beq\.n\s+([0-9a-f]+)", d)
    if not m:
        return (None, None)
    tgt = int(m.group(1), 16)
    t = disasm(tgt, 4)
    m2 = re.search(r"movs\s+r0, #(\d+)", t)
    csbko = int(m2.group(1)) if m2 else None
    d2 = disasm(DATA_START, 0x100)
    # the kind-7 test, then the push(0xc) call, then the loop bound — in that order
    m3 = re.search(r"cmp\s+r0, #7.*?movs\s+r0, #12\n\s*[0-9a-f]+:\s+[0-9a-f ]+\s+bl\s+[0-9a-f]+.*?cmp\s+r4, #(\d+)",
                   d2, re.S)
    count = int(m3.group(1)) if m3 else None
    return (csbko, count)

# The SHIPPED constants in the firmware, and which image-derived builder each must equal.
MON = fwsrc.MON
SHIPPED = {                        # #define name -> (builder key, which value: 'fp' or 'dl')
    "CTLB_FP_HEADER": ("data_header", "fp"),
    "CTLB_HDR_LEN":   ("data_header", "dl"),
    "CTLB_FP_RATE12": ("csbk",        None),   # rate-1/2 is 0x07; see the note in check_shipped()
    "CTLB_BLK_LEN":   (None,          None),   # 12 B, from data_rate_table's rate table
}

def check_shipped(image):
    """Diff ctl_burst.inc.c's #defines against what we just read out of the image."""
    f = fwsrc.path("ctl_burst.inc.c")
    if not os.path.exists(f):
        return []                                       # unit not present: nothing to gate
    src = open(f).read()
    errs = []
    def defval(name):
        m = re.search(r"#define\s+" + name + r"\s+(0x[0-9a-fA-F]+|\d+)u?", src)
        return int(m.group(1), 0) if m else None
    # the two the image proves directly
    want_fp, want_dl = image["data_header"]
    got = defval("CTLB_FP_HEADER")
    if got != want_fp:
        errs.append("ctl_burst.inc.c CTLB_FP_HEADER = 0x%02x, image says 0x%02x" % (got or 0, want_fp))
    got = defval("CTLB_HDR_LEN")
    if got != want_dl:
        errs.append("ctl_burst.inc.c CTLB_HDR_LEN = %s, image says %d" % (got, want_dl))
    # rate-1/2: FrameProperty 0x07 and a 12-byte block come from data_rate_table's rate table
    # (flash 0x0808dc10), which this gate does not parse — pinned as literals with the source named.
    if defval("CTLB_FP_RATE12") != 0x07:
        errs.append("ctl_burst.inc.c CTLB_FP_RATE12 must be 0x07 (flash 0x0808dc10 rate table)")
    if defval("CTLB_BLK_LEN") != 12:
        errs.append("ctl_burst.inc.c CTLB_BLK_LEN must be 12 (rate-1/2, flash 0x0808dc10)")
    # and the data class: bits 5-4 clear, or the SCT treats the burst as VOICE
    for n in ("CTLB_FP_HEADER", "CTLB_FP_RATE12"):
        v = defval(n)
        if v is not None and (v & 0x30):
            errs.append("ctl_burst.inc.c %s = 0x%02x has bits 5-4 set — that is the VOICE class" % (n, v))
    # ★ the preamble: FrameProperty + DataLength from the CSBK builder, CSBKO + count from the image
    want_fp, want_dl = image["csbk"]
    if defval("CTLB_FP_CSBK") != want_fp:
        errs.append("ctl_burst.inc.c CTLB_FP_CSBK = %s, image says 0x%02x" % (defval("CTLB_FP_CSBK"), want_fp))
    if defval("CTLB_CSBK_LEN") != want_dl:
        errs.append("ctl_burst.inc.c CTLB_CSBK_LEN = %s, image says %d" % (defval("CTLB_CSBK_LEN"), want_dl))
    csbko, count = extract_preamble()
    if csbko is None or count is None:
        errs.append("could not read the preamble CSBKO/count out of the image (anchors moved?)")
    else:
        if defval("CTLB_CSBKO_PREAMBLE") != csbko:
            errs.append("ctl_burst.inc.c CTLB_CSBKO_PREAMBLE = %s, image says 0x%02x"
                        % (defval("CTLB_CSBKO_PREAMBLE"), csbko))
        if defval("CTLB_PREAMBLES") != count:
            errs.append("ctl_burst.inc.c CTLB_PREAMBLES = %s, image's data call airs %d"
                        % (defval("CTLB_PREAMBLES"), count))
    return errs

def main():
    errs = []
    image = {}
    for name, (addr, want_fp, want_dl) in sorted(TABLE.items()):
        got_fp, got_dl = extract(addr)
        if got_dl is None:
            errs.append("%-16s @ 0x%08x: could not parse the builder — did the image or the "
                        "address change?" % (name, addr)); continue
        image[name] = (got_fp, got_dl)
        if got_fp != want_fp or got_dl != want_dl:
            errs.append("%-16s @ 0x%08x: image says FrameProperty=0x%02x len=%d, table says "
                        "0x%02x/%d" % (name, addr, got_fp, got_dl, want_fp, want_dl))
    if not errs:
        errs += check_shipped(image)          # only meaningful once the table itself agrees
    if errs:
        print("check_data_burst FAILED — the shipped burst table disagrees with the D878 image:")
        for e in errs: print("   " + e)
        return 1
    print("check_data_burst: PASS — %d builder(s) match the D878 image; ctl_burst.inc.c constants "
          "match the builders, preamble CSBKO 0x%02x x%d" % ((len(TABLE),) + extract_preamble()))
    return 0



def selftest():
    """Fault injection via the shared gateproof harness — a burst constant drifting off the image."""
    import gateproof
    return gateproof.prove(__file__, [
        ("FrameProperty edited away from the D878's", "ctl_burst.inc.c",
         "#define CTLB_FP_HEADER   0x06u", "#define CTLB_FP_HEADER   0x05u"),
        ("DataLength edited away from the D878's", "ctl_burst.inc.c",
         "#define CTLB_HDR_LEN     10u", "#define CTLB_HDR_LEN     11u"),
        ("the rate-1/2 FrameProperty changed", "ctl_burst.inc.c",
         "#define CTLB_FP_RATE12   0x07u", "#define CTLB_FP_RATE12   0x09u"),
        ("the preamble CSBKO drifted off stock's 0x3D", "ctl_burst.inc.c",
         "#define CTLB_CSBKO_PREAMBLE 0x3Du", "#define CTLB_CSBKO_PREAMBLE 0x3Cu"),
        ("the preamble count drifted off stock's 5", "ctl_burst.inc.c",
         "#define CTLB_PREAMBLES      5u", "#define CTLB_PREAMBLES      3u"),
        ("the CSBK FrameProperty drifted", "ctl_burst.inc.c",
         "#define CTLB_FP_CSBK        0x03u", "#define CTLB_FP_CSBK        0x04u"),
        # ★ POSITIVE CONTROL: CTLB_MAX_BLOCKS is OURS — a buffer sizing choice the image cannot
        #   source — so changing it must not fire. This is the boundary between what the gate is
        #   entitled to pin (stock's constants) and what it is not (our own).
        ("...our own buffer sizing changed", "ctl_burst.inc.c",
         "#define CTLB_MAX_BLOCKS   8u", "#define CTLB_MAX_BLOCKS   9u", False),
    ])


if __name__ == "__main__":
    private_ref.need(ELF, "the stock ELF")
    sys.exit(selftest() if "--selftest" in sys.argv else main())
