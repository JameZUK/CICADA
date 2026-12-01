#!/usr/bin/env python3
"""bootcheck — does the built image actually BOOT? Runs monitor.elf in Renode and asserts it
reaches the console idle loop.

WHY THIS EXISTS. Every other gate in this repo checks SOURCE. This one RUNS the built image, which
is the only way to catch a firmware that compiles, links, flashes — and never comes up.

VALIDATED BOTH WAYS, and one result is negative. Do not overstate what this catches:
  CATCHES a real boot hang. An infinite loop injected at the top of SystemInit fails the check
     ("never reached the console idle loop", stuck at 0x080048CC).
  DOES **NOT** catch a USB brick. A build that reaches the console loop fine but never enumerates (flashed to two
     radios, neither enumerated again) PASSES this check: there is no USB model here. Said plainly so nobody mistakes
     a green run for "safe to flash".

WHAT IT ASSERTS, EXACTLY ONE THING: starting from the app vector table, the firmware completes
startup + SystemInit + init and reaches `wait_key`/`repl` — the console idle loop — within a bounded
simulated time. Not reaching it means a hard fault, a hang, or an init path that never returns.
Note: `wait_key` is reached from the console THREAD, so a hang in an unreached branch of main() does not fail this
check (an injection there passes; aim it at SystemInit). The assertion is "the console thread runs", not "every line of
main executed".

Note: WHAT IT DOES **NOT** ASSERT, and must never be extended to. There is no SCT, no AT1846S, no codec,
no USB device model. It cannot tell you the radio will transmit, receive, or enumerate — only that
the image is not dead on arrival. A modelled peripheral can only encode what is already believed, and the findings that
matter come from hardware CONTRADICTING a belief. Keep it bounded.

Note: NOT A BUILD GATE (yet), for the same reason `wirecheck` is not: it needs an external resource
(docker + the Renode image). A gate that silently skips when its resource is missing is worse than
no gate — it reads as coverage. Run it explicitly: `make bootcheck BENCH=1`.
"""
import os, re, shutil, subprocess, sys
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
# --root <dir> runs the check against ANOTHER checkout (a worktree at an older commit, say) — how this tool was
# validated against the USB-brick build.
if "--root" in sys.argv:
    ROOT = os.path.abspath(sys.argv[sys.argv.index("--root") + 1])
import private_ref   # the emulator platform description is not distributed

MON  = fwsrc.MON
EMU  = private_ref.path("emu")     # THIS checkout's platform, also under --root
IMAGE = "antmicro/renode:latest"
RUN_SECONDS = "2"          # simulated seconds; boot+init is milliseconds of simulated time


def sym(elf, name):
    out = subprocess.run(["arm-none-eabi-nm", elf], capture_output=True, text=True).stdout
    for ln in out.splitlines():
        p = ln.split()
        if len(p) == 3 and p[2] == name:
            return int(p[0], 16)
    return None


def main():
    private_ref.need(EMU, "the emulator's platform description")
    elf = fwsrc.path("monitor.elf")
    binf = fwsrc.path("monitor.bin")
    for f in (elf, binf):
        if not os.path.exists(f):
            print("bootcheck: %s missing — build the monitor first" % os.path.basename(f)); return 1
    if not shutil.which("docker"):
        print("bootcheck: docker not found. Renode runs from the %s image; install docker or run "
              "Renode natively. NOT treating this as a pass." % IMAGE); return 2
    have = subprocess.run(["docker", "image", "inspect", IMAGE], capture_output=True)
    if have.returncode != 0:
        print("bootcheck: image %s not present. Fetch it once with:\n    docker pull %s" % (IMAGE, IMAGE))
        return 2

    d = open(binf, "rb").read()
    sp = int.from_bytes(d[0:4], "little")
    pc = int.from_bytes(d[4:8], "little")
    targets = {n: sym(elf, n) for n in ("wait_key", "repl")}
    targets = {n: a for n, a in targets.items() if a}
    if not targets:
        print("bootcheck: neither `wait_key` nor `repl` is in the image — the liveness target is gone. "
              "Update this check deliberately rather than dropping the assertion."); return 1

    plat = os.path.join(EMU, "gd32f303.repl")     # platform always comes from THIS checkout
    resc = ["using sysbus", 'mach create "gd32"',
            "machine LoadPlatformDescription @/e/gd32f303.repl",
            "sysbus LoadELF @/w/firmware/monitor/monitor.elf",
            "cpu VectorTableOffset 0x08004000",
            "cpu SP 0x%08X" % sp, "cpu PC 0x%08X" % pc]
    for n, a in sorted(targets.items()):
        resc.append('cpu AddHook 0x%08X "cpu.Log(LogLevel.Error, \'BOOTCHECK_REACHED %s\')"' % (a, n))
    resc += ['emulation RunFor "%s"' % RUN_SECONDS, 'echo "BOOTCHECK_FINAL_PC:"', "cpu PC", "quit"]
    path = os.path.join(EMU, ".bootcheck.resc")
    open(path, "w").write("\n".join(resc) + "\n")

    cmd = ["docker", "run", "--rm", "-v", "%s:/w" % ROOT, "-v", "%s:/e" % EMU, "-w", "/w", IMAGE,
           "renode", "--disable-xwt", "--console", "-e", "include @/e/.bootcheck.resc"]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    out = r.stdout + r.stderr
    os.remove(path)

    reached = sorted(set(re.findall(r"BOOTCHECK_REACHED (\w+)", out)))
    m = re.search(r"BOOTCHECK_FINAL_PC:\s*\n?\s*(0x[0-9a-fA-F]+)", out)
    final_pc = m.group(1) if m else "?"
    faults = [l.strip() for l in out.splitlines()
              if re.search(r"HardFault|escalat|CPU abort|Unhandled|aborted", l, re.I)]

    if reached:
        print("bootcheck: BOOT OK — reached %s (SP=0x%08X PC=0x%08X, %ss simulated, final PC %s)"
              % ("+".join(reached), sp, pc, RUN_SECONDS, final_pc))
        if faults:
            print("  note: %d fault-ish log line(s) seen before/after; not fatal but worth a look:" % len(faults))
            for l in faults[:3]: print("    " + l[:150])
        return 0

    print("bootcheck FAILED: the image never reached the console idle loop (%s)."
          % ", ".join(sorted(targets)))
    print("  start SP=0x%08X PC=0x%08X, ran %ss simulated, final PC %s" % (sp, pc, RUN_SECONDS, final_pc))
    print("  The image builds and links but does not come up. Do NOT flash it.")
    for l in faults[:6]: print("    " + l[:150])
    if not faults:
        tail = [l for l in out.splitlines() if l.strip()][-8:]
        print("  last emulator output:")
        for l in tail: print("    " + l[:150])
    return 1


if __name__ == "__main__":
    sys.exit(main())
