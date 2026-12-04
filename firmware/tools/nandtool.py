#!/usr/bin/env python3
"""nandtool — back up a CICADA radio's whole NAND, arm its settings store from that verified backup, and load the main screen's font tables, over the radio's USB console.

WHY. The radio's NAND holds its factory calibration, its identity records and the stock codeplug, none of which can be
recreated. So the firmware refuses EVERY settings write (channels, menu choices, pairing, the hop plan) until a verified
backup of the whole chip exists and the radio has been ARMED from it: it recomputes a fingerprint of its own calibration
and bad-block blocks and refuses an image that is not of this chip as it is now. Until then the radio works, but nothing
you change survives a restart. The smoothed fonts live in a separate window of the radio's own flash; without them the
screen draws its plain 5x7 font (and flashing the stock firmware wipes them, so load them again after one).

USAGE (PORT is the radio's serial port: /dev/ttyACM0 on Linux, /dev/cu.usbmodem... on macOS; the /dev/serial/by-id/
path is best, since it survives the reboot the font load does). Options may come before or after PORT.
  python3 nandtool.py status PORT                 what the radio says: armed or not, its store region, its fonts
  python3 nandtool.py backup PORT [--out DIR]     back up the whole NAND into DIR (default: here) — reads only
  python3 nandtool.py backup --arm PORT           ...then arm the radio from that backup
  python3 nandtool.py backup --arm --fonts PORT   ...then load the font tables too (skipped if the backup or arm fails)
  python3 nandtool.py arm PORT --image DIR/nand_<serial>.bin   arm from a backup you made earlier
  python3 nandtool.py fonts PORT [--font FILE]    load the font tables (default: assets/fonts/cicada_a.fnt), reboot, check
  python3 nandtool.py --selftest                  test this tool against a simulated radio (no radio needed)
A backup is three files, kept together and somewhere safe off the radio: nand_<serial>.bin (the 128 or 256 MB image),
nand_<serial>.json (the manifest: radio, build, UID, NAND id, per-chunk CRCs, SHA-256 of the image, the bad blocks) and
nand_<serial>.bin.sha256 (`sha256sum -c` checks it). <serial> is the radio's USB serial (`status` prints it). A whole
1 Gbit chip takes several minutes: every chunk is read twice and checked at both ends; a chunk that never reads the same
twice stops the backup, which is then NOT complete and is never used to arm. An existing backup is never overwritten.

WHAT IT WRITES TO THE RADIO: nothing, unless asked — `backup` and `status` only read. `--arm` / `arm` write the radio's
arm record (one page of its internal flash, via `nv arm`), and only after the radio has REFUSED a deliberately wrong
fingerprint with its state unchanged (the control: a radio that would arm on anything is never trusted). If the radio
had already tried to save something and been refused (its first boot's channel list, say: `nv` counts them), the arm
then restarts it once so that is saved now, and checks no write is refused after the restart. `fonts` /
`--fonts` write the font window (`font erase`, `font w`, `font commit`) and then reset the radio once to prove the tables
survive. Nothing writes the NAND itself: the store's own writes come later, from the radio, once it is armed.
Needs Python 3 and pyserial (`pip install pyserial`); talks through mon_client.py beside this file. Every step is printed.
The protocol itself (commands, checks, verdicts) is nandlib.py, shared with the bench recipes nandbackup and provision.
"""
import argparse, hashlib, os, re, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import nandlib as L

FONT_DEFAULT = os.path.normpath(os.path.join(HERE, "..", "..", "assets", "fonts", "cicada_a.fnt"))
CHUNK = 0x40                       # blocks per `flash backup` call (8 MB), as the nandbackup recipe
REBOOT_WAIT_S, REBOOT_POLL_S = 60.0, 2.0
_ID_BUILD = re.compile(r"^build [0-9a-f]{7,40}\*? \(", re.M)   # the `id` banner's first line
_UPTIME = re.compile(r"uptime (\d+) s")
# the command lines each action may send, WHOLE (fullmatch: `nv` must not admit `nv arm`) — `status` and `backup` read
# only; the selftest holds every run to this
READS = (r"ping", r"id", r"flash id", r"flash (?:backup|bkhash) 0x[0-9a-f]+ 0x[0-9a-f]+", r"nv", r"font", r"uptime")
ALLOWED = {"status": READS, "backup": READS, "arm": READS + (r"nv arm 0x[0-9a-f]{8}", r"reset"),
           "fonts": READS + (r"font erase", r"font w 0x[0-9a-f]+ [0-9a-f]+", r"font commit", r"reset")}


def open_radio(port):
    """The radio's console (mon_client.Mon, pyserial). The selftest replaces this with a simulated radio."""
    from mon_client import Mon
    return Mon(port)


def _demojibake(s):
    """Mon decodes replies as latin-1, so the firmware's UTF-8 punctuation arrives as mojibake: show it as it was sent."""
    def fix(m):
        try:
            return m.group(0).encode("latin1").decode("utf-8")
        except UnicodeError:
            return m.group(0)
    return re.sub(r"[\xc2-\xf4][\x80-\xbf]+", fix, s)


def say(s):
    print(_demojibake(s), flush=True)


def stable_port(port):
    """The radio's /dev/serial/by-id path when PORT is a bare /dev/ttyACM* node: a reset re-enumerates the radio, and it
    may come back on another node. PORT unchanged when there is no such link (macOS, or PORT already is one)."""
    d = "/dev/serial/by-id"
    try:
        real = os.path.realpath(port)
        for n in sorted(os.listdir(d)):
            if os.path.realpath(os.path.join(d, n)) == real:
                return os.path.join(d, n)
    except OSError:
        pass
    return port


def _identify(m):
    """identify() + this tool's refusals: a radio that names no USB serial, no NAND, or a NAND of unknown size."""
    info = L.identify(m)
    if not info["tag"]:
        say("the radio did not identify itself (`id` printed no by-id serial: %s) — is it running the CICADA firmware?"
            % " ".join(info["id_text"].split())[:100])
        return None
    if info["mfr"] is None:
        say("`flash id` did not answer with a NAND id (%s)" % " ".join(info["flash_id_text"].split())[:80])
        return None
    if not info["total"]:
        say("NAND %s/%s is not a part this tool knows the size of — refusing to guess" % (info["mfr"], info["dev"]))
        return None
    say("radio %s: build %s, UID %s, NAND %s/%s = %d blocks (%d MB)"
        % (info["tag"], info["build"], info["uid"], info["mfr"], info["dev"], info["total"], info["total"] * L.BLOCK >> 20))
    return info


def do_status(port):
    m = open_radio(port)
    try:
        info = L.identify(m)
        nvt = m.cmd("nv", read_secs=12, idle_gap=4) or ""
        ft = m.cmd("font", read_secs=8) or ""
    finally:
        m.close()
    say("radio %s: build %s, UID %s, NAND %s" % (info["tag"], info["build"], info["uid"],
                                                  "%s/%s" % (info["mfr"], info["dev"]) if info["mfr"] else "not identified"))
    nv = L.parse_nv(nvt)
    if not nv:
        say("nv: no status line (%s) — firmware without the NAND settings store?" % " ".join(nvt.split())[:100])
        return 1
    say("settings store: NAND blocks %d..%d of %d; %s" % (nv["first"], nv["first"] + nv["n"] - 1, nv["blocks"],
        "ARMED — settings are saved" if nv["armed"] else
        "NOT armed — every settings write is refused until a verified backup arms it (nandtool.py backup --arm PORT)"))
    say("  since boot: %d page programs, %d block erases, %d writes refused; failures: program %d, erase %d, timeout %d, relock %d"
        % (nv["progs"], nv["erases"], nv["refused"], nv["pfail"], nv["efail"], nv["tmo"], nv["relockfail"]))
    say("fonts: %s" % (" ".join(ft.split())[:160] or "(no answer)"))
    return 0


def do_backup(port, out, arm, fonts, font_path):
    if fonts and not _font_blob(font_path):
        return 1                                           # refuse up front, before a 10-minute read
    os.makedirs(out, exist_ok=True)
    port = stable_port(port)                               # the arm may reboot the radio (_finish_setup)
    rec = None
    m = open_radio(port)
    try:
        info = _identify(m)
        if not info:
            return 1
        tag = info["tag"]
        paths = [os.path.join(out, "nand_%s%s" % (tag, x)) for x in (".bin", ".json", ".bin.sha256")]
        old = [p for p in paths if os.path.exists(p)]
        if old:
            say("refusing: %s already exists — an earlier backup is never overwritten; choose another --out" % old[0])
            return 1
        say("reading the whole NAND into %s: %d blocks, 0x%x a call, each chunk read twice and checked at both ends "
            "(several minutes). Nothing is written to the radio." % (paths[0], info["total"], CHUNK))
        man = L.new_manifest(tag, None, info, 0, info["total"])
        img, done = L.backup(m, say, paths[0], paths[1], man, CHUNK, name="nandtool")
        if not man["complete"]:
            say("backup NOT complete: %s and %s are kept but say complete=false; they can never arm a radio"
                % (paths[0], paths[1]))
            return 1
        with open(paths[2], "w") as f:
            f.write("%s  %s\n" % (man["sha256_image"], os.path.basename(paths[0])))
        say("backup COMPLETE: %s (%d bytes), %s, %s — keep the three together, somewhere safe off the radio"
            % (paths[0], len(img), os.path.basename(paths[1]), os.path.basename(paths[2])))
        if not arm:
            say("nothing was written to the radio%s." % (" by the backup; now the font tables" if fonts else ""))
        else:
            say("arming the radio from this backup (it writes the radio's arm record only)")
            rc, rec = L.arm(m, img, say, tag, name="nandtool")
            if rc:
                say("NOT armed: the radio still refuses every settings write.%s" % (" Fonts NOT loaded." if fonts else ""))
                return 1
            say("ARMED: the radio now saves its settings to the NAND.")
    finally:
        m.close()                                          # before the reboot / the font load opens the port again
    if rec is not None and _finish_setup(port, rec, tag):
        return 1
    return do_fonts(port, font_path) if fonts else 0


def do_arm(port, image):
    port = stable_port(port)                               # the arm may reboot the radio (_finish_setup)
    m = open_radio(port)
    try:
        info = _identify(m)
        if not info:
            return 1
        try:
            img, man = L.load_image(os.path.abspath(image), info["tag"], info["uid"], info["jedec"])
        except ValueError as e:
            say("image %s REFUSED: %s" % (image, e))
            return 1
        say("image %s verified against its manifest (sha256 %s, taken on build %s at %s)"
            % (image, man["sha256_image"][:16], man.get("build"), man.get("utc_end")))
        say("arming the radio from this image (it writes the radio's arm record only)")
        rc, rec = L.arm(m, img, say, info["tag"], name="nandtool")
    finally:
        m.close()
    say("ARMED: the radio now saves its settings to the NAND." if rc == 0 else
        "NOT armed: the radio still refuses every settings write.")
    return rc or _finish_setup(port, rec, info["tag"])


def _finish_setup(port, rec, tag):
    """#113: what the radio could not save before the arm (its first boot's channel list, its config) is saved by a reboot
    — nandlib.finish_setup decides whether one is needed and checks the store after it. 0 = nothing left unsaved."""
    rc, m = L.finish_setup(None, lambda: reboot(port), say, tag, rec.get("unarmed"), name="nandtool")
    if m is not None:
        m.close()
    if rc:
        say("the radio is ARMED, but what it tried to save before the arm is NOT known to be saved: restart it and run "
            "`status`")
    return rc


def _font_blob(path):
    try:
        blob = open(path, "rb").read()
    except OSError as e:
        say("font file %s: %s — pass --font FILE" % (path, e))
        return None
    if L.font_crc(blob) is None:
        say("%s is not a valid CFN1 blob (magic/CRC) — refusing to load it" % path)
        return None
    return blob


def reboot(port):
    """`reset`, then wait for the radio to answer again AND prove it rebooted (its uptime is younger than the reset).
    Returns the open console, or None after REBOOT_WAIT_S."""
    t0 = time.time()
    m = open_radio(port)
    try:
        m.cmd("reset", read_secs=3)
    finally:
        m.close()
    say("  reset sent; waiting for the radio to come back (about 10 s)")
    while time.time() - t0 < REBOOT_WAIT_S:
        time.sleep(REBOOT_POLL_S)
        try:
            m = open_radio(port)
        except Exception:
            continue                                       # still re-enumerating
        try:
            ok = bool(_ID_BUILD.search(m.cmd("id", read_secs=6) or ""))
            u = _UPTIME.search(m.cmd("uptime", read_secs=4) or "") if ok else None
            ok = bool(u) and int(u.group(1)) <= (time.time() - t0) + 5
        except Exception:
            ok = False
        if ok:
            say("  back after %.0f s (uptime %s s)" % (time.time() - t0, u.group(1)))
            return m
        m.close()
    return None


def do_fonts(port, font_path):
    blob = _font_blob(font_path)
    if blob is None:
        return 1
    port = stable_port(port)
    m = open_radio(port)
    try:
        info = L.identify(m)
        tag = info["tag"] or port
        say(L.font_banner(tag, blob))
        bad = L.font_load(m, blob, say, tag)
    finally:
        m.close()
    if bad:
        say("font load FAILED: %s" % bad)
        return 1
    say("rebooting the radio once to prove the tables survive a restart")
    m = reboot(port)
    if m is None:
        say("font load FAILED: the radio did not come back from its reset (with a fresh uptime) within %d s" % REBOOT_WAIT_S)
        return 1
    try:
        bad = L.font_confirm(m, blob, say, tag)
    finally:
        m.close()
    say("fonts LOADED, %s, and still there after a reboot." % ("crc=0x%08x" % L.font_crc(blob)) if not bad else
        "font load FAILED: %s" % bad)
    return 1 if bad else 0


def main(argv):
    if argv[1:] == ["--selftest"]:
        return _selftest()
    ap = argparse.ArgumentParser(prog="nandtool.py", description=__doc__.split("\n", 1)[0],
                                 epilog="Options may come before or after PORT. See the module docstring for the details.")
    sub = ap.add_subparsers(dest="action", metavar="{status,backup,arm,fonts}")
    p = sub.add_parser("status", help="the radio's arm state, store region and fonts (reads only)")
    p.add_argument("port")
    p = sub.add_parser("backup", help="whole-NAND backup, verified twice (reads only); --arm, --fonts follow it")
    p.add_argument("port")
    p.add_argument("--out", default=".", help="directory for nand_<serial>.bin/.json/.bin.sha256 (default: here)")
    p.add_argument("--arm", action="store_true", help="then arm the radio from this backup (only if it is complete)")
    p.add_argument("--fonts", action="store_true", help="then load the font tables (after the backup, and after the arm "
                   "when --arm is given; skipped if either fails)")
    p.add_argument("--font", default=FONT_DEFAULT, help="the font blob (default: assets/fonts/cicada_a.fnt)")
    p = sub.add_parser("arm", help="arm the radio from an earlier complete backup of it")
    p.add_argument("port")
    p.add_argument("--image", required=True, help="nand_<serial>.bin (or .bin.zst) with its nand_<serial>.json beside it")
    p = sub.add_parser("fonts", help="load the font tables, reboot, and check them")
    p.add_argument("port")
    p.add_argument("--font", default=FONT_DEFAULT, help="the font blob (default: assets/fonts/cicada_a.fnt)")
    a = ap.parse_args(argv[1:])
    if not a.action:
        ap.print_help()
        return 2
    try:
        sys.stdout.reconfigure(errors="replace")           # a console that cannot show a character must not stop a run
    except (AttributeError, ValueError):
        pass
    if a.action == "status":
        return do_status(a.port)
    if a.action == "backup":
        return do_backup(a.port, a.out, a.arm, a.fonts, a.font)
    if a.action == "arm":
        return do_arm(a.port, a.image)
    return do_fonts(a.port, a.font)


# ===================== selftest: the real Mon over a simulated radio =====================
def _selftest():
    """Every action against nandlib.SimRadio through the REAL mon_client.Mon (sync, echo, prompt), the radio swapped in at
    the socket. The faithful runs must pass and send only their allowed commands; each fault a check exists for must make
    the action FAIL (R-C3): a chunk that never reads the same, a radio that arms on a wrong fingerprint, a chip that changed
    since its backup, an image of another radio / incomplete / altered, a bad font blob, a failed write, tables lost across
    the reboot, a reset that did not reboot. Returns 0 when all hold."""
    import contextlib, importlib.util, io, json, shutil, socket, tempfile
    global open_radio, REBOOT_WAIT_S, REBOOT_POLL_S
    spec = importlib.util.spec_from_file_location("_nandtool_mon_client", os.path.join(HERE, "mon_client.py"))
    MC = importlib.util.module_from_spec(spec); spec.loader.exec_module(MC)

    class SimSock:
        """A socket face (sendall / recv / settimeout / close) on a SimRadio: each line sent is answered with the console's
        bytes; after a reset this connection reads EOF, as a USB port that went away. A second connection opened while
        one is still open is recorded in `overlaps`: on a real serial port two readers garble each other."""
        def __init__(self, sim):
            self.sim, self.q, self.inbuf, self.epoch, self.closed = sim, bytearray(), b"", sim.epoch, False
            if any(not k.closed for k in socks):
                overlaps.append(" ".join(sim.sent[-1:]) or "(first command)")
            socks.append(self)
        def sendall(self, b):
            self.inbuf += b
            while b"\n" in self.inbuf:
                line, self.inbuf = self.inbuf.split(b"\n", 1)
                c = line.decode("latin1").strip()
                self.q += self.sim.raw(c) if c else b"\r\n> "
        def recv(self, n):
            if self.q:
                d = bytes(self.q); self.q.clear(); return d
            if self.epoch != self.sim.epoch:
                return b""
            time.sleep(0.002)                              # a serial read waits for its timeout; do not spin
            raise socket.timeout()
        def settimeout(self, t): pass
        def close(self): self.closed = True

    sims, socks, overlaps = {}, [], []
    def sim_open(port):
        m = MC.Mon.__new__(MC.Mon)
        m.s = SimSock(sims[port]); m._at_prompt = False; m.sync_count = 0; m.cmd_count = 0
        return m

    def run(argv, sim):
        sims["SIM"] = sim
        del sim.sent[:]
        del socks[:]
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = main(["nandtool.py"] + argv)
        return rc, buf.getvalue()

    def outside(action, sent):
        """the commands `action` sent that it may not send (ALLOWED); [] = it stayed inside its set"""
        return [c for c in sent if not any(re.fullmatch(a, c) for a in ALLOWED[action])]

    keep = open_radio, REBOOT_WAIT_S, REBOOT_POLL_S
    open_radio, REBOOT_WAIT_S, REBOOT_POLL_S = sim_open, 1.5, 0.0
    bad, n_fault = [], 0
    td = tempfile.mkdtemp(prefix="nandtool_selftest_")
    try:
        blob = L.sim_font_blob()
        font = os.path.join(td, "f.fnt"); open(font, "wb").write(blob)
        badfont = os.path.join(td, "bad.fnt"); open(badfont, "wb").write(blob[:-1] + bytes([blob[-1] ^ 1]))
        def ck(cond, what, out=""):
            if not cond:
                bad.append(what + ((" | " + " / ".join(out.strip().splitlines()[-3:])) if out else ""))
        def fault(rc, sim, what, out, must_not=()):
            nonlocal n_fault
            n_fault += 1
            ck(rc != 0, "NOT caught: " + what, out)
            for w in must_not:
                ck(not any(c.startswith(w) for c in sim.sent), "%s: `%s` was still sent" % (what, w))

        # ---- faithful runs ----
        s = L.SimRadio()
        rc, out = run(["status", "SIM"], s)
        ck(rc == 0 and "NOT armed" in out and "a1b2c3d4" in out, "status", out)
        ck(not outside("status", s.sent), "status sent %s" % outside("status", s.sent))
        d1 = os.path.join(td, "b1")
        rc, out = run(["backup", "SIM", "--out", d1], s)
        img = os.path.join(d1, "nand_a1b2c3d4.bin")
        ck(rc == 0 and "backup COMPLETE" in out and "nothing was written to the radio" in out, "plain backup", out)
        ck(os.path.isfile(img) and open(img, "rb").read() == s.chip, "the image is not the chip")
        man = json.load(open(os.path.join(d1, "nand_a1b2c3d4.json")))
        ck(man.get("complete") is True and man.get("radio") == "a1b2c3d4" and man.get("uid") == s.uid, "manifest %s" % man.get("radio"))
        ck(open(img + ".sha256").read() == "%s  nand_a1b2c3d4.bin\n" % hashlib.sha256(s.chip).hexdigest(), "the .sha256 file")
        sent = list(s.sent)
        ck(not outside("backup", sent) and not s.armed, "a plain backup wrote: %s" % outside("backup", sent))
        ck(outside("backup", ["nv arm 0x00001234", "font erase", "flash backup 0x0 0x1", "nv", "font"]) == ["nv arm 0x00001234", "font erase"],
           "the allow-list check cannot see a write (R-C3)")
        rc, out = run(["backup", "SIM", "--out", d1], s)
        ck(rc == 1 and "never overwritten" in out and not any(c.startswith("flash backup") for c in s.sent),
           "a second backup into the same place was not refused", out)
        s = L.SimRadio()
        rc, out = run(["backup", "--arm", "--fonts", "--font", font, "--out", os.path.join(td, "b2"), "SIM"], s)
        ck(rc == 0 and s.armed and bytes(s.font[:len(blob)]) == blob and s.epoch == 1 and "fonts LOADED" in out,
           "backup --arm --fonts (armed=%s, epoch=%d)" % (s.armed, s.epoch), out)
        ck(s.sent.index("nv arm 0x%08x" % (L.fingerprint(s.chip) ^ 1)) < s.sent.index("nv arm 0x%08x" % L.fingerprint(s.chip)),
           "the wrong fingerprint was not sent before the right one")
        s = L.SimRadio()
        rc, out = run(["backup", "SIM", "--fonts", "--font", font, "--out", os.path.join(td, "b3")], s)
        ck(rc == 0 and not s.armed and bytes(s.font[:len(blob)]) == blob and "fonts LOADED" in out,
           "backup --fonts without --arm (armed=%s)" % s.armed, out)
        s = L.SimRadio()
        rc, out = run(["arm", "SIM", "--image", img], s)
        ck(rc == 0 and s.armed and "ARMED" in out, "arm --image", out)
        ck(not outside("arm", s.sent), "arm sent %s" % outside("arm", s.sent))
        ck(s.epoch == 0 and "nothing to finish, no reboot" in out, "arm with no refused write rebooted the radio (#113)", out)
        s = L.SimRadio(faults={"pre_arm_writes": 12})                   # #113: the store refused its first boot's writes
        rc, out = run(["arm", "SIM", "--image", img], s)
        ck(rc == 0 and s.armed and s.epoch == 1 and "setup saved" in out and s.unarmed == 0,
           "arm after refused writes: no reboot, or the setup not checked (#113, epoch=%d)" % s.epoch, out)
        ck(not outside("arm", s.sent), "arm (+ reboot) sent %s" % outside("arm", s.sent))
        s = L.SimRadio(faults={"pre_arm_writes": 12})
        rc, out = run(["backup", "--arm", "SIM", "--out", os.path.join(td, "b4")], s)
        ck(rc == 0 and s.armed and s.epoch == 1 and "setup saved" in out, "backup --arm after refused writes (#113)", out)
        s = L.SimRadio()
        rc, out = run(["fonts", "--font", font, "SIM"], s)
        ck(rc == 0 and bytes(s.font[:len(blob)]) == blob and "fonts LOADED" in out, "fonts", out)
        ck(not outside("fonts", s.sent), "fonts sent %s" % outside("fonts", s.sent))

        # ---- faults: each must FAIL the action ----
        s = L.SimRadio(faults={"corrupt_always": 0x50})
        rc, out = run(["backup", "--arm", "SIM", "--out", os.path.join(td, "f1")], s)
        fault(rc, s, "a chunk that never reads the same", out, must_not=("nv arm",))
        ck(not os.path.exists(os.path.join(td, "f1", "nand_a1b2c3d4.bin.sha256")), "an incomplete backup got a .sha256")
        s = L.SimRadio(faults={"hash_wrong": 0x50})
        rc, out = run(["backup", "SIM", "--out", os.path.join(td, "f2")], s)
        fault(rc, s, "a second read that disagrees", out)
        s = L.SimRadio(faults={"arm_any": 1})
        rc, out = run(["backup", "--arm", "--fonts", "--font", font, "SIM", "--out", os.path.join(td, "f3")], s)
        fault(rc, s, "a radio that arms on a wrong fingerprint (backup --arm --fonts)", out, must_not=("font",))
        s = L.SimRadio(); s.chip[381 * L.BLOCK] ^= 0xFF                 # the identity block changed since the backup
        rc, out = run(["arm", "SIM", "--image", img], s)
        fault(rc, s, "a chip that changed since its backup", out)
        ck(not s.armed, "armed from an image of the chip as it WAS")
        s = L.SimRadio(tag="e5f6a7b8")
        rc, out = run(["arm", "SIM", "--image", img], s)
        fault(rc, s, "another radio's image", out, must_not=("nv",))
        for what, edit in (("an incomplete backup", lambda m: m.update(complete=False)),
                           ("a manifest naming another radio", lambda m: m.update(radio="e5f6a7b8")),
                           ("a manifest of another UID", lambda m: m.update(uid="ffffffffffffffffffffffff"))):
            d = os.path.join(td, "m%d" % n_fault); os.makedirs(d)
            shutil.copy(img, d); mm = dict(man); edit(mm)
            json.dump(mm, open(os.path.join(d, "nand_a1b2c3d4.json"), "w"))
            s = L.SimRadio()
            rc, out = run(["arm", "SIM", "--image", os.path.join(d, "nand_a1b2c3d4.bin")], s)
            fault(rc, s, what, out, must_not=("nv",))
        d = os.path.join(td, "alt"); os.makedirs(d)
        shutil.copy(os.path.join(d1, "nand_a1b2c3d4.json"), d)
        alt = bytearray(open(img, "rb").read()); alt[1234] ^= 1
        open(os.path.join(d, "nand_a1b2c3d4.bin"), "wb").write(alt)
        s = L.SimRadio()
        rc, out = run(["arm", "SIM", "--image", os.path.join(d, "nand_a1b2c3d4.bin")], s)
        fault(rc, s, "an image that does not hash to its manifest", out, must_not=("nv",))
        s = L.SimRadio()
        rc, out = run(["fonts", "SIM", "--font", badfont], s)
        fault(rc, s, "a font blob with a bad CRC", out, must_not=("font", "id"))
        rc, out = run(["backup", "--arm", "--fonts", "--font", badfont, "SIM", "--out", os.path.join(td, "f4")], s)
        fault(rc, s, "backup --fonts with a bad blob (refused before the read)", out, must_not=("flash", "nv"))
        for flt, what, stop in (({"font_w_fails": L.FONT_CHUNK}, "a failed `font w`", ("reset", "font commit")),
                                ({"commit_crc": 1}, "a commit with another CRC", ("reset",)),   # a failed load stops there
                                ({"font_lost": 1}, "tables lost across the reboot", ()),
                                ({"reset_ignored": 1}, "a reset that did not reboot", ())):
            s = L.SimRadio(faults=flt)
            rc, out = run(["fonts", "SIM", "--font", font], s)
            fault(rc, s, what, out, must_not=stop)
        for flt, what in (({"pre_arm_writes": 12, "store_refuses": 3}, "a store still refusing writes after the reboot (#113)"),
                          ({"pre_arm_writes": 12, "reset_ignored": 1}, "a reset that did not reboot, after the arm (#113)")):
            s = L.SimRadio(faults=flt)
            rc, out = run(["arm", "SIM", "--image", img], s)
            fault(rc, s, what, out)
        ck(not overlaps, "a connection was opened while another was still open (after: %s)" % overlaps[:3])
    finally:
        open_radio, REBOOT_WAIT_S, REBOOT_POLL_S = keep
        shutil.rmtree(td, ignore_errors=True)
    print("nandtool selftest:", "PASSED (status, backup, backup --fonts, backup --arm --fonts, arm --image, fonts on a simulated radio "
          "through the real Mon; %d faults all FAILED the action)" % n_fault if not bad else "FAILED %s" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
