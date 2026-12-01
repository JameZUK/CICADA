#!/usr/bin/env python3
"""ambe_resynth.py — re-synthesise the AMBE+2 frames dsd-fme logged (`-Z`) through a CHOSEN vocoder library, one WAV per call.

The AMBE+2 vocoder library dsd-fme links (classic mbelib 1.3) is a re-implementation whose own artefacts can read as a
firmware fault; mbelib-neo (dsd-neo's vocoder) publishes a parity study against the vendor's test vectors. This tool
isolates the VOCODER and nothing else: the same 49-bit frames (the `AMBE <14 hex> err = [c0] [c1]` lines dsd-fme prints,
which a chancap air run keeps in air_dsd.txt even after it deletes the IQ) go through either library, so two WAVs of one
call differ only in the synthesiser. Same demod, same FEC, same frames, same level stage.

LEVEL STAGE. dsd-fme's short-sample path (`processAudio`, dsd_audio.c, audio_gain 0 = auto) is reproduced exactly:
peak over a 25-frame history -> 30000/peak, capped at 50, rising at most 5 %/frame, falling at once; starts at 15 and
carries across calls; clip to int16; 160 samples per frame at 8 kHz. Both libraries get the identical stage.
Note: on IDENTICAL frames classic mbelib's raw output is 9-20 dB LOUDER than mbelib-neo's (measured, active RMS, 9
calls; the gap varies call to call), and mbelib-neo's float scale is the documented int16/7. Through dsd-fme's stage
(gain capped at 50) neo therefore plays ~10-19 dB quieter — a level-stage artefact, not a quality verdict. For listening
A/B use `--level match`: every call scaled so its active frames (RMS > 3 % of the call's loudest) sit at -20 dBFS RMS,
identically for both libraries, so the ear compares the vocoders and not their loudness.

CONTROL (path C, run it first and last). `check` compares the classic re-synthesis of a run against dsd-fme's own call
WAVs from that run. A frame count that disagrees, a per-frame loudness envelope that does not track (90th-percentile
|frame dB error| > 6 dB), or a median level off by more than 3 dB means this tool's parsing, call split or level stage
is wrong, and nothing it says about mbelib-neo can be believed. Note: it CANNOT be sample-exact, and that is not a
defect: classic mbelib synthesises unvoiced bands and harmonic phases from libc rand(), and dsd-fme also draws rand()
for its WAV file names, so the noise differs sample by sample, and the peak-driven level stage follows those random
peaks. Measured over 7 chancap air runs (20 calls, speech-in-room and a 1 kHz sine): frames equal in 20/20; dsd-fme vs
this tool p90 0.76-5.07 dB, level -2.33..+0.52 dB; THIS TOOL VS ITSELF with two rand() seeds p90 0.96-4.85 dB, level
-2.39..+0.69 dB — the same band, i.e. dsd-fme's WAV is indistinguishable from a re-run of the same frames; the nearest
mutant (one frame dropped) p90 7.27-31.1 dB. Tighter bars fail on good data (a 0.999 sample-corr bar refuses everything;
an envelope-corr bar refuses a sine run, whose flat envelope has nothing to correlate; a 5 dB/1 dB bar refuses calls
inside the self-variation band). The 6 dB margin to the 7.27 dB mutant is thin: widen n first.
synth seeds libc rand() (srand(1)) so this tool's own output is repeatable run to run.

  ambe_resynth.py synth <air_dsd.txt> <outdir> --lib classic|neo [--init call|once] [--level dsdfme|match]
  ambe_resynth.py check <resynth_dir> <dsdfme_calls_dir>     -> per call: frames, envelope p90 dB, level dB; rc 1 on mismatch
  ambe_resynth.py selftest <run_dir>                         -> control + 3 injected faults that MUST fail the check
  ambe_resynth.py frames <air_dsd.txt>                       -> per call: mbelib-neo's per-frame verdicts (the report)
  ambe_resynth.py frames --selftest                          -> 2 known frames labelled as measured + 2 mutants refused

FRAME LABELS. Classic mbelib plays every frame and says nothing; mbelib-neo returns a verdict per frame: tone, erasure
(treated as LOST), repeat (the previous frame replayed — the TIA-102.BABA-1 concealment), mute, silence. `frames` prints
one line per call: frame count, frames dsd-fme's FEC reported errors in, and every frame neo did not play normally, by
index (frame n = n*20 ms into the call). chancap air= appends it to its run.log. Note: the error COUNTS are dsd-fme's
(it does the FEC; neo only gets the corrected 49 bits), so the new information is the verdict, not an independent error
count. A verdict on a frame with 0 FEC errors means the TRANSMITTER sent it so.
Libraries: classic = /usr/local/lib64/libmbe.so.1 (toolbox), neo = mbelib-neo's libmbe-neo.so.2 (v2.6.5, built from
source). Run inside the lab toolbox. One library per process (both export the same symbols).
"""
import ctypes
import math
import os
import random
import re
import struct
import sys
import wave

# the two mbelib builds, where the bench host installs them; $MBELIB / $MBELIB_NEO name another install
LIBS = {"classic": os.environ.get("MBELIB") or "/usr/local/lib64/libmbe.so.1",
        "neo": os.environ.get("MBELIB_NEO") or os.path.expanduser("~/opt/mbelib-neo/lib64/libmbe-neo.so.2")}
FRAME = re.compile(r"AMBE ([0-9A-Fa-f]{14}) err = \[([0-9A-Fa-f]+)\] \[([0-9A-Fa-f]+)\]")
VLC = re.compile(r"\| VLC ")          # voice LC header: a call starts
TLC = re.compile(r"\| TLC ")          # terminator with LC: a call ends
# a receiver's `dmr2 rxcap dump` (vbert rxcap=voc: what it RE-INJECTED to its vocoder) is ONE call: each 9-byte
# sub-frame's bytes 0-6 are the 49 info bits MSB-first (byte 6: bit 7 only) — the dsd-fme AMBE line's own layout
# (refber.py)
RXCAP = re.compile(r"^RXCAP \d+: ([0-9a-fA-F]{18})")


def rxcap_bits(h18):
    """an RXCAP record's 18 hex -> its 49 info bits, MSB first (byte 6's low 7 bits are not info)."""
    v = int(h18[:14], 16)
    return [(v >> (55 - i)) & 1 for i in range(49)]
PARMS_BYTES = 1 << 16                 # opaque mbe_parms buffer, far above either library's struct
NEO_C0_VALID = 0x0002                 # MBE_PROCESS_FLAG_C0_VALID (mbelib-neo mbelib.h)
NEO_FLAGS = {0x0040: "repeat", 0x0080: "mute", 0x0020: "erasure", 0x0010: "tone", 0x0100: "silence"}
ENV_P90_DB_MAX, LEVEL_DB_MAX = 6.0, 3.0  # control bar (see CONTROL above: envelope + level, never sample-exact)


class NeoResult(ctypes.Structure):
    _fields_ = [("c0_errors", ctypes.c_int), ("protected_errors", ctypes.c_int), ("c4_errors", ctypes.c_int),
                ("total_errors", ctypes.c_int), ("flags", ctypes.c_uint)]


def parse_calls(text):
    """dsd-fme -Z log -> [[(ambe_d[49], c0, total), ...] per call]. A call opens on the first frame after a VLC (or
    after a TLC, for a late entry) and closes on the TLC."""
    calls, cur = [], None
    rx = [rxcap_bits(m.group(1)) for m in (RXCAP.match(l.strip()) for l in text.splitlines()) if m]
    if rx:                                                # a capture dump: one call, no FEC counts (the SCT re-encodes)
        return [[(b, 0, 0) for b in rx]]
    for line in text.splitlines():
        if VLC.search(line):
            if cur:
                calls.append(cur)
            cur = []
            continue
        if TLC.search(line):
            if cur:
                calls.append(cur)
            cur = None
            continue
        for m in FRAME.finditer(line):
            v = int(m.group(1), 16)
            bits = [(v >> (55 - i)) & 1 for i in range(49)]   # PrintAMBEData: 49 bits MSB-first, then << 7
            if cur is None:
                cur = []
            cur.append((bits, int(m.group(2), 16), int(m.group(3), 16)))
    if cur:
        calls.append(cur)
    return calls


class Agc:
    """dsd-fme processAudio, audio_gain == 0 (auto), short-sample path."""
    def __init__(self):
        self.gain, self.hist, self.idx = 15.0, [0.0] * 25, 0

    def run(self, buf):
        mx = max(abs(x) for x in buf)
        self.hist[self.idx] = mx
        self.idx = (self.idx + 1) % 25
        mx = max(self.hist + [mx])
        gf = 30000.0 / mx if mx > 0 else 50.0
        if gf < self.gain:
            self.gain, gd = gf, 0.0
        else:
            gf = min(gf, 50.0)
            gd = min(gf - self.gain, 0.05 * self.gain)
        gd /= 160.0
        out = [(self.gain + n * gd) * x for n, x in enumerate(buf)]
        self.gain += 160.0 * gd
        return [int(max(-32768.0, min(32767.0, x))) for x in out]   # (short) truncates toward zero, as C


def synth(calls, lib, init="call", level=True):
    """-> (pcm per call, neo flag counts per call, neo labels per call [(frame, c0, total, [names])] for frames not
    played normally — empty for classic). level=True: int16 through dsd-fme's stage; False: the library's
    raw floats, unrounded (mbelib-neo's are small — RMS ~5-40 here — so rounding them first would quantise the speech)."""
    ctypes.CDLL("libc.so.6").srand(1)     # classic mbelib's unvoiced/phase noise comes from rand(): repeatable output
    so = ctypes.CDLL(LIBS[lib], mode=ctypes.RTLD_LOCAL)
    cur, prev, enh = (ctypes.create_string_buffer(PARMS_BYTES) for _ in range(3))
    aout = (ctypes.c_float * 160)()
    ambe = (ctypes.c_char * 49)()
    agc, pcm, flags, labels = Agc(), [], [], []
    if lib == "classic":
        errs, errs2, err_str = ctypes.c_int(), ctypes.c_int(), ctypes.create_string_buffer(256)
        so.mbe_processAmbe2450Dataf.restype = None
    so.mbe_initMbeParms(cur, prev, enh)
    for call in calls:
        if init == "call":
            so.mbe_initMbeParms(cur, prev, enh)
        out, fc, lab = [], {}, []
        for fi, (bits, c0, tot) in enumerate(call):
            for i, b in enumerate(bits):
                ambe[i] = b
            if lib == "classic":
                errs.value, errs2.value = c0, tot
                so.mbe_processAmbe2450Dataf(aout, ctypes.byref(errs), ctypes.byref(errs2), err_str, ambe,
                                            cur, prev, enh, 3)      # uvquality 3 = dsd-fme default
            else:
                r = NeoResult(c0, tot - c0, 0, tot, NEO_C0_VALID)
                rc = so.mbe_processAmbe2450Dataf(aout, ctypes.byref(r), ambe, cur, prev, enh)
                if rc < 0:
                    raise RuntimeError("mbelib-neo returned status %d" % rc)
                names = [name for bit, name in sorted(NEO_FLAGS.items()) if r.flags & bit]
                for name in names:
                    fc[name] = fc.get(name, 0) + 1
                odd = [n for n in names if n != "silence"]   # a silence codeword is a valid frame, played as sent
                if odd:
                    lab.append((fi, c0, tot, odd))
            out.extend(agc.run(list(aout)) if level else list(aout))
        pcm.append(out)
        flags.append(fc)
        labels.append(lab)
    return pcm, flags, labels


def match_level(pcm, dbfs=-20.0):
    """Scale one call so its active frames sit at `dbfs` RMS (see LEVEL STAGE). Hard clip, counted."""
    env = envelope(pcm)
    act = [x for x in env if x > 0.03 * max(env)] if env and max(env) > 0 else []
    if not act:
        return pcm, 0
    k = 32768.0 * 10 ** (dbfs / 20.0) / math.sqrt(sum(x * x for x in act) / len(act))
    out = [int(round(v * k)) for v in pcm]
    clipped = sum(1 for v in out if v > 32767 or v < -32768)
    return [max(-32768, min(32767, v)) for v in out], clipped


def write_wav(path, pcm):
    w = wave.open(path, "wb")
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000)
    w.writeframes(struct.pack("<%dh" % len(pcm), *pcm))
    w.close()


def read_wav(path):
    w = wave.open(path, "rb")
    n = w.getnframes()
    return list(struct.unpack("<%dh" % n, w.readframes(n)))


def wavs(d):
    return sorted(os.path.join(d, n) for n in os.listdir(d) if n.endswith(".wav"))


def envelope(x):
    """RMS per 160-sample frame (20 ms)."""
    return [math.sqrt(sum(v * v for v in x[i:i + 160]) / 160.0) for i in range(0, len(x) - 159, 160)]


def compare(a, b):
    """-> (90th-percentile |frame dB error|, median signed frame dB error), over frames where b is not near-silent."""
    ea, eb = envelope(a), envelope(b)
    r = [20 * math.log10(max(x, 1e-3) / y) for x, y in zip(ea, eb) if y > 50]
    if not r:
        return 99.0, 99.0
    return sorted(abs(v) for v in r)[int(len(r) * 0.9)], sorted(r)[len(r) // 2]


def check(rdir, ddir, quiet=False):
    """Control: classic re-synthesis vs dsd-fme's own call WAVs. -> True when every call matches."""
    ra, da = wavs(rdir), wavs(ddir)
    ok = len(ra) == len(da) and len(ra) > 0
    if not quiet:
        print("check: %d re-synthesised call(s) vs %d dsd-fme call WAV(s)" % (len(ra), len(da)))
    for r, d in zip(ra, da):
        a, b = read_wav(r), read_wav(d)
        p90, db = compare(a, b)
        good = len(a) == len(b) and p90 <= ENV_P90_DB_MAX and abs(db) <= LEVEL_DB_MAX
        ok &= good
        if not quiet:
            print("  %-4s %s  frames %d vs %d  envelope p90 %.2f dB  level %+.2f dB" % (
                "ok" if good else "FAIL", os.path.basename(d)[:40], len(a) // 160, len(b) // 160, p90, db))
    return ok


def do_synth(src, outdir, lib, init, level="dsdfme"):
    calls = parse_calls(open(src, errors="replace").read())
    pcm, flags, _ = synth(calls, lib, init, level=(level == "dsdfme"))
    os.makedirs(outdir, exist_ok=True)
    for i, (p, f) in enumerate(zip(pcm, flags)):
        clip = ""
        if level == "match":
            p, n = match_level(p)
            clip = "  clipped %d" % n
        name = os.path.join(outdir, "call%02d_%s%s.wav" % (i, lib, "_match" if level == "match" else ""))
        write_wav(name, p)
        extra = clip + (("  neo flags " + " ".join("%s=%d" % kv for kv in sorted(f.items()))) if lib == "neo" else "")
        print("  %s  %d frames%s" % (os.path.basename(name), len(p) // 160, extra))
    return 0 if pcm else 1


def selftest(run_dir):
    """The control must PASS on the real run, and each injected fault must make it FAIL (R-C3: a check that has never
    rejected anything is a comment)."""
    import shutil
    import tempfile
    src, calls_dir = os.path.join(run_dir, "air_dsd.txt"), os.path.join(run_dir, "calls")
    text = open(src, errors="replace").read()
    tmp = tempfile.mkdtemp(prefix="ambe_resynth_")
    try:
        def run(label, mutate, want, level=True):
            calls = mutate(parse_calls(text))
            pcm, _, _ = synth(calls, "classic", level=level)
            pcm = [[int(max(-32768.0, min(32767.0, x))) for x in p] for p in pcm] if not level else pcm
            d = os.path.join(tmp, label)
            os.makedirs(d)
            for i, p in enumerate(pcm):
                write_wav(os.path.join(d, "call%02d.wav" % i), p)
            got = check(d, calls_dir, quiet=(label != "control"))
            print("  %-22s check=%s  (want %s)  %s" % (label, "PASS" if got else "FAIL", "PASS" if want else "FAIL",
                                                     "ok" if got == want else "<-- SELFTEST BROKEN"))
            return got == want
        res = [run("control", lambda c: c, True),
               run("mutant: bit order", lambda c: [[(b[::-1], e0, e1) for b, e0, e1 in call] for call in c], False),
               run("mutant: drop frame 0", lambda c: [call[1:] for call in c], False),
               run("mutant: no level stage", lambda c: c, False, level=False)]
        return 0 if all(res) else 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def frame_report(calls):
    """-> report lines: one per call, mbelib-neo's verdict on every frame it did not play normally."""
    _, _, labels = synth(calls, "neo", level=False)
    out = []
    for i, (call, lab) in enumerate(zip(calls, labels)):
        fec = sum(1 for _, c0, tot in call if c0 or tot)
        what = "; ".join("frame %d %s (FEC %d/%d)" % (fi, "+".join(n), c0, tot) for fi, c0, tot, n in lab)
        out.append("call %d: %d frames, %d with FEC errors, %s" % (i + 1, len(call), fec,
                   ("%d not played normally: %s" % (len(lab), what)) if lab else "every frame played normally"))
    return out


def synthetic_fixture(seed=0xA3BE):
    """-> FRAME_FIXTURE: two call starts of SYNTHETIC frames, FEC-clean, each with the verdict mbelib-neo gives it — the
    same shape as a clear-DMR air run's (a tone-signature frame at 2 of the first call, a lost frame at 1 of the second).
    A frame is the 49 info bits MSB-first in 14 hex digits, as dsd-fme's AMBE line prints them. By construction:
      voice    random bits whose pitch index b0 (bits 0-3, 37-39) is below 120: decoded normally, no label;
      tone     the tone signature (bits 0-5 set) and every other bit clear, so no tone the decoder can play: it is flagged
               a tone, erased, and the last frame repeated;
      erasure  b0 = 121 (bits 0-3 set, bit 4 clear, so not the tone signature): an invalid pitch, erased and repeated.
    Deterministic (a seeded generator), so the fixture is the same on every host."""
    rng = random.Random(seed)

    def frame(kind):
        b = [0] * 49 if kind == "tone" else [rng.getrandbits(1) for _ in range(49)]
        if kind == "tone":
            b[0:6] = [1] * 6
        elif kind == "erasure":
            b[0:5] = [1, 1, 1, 1, 0]
            b[37:40] = [0, 0, 1]
        elif b[0:4] == [1, 1, 1, 1]:
            b[3] = 0                                   # keep b0 below 120
        return "%014X" % sum(x << (55 - i) for i, x in enumerate(b))

    verdict = {"tone": ["tone", "erasure", "repeat"], "erasure": ["erasure", "repeat"]}
    return [([frame(k) for k in kinds], [(i, verdict[k]) for i, k in enumerate(kinds) if k in verdict])
            for kinds in (("voice", "voice", "tone", "voice"), ("voice", "erasure", "voice"))]


FRAME_FIXTURE = synthetic_fixture()


def frames_selftest():
    """R-C3: the labels must come out as measured, and a corrupted input must NOT produce them."""
    def calls_of(hexes, bitrev=False):
        c = []
        for h in hexes:
            v = int(h, 16)
            b = [(v >> (55 - i)) & 1 for i in range(49)]
            c.append((b[::-1] if bitrev else b, 0, 0))
        return c
    def got(calls):
        return [[(fi, n) for fi, _, _, n in lab] for lab in synth(calls, "neo", level=False)[2]]
    want = [w for _, w in FRAME_FIXTURE]
    res = []
    for label, calls, expect in [
            ("control", [calls_of(h) for h, _ in FRAME_FIXTURE], True),
            ("mutant: bit order", [calls_of(h, bitrev=True) for h, _ in FRAME_FIXTURE], False),
            ("mutant: frame 0 dropped", [calls_of(h)[1:] for h, _ in FRAME_FIXTURE], False)]:
        g = got(calls)
        match = g == want
        print("  %-24s labels=%s  (want %s)  %s" % (label, "MATCH" if match else "DIFFER", "MATCH" if expect else "DIFFER",
                                                  "ok" if match == expect else "<-- SELFTEST BROKEN  got %r" % g))
        res.append(match == expect)
    # a capture record must parse to the SAME 49 bits as the frame's dsd-fme line — with junk in byte 6's low 7 bits and
    # in bytes 7-8 (they are not info). A parse that keeps byte 6's low bits (the mutant) must NOT match.
    for label, parse, expect in [("rxcap parse", rxcap_bits, True),
                                 ("mutant: rxcap off by one", lambda h: [(int(h[:14], 16) >> (54 - i)) & 1 for i in range(49)],
                                  False)]:
        ok = True
        for h, _ in FRAME_FIXTURE:
            for hx in h:
                rec = hx.lower()[:12] + "%02x" % (int(hx[12:14], 16) | 0x35) + "a7c3"   # junk in b6 low 7 bits and b7-b8
                ref = parse_calls("AMBE %s err = [0] [0]" % hx)[0][0][0]
                ok = ok and parse(rec) == ref
        print("  %-24s %s  (want %s)  %s" % (label, "MATCH" if ok else "DIFFER", "MATCH" if expect else "DIFFER",
                                            "ok" if ok == expect else "<-- SELFTEST BROKEN"))
        res.append(ok == expect)
    return 0 if all(res) else 1


def main(argv):
    if len(argv) >= 4 and argv[1] == "synth":
        lib = argv[argv.index("--lib") + 1] if "--lib" in argv else "classic"
        init = argv[argv.index("--init") + 1] if "--init" in argv else "call"
        level = argv[argv.index("--level") + 1] if "--level" in argv else "dsdfme"
        if level not in ("dsdfme", "match") or lib not in LIBS:
            print("--lib must be one of %s and --level dsdfme or match" % "/".join(sorted(LIBS)))
            return 2
        return do_synth(argv[2], argv[3], lib, init, level)
    if len(argv) == 4 and argv[1] == "check":
        return 0 if check(argv[2], argv[3]) else 1
    if len(argv) == 3 and argv[1] == "frames":
        if argv[2] == "--selftest":
            return frames_selftest()
        calls = parse_calls(open(argv[2], errors="replace").read())
        for ln in frame_report(calls):
            print(ln)
        return 0 if calls else 1
    if len(argv) == 3 and argv[1] == "selftest":
        return selftest(argv[2])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
