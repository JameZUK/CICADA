#!/usr/bin/env python3
"""check_ztext — prove the compressed console text prints exactly what the source literals say, call by call.

The image is compiled from main.c's preprocessed text with every puts_("literal") rewritten to puts_z(<offset>) into a
dictionary-coded copy of the text (tools/ztext.py, src/platform/ztext.h). A wrong code, a wrong offset or a decoder bug
would print the wrong text on the console with nothing else visibly wrong, so this gate checks every rewritten call, on
two independent paths:

  1. THE DECODER, ON THE HOST. A host program is generated with the tables read back out of the very file the image was
     compiled from (.ztext/main.z.i), the firmware's own decoder (ztext.h, the same file io.inc.c includes), and one row
     per rewritten call holding that call's literal as it is written in the source. The host C compiler reads each
     literal's escapes itself; the program decodes each call's offset and compares the bytes. Every call must match.
  2. THE IMAGE. The tables are read out of monitor.elf (nm + the section bytes) and every string the manifest lists is
     decoded at its offset by the Python decoder (tools/ztext.py), which shares no code with ztext.h. Each must equal
     the string the tool was given.
The Makefile's ztextcheck adds a third: main.c compiled through its unmodified preprocessed text gives the same image,
byte for byte, as main.c compiled directly, so the rewrite is the only change the .i route makes.

Usage: check_ztext.py [--release] [--selftest]
  --release   check the release image (monitor-release.elf, .ztext/main-release.*) instead of the bench image
  --selftest  R-C3, on a synthetic unit (so it runs before the first link, in gateselftests): the unchanged unit must
              pass, and each planted fault must FAIL its path — a decoder that drops the right half of every pair, a
              flipped code in the tables (ZTEXT_FAULT=flip), a call whose expected literal is wrong (ZTEXT_FAULT=lit),
              one byte of the image's text changed, and a rewrite that found too few calls.
The check itself is an order-only prerequisite of monitor.bin (post-link, like hotflashcheck): it reads the built ELF.
It also requires the rewrite to have found at least 90 % of the `puts_("` calls in the sources, so a tokenizer that
stopped matching cannot leave the text plain while the other checks pass on what little was rewritten.
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fwsrc     # noqa: E402  firmware files by name
import ztext     # noqa: E402

MON = fwsrc.MON
ZT = os.path.join(MON, ".ztext")
HOSTCC = os.environ.get("HOSTCC", "gcc")


def paths(release):
    stem = "main-release" if release else "main"
    return (os.path.join(ZT, stem + ".z.i"), os.path.join(ZT, stem + ".zt.json"),
            os.path.join(MON, "monitor-release.elf" if release else "monitor.elf"))


def host_roundtrip(zi, man, work, env=None, cflags=()):
    """path 1 -> (ok, message)."""
    c = os.path.join(work, "zt_roundtrip.c")
    exe = os.path.join(work, "zt_roundtrip")
    r = subprocess.run([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), "ztext.py"),
                        "roundtrip", zi, man, c], capture_output=True, text=True, env=env)
    if r.returncode:
        return False, "the round-trip program could not be written: " + (r.stdout + r.stderr).strip()
    inc = os.path.dirname(fwsrc.path("ztext.h"))
    r = subprocess.run([HOSTCC, "-O1", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I" + inc, *cflags, c, "-o", exe],
                       capture_output=True, text=True)
    if r.returncode:
        return False, "the round-trip program does not compile:\n" + r.stderr[-1500:]
    r = subprocess.run([exe], capture_output=True, text=True)
    return r.returncode == 0, r.stdout.strip()


def image_check(elf, man):
    """path 2 -> (ok, message)."""
    m = json.load(open(man))
    txt, sym = ztext._elf_symbol(elf, "g_zt_txt"), ztext._elf_symbol(elf, "g_zt_sym")
    if txt is None or sym is None:
        return False, "%s has no g_zt_txt / g_zt_sym: the image was not built through ztext" % os.path.basename(elf)
    import struct
    rows = [struct.unpack_from("<HH", sym, i) for i in range(0, len(sym), 4)]
    if [list(r) for r in rows] != [list(r) for r in m["sym"]]:
        return False, "the image's symbol table is not the one the tool generated"
    if rows[0][0] != m["esc"]:
        return False, "row 0 of the image's table does not hold ZT_ESC"
    bad = []
    for s, o in zip(m["strings"], m["offs"]):
        if ztext.decode(rows, m["esc"], txt[o:]) != bytes.fromhex(s):
            bad.append(o)
    if bad:
        return False, "%d of %d strings decode wrong out of the image (first at offset %d)" % (len(bad), len(m["strings"]), bad[0])
    if 8 in txt:
        return False, "the image's text holds a 0x08 byte (a flash-address-shaped word for check_hot_flash)"
    return True, "%d strings decode out of %s, table and text as generated" % (len(m["strings"]), os.path.basename(elf))


def source_literal_calls():
    """how many `puts_("` the firmware sources hold: a floor for the calls the rewrite must find (some sit in #if
    branches a build leaves out, and a ?: call is not counted, so the rewrite finds more than this in practice)."""
    n = 0
    for f in fwsrc.glob("*.inc.c") + fwsrc.glob("*.h") + [fwsrc.path("main.c")]:
        if os.sep + "tests" + os.sep in f:
            continue
        n += open(f, encoding="utf-8", errors="replace").read().count('puts_("')
    return n


def rewritten_enough(m, src_calls):
    """path 3 -> (ok, message): the rewrite found at least 90 % of the source's literal calls (a tokenizer that stopped
    matching would otherwise leave the text plain and every other check passing on what little was rewritten)."""
    got = m.get("calls", 0)
    ok = got >= 0.9 * src_calls
    return ok, "%d calls rewritten; the sources hold %d `puts_(\"` (floor 90 %%)%s" % (
        got, src_calls, "" if ok else " — the rewrite missed calls")


def check(release=False):
    zi, man, elf = paths(release)
    for f in (zi, man, elf):
        if not os.path.exists(f):
            print("check_ztext: FAILED — %s missing (build the image first)" % os.path.relpath(f, MON))
            return 1
    work = tempfile.mkdtemp(prefix="zt_check_")
    try:
        ok1, msg1 = host_roundtrip(zi, man, work)
        ok2, msg2 = image_check(elf, man)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    ok3, msg3 = rewritten_enough(json.load(open(man)), source_literal_calls())
    print("  " + msg1)
    print("  " + msg2)
    print("  " + msg3)
    if not (ok1 and ok2 and ok3):
        print("check_ztext: FAILED — the console text would not print as written")
        return 1
    m = json.load(open(man))
    print("check_ztext: PASS — %d calls (%d literals) print exactly what their literals say (%s image); %d B of text "
          "stored as %d B + a %d B table" % (m["calls"], len(m["sites"]), "release" if release else "bench", m["raw"],
                                            m["text"], 4 * len(m["sym"])))
    return 0


def synthetic(work):
    """a small preprocessed unit that exercises every path the image's does: line markers, escapes, UTF-8, a \\b, adjacent
    literals, nested ?:, calls that must stay plain, and enough distinct words that two-byte codes are used. -> (.i path)"""
    import random
    rnd = random.Random(7)
    base = ["the ", "radio ", "  usage: ", "\\n", "PA ", "\xe2\x80\x94", "\\b", "key ", "\\t", "0x", "dmr2 ",
            "\\\"q\\\" ", "\\x41", "\\101", "%%u ", "a\\\\b"]
    base += ["".join(rnd.choice("abcdefghijklmnopqrstuvwxyz") for _ in range(rnd.randint(3, 7))) + " " for _ in range(300)]
    lines = ['# 1 "synthetic.c"', "static void puts_(const char *s);", "void f(int c, const char *p) {"]
    for i in range(1200):
        lit = "".join(rnd.choice(base) for _ in range(rnd.randint(0, 12)))
        k = i % 5
        if k == 0:
            lines.append('    puts_("%s");' % lit)
        elif k == 1:
            lines.append('    puts_("%s" "%s");' % (lit, rnd.choice(base)))
        elif k == 2:
            lines.append('    puts_(c ? "%s" : (c > 1 ? "%s" : "%s"));' % (lit, rnd.choice(base), rnd.choice(base)))
        elif k == 3:
            lines.append('    puts_(p);  puts_(c ? p : "%s");' % lit)     # stay plain
        else:
            lines.append('# %d "other.c"' % (i + 10))
            lines.append('    puts_("%s");' % lit)
    lines.append("}")
    path = os.path.join(work, "synthetic.i")
    with open(path, "w", encoding="latin-1") as fh:
        fh.write("\n".join(lines) + "\n")
    return path


def link_tables(zi, work):
    """the tables of a rewritten unit, compiled and linked for the target, as the image check reads an image."""
    text = open(zi, encoding="latin-1").read()
    a, b = text.find("/* ZTEXT-BEGIN"), text.find("/* ZTEXT-END */")
    c = os.path.join(work, "tables.c")
    with open(c, "w", encoding="latin-1") as fh:
        fh.write(text[a:b] + "\nconst void *const zt_keep[2] = { g_zt_txt, g_zt_sym };\nvoid zt_start(void){}\n")
    elf = os.path.join(work, "tables.elf")
    cross = os.environ.get("CROSS", "arm-none-eabi-")
    r = subprocess.run([cross + "gcc", "-mcpu=cortex-m4", "-mthumb", "-O1", "-w", "-nostdlib", "-Wl,--entry=zt_start",
                        "-Wl,-Ttext=0x08004000", c, "-o", elf], capture_output=True, text=True)
    return elf if r.returncode == 0 else None


def selftest():
    """R-C3, on a synthetic unit (the image need not exist: this runs before the first link, in gateselftests): the
    unchanged unit must PASS both paths, and each planted fault must FAIL its path."""
    work = tempfile.mkdtemp(prefix="zt_self_")
    rc = 0
    tool = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ztext.py")

    def want_fail(ok, what):
        nonlocal rc
        print("  %s: %s" % ("caught" if not ok else "MISSED", what))
        if ok:
            rc = 1

    def build(src, dst, man, env=None):
        r = subprocess.run([sys.executable, tool, "build", src, dst, "--manifest", man], capture_output=True, text=True,
                           env=env)
        return r.returncode == 0, r.stdout + r.stderr
    try:
        si = synthetic(work)
        zi, man = os.path.join(work, "s.z.i"), os.path.join(work, "s.json")
        ok, out = build(si, zi, man)
        if not ok:
            print("check_ztext --selftest: the synthetic unit does not build: " + out[-600:]); return 1
        m = json.load(open(man))
        if m["esc"] >= 256 or not any(r[0] >= 256 or r[1] >= 256 for r in m["sym"]) or len(m["sites"]) < 1000:
            print("check_ztext --selftest: BROKEN — the synthetic unit no longer uses two-byte codes or has too few calls")
            return 1
        ok, msg = host_roundtrip(zi, man, work)
        if not ok:
            print("check_ztext --selftest: the synthetic round trip fails: " + msg); return 1
        elf = link_tables(zi, work)
        if elf is None:
            print("check_ztext --selftest: the synthetic tables do not link for the target"); return 1
        ok, msg = image_check(elf, man)
        if not ok:
            print("check_ztext --selftest: the synthetic image check fails: " + msg); return 1
        print("  the unchanged synthetic unit passes: %d calls round-trip, %d strings decode out of its image"
              % (len(m["sites"]), len(m["strings"])))
        # 1. the decoder loses the right half of every pair
        ok, _ = host_roundtrip(zi, man, work, cflags=("-DZT_FAULT_DROP_RIGHT", "-Wno-unused-variable"))
        want_fail(ok, "a decoder that drops the right half of every pair (-DZT_FAULT_DROP_RIGHT)")
        # 2. one code of the generated tables made another symbol (the tool's own fault plant)
        fz, fm = os.path.join(work, "flip.z.i"), os.path.join(work, "flip.json")
        shutil.copy(man, fm)                      # the cache: the fault build reuses the same table
        ok, out = build(si, fz, fm, env=dict(os.environ, ZTEXT_FAULT="flip"))
        if not ok:
            print("  INJECTION DID NOT APPLY: the flip build failed: " + out[-400:]); rc = 1
        else:
            ok, _ = host_roundtrip(fz, fm, work)
            want_fail(ok, "a flipped code in the generated tables (ZTEXT_FAULT=flip)")
        # 3. a call whose expected text is not its literal: the comparison must see it
        ok, _ = host_roundtrip(zi, man, work, env=dict(os.environ, ZTEXT_FAULT="lit"))
        want_fail(ok, "one call's expected literal changed (ZTEXT_FAULT=lit)")
        # 4. one byte of the image's text changed: the image path must see it
        txt = ztext._elf_symbol(elf, "g_zt_txt")
        data = bytearray(open(elf, "rb").read())
        at = data.find(txt)
        o = next(o for s_, o in zip(m["strings"], m["offs"]) if len(s_) >= 4)
        data[at + o] = 1 if data[at + o] != 1 else 2
        bad_elf = os.path.join(work, "bad.elf")
        open(bad_elf, "wb").write(data)
        ok, _ = image_check(bad_elf, man)
        want_fail(ok, "one byte of the image's console text changed")
        # 5. too few calls rewritten (the rewrite stopped matching): the real check's floor must see it
        ok = rewritten_enough(m, 10 ** 6)[0]
        want_fail(ok, "a rewrite that found fewer calls than the source has")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("check_ztext --selftest: %s" % ("PASS — every planted fault was caught" if rc == 0 else "FAILED"))
    return rc


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    sys.exit(check("--release" in sys.argv))
