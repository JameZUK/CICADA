"""rescue — bring a bench radio back without the operator, from off USB (port, hub, host) or from a silent console.

Off USB: a dropped or switched-off port, a hub that stopped answering, a host whose USB failed. On USB: a console
that will not talk.

WHY IT RECOVERS USB (operator 2026-12-08: "Next time a radio drops, I want you to try and recover it without me. I have
not found a radio that has locked up any of the times I checked"). The radios do not lock up; their USB path does. The
lab's kernel log, 11 give-ups on one radio's hub port (2026-12-06..08): 7 came back by themselves in 14-89 s (the
firmware's USB re-present); 4 took 5.5 min to 2 h 35 min, each after the hub had stopped answering its own port requests
(`cannot reset / cannot disable (err = -110)`), and the kernel then tried nothing more. During one outage that port's
`disable` flag read 1 and 0 once the radio was back — but the kernel reads a port it cannot get a status from as 1 too,
so that says "off, or the hub not answering", not which. So the recovery is a LADDER on the host, cheapest and narrowest
first, each rung followed by a bounded watch for the radio itself:

  1. wait     SELF_WAIT_S for the radio to re-present itself (the 7-of-11 case; touches nothing)
  2. port     the radio's own hub port off and on (just on, if it reads off): a fresh enumeration of this radio only —
              useless when the hub itself has stopped answering, which is what rung 3 is for
  3. hub      `usbreset` the hub the radio hangs off — a reset from that hub's healthy upstream port, the one thing that
              clears a hub that no longer answers (its other devices drop and return with it)
  4. upper    the port that hub hangs off, off then on: the hub and everything below it enumerate from scratch
  A PORT rung (2, 4) runs only where that port's hub can SWITCH port power — per-port or ganged, as its hub descriptor
  says (`lsusb -v`). On a hub that cannot (this lab's xHCI root hub: "No power switching"), `disable`=1 only
  disconnects what is below the port, and `disable`=0 changes nothing on the wire, so the kernel sees no new connection
  and never enumerates it again: the rung would strand a healthy hub and every device on it (on the lab, the scope
  beside m3) until someone replugs it. Such a rung is skipped and said. Read 2026-12-08: m3's hub per-port, every hub
  on tx's and m2's path ganged, the root hub none.
  A radio on another host (the Pi): reboot that host — its USB is what fails (operator 2026-11-22); the radio runs on.

WHY IT PROBES THE CONSOLE (R-B7). A radio can enumerate perfectly and answer nothing to every tool, because every tool
asks the same way: mon_client.sync() sends `ping` and waits ONE SECOND for `pong`, ten times. A radio whose foreground
holds the bus in a long device operation cannot answer inside 1 s (holds of 3.8 s have been measured on a healthy
radio), so a slow-but-alive console is indistinguishable from a dead one. So, once a radio is on USB: no ping/pong gate,
a LONG read window, and the RAW BYTES of whatever arrives. Console commands are sent only as listed (newline, ping, id,
or cmd=); the probe never blind-fires recovery commands at a silent radio.

The verdict is only ever the radio itself — on USB (benchctl.resolve) and answering. A rung that RAN is not a recovery.
The teardown then proves every PA off, as for any run: that, not this recipe, is the safety claim.

Args: who=tx|rx|m<i>|all  [secs=<read window, default 45>]  [cmd=<what to send, default a bare newline>]  [drill=…]
  who=all: every bench radio — a missing one through the ladder, a present one asked `id` (the probe if it does not
  answer). rc=0 only when every radio is on USB and answered. A present radio is the non-firing case: nothing is reset.
  drill=port|hub|upper (one local radio): PROVE a rung on hardware, the way usbrepresent proves the firmware's half.
  port: switch the radio's own port off (off USB, as in an outage), confirm it vanished, then recover() — the full
  ladder, unchanged — must bring it back. hub / upper: run that rung's action on the present radio and
  require it back on USB within RUNG_WAIT_S (upper must re-enumerate it). A drill that does not make the radio vanish
  proves nothing and fails; a port drill on a hub that cannot switch power is refused, touching nothing (the guard).
Non-keying: console reads only; USB resets and a host reboot touch no RF.
"""
import os, re, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # _common, beside this recipe

RX_REQUIRED = False

# NO_PREFLIGHT is not optional for a recovery tool. benchctl's preflight reads `id` off every radio and refuses the
# run if it cannot parse a build stamp, which would gate this recipe on the health of the very radio it exists to
# rescue. The one operation that can fix a radio must not be blocked by the state of the firmware it is replacing
# (sctrecover carries the same flag). Teardown and the PA-safe checks still run: those are safety, not measurement
# hygiene.
NO_PREFLIGHT = True

SELF_WAIT_S = 150    # rung 1: the measured self re-presents came back 14-89 s after the kernel gave up
RUNG_WAIT_S = 60     # after each host-side rung
HOST_WAIT_S = 300    # after a host reboot (the Pi's radio was back in ~2 min on 2026-11-22)
SYS = "/sys/bus/usb/devices"
_USB_NAME = re.compile(r"^(\d+)-(\d+(?:\.\d+)*)$")


def usb_upstream(name):
    """'3-2.4' -> ('3-2', 4); '3-9.4.4.1' -> ('3-9.4.4', 1); '3-2' -> ('usb3', 2): the hub a USB device hangs off (a
    root hub is 'usb<bus>') and its port number there; None for anything else. Pure (--selftest)."""
    m = _USB_NAME.match(name or "")
    if not m:
        return None
    bus, path = m.group(1), m.group(2).split(".")
    if len(path) == 1:
        return "usb" + bus, int(path[0])
    return "%s-%s" % (bus, ".".join(path[:-1])), int(path[-1])


def port_disable_path(name):
    """The sysfs `disable` flag of the port that device `name` is plugged into (1 = switched off). Pure (--selftest)."""
    up = usb_upstream(name)
    if up is None:
        return None
    hub, n = up
    if hub.startswith("usb"):                              # a root hub's interface is named <bus>-0:1.0
        return "%s/%s/%s-0:1.0/%s-port%d/disable" % (SYS, hub, hub[3:], hub, n)
    return "%s/%s/%s:1.0/%s-port%d/disable" % (SYS, hub, hub, hub, n)


_SWITCHING = re.compile(r"\b(Ganged|Per-port|No) power switching", re.I)


def power_switching(text):
    """`lsusb -v` output for one hub -> 'per-port' | 'ganged' | 'none', or None when it says neither (an unread
    descriptor). Pure (--selftest)."""
    m = _SWITCHING.search(text or "")
    return {"ganged": "ganged", "per-port": "per-port", "no": "none"}[m.group(1).lower()] if m else None


def can_switch(kind):
    """May a port rung run on a hub of this kind? Only where the hub switches port power: 'none' — and an unread
    descriptor — would only disconnect what is below the port, for good (see the docstring). Pure (--selftest)."""
    return kind in ("per-port", "ganged")


def ladder(name):
    """The host-side rungs for a radio last seen on USB port `name`, narrowest first -> [(rung, target)]:
    ("port", name) its own port off/on; ("hub", hub) usbreset of the hub it hangs off; ("port", hub) that hub's own
    port off/on. A radio on a root port has no hub above it: its own port only. Pure (--selftest)."""
    up = usb_upstream(name)
    if up is None:
        return []
    hub = up[0]
    return [("port", name)] + ([] if hub.startswith("usb") else [("hub", hub), ("port", hub)])


def _watch(h, sid, secs, step=1.0):
    """The ONLY verdict: is the radio on USB again (h.present), within `secs`? -> its port or None."""
    t0 = h.now()
    while True:
        p = h.present(sid)
        if p:
            return p
        if h.now() - t0 >= secs:
            return None
        h.sleep(step)


def _port_cycle(h, path):
    """Switch a port back on: off first only when it reads on (a port the kernel left off is just switched on)."""
    if h.read(path) != "1":
        h.sudo(["tee", path], "1\n")
        h.sleep(2.0)
    return h.sudo(["tee", path], "0\n")


def recover(log, sid, h):
    """Bring radio `sid` back onto USB if it is not there -> its port, or None. Nothing is touched for a present radio."""
    port = h.present(sid)
    if port:
        return port
    r = h.remote(sid)
    step = 5.0 if r else 1.0
    log("  %s is not on USB — rung 1: waiting up to %d s for it to re-present itself" % (sid, SELF_WAIT_S))
    t0 = h.now()
    port = _watch(h, sid, SELF_WAIT_S, step)
    if port:
        log("  ✅ %s back by itself after %.0f s -> %s" % (sid, h.now() - t0, port))
        return port
    if r:
        log("  %s is on %s — rebooting that host (its USB is what fails; the radio keeps running)" % (sid, r["host"]))
        rc, out = h.reboot_host(r["host"])
        log("    reboot asked: rc=%s %s" % (rc, " ".join(out.split())[:120]))
        t0 = h.now()
        port = _watch(h, sid, HOST_WAIT_S, 5.0)
        log(("  ✅ %s back %.0f s after the host reboot -> %s" % (sid, h.now() - t0, port)) if port else
            ("  ⛔ %s still missing %d s after the host reboot" % (sid, HOST_WAIT_S)))
        return port
    name = h.known_port(sid)
    if not name or not ladder(name):
        log("  ⛔ %s: no remembered USB port (%r) — the host-side rungs need one; nothing reset" % (sid, name))
        return None
    for i, (rung, target) in enumerate(ladder(name), 2):
        if rung == "port":
            path, hub = port_disable_path(target), usb_upstream(target)[0]
            sw = h.switching(hub)
            if not can_switch(sw):
                log("  rung %d: skipped — %s's port is on %s, which reports %s power switching: off would only "
                    "disconnect what is below it, and on cannot bring that back" % (i, target, hub, sw or "UNREAD"))
                continue
            log("  rung %d: %s's port %s (%s: %s power switching) — disable reads %s, state %s; switching it back on"
                % (i, target, path, hub, sw, h.read(path), h.read(os.path.join(os.path.dirname(path), "state"))))
            rc, out = _port_cycle(h, path)
        else:
            node = h.devnode(target)
            log("  rung %d: usbreset hub %s (%s) — its other devices drop too: %s"
                % (i, target, node, ", ".join(h.children(target)) or "none"))
            rc, out = h.sudo(["usbreset", node], None) if node else (-1, "no device node")
        log("    rc=%s %s" % (rc, " ".join((out or "").split())[:120]))
        t0 = h.now()
        port = _watch(h, sid, RUNG_WAIT_S)
        if port:
            log("  ✅ %s back %.0f s after rung %d (%s %s) -> %s" % (sid, h.now() - t0, i, rung, target, port))
            return port
        log("    %s still missing %d s after rung %d" % (sid, RUNG_WAIT_S, i))
    log("  ⛔ %s: every rung tried, still not on USB — the operator's hands are needed (cable / power)" % sid)
    return None


def _devnum(h, name):
    return h.read("%s/%s/devnum" % (SYS, name))


def drill(log, sid, h, kind):
    """Provoke on a PRESENT local radio what rung `kind` exists for, then require it back -> 0 ok, 1 failed."""
    if not h.present(sid):
        log("  drill: %s is not on USB to begin with — a drill needs a present radio" % sid); return 1
    if h.remote(sid):
        log("  drill: %s is on another host — the host-reboot rung is not drilled here" % sid); return 1
    name = h.known_port(sid)
    up = usb_upstream(name)
    if up is None:
        log("  drill: no USB port known for %s (%r)" % (sid, name)); return 1
    hub, before = up[0], _devnum(h, name)
    if kind in ("hub", "upper") and hub.startswith("usb"):
        log("  drill %s: %s sits on a root port — there is no hub above it to drill" % (kind, sid)); return 1
    if kind in ("port", "upper"):
        on = hub if kind == "port" else usb_upstream(hub)[0]
        sw = h.switching(on)
        if not can_switch(sw):
            log("  drill %s: REFUSED, nothing touched — the port is on %s, which reports %s power switching: the ladder "
                "skips that rung, and switching it off would strand what is below it" % (kind, on, sw or "UNREAD"))
            return 1
        log("  drill %s: the port is on %s (%s power switching)" % (kind, on, sw))
    if kind == "port":
        path = port_disable_path(name)
        log("  drill port: switching %s's port OFF (%s) — off USB, as in an outage" % (sid, path))
        rc, out = h.sudo(["tee", path], "1\n")
        t0 = h.now()
        while h.present(sid) and h.now() - t0 < 15:
            h.sleep(1.0)
        if h.present(sid):
            log("  ⛔ drill port: %s still on USB 15 s after its port was switched off (rc=%s %s) — the drill proved "
                "nothing" % (sid, rc, " ".join((out or "").split())[:80]))
            h.sudo(["tee", path], "0\n")
            return 1
        log("  %s is off USB (port disable reads %s) — now the ladder, unchanged:" % (sid, h.read(path)))
        port = recover(log, sid, h)
        ok = bool(port) and h.read(path) == "0"
    elif kind in ("hub", "upper"):
        if kind == "hub":
            node = h.devnode(hub)
            log("  drill hub: usbreset %s (%s) — also drops: %s" % (hub, node, ", ".join(h.children(hub)) or "none"))
            rc, out = h.sudo(["usbreset", node], None) if node else (-1, "no device node")
        else:
            path = port_disable_path(hub)
            log("  drill upper: %s's own port off, then on (%s)" % (hub, path))
            rc, out = _port_cycle(h, path)
        log("    rc=%s %s" % (rc, " ".join((out or "").split())[:120]))
        h.sleep(3.0)
        port = _watch(h, sid, RUNG_WAIT_S)
        after = _devnum(h, name) if port else "-"
        log("    %s device number %s -> %s (%s)" % (sid, before, after,
                                                    "re-enumerated" if after != before else "kept — it never dropped"))
        ok = bool(port) and (kind == "hub" or after != before)
    else:
        log("  drill=%r: one of port, hub, upper" % kind); return 1
    log(("  ✅ drill %s: %s back on USB -> %s" % (kind, sid, port)) if ok else
        ("  ⛔ drill %s: %s NOT recovered as the rung requires" % (kind, sid)))
    return 0 if ok else 1


class Host:
    """Every effect recover() has, in one place, so --selftest replaces it whole."""
    def __init__(self, B):
        self.B = B
    def present(self, sid):
        return self.B.resolve(sid)
    def known_port(self, sid):
        import benchlib as BL
        return BL.known_radio_port(sid)
    def remote(self, sid):
        import benchlib as BL
        return BL.remote_of(sid)
    def read(self, path):
        try:
            with open(path) as f:
                return f.read().strip()
        except OSError as e:
            return "unreadable(%s)" % e.strerror
    def devnode(self, name):
        try:
            return "%03d/%03d" % (int(self.read("%s/%s/busnum" % (SYS, name))), int(self.read("%s/%s/devnum" % (SYS, name))))
        except ValueError:
            return None
    def switching(self, hub):
        node = self.devnode(hub)
        if not node:
            return None
        return power_switching(self.sudo(["lsusb", "-v", "-s", node.replace("/", ":")], None)[1])
    def children(self, hub):
        import glob
        out = []
        for d in sorted(glob.glob("%s/%s.*" % (SYS, hub))):
            if ":" not in os.path.basename(d):
                out.append("%s %s %s" % (os.path.basename(d), self.read(d + "/product"), self.read(d + "/serial")))
        return out
    def sudo(self, argv, stdin):
        try:
            p = subprocess.run(["sudo", "-n"] + argv, input=stdin, capture_output=True, text=True, timeout=60)
            return p.returncode, p.stdout + p.stderr
        except Exception as e:
            return -1, str(e)
    def reboot_host(self, host):
        from mon_client import ssh_argv
        try:
            p = subprocess.run(["ssh", "-o", "ControlPath=none", "-o", "ConnectTimeout=10", "-o", "BatchMode=yes", host,
                                "sudo -n systemctl reboot"], capture_output=True, text=True, timeout=60)
            rc, out = p.returncode, p.stdout + p.stderr
        except Exception as e:
            rc, out = -1, str(e)
        # the shared ssh master to that host is now dead: close it, or the next open waits on it
        cp = [a for a in ssh_argv(host) if a.startswith("ControlPath=")]
        try:
            subprocess.run(["ssh", "-O", "exit", "-o", cp[0], host], capture_output=True, timeout=20)
        except Exception:
            pass
        return rc, out
    now = staticmethod(time.time)
    sleep = staticmethod(time.sleep)


def _probe(ctx, B, sid, secs, extra=None):
    """The sync-free console probe (R-B7) through the SHARED benchctl helper -> what it said, or ""."""
    attempts = [("", "a bare newline — just show me a prompt"), ("ping", "ping, unsynced"), ("id", "id, unsynced")]
    if extra:
        attempts.insert(0, (extra, "operator-supplied"))
    for what, why in attempts:
        ctx.log("  -> sending %-6r (%s)" % (what or "\n", why))
        r = B.mon_raw(sid, what, read_secs=secs)
        printable = " ".join(x.strip() for x in r.replace("\r", "\n").split("\n") if x.strip())
        if printable and "SYNC FAILED" not in printable:
            ctx.log("    ANSWERED: %s" % printable[:300])
            ctx.log("    raw hex: %s" % r.encode("utf-8", "replace")[:64].hex(" "))
            return printable
        ctx.log("    silence (%d byte(s))" % len(r))
    return ""


def _has_stamp(text):
    """A reply to `id` carries a `build <stamp>` line (the preflight reads the same line)."""
    return any(ln.strip().startswith("build ") for ln in (text or "").replace("\r", "\n").split("\n"))


def run(ctx, args):
    import benchctl as B
    import _common as C
    who = args.get("who", "rx")
    secs = float(args.get("secs", "45"))
    h = Host(B)
    if who == "all":
        bad = []
        for tag, sid in B.bench_ids():
            ctx.log("── %s (%s) ──" % (tag, sid))
            port = recover(ctx.log, sid, h)
            if port is None:
                bad.append(tag); continue
            r = B.mon_raw(sid, "id", read_secs=8)
            if _has_stamp(r):
                ctx.log("  ✅ %s on %s answers: %s" % (tag, port, [l.strip() for l in r.splitlines() if l.strip().startswith("build ")][0]))
                continue
            ctx.log("  %s on %s did not answer `id` — the sync-free probe" % (tag, port))
            if not _probe(ctx, B, sid, secs):
                bad.append(tag)
        ctx.log("-- DONE: %s --" % ("every radio on USB and answering" if not bad else "NOT RECOVERED: " + " ".join(bad)))
        return 1 if bad else 0

    sid = C.by_tag(who)
    if sid is None:
        ctx.log("rescue: who=%r is not a bench radio — one of all %s" % (who, " ".join(t for t, _ in B.bench_ids())))
        return 1
    # a drill is followed by the full recovery WHATEVER its verdict: a drill must never leave a radio off USB
    drilled = drill(ctx.log, sid, h, args["drill"]) if args.get("drill") else 0
    port = recover(ctx.log, sid, h)
    if port is None:
        ctx.log("  %s is not on USB — nothing to probe." % sid)
        return 1

    ctx.log("rescue: %s on %s — sync-free probe, %.0f s window per attempt." % (sid, port, secs))
    ctx.log("  (every other tool gates on a 1 s ping/pong; a console that is merely SLOW looks dead to it)")
    got = _probe(ctx, B, sid, secs, args.get("cmd"))
    ctx.log("-- DONE --")
    if drilled:
        ctx.log("  ⛔ the drill FAILED (above); the radio is %s" % ("back and answering" if got else "back on USB but silent"))
        return 1
    if got:
        ctx.log("  ✅ THE CONSOLE IS ALIVE — it was only too slow for the 1 s sync gate. Recovery is "
                "possible over the wire: re-run with cmd=… , or flash it.")
        return 0
    ctx.log("  ⛔ genuinely silent across the sync-free attempts of %.0f s each. The MCU runs (USB "
            "enumerates and stays up) but the foreground never services the console." % secs)
    ctx.log("     That is consistent with the boot path blocking on a device. An MCU reset does NOT "
            "reset the SCT or the AT1846S, which is why the watchdog resets it has already taken did "
            "not help — only a POWER CYCLE clears that.")
    return 1


# ───────────────────────────── --selftest: the ladder on a simulated USB tree ─────────────────────────────
class _Fake:
    """A radio off USB on a simulated host. `fix(act)` says which host action brings it back (None: none does);
    `self_back` the seconds after which it re-presents by itself; `remote` makes it another host's radio."""
    def __init__(self, known="3-2.4", fix=None, self_back=None, remote=None, disabled="1", up=False, drop=None, own=None,
                 sw=None):
        self.t, self.acts, self.up, self.dev = 0.0, [], up, 7
        # each hub's power switching as the lab read it 2026-12-08, unless a check says otherwise
        self.sw = dict({"3-2": "per-port", "usb3": "none", "3-9.4.4": "ganged", "3-9.4": "ganged"}, **(sw or {}))
        self.known, self.fix, self.self_back, self.rem, self.drop = known, fix, self_back, remote, drop
        # each port's `disable` flag: the radio's own port starts as `disabled`; every port above it is on ("0")
        self.dis = {own or SYS + "/3-2/3-2:1.0/3-2-port4/disable": disabled}
    def present(self, sid):
        if self.self_back is not None and self.t >= self.self_back:
            self.up = True
        return "/dev/ttyACM9" if self.up else None
    def known_port(self, sid): return self.known
    def remote(self, sid): return self.rem
    def read(self, path):
        if path.endswith("/disable"):
            return self.dis.get(path, "0")
        return str(self.dev) if path.endswith("/devnum") else "x"
    def devnode(self, name): return {"3-2": "003/085", "3-9.4.4": "003/012"}.get(name)
    def switching(self, hub): return self.sw.get(hub)
    def children(self, hub): return ["%s.1 scope" % hub]
    def _did(self, act):
        self.acts.append(act)
        if act[0] == "tee" and act[1].endswith("/disable"):
            self.dis[act[1]] = act[2].strip()
        if self.drop and self.drop(act):
            self.up = False
        if self.fix and self.fix(act):
            self.up, self.dev = True, self.dev + 1
    def sudo(self, argv, stdin):
        self._did((argv[0], argv[-1], stdin)); return 0, ""
    def reboot_host(self, host):
        self._did(("reboot", host, None)); return 255, "Connection closed"
    def now(self): return self.t
    def sleep(self, s): self.t += s


def _checks():
    """Every property the ladder must have -> [failure]. Module globals are looked up at call time, so a mutant planted
    in them is what these checks run."""
    bad = []
    P4 = SYS + "/3-2/3-2:1.0/3-2-port4/disable"
    ROOT2 = SYS + "/usb3/3-0:1.0/usb3-port2/disable"
    g = globals()
    if g["usb_upstream"]("3-9.4.4.1") != ("3-9.4.4", 1) or g["usb_upstream"]("3-2") != ("usb3", 2) \
            or g["usb_upstream"]("3-2.4") != ("3-2", 4) or g["usb_upstream"]("ttyACM0") is not None:
        bad.append("usb_upstream: %r %r" % (g["usb_upstream"]("3-9.4.4.1"), g["usb_upstream"]("3-2")))
    if g["port_disable_path"]("3-2.4") != P4 or g["port_disable_path"]("3-2") != ROOT2 \
            or g["port_disable_path"]("3-9.4.4.1") != SYS + "/3-9.4.4/3-9.4.4:1.0/3-9.4.4-port1/disable":
        bad.append("port_disable_path: %r %r" % (g["port_disable_path"]("3-2.4"), g["port_disable_path"]("3-2")))
    if g["ladder"]("3-2.4") != [("port", "3-2.4"), ("hub", "3-2"), ("port", "3-2")] or g["ladder"]("3-1") != [("port", "3-1")]:
        bad.append("ladder: %r / root port %r" % (g["ladder"]("3-2.4"), g["ladder"]("3-1")))
    rec = g["recover"]
    logs = []
    # 1. present: the non-firing case touches nothing
    f = _Fake(up=True)
    if rec(logs.append, "S", f) != "/dev/ttyACM9" or f.acts or f.t:
        bad.append("present radio: acts=%r t=%r" % (f.acts, f.t))
    # 2. back by itself inside rung 1: no host action at all
    f = _Fake(self_back=40)
    if rec(logs.append, "S", f) is None or f.acts:
        bad.append("self re-present: acts=%r" % f.acts)
    # 3. the kernel left the port switched off: rung 2 switches it ON (one write of 0), nothing wider is reset
    f = _Fake(fix=lambda a: a == ("tee", P4, "0\n"))
    if rec(logs.append, "S", f) is None or f.acts != [("tee", P4, "0\n")]:
        bad.append("port off: acts=%r" % f.acts)
    if f.t < SELF_WAIT_S:
        bad.append("port off: rung 2 ran before rung 1's wait was out (t=%r)" % f.t)
    # 3b. a port that reads ON but holds nothing is cycled: off, then on
    f = _Fake(disabled="0", fix=lambda a: a == ("tee", P4, "0\n"))
    if rec(logs.append, "S", f) is None or f.acts != [("tee", P4, "1\n"), ("tee", P4, "0\n")]:
        bad.append("port on but empty: acts=%r" % f.acts)
    # 4. a hub that stopped answering: the usbreset of THAT hub brings it back, and nothing above it is touched
    f = _Fake(fix=lambda a: a[0] == "usbreset" and a[1] == "003/085")
    if rec(logs.append, "S", f) is None or f.acts != [("tee", P4, "0\n"), ("usbreset", "003/085", None)]:
        bad.append("wedged hub: acts=%r" % f.acts)
    # 5. never back: every rung in order, and the verdict is None (a rung that RAN is not a recovery) — where the hub
    #    above can switch port power, rung 4 runs; where it cannot (the lab's root hub), rung 4 is skipped, untouched
    f = _Fake(sw={"usb3": "per-port"})
    if rec(logs.append, "S", f) is not None or f.acts != [("tee", P4, "0\n"), ("usbreset", "003/085", None),
                                                          ("tee", ROOT2, "1\n"), ("tee", ROOT2, "0\n")]:
        bad.append("never back: acts=%r" % f.acts)
    f = _Fake()
    if rec(logs.append, "S", f) is not None or f.acts != [("tee", P4, "0\n"), ("usbreset", "003/085", None)]:
        bad.append("never back, root hub cannot switch: acts=%r" % f.acts)
    # 5b. a hub whose descriptor could not be read, or that cannot switch: its port rung is skipped too
    for kind in (None, "none"):
        f = _Fake(sw={"3-2": kind, "usb3": "per-port"}, fix=lambda a: a[0] == "usbreset")
        if rec(logs.append, "S", f) is None or f.acts != [("usbreset", "003/085", None)]:
            bad.append("hub switching %r: acts=%r" % (kind, f.acts))
    # 6. a radio on a root port: its own port only — there is no hub of its own to reset — and only if it can switch
    f = _Fake(known="3-1", own=SYS + "/usb3/3-0:1.0/usb3-port1/disable", sw={"usb3": "per-port"})
    rec(logs.append, "S", f)
    if f.acts != [("tee", SYS + "/usb3/3-0:1.0/usb3-port1/disable", "0\n")]:
        bad.append("root port: acts=%r" % f.acts)
    f = _Fake(known="3-1", own=SYS + "/usb3/3-0:1.0/usb3-port1/disable")
    if rec(logs.append, "S", f) is not None or f.acts:
        bad.append("root port that cannot switch: acts=%r" % f.acts)
    # 7. another host's radio: that host is rebooted, the bench host's USB is never touched
    f = _Fake(remote={"host": "pi"}, fix=lambda a: a[0] == "reboot")
    if rec(logs.append, "S", f) is None or f.acts != [("reboot", "pi", None)]:
        bad.append("remote: acts=%r" % f.acts)
    # 8. no remembered port: nothing is reset blind
    f = _Fake(known=None)
    if rec(logs.append, "S", f) is not None or f.acts:
        bad.append("unknown port: acts=%r" % f.acts)
    # 9. drill port: the port goes OFF, the radio vanishes, the UNCHANGED ladder switches it back on
    f = _Fake(up=True, disabled="0", drop=lambda a: a == ("tee", P4, "1\n"), fix=lambda a: a == ("tee", P4, "0\n"))
    if g["drill"](logs.append, "S", f, "port") != 0 or f.acts != [("tee", P4, "1\n"), ("tee", P4, "0\n")]:
        bad.append("drill port: acts=%r" % f.acts)
    # 10. a drill whose switch-off does not take proves nothing: it FAILS (and switches the port back on)
    f = _Fake(up=True, disabled="0")
    if g["drill"](logs.append, "S", f, "port") != 1:
        bad.append("drill port that never dropped the radio passed")
    # 11. drill upper must see the radio RE-ENUMERATED (a new device number), not merely still there
    f = _Fake(up=True, disabled="0", sw={"usb3": "per-port"})
    if g["drill"](logs.append, "S", f, "upper") != 1:
        bad.append("drill upper passed on a radio that never re-enumerated")
    f = _Fake(up=True, disabled="0", sw={"usb3": "per-port"}, fix=lambda a: a == ("tee", ROOT2, "0\n"))
    if g["drill"](logs.append, "S", f, "upper") != 0 or f.acts != [("tee", ROOT2, "1\n"), ("tee", ROOT2, "0\n")]:
        bad.append("drill upper: acts=%r" % f.acts)
    # 12. the guard on the drills: a port that cannot switch power is REFUSED with nothing touched (the lab's m3 upper)
    for kind, sw in (("upper", None), ("port", {"3-2": "none"})):
        f = _Fake(up=True, disabled="0", sw=sw)
        if g["drill"](logs.append, "S", f, kind) != 1 or f.acts:
            bad.append("drill %s on a port that cannot switch: acts=%r" % (kind, f.acts))
    for kind in ("hub", "upper"):                                  # a root-port radio has no hub above it to drill
        f = _Fake(known="3-1", up=True, disabled="0", sw={"usb3": "per-port"})
        if g["drill"](logs.append, "S", f, kind) != 1 or f.acts:
            bad.append("drill %s on a root-port radio: acts=%r" % (kind, f.acts))
    # 13. the descriptor reading, on lsusb's own lines
    for text, want in (("  wHubCharacteristic 0x00e9\n    Per-port power switching\n", "per-port"),
                       ("    Ganged power switching\n", "ganged"), ("    No power switching (usb 1.0)\n", "none"),
                       ("Couldn't open device, some information will be missing\n", None), ("", None)):
        if g["power_switching"](text) != want:
            bad.append("power_switching(%r) = %r, want %r" % (text[:30], g["power_switching"](text), want))
    if not _has_stamp("id\r\nbuild d58916d4 2026-12-07\r\n") or _has_stamp("!! SYNC FAILED") or _has_stamp(""):
        bad.append("_has_stamp")
    return bad


def _selftest():
    bad = _checks()
    g = globals()
    mutants = [
        ("upstream strips the FIRST hop", "usb_upstream",
         lambda n: (lambda m: m and ("%s-%s" % (m.group(1), ".".join(m.group(2).split(".")[1:])) if "." in m.group(2)
                                     else "usb" + m.group(1), int(m.group(2).split(".")[0])))(_USB_NAME.match(n or ""))),
        ("root port named on the hub's own interface", "port_disable_path",
         lambda n: (SYS + "/usb3/usb3:1.0/usb3-port2/disable") if n == "3-2" else _orig["port_disable_path"](n)),
        ("ladder without the hub reset", "ladder", lambda n: [r for r in _orig["ladder"](n) if r[0] != "hub"]),
        ("a rung that ran counts as back", "_watch", lambda h, sid, secs, step=1.0: h.present(sid) or (h.acts and "/dev/x")),
        ("port switched off, never back on", "_port_cycle", lambda h, path: h.sudo(["tee", path], "1\n")),
        ("every device-number read looks new (re-enumeration assumed)", "_devnum",
         lambda h, name, _c=__import__("itertools").count(): str(next(_c))),
        ("the power-switching guard ignored", "can_switch", lambda kind: True),
        ("an unread descriptor taken as switchable", "can_switch", lambda kind: kind != "none"),
        ("'No power switching' read as switching", "power_switching",
         lambda text: None if not text or "switching" not in text else "ganged"),
    ]
    _orig = {k: g[k] for _, k, _ in mutants}
    for why, name, fn in mutants:
        g[name] = fn
        try:
            caught = bool(_checks())
        except Exception:
            caught = True
        finally:
            g[name] = _orig[name]
        if not caught:
            bad.append("MUTANT NOT CAUGHT: %s" % why)
    print("rescue selftest:", "PASSED (%d mutants caught)" % len(mutants) if not bad else "FAILED %s" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(_selftest() if "--selftest" in sys.argv else 0)
