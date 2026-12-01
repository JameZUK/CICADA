"""chancap — comprehensive STREAMING capture of stock channel changes (analog<->DMR) + key-ups.

Captures ALL IO from the oracle (the GD32 VCP radio running stock + the iocap STREAM=1 firmware): every
HPI/SCT field, AT1846S register read/write, GPIO edge, and codec (0x40) relay, streamed continuously (no
ring freeze) while a person switches the oracle between an analog channel and a DMR channel and keys
up on each. Purpose (DMR-TX 2-pt-mod eye investigation): see whether stock RECONFIGURES the codec
DAC-output path (P0_R63 stereo power/routing, P1_R14/15 DAC->LOL/LOR routing, P0_R65/66 DAC volume) when
entering a DMR channel: the one place a "codec level we don't set" would appear. The raw + decode are
kept in the run dir for later analysis.

The recipe itself NEVER keys anything in this mode: the oracle's PTT is pressed by hand. Charter: plain analog/DMR
on 70 cm is fine for a licensed operator; encrypted/hopping must go to a dummy load (the oracle keys
whatever its channel is, so use plain channels).

FLOW: starts the stream, SELF-TESTS that records are flowing (idle stock still polls the AT1846S), then
prompts. Watch the run.log live. Suggested sequence within the window:
  analog ch -> key ~2s -> DMR ch -> key ~2s -> analog ch -> key ~2s -> DMR ch -> key ~2s ...
Do several round-trips; each analog<->DMR transition is a mode change worth seeing.

Args: secs=300 (capture window)  arm=15 (stream settle before the self-test)
No one needed: run with go=0 to ONLY self-test the stream (verify the oracle streams; no prompt, short).

who=tx|rx|both — the same capture from OUR MONITOR radios (their `rf tape stream`, read by iocap_stream.py --monitor:
the same 40-byte record, so the decode and iodiff are shared). reset=1 soft-resets each radio first and starts its
stream as soon as it re-enumerates, so the capture covers the state FROM BOOT: the one window no preflighted recipe can
see (every preflight re-inits the SCT/RF). This recipe has NO_PREFLIGHT for those args and keys nothing; the radios
are used by hand. Outputs per radio: mon_<id>.raw + mon_<id>.txt (iocap_decode --flat) + mon_<id>_stream.log (the
device's own LOST/gap counts).
  who=both reset=1 secs=900      — both radios from boot, 15 min, while someone talks
  rdfilt=1 (default) drops the AT1846S status-poll READS (0x1c/0x21/0x0d) so the reader keeps up; rdfilt=0 keeps them

air=<secs> (10..120) — record the AIR with the HackRF while the radios are keyed by hand, then decode every CLEAR
voice call to its own WAV (gr_demod -> dsd-fme -P into <run>/calls/). dsd-fme is a stateless receiver, so the WAVs are
what the TRANSMITTER aired, whatever state a receiving radio is in. No monitor is touched (radios may be unplugged).
After the WAVs, run.log gets one `frames (mbelib-neo):` line per call (`ambe_resynth.py frames`): which frames
mbelib-neo treated as lost / tone / repeated; the classic-mbelib WAVs play those silently. Report only.
  air=90 [freq=440000] [lna= vga=] [gain_for=<radio id>]
  keys=N key=tx|rx [hold=5000] — the recipe itself presses that radio's front-panel PTT (`ptt sim`) N times inside the
  recording (KEYS THE PA; clear, dummy-load bench): the instrument's self-check and a key-1/key-2 pair with no human.
  This mode DOES drive a monitor, so it runs the full preflight; without keys= the air mode touches none.
  reset=1 [boot_wait=60] — soft-reset the keying radio first (key 1 = first key after a restart); after each key the
  sender's tx-relay line from `dmr2 stat` is logged (the relay phase of key 1 vs key 2).
  vtone=<hz> is RETIRED and refused. A `ptt sim` over runs ON THE CONSOLE THREAD (main.c wait_key -> radio_over), whose
  loop eats console bytes (io_abort_requested), so mon_client's sync pings go unanswered until the over ENDS and a
  `sct vtone` "~1 s into each press" is really sent afterwards, to an idle SCT: nothing is known about VOCODER_TONE
  mid-call from it. A mid-over tone needs a firmware-side arm, not a console command.
  sine=<hz> is REFUSED: no audio goes into or out of a radio on the USB cable. The cable shares the radio's accessory
  connector with the microphone and speaker, so a sound played at a cabled radio never reaches its mic path. Audio
  questions are answered with the firmware's own instruments (the vocoder's frames, the wire tape, codec register
  reads, the HackRF + dsd-fme decode this mode makes); a listening test is by ear, with the cable unplugged.
"""
import os, re, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))   # the harness: recipes/ sits in it

RECSZ = 40
RX_REQUIRED = False
# The monitor capture must see the radios' OWN state: a preflight re-inits the SCT/RF (rf full + sct boot) and pauses
# background time sync, exactly what the capture exists to observe. The oracle mode keeps its preflight.
# EXCEPT keys=N: that mode presses a radio's PTT itself (`ptt sim`, KEYS THE PA), and without the preflight it would run
# with no SCT check (R-B6), no time-sync pause (a background over could key inside the recording), no FH clear and no
# fault baseline. A keying run gets the full preflight; its reset=1 then puts the rebooted radio back on the bench
# channel, as the preflight does. A sine= run is refused before anything starts (run()), so it needs no preflight.
NO_PREFLIGHT = lambda args: bool(args.get("sine")) or (
    (args.get("who", "oracle") != "oracle" or bool(args.get("air"))) and not args.get("keys"))


def _lab(*p):
    """<the bench directory>/<p> (benchctl.HOME, the site's lab.dir): deploy.sh installs the iocap tools there."""
    import benchctl as BC
    return os.path.join(BC.HOME, *p)


def oracle_port():
    """The oracle is the GD32 VCP (stock's own USB stack); the monitors are STM VCPs. By descriptor,
    never by path (paths renumber on re-enumeration)."""
    import glob
    for d in sorted(glob.glob("/dev/ttyACM*")):
        p = subprocess.run(["udevadm", "info", "-q", "property", "-n", d],
                           capture_output=True, text=True).stdout
        if "ID_VENDOR=GD32Microelectronics" in p:
            return d
    return None


def _reset(ctx, sid, keep_fh):
    """Soft-reset `sid` and wait until it has REALLY rebooted — through the shared reboot (_common.reboot). keep_fh=True for
    the un-preflighted monitor capture (the radio keeps its own boot state, which is what it exists to see); False after a
    preflight (keys=N), which had put the radio on the bench channel the HackRF records. A raw pyserial `reset` + "the
    port came back" would skip benchctl's save of the fault ring before a wipe (so teardown reads the reset as a
    phantom mid-run reboot) and accept a radio that IGNORED the reset."""
    import _common as C
    import benchctl as BC
    try:
        C.reboot(sid, ctx, keep_fh=keep_fh)
        return True
    except BC.BenchError as e:
        ctx.log("  ⛔ reset=1: %s" % e)
        return False


def run_monitors(ctx, args):
    """Stream OUR monitor radios' I/O capture (see the module docstring)."""
    import benchlib as B
    import serial as pyserial
    who = args.get("who")
    secs = int(args.get("secs", "300"))
    ids = {"tx": [B.tx_id()], "rx": [B.rx_id()], "both": [B.tx_id(), B.rx_id()]}.get(who)
    if not ids:
        ctx.log("chancap: who= must be oracle|tx|rx|both"); return 1
    ports = {}
    for sid in ids:
        p = B.port_of(sid)
        if p is None or p.startswith("ssh:"):
            ctx.log("  ⛔ %s not on a local port (%s) — this capture needs the radio's own USB here" % (sid, p)); return 1
        if args.get("reset", "0") != "0":
            if not _reset(ctx, sid, keep_fh=True):
                return 1
            p = B.port_of(sid)
        ports[sid] = p
    # rdfilt (default 1): drop the AT1846S status POLLS (0x1c/0x21/0x0d reads, ~all of an idle stream) so the USB
    # reader keeps up: unfiltered, a dry run lapped (LOST 78 / 20,811) and one radio's port died under ~270 rec/s.
    # Writes, SCT frames and GPIO are untouched. Restored to 0 at the end (it is a sticky knob).
    rdf = "1" if args.get("rdfilt", "1") != "0" else "0"
    for sid, p in ports.items():
        with pyserial.Serial(p, 115200, timeout=0.5) as ser:
            ser.write(("\r\nrf tape rdfilt %s\r\n" % rdf).encode()); ser.flush()
    time.sleep(1)
    procs = []
    try:
        return _stream_monitors(ctx, args, B, ports, procs, secs, who)
    finally:
        # stream OFF + rdfilt back to 0 on a FRESHLY resolved port: if a port died mid-run the stream tool's own
        # `stream off` never reached the radio, which then floods its console until told (the R-B7 undrained shape).
        # In a finally, so a signalled run (BenchSignal) still does it; the in-container reader is tagged
        # (benchctl.tag_inner) so it is killed too, and the radio is not left streaming.
        for sp in [t[4] for t in procs]:
            if sp.poll() is None:
                ctx.procs.kill(sp)
        for t in procs:
            try:
                t[3].close()
            except Exception:
                pass
        import serial as pyserial
        for sid in ports:
            p = B.port_of(sid)
            if p and not p.startswith("ssh:"):
                try:
                    with pyserial.Serial(p, 115200, timeout=0.5) as ser:
                        ser.write(b"\r\nrf tape stream off\r\nrf tape rdfilt 0\r\n"); ser.flush()
                except Exception as e:
                    ctx.log("  ⚠ %s: could not send stream off / rdfilt 0 (%s)" % (sid, e))


def _stream_monitors(ctx, args, B, ports, procs, secs, who):
    """run_monitors' body after the radios are ready: spawn the readers (appended to `procs` as they start, so the caller's
    finally can kill them and restore the radios), self-test, wait, decode. Returns the recipe rc."""
    for sid, p in ports.items():
        raw, slog = ctx.artifact("mon_%s.raw" % sid), ctx.artifact("mon_%s_stream.log" % sid)
        f = open(slog, "w")
        sp = ctx.procs.spawn(["toolbox", "run", "python3", _lab("iocap_stream.py"), p, "--monitor",
                              "--raw", raw, "--quiet", "--secs", str(secs)], env=dict(os.environ), stdout=f, stderr=f)
        procs.append((sid, raw, slog, f, sp))
        ctx.log("  %s on %s: streaming %d s -> %s" % (sid, p, secs, raw))
    # The self-test means something because iocap_stream flushes the .raw as it reads (a buffered .raw reads 0 on
    # every good run, and an EMPTY capture would get a GO and someone keying for nothing). 12 s covers iocap_stream's
    # own start check (3 sends x 3 s) after a re-enumeration.
    time.sleep(12)
    ok = True
    for sid, raw, slog, f, sp in procs:
        n = os.path.getsize(raw) // RECSZ if os.path.exists(raw) else 0
        ctx.log("  SELF-TEST %s: %d records after 12 s — %s" % (sid, n, "STREAMING OK" if n > 0 else "NO STREAM"))
        ok = ok and n > 0
    if not ok:
        ctx.log("  ⛔ a radio is not streaming — see its mon_<id>_stream.log. NO GO: the capture would be empty, so the run")
        ctx.log("     stops here rather than ask anyone to key into it.")
        for sid, raw, slog, f, sp in procs:
            ctx.procs.kill(sp)
    else:
        ctx.log("")
        ctx.log("  ████  GO — use the radios normally (DMR calls).  Note the TIME (UTC) the warble starts.  ████")
        ctx.log("  ████  %d s of window.  ████" % secs)
        ctx.log("")
    for sid, raw, slog, f, sp in procs:
        try:
            sp.wait(timeout=secs + 60)
        except Exception:
            ctx.procs.kill(sp)
        f.close()
    total = 0
    for sid, raw, slog, f, sp in procs:
        n = os.path.getsize(raw) // RECSZ if os.path.exists(raw) else 0
        total += n
        for ln in open(slog, errors="replace").read().splitlines()[-4:]:
            if ln.strip():
                ctx.log("    %s: %s" % (sid, ln.strip()[:120]))
        d = subprocess.run(["python3", _lab("iocap_decode.py"), raw, "--flat"], capture_output=True, text=True)
        open(ctx.artifact("mon_%s.txt" % sid), "w").write((d.stdout or "") + (d.stderr or ""))
        ctx.log("  %s: %d records -> mon_%s.raw / .txt (KEPT)" % (sid, n, sid))
    ctx.record(rx_required=False, relayed=0, kind="chancap-monitor", records=total, verified=ok,
               note="who=%s reset=%s secs=%d" % (who, args.get("reset", "0"), secs))
    return 0 if ok and total else 1


def run_air(ctx, args):
    """Record the AIR (HackRF) while the radios are keyed by hand, and decode every CLEAR voice call to its own WAV.
    dsd-fme is a fresh, stateless receiver, so the WAVs are what the TRANSMITTER aired — independent of any receiving
    radio's state. Listen to call 1 vs call 2: warble in the WAV = TX side; clean WAVs = the receiving radio adds it.
    The radios can be unplugged (USB mutes the speaker); without keys= this run touches no monitor (keys=N presses one)."""
    import benchlib as BL
    import benchctl as BC
    import oraclecap as OC
    secs = max(10, min(BC.PA_INTERLOCK_S, int(args.get("air", "90"))))   # the interlock, not a literal
    khz = int(args.get("freq", "440000"))           # DECIMAL kHz
    lna, vga = BL.gain_for(args.get("gain_for") or BL.tx_id())
    os.makedirs(OC.WORK, exist_ok=True)
    if args.get("keys") and args.get("reset", "0") != "0":
        # reset=1 with keys=N: soft-reset the keying radio first, so key 1 is the FIRST key after a restart (the clean
        # case) and key 2 the one that can warble. boot_wait (DECIMAL s, default 60) lets the boot arm finish: a key at
        # 46 s uptime runs the full cold entry inside the press, which is not the case under test.
        sid = {"tx": BL.tx_id(), "rx": BL.rx_id()}.get(args.get("key", "rx"), BL.rx_id())
        if not _reset(ctx, sid, keep_fh=False):
            return 1
        bw = max(0, min(300, int(args.get("boot_wait", "60"))))
        ctx.log("  %s back; waiting %d s for the boot arm before recording" % (sid, bw))
        time.sleep(bw)
    iq = "%s/chancap_air_%d.iq" % (OC.WORK, int(time.time()))
    cap = OC._hackrf_start(ctx, iq, secs, args.get("lna", lna), args.get("vga", vga), khz)
    time.sleep(2.0)
    nk = max(0, min(6, int(args.get("keys", "0"))))
    if nk:
        # keys=N key=tx/rx: the recipe presses the FRONT-PANEL PTT itself (`ptt sim`, the button's path, R-U1) N times
        # inside the recording: the instrument's own check, and a key-1 vs key-2 pair with no human timing in it.
        import benchctl as BC
        sid = {"tx": BL.tx_id(), "rx": BL.rx_id()}.get(args.get("key", "rx"), BL.rx_id())
        cap_ms = BC.PA_INTERLOCK_S * 1000   # ms; the interlock, not a literal
        hold = max(1000, min(cap_ms, int(args.get("hold", "5000"))))
        if args.get("vtone"):
            # the console cannot reach the radio during a `ptt sim` over (see the module docstring): refused
            ctx.log("  ⛔ vtone= is retired: a console command cannot act inside a ptt-sim over"); return 1
        for k in range(nk):
            r = BC.mon(sid, "ptt sim %d" % hold, read_secs=hold // 1000 + 15, idle_gap=4.0) or ""
            ctx.log("  key %d/%d on %s: %s" % (k + 1, nk, sid, " ".join(r.split())[-70:] or "(no answer)"))
            time.sleep(4)
            # the sender's own record of that over's relay (dmr2 stat's tx-relay line: phase sent-on[req,dlv],
            # stale-at-key, ring-ovf): key 1 vs key 2 of the SAME radio, beside the aired WAVs.
            st = BC.mon(sid, "dmr2 stat", read_secs=6, idle_gap=1.5) or ""
            rl = [l.strip() for l in st.splitlines() if "tx-relay" in l]
            ctx.log("  key %d/%d relay: %s" % (k + 1, nk, rl[-1] if rl else "(no tx-relay line in dmr2 stat)"))
    else:
        ctx.log("")
        ctx.log("  ████  GO — key the radios BY HAND now (CLEAR DMR, talk).  %d s of air recording.  ████" % secs)
        ctx.log("")
    try:
        out = (cap.communicate(timeout=secs + 60)[0] or b"").decode("utf-8", "replace")
    except Exception:
        ctx.procs.kill(cap); out = "(hackrf_transfer killed after timeout)"
    ctx.log("  hackrf_transfer rc=%s  %s" % (cap.returncode, " | ".join(l.strip() for l in out.splitlines()[-2:])[:200]))
    if not OC.capqual(ctx, iq):
        ctx.log("  ⚠ capqual did NOT qualify this IQ (gain/offset/clip) — decode below is not to be believed")
    wav = iq[:-3] + ".wav"
    r1 = subprocess.run(["toolbox", "run", "python3", "gr_demod.py", iq, wav, "--rate", str(OC.RATE), "--bw", "7000",
                         "--sym", "4800", "--if-offset", str(OC.IFO)], cwd=OC.LAB, capture_output=True, text=True,
                        timeout=900)
    for ln in ((r1.stdout or "") + (r1.stderr or "")).splitlines()[-2:]:
        ctx.log("    gr_demod: " + ln.strip()[:160])
    calls = ctx.artifact("calls")
    os.makedirs(calls, exist_ok=True)
    r2 = subprocess.run(["toolbox", "run", "dsd-fme", "-fs", "-Z", "-i", wav, "-o", "/dev/null", "-7", calls, "-P"],
                        cwd=OC.LAB, capture_output=True, text=True, timeout=900)
    open(ctx.artifact("air_dsd.txt"), "w").write((r2.stdout or "") + (r2.stderr or ""))
    for f in (iq, wav):
        try:
            os.remove(f)
        except OSError:
            pass
    got = sorted(n for n in os.listdir(calls) if n.endswith(".wav"))
    for n in got:
        ctx.log("  call WAV: calls/%s  (%d bytes)" % (n, os.path.getsize(os.path.join(calls, n))))
    if not got:
        ctx.log("  ⚠ dsd-fme wrote no call WAV — see air_dsd.txt (no clear voice on air, or the capture did not qualify)")
    else:
        # mbelib-neo's per-frame verdict on the same frames: which frames it treated as lost / tone / repeated, which
        # classic mbelib (dsd-fme's WAVs) plays silently. Report only: the WAVs are unchanged.
        r3 = subprocess.run(["toolbox", "run", "python3", "ambe_resynth.py", "frames", ctx.artifact("air_dsd.txt")],
                            cwd=OC.LAB, capture_output=True, text=True, timeout=300)
        rep = (r3.stdout or "").splitlines()
        if r3.returncode != 0 or not rep:
            ctx.log("  ⚠ frame labels UNAVAILABLE (ambe_resynth frames rc=%s): %s"
                    % (r3.returncode, " | ".join((r3.stderr or "").strip().splitlines()[-2:])[:200]))
        for ln in rep:
            ctx.log("  frames (mbelib-neo): " + ln)
    ctx.record(rx_required=False, relayed=0, kind="chancap-air", records=len(got), verified=bool(got),
               note="air=%d s, %d call WAV(s)" % (secs, len(got)))
    return 0 if got else 1


SINE_REFUSED = ("sine= is refused: no audio goes into or out of a radio on the USB cable (the cable shares the radio's "
                "accessory connector with the microphone and speaker). Use the firmware's own audio instruments, or "
                "listen by ear with the cable unplugged.")


def run(ctx, args):
    if args.get("sine"):                 # before anything is started or touched
        ctx.log("  " + SINE_REFUSED)
        return 1
    if args.get("air"):
        return run_air(ctx, args)
    if args.get("who", "oracle") != "oracle":
        return run_monitors(ctx, args)
    secs = int(args.get("secs", "300"))
    arm = int(args.get("arm", "15"))
    go = args.get("go", "1") != "0"     # go=0 -> self-test only (no operator prompt, short window)

    port = oracle_port()
    if port is None:
        ctx.log("oracle (GD32 VCP) not enumerated — is it powered + flashed with the iocap STREAM firmware?")
        return 1
    ctx.log("chancap: oracle on %s — streaming ALL IO (HPI/SCT + AT1846S + GPIO + codec), %d s window"
            % (port, secs if go else arm + 8))

    raw = ctx.artifact("chancap.raw")
    slog = ctx.artifact("stream.log")
    win = secs if go else arm + 8
    argv = ["toolbox", "run", "python3", _lab("iocap_stream.py"),
            port, "--raw", raw, "--quiet", "--secs", str(win)]
    _sf = open(slog, "w")
    sp = ctx.procs.spawn(argv, env=dict(os.environ), stdout=_sf, stderr=_sf)

    # --- SELF-TEST: idle stock still streams AT1846S polls; confirm records are flowing before we prompt ---
    ctx.log("  stream started; settling %d s then self-testing (idle stock still polls the AT1846S)..." % arm)
    time.sleep(arm)
    n0 = os.path.getsize(raw) // RECSZ if os.path.exists(raw) else 0
    time.sleep(4)
    n1 = os.path.getsize(raw) // RECSZ if os.path.exists(raw) else 0
    rate = (n1 - n0) / 4.0
    ctx.log("  SELF-TEST: %d records after %d s, +%d in 4 s (~%.0f rec/s) — %s"
            % (n1, arm, n1 - n0, rate, "STREAMING OK" if n1 > 0 and rate > 0 else "NO STREAM"))
    if n1 == 0 or rate <= 0:
        ctx.log("  ⛔ the oracle is NOT streaming — check it is powered and flashed with iocap STREAM=1 "
                "(re/build_sctcap_d878_iocap.py STREAM=1 TRIG=full -> flash who=oracle). See stream.log.")
        try:
            ctx.procs.kill(sp); _sf.close()
        except Exception:
            pass
        ctx.record(rx_required=False, relayed=0, kind="chancap", records=n1, verified=False, note="no stream")
        return 1

    if not go:
        ctx.log("  ✅ self-test only (go=0): the oracle streams. Re-run with go=1 for the full capture.")
        try:
            sp.wait(timeout=win + 20)
        except Exception:
            ctx.procs.kill(sp)
        _sf.close()
    else:
        ctx.log("")
        ctx.log("  ████  GO — START SWITCHING THE ORACLE'S CHANNELS NOW.  ████")
        ctx.log("  ████  Sequence: analog ch -> key ~2s -> DMR ch -> key ~2s -> repeat several times.")
        ctx.log("  ████  Each analog<->DMR change is a mode transition we want. %d s of window." % secs)
        ctx.log("")
        try:
            sp.wait(timeout=secs + 60)
        except Exception:
            ctx.procs.kill(sp)
        try:
            _sf.close()
        except Exception:
            pass

    for ln in open(slog, errors="replace").read().splitlines():
        if ln.strip():
            ctx.log("    " + ln.strip()[:120])

    n = os.path.getsize(raw) // RECSZ if os.path.exists(raw) else 0
    ctx.log("  captured %d records -> %s (KEPT)" % (n, raw))
    if n == 0:
        ctx.record(rx_required=False, relayed=0, kind="chancap", records=0, verified=False, note="empty")
        return 1

    # --- decode + KEEP (a STREAM has no ring header -> iocap_decode needs --flat, or it refuses) ---
    dec = ctx.artifact("chancap.txt")
    d = subprocess.run(["python3", _lab("iocap_decode.py"), raw, "--flat"],
                       capture_output=True, text=True)
    out = (d.stdout or "") + (d.stderr or "")
    open(dec, "w").write(out)
    lines = out.splitlines()

    # --- summarize the mode transitions + codec DAC-path writes we care about ---
    # codec writes are HPI-TX type=40 records; the packet hex carries 40 00 <page> <reg> <val>.
    codec = [ln for ln in lines if "type=40" in ln]
    csel = [ln for ln in lines if "CODEC_SELECT" in ln or "field=2d" in ln]
    pm = [ln for ln in lines if "field=1a" in ln or "PROCESS_MODE" in ln]
    voc = [ln for ln in lines if "field=10" in ln or "VOCODER_SEL" in ln]
    # DAC-output path regs in the type=40 packet hex: P0_R63=4000003f, P1_R14/15=4000010e/4000010f,
    # DAC vol/mute P0_R64/65/66=4000004[012] (spaces tolerated).
    dacre = re.compile(r"4000\s?00\s?3f|4000\s?01\s?0[ef]|4000\s?00\s?4[012]", re.I)
    dacpath = [ln for ln in codec if dacre.search(ln.replace(" ", ""))]
    ctx.log("  ── SUMMARY ──")
    ctx.log("  decoded lines: %d | CODEC_SELECT: %d | PROCESS_MODE(80/02/82): %d | VOCODER_SEL: %d"
            % (len(lines), len(csel), len(pm), len(voc)))
    ctx.log("  codec DAC-PATH writes (P0_R63 / P1_R14-15 / DAC vol) seen: %d  %s"
            % (len(dacpath), "<-- STOCK SETS THE DAC PATH!" if dacpath else "(none — DAC path stays SCT-owned)"))
    for ln in dacpath[:12]:
        ctx.log("      " + ln.strip()[:110])
    ctx.log("  full decode kept: %s" % dec)
    ctx.record(rx_required=False, relayed=1, kind="chancap", records=n, verified=True,
               note="records=%d dacpath_writes=%d csel=%d pm=%d" % (n, len(dacpath), len(csel), len(pm)))
    return 0
