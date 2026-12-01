"""stockflash — flash a RAW (un-magic-tagged) image to whichever radio is HELD IN THE USB BOOTLOADER.

WHY (not the flash recipe's who=oracle path): that path probes only the FIRST GD32 port and verifies via
the iocap ring magic. With BOTH the oracle (a GD32 stock VCP, normal mode) and a target radio (GD32
bootloader) plugged in, it picks the wrong port; and a RAW stock image has no magic to verify. This recipe
probes EVERY GD32 port, flashes the ONE actually in update mode (flash_serial refuses any port that is not),
and verifies by re-enumeration (a GD32 VCP comes back) instead of a magic tag.

USE: put the target radio in UPDATE mode (hold PTT + top button at power-on, LED flashing red), then
  benchctl run stockflash bin=<path to the raw image on the bench host>
The bootloader is NEVER written (flash_serial guards BOOT_END=0x08004000). Codeplug + factory cal (NAND)
are preserved. To restore the monitor afterward: re-enter update mode + stockflash bin=<monitor.bin>, OR
flash who=<tx|rx> once the monitor is back. Nothing is keyed. PASS (exit 0) = the transfer finished; the
running image is NOT verified here (a raw stock image has no console to ask).
Args: bin=<path on the bench host>  model=D878UV  hw=V100  [who=tx|rx]
  who= names the radio. If it is a REMOTE radio (radios.json "remote") the bootloader is on THAT host's USB:
  flash_serial.py and the image are copied there and the same probe/flash runs there over the bench's ssh hop.
  Without who= (or for a local radio) it is the local path, unchanged. Either way: exactly ONE port in update
  mode or it refuses, and the bootloader region is never written.
"""
import os, glob, shlex, subprocess, time

# Flash-only: the target radio is INTENTIONALLY in the USB bootloader (not a monitor), so the
# monitor-health preflight does not apply. This recipe never keys the PA.
NO_PREFLIGHT = True
RX_REQUIRED = False


def _fs():
    """flash_serial.py in the bench directory (benchctl.HOME), where deploy.sh installs it."""
    import benchctl as B
    return os.path.join(B.HOME, "flash_serial.py")


def _gd32_ports():
    out = []
    for d in sorted(glob.glob("/dev/ttyACM*")):
        p = subprocess.run(["udevadm", "info", "-q", "property", "-n", d],
                           capture_output=True, text=True).stdout
        if "GD32Microelectronics" in p:
            out.append(d)
    return out


def _remote_host(args):
    """The ssh host whose USB holds the target, or None for the lab's own USB."""
    who = args.get("who")
    if not who:
        return None
    import benchctl as B, benchlib as BL
    sid = {"tx": B.TX_ID, "rx": B.RX_ID}.get(who)
    r = BL.remote_of(sid) if sid else None
    return r["host"] if r else None


def _run_remote(ctx, host, binp, model, hw):
    """The same probe + flash as the local path, executed on `host` (the remote host that holds the radio's USB)."""
    from mon_client import ssh_argv
    rbin = "fw_" + os.path.basename(binp)
    for src, dst in ((_fs(), "flash_serial.py"), (binp, rbin)):
        r = subprocess.run(["scp", "-q", "-o", "BatchMode=yes", "-o", "ConnectTimeout=15", src, "%s:%s" % (host, dst)],
                           capture_output=True, text=True, timeout=300)
        if r.returncode != 0:
            ctx.log("  copy %s -> %s failed: %s" % (os.path.basename(src), host, (r.stderr or "").strip()[:120]))
            return 1
    probe = ("import glob,subprocess as s\n"
             "for d in sorted(glob.glob('/dev/ttyACM*')):\n"
             "  u=s.run(['udevadm','info','-q','property','-n',d],capture_output=True,text=True).stdout\n"
             "  if 'GD32Microelectronics' not in u: continue\n"
             "  p=s.run(['python3','flash_serial.py','--probe',d],capture_output=True,text=True,timeout=60)\n"
             "  t=' '.join((p.stdout+p.stderr).split())\n"
             "  print('PORT',d,'BOOT' if ('handshake OK' in t and p.returncode==0) else 'APP')\n")
    # Note: ssh JOINS its argv into ONE remote shell line: a multi-line script must be shell-quoted as a single word,
    # or the remote shell mangles it and nothing prints ("0 ports" with the radio enumerated).
    r = subprocess.run(ssh_argv(host, connect_timeout=15) + ["python3 -c " + shlex.quote(probe)],
                       capture_output=True, text=True, timeout=180)
    rows = [l.split() for l in (r.stdout or "").splitlines() if l.startswith("PORT ")]
    if r.returncode != 0 or (r.stderr or "").strip():
        ctx.log("  remote probe rc=%s stderr: %s" % (r.returncode, " ".join((r.stderr or "").split())[:200]))
    ctx.log("stockflash @%s: GD32 ports = %s ; image %s (%d B)" % (host, [x[1] + ":" + x[2] for x in rows],
            os.path.basename(binp), os.path.getsize(binp)))
    boot = [x[1] for x in rows if x[2] == "BOOT"]
    if len(boot) != 1:
        ctx.log("  %d ports in UPDATE mode on %s — need exactly one (hold PTT + top button at power-on). Refusing." % (len(boot), host))
        return 1
    ctx.log("  ██ flashing %s to %s:%s (bootloader) — do NOT touch the radio ██" % (os.path.basename(binp), host, boot[0]))
    rc, out = ctx.procs.run(ssh_argv(host, connect_timeout=15) + [" ".join(shlex.quote(a) for a in
                            ["python3", "-u", "flash_serial.py", rbin, boot[0], "--model", model, "--hw", hw, "-y"])],
                            timeout=900, label="flash_serial remote")
    return _finish(ctx, binp, rc, out)


def run(ctx, args):
    binp = args.get("bin")
    model = args.get("model", "D878UV")
    hw = args.get("hw", "V100")
    if not binp or not os.path.exists(os.path.expanduser(binp)):
        ctx.log("stockflash: bin=<path on lab> required and must exist (%s)" % binp)
        return 1
    binp = os.path.expanduser(binp)
    host = _remote_host(args)
    if host:
        return _run_remote(ctx, host, binp, model, hw)
    ports = _gd32_ports()
    ctx.log("stockflash: GD32 ports = %s ; image %s (%d B)"
            % (ports, os.path.basename(binp), os.path.getsize(binp)))
    if not ports:
        ctx.log("  no GD32 port. Hold PTT + top button at power-on (LED red), then re-run.")
        return 1

    target = None
    for d in ports:
        pr = subprocess.run(["python3", _fs(), "--probe", d], capture_output=True, text=True, timeout=60)
        txt = " ".join(((pr.stdout or "") + (pr.stderr or "")).split())
        boot = ("handshake OK" in txt) and pr.returncode == 0
        ctx.log("  probe %s -> %s" % (d, "BOOTLOADER (update mode)" if boot else "normal/PC mode (skip)"))
        if boot and target is None:
            target = d
    if target is None:
        ctx.log("  no port is in UPDATE mode. Hold PTT + top button at power-on (LED red), then re-run.")
        return 1

    ctx.log("  ██ flashing %s to %s (bootloader) — do NOT touch the radio ██" % (os.path.basename(binp), target))
    rc, out = ctx.procs.run(["python3", "-u", _fs(), binp, target, "--model", model, "--hw", hw, "-y"],
                            timeout=900, label="flash_serial stock")
    return _finish(ctx, binp, rc, out)


def _finish(ctx, binp, rc, out):
    open(ctx.artifact("stockflash.log"), "w").write(out or "")
    if rc != 0:
        ctx.log("  flash_serial rc=%s — see stockflash.log" % rc)
        ctx.record(rx_required=False, action="stockflash", relayed=0, verified=False, note="flash rc=%s" % rc)
        return 1

    # The radio installs the image and reboots on its own after the transfer (the image runs ~50 s later with nobody
    # touching the radio): no PTT + PF1 power-on is needed. This recipe does NOT check that the image is running (a
    # raw stock image has no console to ask), so it says so and names the check: `con who=<tx|rx> cmd=id` for a
    # monitor image.
    finished = "finalize 0x18 -> ACK" in (out or "")     # flash_serial's own end-of-transfer ACK
    ctx.log("  TRANSFER COMPLETE — the radio installs the image and reboots on its own (no button needed).")
    ctx.log("  NOT verified running here: for a monitor image read `benchctl run con who=<tx|rx> cmd=id` once it is back.")
    ctx.record(rx_required=False, action="stockflash", relayed=1, verified=finished,
               note="transferred %s; running image not verified by this recipe" % os.path.basename(binp))
    return 0
