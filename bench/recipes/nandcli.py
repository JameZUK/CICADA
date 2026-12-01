"""nandcli — run the public user tool (firmware/tools/nandtool.py) on a bench radio, exactly as a user runs it, under benchctl.

WHY. A user installs CICADA without the bench harness: firmware/tools/nandtool.py backs the radio's NAND up, verifies it,
arms the settings store and loads the fonts, talking to the radio over its own serial port. Every bench action goes through
benchctl (R-B1), so this recipe is the way the bench exercises that user path: benchctl holds the bench lock and resolves
the radio's port, then the tool runs as a subprocess on that port with nothing else holding it, and every line it prints is
logged. The recipe adds nothing to what the tool does; nandlib.py is the one implementation both share.

Args: who=tx|rx  action=status|backup|arm|fonts  [arm=1] [fonts=1] (backup)  [image=<nand_<serial>.bin on the bench
      host>] (arm)  [out=<dir on the bench host>] (backup; default the run directory)
TX: none — the tool never keys. Writes to the radio: only the arm record (backup arm=1, action=arm) and the font store
(fonts=1, action=fonts). Exit status: the tool's own (0 = done as asked).
"""
import os
import subprocess
import sys


def _tool():
    here = os.path.dirname(os.path.abspath(__file__))
    for c in (os.path.join(here, "..", "nandtool.py"),                        # the bench host: beside benchctl
              os.path.join(here, "..", "..", "firmware", "tools", "nandtool.py")):   # the repository
        if os.path.isfile(c):
            return os.path.abspath(c)
    return None


def command(tool, action, port, args, run_dir):
    """The tool's command line for these recipe args (pure — the selftest checks it)."""
    cmd = [sys.executable, tool, action]
    if action == "backup":
        if str(args.get("arm", "")) == "1":
            cmd.append("--arm")
        if str(args.get("fonts", "")) == "1":
            cmd.append("--fonts")
        cmd += ["--out", str(args.get("out") or run_dir)]
    elif action == "arm":
        cmd += ["--image", str(args["image"])]
    cmd.append(port)
    return cmd


def run(ctx, args):
    import benchctl as B
    import benchlib as BL
    who = str(args.get("who", "")).lower()
    action = str(args.get("action", "status")).lower()
    if who not in ("tx", "rx") or action not in ("status", "backup", "arm", "fonts"):
        ctx.log("nandcli: who=tx|rx action=status|backup|arm|fonts"); return 1
    if action == "arm" and not args.get("image"):
        ctx.log("nandcli: action=arm needs image=<a verified nand_<serial>.bin>"); return 1
    tool = _tool()
    if tool is None:
        ctx.log("nandcli: nandtool.py not found beside benchctl or in firmware/tools — deploy it"); return 1
    sid = BL.tx_id() if who == "tx" else BL.rx_id()
    port = B.resolve(sid)
    if port is None:
        ctx.log("nandcli: %s is not enumerated — VOID" % sid); return 1
    cmd = command(tool, action, port, args, getattr(ctx, "dir", os.getcwd()))
    ctx.log("nandcli %s on %s: %s" % (sid, port, " ".join(os.path.basename(c) if c == tool else c for c in cmd[1:])))
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for line in p.stdout:
        ctx.log("  " + line.rstrip())
    rc = p.wait()
    ctx.log("nandcli: nandtool exit %d" % rc)
    return rc


def _selftest():
    t = "/x/nandtool.py"
    ok = True
    want = {
        ("status", ()): [t, "status", "P"],
        ("backup", (("arm", "1"), ("fonts", "1"))): [t, "backup", "--arm", "--fonts", "--out", "/run", "P"],
        ("backup", ()): [t, "backup", "--out", "/run", "P"],
        ("arm", (("image", "/i/nand_x.bin"),)): [t, "arm", "--image", "/i/nand_x.bin", "P"],
        ("fonts", ()): [t, "fonts", "P"],
    }
    for (action, kv), exp in want.items():
        got = command(t, action, "P", dict(kv), "/run")[1:]
        print("  %-8s %-40s -> %s" % (action, " ".join("%s=%s" % x for x in kv), "ok" if got == exp else "!! %s" % got))
        ok = ok and got == exp
    print("SELFTEST:", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(_selftest())
    print(__doc__)
