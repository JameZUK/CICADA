#!/usr/bin/env python3
"""benchctl — the single entry point for anything that touches the radios.

WHY THIS EXISTS. A session's worth of conclusions was once corrupted not by the hardware but by the
scripts driving it. Every failure below was real, and each is now prevented STRUCTURALLY rather
than by remembering to be careful:

  1. A wrapper script was killed; its oracle_prefill.py CHILD survived and kept KEYING THE PA. The
     radio transmitted unattended after it was reported stopped.          -> process groups + killpg
  2. A second harness was started while the first still drove the same two radios.   -> exclusive lock
  3. That contention was misdiagnosed as "the RX monitor is HUNG", costing three unnecessary
     power-cycles and a firmware investigation into a bug that did not exist.  -> lock makes it impossible
  4. A helper was written through an ssh command wrapped in single quotes; its body contained
     B.radio('$id'), whose inner quotes CLOSED the outer quoting, so the file shipped as B.radio().
     It then reported two present radios as "not enumerated".            -> no shell quoting, argv only
  5. 16 calls were scored VOID that never happened: sub-frames=0 came from an untuned/held RX. A dead
     link and a genuine VOID are OPPOSITE findings.                       -> provenance gates, INVALID
  6. An A/B's cleanup deleted the exact healthy capture the next experiment needed. -> artifacts immutable
  7. A port was resolved once at startup, right after a DFU install, so every later query silently
     failed against an empty path.                                        -> resolve per command
  8. 2>/dev/null hid the errors that would have revealed 4 and 7 immediately.  -> never swallow stderr

INVARIANTS (enforced here, so no recipe can violate them):
  exclusive · no orphans · always PA-safe · never hangs · no shell quoting · provenance-or-invalid ·
  immutable artifacts · preflight-or-refuse
"""
import os, re, sys, json, time, signal, fcntl, subprocess, datetime, argparse, importlib.util, traceback

UTC = datetime.timezone.utc
def _now():
    return datetime.datetime.now(UTC)

LAB = os.path.dirname(os.path.abspath(__file__))
# ⇒ THE BENCH DIRECTORY AND THE RADIOS ARE DERIVED, never defined here. Both come through benchlib from the bench's
#   site file (R-S3): HOME is its lab.dir — where deploy.sh installs this file, beside benchlib.py and site.json — and the
#   pair resolves env DMR_TX_ID/DMR_RX_ID -> <lab dir>/radios.json -> the site's roles, so it has exactly ONE source and
#   an operator overrides it for a run without editing code. See benchlib.tx_id()/rx_id(). The bench's other monitor
#   radios are the site's other members (benchlib.members()).
# ⚠ EVERY RECIPE IMPORTS THESE, so a stale value here would silently aim the whole bench at a radio that is not present —
#   and `who=recover` resolves a DFU radio by PORT, so it would happily write to whatever now sits in that port while
#   calling it by the old name. One definition, updated once.
try:
    import benchlib as _BL                 # the bench host: deployed beside this file
except ImportError:                        # a checkout: tools/, beside bench/
    sys.path.insert(0, os.path.join(os.path.dirname(LAB), "tools"))
    import benchlib as _BL
HOME = _BL.lab_dir()
sys.path.insert(0, HOME)
LOCK_PATH = "/var/tmp/dmr-bench.lock"
RUNS = os.path.join(HOME, "runs")
TX_ID, RX_ID = _BL.tx_id(), _BL.rx_id()
# EVERY MONITOR RADIO ON THE BENCH, not only the pair a recipe keys: the site's members beyond tx and rx. The preflight puts
# each in the bench's known state and every teardown proves each one's PA off and hands each back, whether or not the run
# used it — a radio left keyed is a radio on the bench, wherever the experiment was. These are module globals read at call
# time, so a test that points the roles at stubs points this list at stubs too.
MORE_IDS = tuple(s for s in _BL.members() if s not in (TX_ID, RX_ID))


def bench_ids():
    """Every monitor radio this run keeps safe -> [(tag, serial)]: the tx and rx roles as they resolve for the run, then
    each other member, tagged m<its member index>. THE one list every preflight, teardown, restore and status loop walks."""
    return _BL.tagged(TX_ID, RX_ID, MORE_IDS)


def bench_serials():
    """bench_ids() without the tags -> [serial]."""
    return [s for _, s in bench_ids()]

# ONE DURATION CONSTANT — the 5-minute PA interlock, and nothing else is a hard limit.
# ⚠ MIRROR of MP_PA_INTERLOCK_S in firmware/monitor/src/console/monparse.h, which is THE source of truth.
# Python cannot include the header, so this copy is GATED: tools/check_keydown_caps.py
# fails the build if the two drift, exactly as check_ack_codes.py does for the SCT ACK table.
#   WHY: there used to be FOUR limits on THREE clocks (a 180 s hold clamp, a 10 s `rf keydown` DEFAULT
#   that tripped first, a 30 s TOT on a clock that wraps at 35.79 s, and the interlock). Asking for a
#   180 s key got you 10 s, silently. So there is no hard limit anywhere except the watchdog / PA interlock
#   (5 minutes); RX needs no maximum.
PA_INTERLOCK_S     = 300                      # THE limit: PA runaway interlock, seconds
KEYDOWN_CAP_MS     = PA_INTERLOCK_S * 1000    # what recipes pass to `rf keydown` (DECIMAL ms)
KEYDOWN_MAX_S      = PA_INTERLOCK_S           # alias — recipes (incl. _archive) say this; ONE value
# ⚠ NOT a firmware cap. The firmware has NO RX limit; this is the HARNESS bounding its own listen
# window so a run terminates. A recipe must bound its waits; the radio need not bound its receiver.
RX_LISTEN_MAX_S    = PA_INTERLOCK_S + 20


# ─────────────────────────────── invariant 1: exclusive ───────────────────────────────
class BenchLock:
    """flock, not a pidfile: the kernel releases it when the holder dies, so a crashed run can never
    leave a stale lock that needs manual clearing (and never blocks a later run silently)."""
    def __init__(self, recipe):
        self.recipe, self.fd = recipe, None

    def __enter__(self):
        self.fd = os.open(LOCK_PATH, os.O_RDWR | os.O_CREAT, 0o666)
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            try:
                holder = os.read(self.fd, 4096).decode(errors="replace").strip() or "(unknown)"
            except Exception:
                holder = "(unreadable)"
            os.close(self.fd)
            # SAY WHICH KIND OF BUSY IT IS. The docstring above is right that the kernel
            # releases an flock when the holder dies — but flock lives on the OPEN FILE DESCRIPTION and
            # is INHERITED ACROSS fork(), so a surviving CHILD (a dfu_send / serial helper) keeps it
            # after the parent has exited. The refusal then names a PID that no longer exists, which
            # reads as a corrupt lock and sends you looking in the wrong place (a completed `flash` run, rc=0,
            # once blocked the next recipe for minutes on exactly this).
            extra = ""
            try:
                pid = int(json.loads(holder)["pid"])
                os.kill(pid, 0)
                extra = "\n  (that PID is ALIVE — a run really is in progress; wait, or `benchctl stop`.)"
            except (ValueError, KeyError, TypeError, json.JSONDecodeError):
                pass
            except ProcessLookupError:
                extra = ("\n  ⚠ THAT PID IS GONE. The lock is an flock and is inherited across fork(),"
                         "\n  so a surviving CHILD of that run still holds it. `benchctl stop` ends the run"
                         "\n  (its teardown releases it) — this is not a corrupt lock file.")   # `safe` does not
            except PermissionError:
                extra = "\n  (that PID exists but is not ours — treat it as a live run.)"
            # exit 3 = "refused, bench busy" — distinct from 1 (recipe failed) and 4 (unsafe teardown),
            # so a caller can tell "I was not allowed to start" from "the experiment went wrong".
            print("REFUSED: the bench is already in use.\n  holder: %s%s\n"
                  "Nothing was started. Use `benchctl status`, or `benchctl stop` if it is wedged."
                  % (holder, extra), file=sys.stderr)
            sys.exit(3)
        os.ftruncate(self.fd, 0)
        os.write(self.fd, json.dumps({"pid": os.getpid(), "recipe": self.recipe,
                                      "started": _now().isoformat()}).encode())
        os.fsync(self.fd)
        return self

    def __exit__(self, *a):
        try:
            os.ftruncate(self.fd, 0); fcntl.flock(self.fd, fcntl.LOCK_UN); os.close(self.fd)
        except Exception:
            pass


# ─────────────────────────── invariant 2: no orphans ────────────────────────────
class Procs:
    """Every child starts in its OWN session, so teardown can kill the whole group. Failure 1 was a
    child that outlived its parent and kept the PA keyed; a plain kill of the wrapper cannot fix that."""
    def __init__(self):
        self.live = []

    def spawn(self, argv, env=None, **kw):
        # env is EXPLICIT: the first real recipe run built an env dict with IQCAP/RFTAPE and never
        # passed it, so every call ran without the capture enabled and produced 0-byte artifacts.
        # A silently-dropped env is exactly the kind of quiet failure this tool exists to stop.
        p = subprocess.Popen(argv, start_new_session=True,
                             stdout=kw.pop("stdout", subprocess.PIPE),
                             stderr=kw.pop("stderr", subprocess.STDOUT),
                             env=env, text=True, **kw)
        tag_inner(p, argv)                             # an in-container child is killable too
        self.live.append(p)
        return p

    def run(self, argv, timeout, label="", env=None):
        """Never hangs: a timeout ALWAYS kills the whole process group, never just the leader."""
        p = self.spawn(argv, env=env)
        try:
            out, _ = p.communicate(timeout=timeout)
            return p.returncode, out or ""
        except subprocess.TimeoutExpired:
            self.kill(p)
            return None, "TIMEOUT after %ss: %s" % (timeout, label or argv[0])
        finally:
            if p in self.live:
                self.live.remove(p)

    def kill(self, p):
        kill_proc(p)

    def kill_all(self):
        for p in list(self.live):
            if p.poll() is None:
                self.kill(p)
        self.live.clear()


def tag_inner(p, argv):
    """THE ONE TAGGER: give a `toolbox run ...` child the in-container process's own pattern (its file is unique per run),
    so kill_proc can pkill it on the host — the toolbox container shares the host PID namespace, and the process inside
    is spawned by podman/conmon, in no group of ours (killing the `toolbox run` client leaves it running).
    `hackrf_transfer -r|-t <file>`: when only _common.hackrf_rx captures were tagged, hrfsens' transmit replays went
    through Procs.spawn untagged and kept radiating after a raised step until their inner timeout.
    `iocap_stream.py ... --raw <file>` (chancap, both modes): untagged, a killed run left the
    in-container reader holding the radio's port for up to its --secs (900 s for who=both), so the recipe's own
    `rf tape stream off` could not reach the radio and the stream flooded its console (the R-B7 undrained shape)."""
    a = [str(x) for x in argv]
    if "hackrf_transfer" in a:
        for flag in ("-r", "-t"):
            if flag in a and a.index(flag) + 1 < len(a):
                p.inner_pat = "[h]ackrf_transfer.* " + flag + " " + re.escape(a[a.index(flag) + 1])
                return
        return
    if any(x.endswith("iocap_stream.py") for x in a) and "--raw" in a and a.index("--raw") + 1 < len(a):
        p.inner_pat = "[i]ocap_stream[.]py.* --raw " + re.escape(a[a.index("--raw") + 1])


def kill_hackrf_all():
    """Every HackRF process on the bench (host + inside the toolbox). Safe to call from a run's own teardown: the run
    holds the bench lock, so any hackrf_transfer alive is this run's (cmd_safe's shape)."""
    subprocess.run(["pkill", "-9", "-f", "[h]ackrf_transfer"], capture_output=True)


def kill_proc(p):
    """THE ONE KILL for a spawned child: its whole group (SIGTERM, then SIGKILL), and — for a capture started inside the
    toolbox container (tag_inner tags it `inner_pat`) — the process INSIDE the container, which is spawned by
    podman/conmon and is in no group of ours (killing the `toolbox run` client leaves it running). The group kill alone
    does not reach it; cmd_safe's host-side pkill does."""
    for sig in (signal.SIGTERM, signal.SIGKILL):
        try:
            pg = os.getpgid(p.pid)
            if pg == os.getpgrp():                     # never OUR group (a child not started in its own session)
                p.send_signal(sig)
            else:
                os.killpg(pg, sig)
        except Exception:
            pass
        try:
            p.wait(timeout=3); break
        except Exception:
            continue
    pat = getattr(p, "inner_pat", None)
    if pat:
        try:
            subprocess.run(["pkill", "-9", "-f", pat], capture_output=True, timeout=10)
        except Exception:
            pass


# ─────────────────────── invariants 4 & 7: resolution + no quoting ───────────────────────
def resolve(serial):
    """Resolve per CALL, never once at startup: after a DFU install the port disappears and returns,
    sometimes on a different node (failure 7). Errors are raised, never swallowed (failure 8)."""
    import benchlib as B
    try:
        return B.radio(serial)
    except SystemExit:
        return None


# ──────────────────── fault state, so a measurement can be QUALIFIED ────────────────────
# Standing project rule: "a measurement taken while `fault` is non-zero is SUSPECT". The firmware has
# said so on its own output for weeks ("⚠ a measurement taken while this is non-zero is SUSPECT").
# A few diagnostic recipes read `fault` themselves; the MEASUREMENT recipes did not. dmr2rx — the recipe most RX/TX
# results come from — never asked, and because the check lived per-recipe there was no way to know which results were
# qualified and which were not. A grep of dmr2rx runs for a fault code that returned nothing is an ABSENT
# MEASUREMENT, not a zero.
# Putting it in the shared teardown is the fix: every recipe inherits it, including the ones nobody
# remembered to instrument.
#
# ⚠ THE COUNT IS SINCE BOOT ("faults this session"), NEVER PER-RUN. Reporting it raw beside per-run
# figures is the units error that has already produced one wrong report this session, so the baseline
# is taken at preflight and only the DELTA is attributed to the run.
_FAULT_BASE = {}
_FAULT_N = re.compile(r"faults this session:\s*(\d+)")
_FAULT_LAST = re.compile(r"last=E-([0-9A-Fa-f]{4})")


def is_fault_clear(command):
    """True for the monitor command that RESETS the fault counter, and only that command.

    Must not match `fault` (a read) or `fault list` (the static code table) — treating either as a
    clear would zero the baseline and hide real faults, the opposite of this module's job."""
    return " ".join(str(command).split()).lower() == "fault clear"


def parse_faults(text):
    """(count_since_boot, last_code) from `fault`; (None, "") when the radio did not answer.

    None means UNREADABLE and must be reported as such — never silently as zero."""
    m = _FAULT_N.search(text or "")
    if not m:
        return None, ""
    l = _FAULT_LAST.search(text or "")
    return int(m.group(1)), (l.group(1).lower() if l else "")


def mon_raw(serial, command, read_secs=30):
    """One monitor command with NO ping/pong gate — the patient path for a struggling radio.

    `mon()` goes through mon_client.sync(), which sends `ping` and requires `pong`.
    A radio that has just rebooted, or whose foreground is holding the bus, can fail that gate while
    still answering a real command: `rescue` recovered a radio with exactly this — `\n` and `ping`
    returned silence, then an UNSYNCED `id` answered in full. Draining is what woke it, and the sync
    path gave up before that happened.

    So this exists as ONE implementation for every caller that needs to ask a sick radio a question:
    the flash's post-install stamp read-back and the rescue probe. Duplicating it per recipe is how
    one copy quietly drifts back to trusting the gate.

    Returns "" rather than raising: callers are already in a degraded path and want a value to test.
    """
    from mon_client import Mon
    port = resolve(serial)
    if port is None:
        return ""
    try:
        return Mon(port).cmd(command, read_secs=read_secs, require_sync=False, idle_gap=read_secs) or ""
    except Exception:
        return ""


# A FAULT RING IS RAM — anything that reboots the radio destroys it. Twice in one day that
# lost evidence unread: a c1f fault to a reflash, then +6 E-0302 raised in a ctlqual teardown, wiped by the
# next run's pairota persistence reboot (the teardown could only say "counter went BACKWARDS ... LOST").
# So the ring is SAVED, whole and decoded, to the run dir BEFORE any command that wipes it, and the faults
# it held are carried into the run's accounting (_FAULT_PRE) — a deliberate reboot neither loses them nor
# reads as a crash.
_FAULT_PRE = {}          # serial -> faults raised THIS RUN before a deliberate wipe (already saved)
_ACTIVE_RUN = [None]     # the Run whose dir receives the saved rings (set by Run.__init__)


def is_wipe(command):
    """True for a monitor command after which the radio's RAM — and with it the fault ring — is gone:
    `reset`, and the self-flash's `dfu go`. Token match on the normalised command (R-C5), never a
    substring: `rf reset...`-style subcommands and `dfu recv`/`dfu status` do not reboot."""
    t = " ".join(str(command).split()).lower().split(" ")
    return t[:1] == ["reset"] or t[:2] == ["dfu", "go"]


# THE RADIOS' CLOCKS ARE REAL UTC, AND A RUN NEVER LEAVES THEM OTHERWISE: tests do not override the clocks, they all
# use UTC. The RTC holds Unix seconds — GPS writes it, the status bar shows
# it as UTC HH:MM, time sync and the hop/key schedule run on it. fhrejoin/fhreboot/e2evoice used to `rtc set
# 0x100000` (an arbitrary common value: only agreement mattered) and ctlqual's time-sync tests `rtc adj` the master,
# and nothing put them back, so after a test the radios showed 1970. Now: recipes that need agreement set UTC with
# rtc_set_utc(); a DELIBERATE skew (a control arm, a time-sync provocation) is allowed inside a run, and mon()
# notes every clock write so make_safe() puts BOTH radios back on host UTC at teardown — one place, every recipe.
_RTC_TOUCHED = set()      # serials whose clock a command in THIS run moved off UTC
# THE SAME FOR THE HOP PLAN. The preflight's fh_clear_home (`hop clear`) and recipes' `hop range`/`plan add` change the
# plan in RAM only, and nothing put the stored one back: after ANY run the radios sat unhopping on 440.000 until
# power-cycled, so a freshly configured 2000-channel FH net did not hop.
_FH_TOUCHED = set()       # serials whose RAM hop plan this run changed; teardown runs `plan load` (= what a boot does)
_FH_RUN = set()           # ...the ones THIS process changed: _FH_TOUCHED also carries an interrupted run's journal, and only
                          #   that carry-over is "cleared by an interrupted run" (#170)
_TS_QUIET = set()         # serials whose background time sync this run paused (`rtc sync pause`); teardown resumes it
# `hop on|off` is the one FH command that PERSISTS (the FH enable, fh_dis in radio_cfg) — and it
# was not an FH write to this bookkeeping, so a run that switched FH off and died (or simply never switched it back)
# left the radio SAVED with FH off: invisible to `plan load`, which re-reads the plan and not the enable. mon() reads the
# enable (`hop` prints fh=on|off) BEFORE a run's first `hop on|off` on a radio and records it here; teardown puts it back.
# The enable is the CHANNEL IN USE's Freq Hop (stored with that channel, chanrec.h): the read and the
# restore act on the channel in use, which no recipe changes (they tune with `rf freq`), so the bookkeeping is unchanged.
_FH_EN0 = {}              # serial -> "on"|"off": the persisted FH enable before this run's first `hop on|off`
# THE OPERATOR'S TX POWER, THE SAME WAY. Ten recipes' preps send `rf pwr low` (qualify's clean_call, dmr2rx,
# paircap, sqlive, ...) and nothing put it back: after qualify a radio ran LIVE pwr=low against its channel's saved High (`cfg
# show` FLASH pwr=3) until a reboot. `rf pwr` is RAM-only and also ends Auto. mon() reads the channel's SAVED Tx Power (FLASH
# pwr=: 0..4 = vlow..turbo, 5 = Auto — what the radio boots with) BEFORE a run's first power write and records it here;
# restore_pwr puts the radio back on it at teardown. The target is the SAVED value, not the pre-run live one, so a deliberate
# `con rf pwr <the saved level>` survives the teardown and a run's temporary level never does.
_PWR0 = {}                # serial -> 0..5: the channel's saved Tx Power before this run's first power write
# THE COLOUR CODE, THE SAME WAY. `dmr2 cc <n>` is the menu's setter (menu_set SET_COLOUR_CODE): a CHANNEL field
# that store-on-change writes to the NAND ~2 s later. vbert net2= set the receiver's colour code and put it back only at the
# normal end of an FH arm, so a set-up `return False`, an exception or a signal left the channel SAVED on the test's colour
# code — every later run on the pair then heard nothing (it reads as a dead receiver). _cc_note records the saved colour code
# (`dmr2 cc`: "colour code N  (saved as M)") before a run's first write; restore_cc puts it back with the same setter.
_CC0 = {}                 # serial -> 0..15: the channel's saved colour code before this run's first colour-code write

# THE PENDING RESTORES SURVIVE THE PROCESS. The three sets above lived in RAM only, so a run killed
# before its teardown finished (SIGKILL, power loss, an ssh drop mid-teardown) took them with it — and the NEXT run's
# preflight then read FH off / time sync off as "the operator's setting" and handed the radios back that way, silently.
# Seen on HW: `stop`'s old 30 s grace SIGKILLed a qualify mid-teardown; the next run logged "time sync: off (the
# operator's setting — left alone)" on both radios. Every change to a set is journalled; cmd_run loads the journal
# before the preflight, so the next teardown performs what the dead one could not.
RESTORE_JOURNAL = os.path.join(LAB, "restore_pending.json")


def journal_save():
    """write the pending restores (atomic rename); an empty set of all three removes the file."""
    st = {"rtc": sorted(_RTC_TOUCHED), "fh": sorted(_FH_TOUCHED), "ts": sorted(_TS_QUIET), "fhen": dict(_FH_EN0), "pwr": dict(_PWR0),
          "cc": dict(_CC0)}
    try:
        if not any(st.values()):
            if os.path.exists(RESTORE_JOURNAL):
                os.remove(RESTORE_JOURNAL)
            return
        tmp = RESTORE_JOURNAL + ".tmp"
        with open(tmp, "w") as f:
            json.dump(st, f)
        os.replace(tmp, RESTORE_JOURNAL)
    except OSError:
        pass


def journal_load(log):
    """merge restores an interrupted earlier run left pending; logged, so the carry-over is never silent."""
    try:
        with open(RESTORE_JOURNAL) as f:
            st = json.load(f)
    except (OSError, ValueError):
        return
    ours = set(bench_serials())        # only the bench's radios: anything else is a stub's serial, never commanded
    fhen = {k: v for k, v in (st.get("fhen") or {}).items() if k in ours and v in ("on", "off")}
    pwr = {k: v for k, v in (st.get("pwr") or {}).items() if k in ours and isinstance(v, int) and 0 <= v <= PWR_AUTO}
    cc = {k: v for k, v in (st.get("cc") or {}).items() if k in ours and isinstance(v, int) and 0 <= v <= 15}
    st = {k: [x for x in st.get(k, ()) if x in ours] for k in ("rtc", "fh", "ts")}
    _RTC_TOUCHED.update(st["rtc"]); _FH_TOUCHED.update(st["fh"]); _TS_QUIET.update(st["ts"])
    for k, v in fhen.items():
        _FH_EN0.setdefault(k, v)         # the EARLIER run's value is the operator's; never overwrite it with ours
    for k, v in pwr.items():
        _PWR0.setdefault(k, v)           # likewise the saved Tx Power an interrupted run recorded
    for k, v in cc.items():
        _CC0.setdefault(k, v)            # and the saved colour code
    if any(st.get(k) for k in ("rtc", "fh", "ts")) or fhen or pwr or cc:
        log("  RESTORE JOURNAL: an INTERRUPTED earlier run left restores pending (clock=%s plan=%s time-sync=%s "
            "FH-enable=%s TX-power=%s colour-code=%s) — this run's teardown performs them"
            % (st.get("rtc") or "-", st.get("fh") or "-", st.get("ts") or "-", fhen or "-", pwr or "-", cc or "-"))


# TEST STATE A RUN TURNS ON, IT TURNS OFF. `hw txpat N` replaces the operator's voice with a test pattern
# (heard at the far end as a steady tonal buzz); `sct vtone` / `sct tone` sound a tone that runs until stopped. All are
# RAM/SCT state that only a reboot clears, so one left on is the operator's next call ruined (a `con hw txpat 4` never
# put back once had a radio air a pattern instead of voice until its next reflash). mon() notes each switch-on;
# make_safe() sends the off and checks its reply.
# key -> (the off command, the text its reply must contain)
_DIAG_OFF = {
    "txpat":  ("hw txpat 0",     "the encrypted AMBE frame (normal)"),
    "vtone":  ("sct vtone off",  "VOCODER_TONE off"),
    "ltone":  ("sct tone off",   "LOCAL_TONE off"),
    "patchk": ("dmr2 patchk 0",  "patchk) = off"),
    # a test's `hop seed <wrong>` (the decrypt control arm) — put back the radio's SAVED seed, never a value from
    # the bench tools: those restored the pre-pairing provisioned seed and left the listener on the wrong key.
    "seed":   ("hop seed stored", "seed restored from flash"),
    # a CLEAR-voice arm (`voice enc off` / `ptt enc 0`). The recipes put encryption back on their
    # normal path only — pairota's dozen early `return 1`s between its `voice enc off` and the restore left the radio
    # transmitting in the clear, and the next encrypted measurement read it as a decrypt failure.
    # The bench radios are provisioned DMR + AES, so the teardown re-arms AES.
    "plain":  ("voice enc on",   "AES voice-encryption mode ARMED"),
    # the SCT byte tape. Boot arms it ON-FAULT (the boot watch); qualify rxtape= arms `rx`
    # (fill-once) and only its success path disarmed it — with `off`, which ALSO ends the boot watch, as do six other
    # recipes' `sct tape off`. Any mode other than `fault` is a test state; the teardown puts the boot watch back.
    "tape":   ("sct tape fault", "tape ARMED-ON-FAULT"),
    # THE BENCH OVERRIDES (RAM until reboot): the nibble guard, the busy hold, the talk permit.
    # vbert put the nibble guard back on its normal path only and nothing put busy / permit back, so the next run measured an
    # override it never set. `default` answers with the value and no "BENCH OVERRIDE" — a substring cannot say that (the usage line
    # `usage: dmr2 nibguard on|off|default` contains "dmr2 nibguard on"), so the confirm is (must contain, must NOT contain).
    "nibguard": ("dmr2 nibguard default", ("dmr2 nibguard ", ("BENCH OVERRIDE", "usage"))),
    "busy":     ("ptt busy default",      ("ptt busy ",      ("BENCH OVERRIDE", "usage"))),
    "permit":   ("ptt permit default",    ("ptt permit ",    ("BENCH OVERRIDE", "usage"))),
    # the range test's answering override (`ctl echo replies on|off`, RAM until reboot): left off, the radio
    # answers every later range test "off" and never echoes — a refusal the next run would read as a failure of its own.
    "echoreplies": ("ctl echo replies default", ("replies=", ("BENCH OVERRIDE", "usage"))),
}
_DIAG_ON = {}             # serial -> set of _DIAG_OFF keys this run left ON


def diag_state(command):
    """(key, on) when the command switches a test state in _DIAG_OFF, else None. Token match (R-C5): `hw txpat` with no
    value and `dmr2 patchk` with none are READS; `sct vtone`/`sct tone` with no value are ON (1000 Hz) — the trap that
    once turned the vocoder tone on during an "investigation"."""
    t = " ".join(str(command).split()).lower().split(" ")
    if t[:2] == ["hw", "txpat"] and len(t) > 2:
        return ("txpat", t[2] not in ("0", "0x0", "d0"))
    if t[:2] == ["dmr2", "patchk"] and len(t) > 2:
        return ("patchk", t[2] not in ("0", "0x0", "d0"))
    if t[:2] == ["sct", "vtone"]:
        return ("vtone", t[2:3] != ["off"])
    if t[:2] == ["sct", "tone"]:
        return ("ltone", t[2:3] != ["off"])
    if t[:2] == ["hop", "seed"] and len(t) > 2:
        return ("seed", t[2] != "stored")
    if t[:2] == ["voice", "enc"] and t[2:3] in (["on"], ["off"]):
        return ("plain", t[2] == "off")
    if t[:2] == ["ptt", "enc"] and len(t) > 2:
        return ("plain", t[2] in ("0", "0x0", "d0"))
    for k_, cmd_ in (("nibguard", ["dmr2", "nibguard"]), ("busy", ["ptt", "busy"]), ("permit", ["ptt", "permit"])):
        if t[:2] == cmd_ and len(t) > 2:
            return (k_, t[2] != "default")
    if t[:3] == ["ctl", "echo", "replies"] and len(t) > 3:   # (a bare `ctl echo replies` is a read)
        return ("echoreplies", t[3] != "default")
    if t[:2] == ["sct", "tape"] and t[2:3] not in (["stat"], ["dump"]):
        # `stat`/`dump` are reads; `fault` is the boot state. a BARE `sct tape` is NOT a read: the
        # firmware arms the fill-once tape (and so ends the boot watch) — ctlrx sends exactly that.
        return ("tape", t[2:3] != ["fault"])
    return None


def is_fh_write(command):
    """True for a monitor command that changes the RAM hop plan: `hop range|clear|add`, `hop band live|overs` (the plan's
    Band Change), and `plan add|on|off|del|clear|local|force|grant` (a grant's reclaim persists term+2; `plan local` makes a
    paired master's draft live, #111) — or sets the BURST FH bench override
    (`hop burst on|off|every N|conceal on|off`, RAM only: restore_fh drops it with `hop burst chan`, so the radio goes back to
    its channel's Burst FH). Token match (R-C5); `hop`, `hop quality`, `hop burst`, `hop burst chan`, `plan`, `plan show` are
    reads (or the restore itself)."""
    t = " ".join(str(command).split()).lower().split(" ")
    return ((t[:1] == ["hop"] and t[1:2] in (["range"], ["clear"], ["add"])) or
            (t[:2] == ["hop", "burst"] and t[2:3] in (["on"], ["off"], ["every"], ["conceal"])) or
            (t[:2] == ["hop", "band"] and t[2:3] in (["live"], ["overs"])) or   # a bare `hop band` is a read
            (t[:1] == ["plan"] and t[1:2] in (["add"], ["on"], ["off"], ["del"], ["clear"], ["local"], ["force"], ["grant"])))


def is_fh_enable_write(command):
    """True for `hop on` / `hop off` — the FH enable, which the firmware PERSISTS. Token match (R-C5)."""
    t = " ".join(str(command).split()).lower().split(" ")
    return t[:1] == ["hop"] and t[1:2] in (["on"], ["off"]) and len(t) == 2


FH_EN_RE = re.compile(r"\bfh=(on|off)\b")


def is_pwr_write(command):
    """True for a command that changes the TX power level: `rf pwr <level>` (a bare `rf pwr` is a read), `txpwr auto`
    and `txpwr fixed <level>` (`txpwr`, `txpwr check|sim|status` are not). Token match (R-C5)."""
    t = " ".join(str(command).split()).lower().split(" ")
    return ((t[:2] == ["rf", "pwr"] and len(t) == 3) or
            (t[:2] == ["txpwr", "auto"] and len(t) == 2) or (t[:2] == ["txpwr", "fixed"] and len(t) == 3))


PWR_NAMES = ("vlow", "low", "mid", "high", "turbo")   # firmware txpower.h PWR_NAME: index = the stored Tx Power
PWR_AUTO = 5                                          # the menu's Tx Power = Auto (settings_store SET_TX_POWER)
FLASH_PWR_RE = re.compile(r"FLASH:[^\n]*?\bpwr=(\d+)")   # `cfg show`: the channel in use's saved Tx Power


def _pwr_note(serial, command, _read):
    """before a run's FIRST power write on `serial`, record the channel's saved Tx Power (`cfg show` FLASH pwr=) for
    restore_pwr. `_read()` returns the `cfg show` text (mon() reads its own port; selftest T26 a stub). Unreadable = logged."""
    if not is_pwr_write(command) or serial in _PWR0:
        return
    m = FLASH_PWR_RE.search(_read() or "")
    if m and 0 <= int(m.group(1)) <= PWR_AUTO:
        _PWR0[serial] = int(m.group(1)); journal_save()
    else:
        r = _ACTIVE_RUN[0]
        if r is not None:
            r.log("  ⚠ saved Tx Power of %s UNREADABLE before `%s` (no FLASH pwr= in `cfg show`) — the teardown cannot "
                  "restore it" % (serial, command))


def is_cc_write(command):
    """True for `dmr2 cc <n>` — a colour-code write (a bare `dmr2 cc` is a read). Token match (R-C5)."""
    t = " ".join(str(command).split()).lower().split(" ")
    return t[:2] == ["dmr2", "cc"] and len(t) == 3


CC_SAVED_RE = re.compile(r"colour code \d+\s+\(saved as (\d+)\)")   # `dmr2 cc` (mode_dmr.inc.c): the live code and the saved one


def _cc_note(serial, command, _read):
    """before a run's FIRST colour-code write on `serial`, record the channel's SAVED colour code for restore_cc. `_read()`
    returns the `dmr2 cc` text (mon() reads its own port; selftest T37 a stub). Unreadable = logged."""
    if not is_cc_write(command) or serial in _CC0:
        return
    m = CC_SAVED_RE.search(_read() or "")
    if m and 0 <= int(m.group(1)) <= 15:
        _CC0[serial] = int(m.group(1)); journal_save()
    else:
        r = _ACTIVE_RUN[0]
        if r is not None:
            r.log("  ⚠ saved colour code of %s UNREADABLE before `%s` (no 'saved as' in `dmr2 cc`) — the teardown cannot "
                  "restore it" % (serial, command))


BENCH_REV_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "BENCH_REV")


def bench_rev(_path=None):
    """THE BENCH CODE A RUN USED, as deploy.sh recorded it (repo HEAD, `*` if the tree was dirty, UTC time). A firing
    case was once read off a bench-host benchctl a day older than the fix (committed, built and flashed, never
    deployed), and nothing in the run log said so. The run log now says which bench code produced it; "not recorded"
    means deploy.sh never ran here."""
    try:
        with open(_path or BENCH_REV_FILE) as f:
            return f.read().strip() or "not recorded (empty BENCH_REV)"
    except OSError:
        return "not recorded (no BENCH_REV — run bench/deploy.sh)"


def is_rtc_write(command):
    """True for a monitor command that WRITES the RTC: `rtc set <v>` and `rtc adj <ms>`. Token match (R-C5):
    `rtc` (a read), `rtc sync ...` and `rtcskew`-style words do not write."""
    t = " ".join(str(command).split()).lower().split(" ")
    return t[:2] in (["rtc", "set"], ["rtc", "adj"]) and len(t) > 2


def rtc_set_utc(serial, offset_s=0, _mon=None, _clock=None, _sleep=None):
    """Set one radio's RTC to the host's UTC (+offset_s, DECIMAL seconds), the write landing on a host second
    boundary so the radio is off by its command latency (~0.1-0.5 s), not by up to a second. `rtc set` parses
    HEX, so the value is formatted %x here. offset_s=0 is UTC and clears the run's restore mark; a non-zero
    offset is a deliberate skew that make_safe() undoes at teardown. Returns (value_set, reply)."""
    _mon = _mon or mon; _clock = _clock or time.time; _sleep = _sleep or time.sleep
    t = _clock(); _sleep(1.0 - (t % 1.0))
    v = int(round(_clock())) + int(offset_s)
    r = _mon(serial, "rtc set %x" % v, read_secs=8) or ""
    if not offset_s:
        _RTC_TOUCHED.discard(serial)
    return v, r


# A RUN NEVER MEASURES ON A SKEWED CLOCK. A bench radio's RTC read 2020 after a stock flash: its time-rotating
# key matched nothing (encrypted kp 0 %, reported for hours as "muting"), and every preflight passed because none read the
# clock. Like knob_check: read it, and put it back on UTC LOUDLY. The tolerance is the host<->radio read latency over the
# remote Pi (`rtcskew` resolves +/-1.7 s), not the radios' real agreement — the over-the-air sync owns the milliseconds.
CLOCK_TOL_S = 5
_RTC_READ_RE = re.compile(r"\brtc = (\d+)")


def clock_check(radios, log, _mon=None, _clock=None, _set=None):
    """Read EVERY radio's RTC against host UTC (`radios` = [(serial, tag), ...]). If any is more than CLOCK_TOL_S off
    UTC, or two of them differ from each other by more than CLOCK_TOL_S, restore ALL of them to UTC (rtc_set_utc, each
    write on a host second boundary, so they land within command latency of each other) and say so.
    A ONE-RADIO RESTORE SPLITS THE PAIR. This used to judge each radio alone: one radio read +6 s and
    was restored to UTC, the other read +5 s (inside the tolerance) and was left — so the PAIR went from agreeing to
    RX-TX = +6.7 s (`rtcskew`). Frequency hopping finds a call on a CLOCK-DERIVED rendezvous, so every burst-FH run after
    it lost the call (parks, re-hunts, 0-58 % of a call delivered) while fixed-channel calls, which need no shared
    channel, stayed clean — a split that read exactly like a weak-signal effect. What FH needs is the two clocks'
    AGREEMENT; UTC is only the reference that lets the bench restore it. The host read cannot resolve the pair finer
    than ~+/-2 s (the over-the-air sync owns the milliseconds), so the pair tolerance is the same CLOCK_TOL_S.
    Returns (ok, {serial: off_s}): ok False = a clock unreadable, or a restore not confirmed; off_s None = unreadable."""
    _mon = _mon or mon; _clock = _clock or time.time; _set = _set or rtc_set_utc
    ok, offs = True, {}
    for serial, tag in radios:
        t0 = _clock(); r = _mon(serial, "rtc", read_secs=8) or ""; t1 = _clock()
        m = _RTC_READ_RE.search(r)
        if not m:
            log("  %s: clock UNREADABLE (%s) — this run cannot prove the time-rotating key matches"
                % (tag, " ".join(r.split())[:50] or "<no reply>"))
            offs[serial] = None; ok = False
            continue
        off = offs[serial] = int(m.group(1)) - int(round((t0 + t1) / 2.0))
        if abs(off) <= CLOCK_TOL_S:
            log("  %s: clock %+d s vs UTC — OK" % (tag, off))
        else:
            log("  ⚠ %s: CLOCK %+d s OFF UTC (%.1f days) — a skewed clock derives the WRONG time-rotating key (kp"
                " 0 %%, which reads as 'muting'). Restoring to UTC." % (tag, off, off / 86400.0))
    read = [(s, t) for s, t in radios if offs.get(s) is not None]
    vals = [offs[s] for s, _ in read]
    spread = max(vals) - min(vals) if vals else 0
    if all(abs(v) <= CLOCK_TOL_S for v in vals) and spread <= CLOCK_TOL_S:
        return ok, offs
    if len(read) > 1:
        log("  ⚠ restoring ALL %d clocks to UTC TOGETHER (they differ by %d s; a one-radio restore splits the pair and FH"
            " then loses the call on the clock-derived rendezvous)" % (len(read), spread))
    for serial, tag in read:
        v, rr = _set(serial)
        if "rtc set" not in (rr or "").lower():
            log("  ⛔ %s: UTC restore NOT confirmed (%s) — run `benchctl run rtcskew set=now`"
                % (tag, " ".join((rr or "").split())[:50] or "<no reply>"))
            ok = False
            continue
        log("     %s: restored to UTC %s" % (tag, time.strftime("%H:%M:%S", time.gmtime(v))))
    return ok, offs


def save_fault_ring(serial, why, _read=None):
    """Read `fault` (count + the decoded ring) and write it to the active run dir as
    faults-<serial>-<HHMMSS>-<why>.txt. Returns (count, text); count None = UNREADABLE (said so, never 0).
    Never raises: it guards a reboot/flash that must still proceed."""
    try:
        text = (_read or (lambda: mon(serial, "fault", read_secs=10)))() or ""
    except Exception as e:
        text = "UNREADABLE: %s" % e
    count, last = parse_faults(text)
    run = _ACTIVE_RUN[0]
    path = ""
    if run is not None:
        path = os.path.join(run.dir, "faults-%s-%s-%s.txt" % (serial, _now().strftime("%H%M%S"), why))
        try:
            with open(path, "w", newline="") as f:   # byte-exact: the radio's \r\n kept as sent
                f.write(text)
        except OSError:
            path = ""
        run.log("  FAULT RING %s saved before %s: %s%s -> %s"
                % (serial, why, "UNREADABLE" if count is None else "%d since boot" % count,
                   (" last=E-%s" % last) if last else "", os.path.basename(path) if path else "(not written)"))
        if _read is None and re.search(r"E-02[0-9A-Fa-f]{2}", text):
            save_sct_tape(serial, why, run)
    return count, text


def save_sct_tape(serial, why, run):
    """An SCT-class fault (E-02xx) FROZE the radio's HPI fault tape (armed at every boot since
    then): save the whole wire around it to the run dir — RAM, like the fault ring, so the next reboot erases it —
    then RE-ARM it for the next event. The dump form is dmr2rx's (`d` = decimal, R-M5). Never raises."""
    try:
        st = mon(serial, "sct tape stat", read_secs=10) or ""
        dmp = mon(serial, "sct tape dump 0 d3000", read_secs=180, idle_gap=40) or ""
        path = os.path.join(run.dir, "scttape-%s-%s-%s.txt" % (serial, _now().strftime("%H%M%S"), why))
        with open(path, "w", newline="") as f:
            f.write(st + "\n" + dmp)
        rearm = mon(serial, "sct tape fault", read_secs=10) or ""
        run.log("  SCT TAPE %s (%s) saved -> %s (%d lines); re-armed: %s"
                % (serial, " ".join(st.split())[:80], os.path.basename(path), dmp.count("\n"),
                   "yes" if "ARMED-ON-FAULT" in rearm else "⚠ NO: " + " ".join(rearm.split())[:60]))
    except Exception as e:
        run.log("  SCT TAPE %s: could not be saved (%s)" % (serial, e))


def _note_wipe(serial, count):
    """Account a deliberate wipe: faults raised this run so far are carried, and the counter restarts at 0."""
    b = _FAULT_BASE.get(serial)
    if count is not None and b is not None and count > b:
        _FAULT_PRE[serial] = _FAULT_PRE.get(serial, 0) + (count - b)
    if serial in _FAULT_BASE:
        _FAULT_BASE[serial] = 0


def _note_cmd(serial, command):
    """the ONE bookkeeping of what a command changed that the teardown must put back: a moved clock
    (restore_utc), a RAM hop plan (restore_fh), a test tone/pattern switched on (restore_diag). mon() calls it for every
    command; selftest T16/T17 call it directly."""
    if is_rtc_write(command) and serial not in _RTC_TOUCHED:
        _RTC_TOUCHED.add(serial); journal_save()
    if is_fh_write(command):
        _FH_RUN.add(serial)
        if serial not in _FH_TOUCHED:
            _FH_TOUCHED.add(serial); journal_save()
    d = diag_state(command)
    if d:
        if d[1]:
            _DIAG_ON.setdefault(serial, set()).add(d[0])
        else:
            _DIAG_ON.setdefault(serial, set()).discard(d[0])


# A TRANSIENT USB DROP IS NOT A RADIO FAULT. A bench radio's hub port can be repeatedly "disabled by hub (EMI?),
# re-enabling" and come back within ~1-6 s (kernel log), and every blip crashed whatever recipe was running ("radio
# <serial> is not enumerated"). A command now waits a BOUNDED time for the port
# to return and logs it to the run — it is never silent, and a radio that really reset is still caught by the fault /
# reset accounting at teardown. Physical fix (cable / hub) is the operator's.
REENUM_WAIT_S = 15.0


def _await_reenumeration(serial, say=True):
    t0 = time.time()
    while time.time() - t0 < REENUM_WAIT_S:
        time.sleep(1.0)
        port = resolve(serial)
        if port is not None:
            r = _ACTIVE_RUN[0]
            if r is not None and say:
                r.log("  ⚠ USB: %s was not enumerated; it came back on %s after %.1f s (transient drop — check the cable/hub)"
                      % (serial, port, time.time() - t0))
            return port
    return None


SYNC_FAILED = "!! SYNC FAILED"     # mon_client's reply when its ping got no pong: the command itself was NOT sent
_SILENT = set()                    # serials whose re-send also went unanswered: no more re-sends until one answers


def _cmd_delivered(serial, port, command, sink=None, **kw):
    """THE ONE way a command reaches a bench radio: mon() and every RadioMon go through it.

    A command that never reached the radio is sent ONCE more, on the port as it is after a bounded wait
    (REENUM_WAIT_S). Never reaching it means the write failed (EIO: the hub disabled the port under it) or the client's
    ping got no pong (`!! SYNC FAILED`: the client sends nothing after a failed sync), so the second send cannot execute
    anything twice. Any other error propagates and any other reply is returned as it is; a second failure is returned
    or raised as before — a radio that stays gone is still refused, or its PA UNKNOWN. Operator 2026-12-05, after the
    hub dropped a bench member's port for 1-2 s again and again ("disabled by hub (EMI?)") while the radios keyed their own
    background traffic: "that radio should still respond". It did, within 2 s; the preflight refused the run ("no
    answer") and the teardown called it unsafe because a read landed in the gap, outside mon()'s retry.
    A radio that stays silent is not dropping: once a re-send to it also goes unanswered, it gets ONE send per command
    (_SILENT) until it answers again, so a dead console costs a run one wasted re-send, not one per command (2026-12-05
    13:34Z: a console that died mid-run doubled every command of the teardown).
    sink: an object (RadioMon) that is handed the client's `last_prompt` / `last_raw` for the reply returned — False /
    b"" until one arrives — so a caller can tell a whole reply from a cut or lost one (knob_check re-asks on those).
    Without it a RadioMon had no last_prompt at all and knob_check judged every reply whole: a hub drop 0.2 s after
    `rf apccap` was written left an empty reply, read as "NOT SUPPORTED BY THIS BUILD", and the teardown called the run
    unsafe (2026-12-08 06:24Z, #158)."""
    from mon_client import Mon

    def _send(p):
        if sink is not None:
            sink.last_prompt, sink.last_raw = False, b""
        m = Mon(p)
        r_ = m.cmd(command, **kw)
        if sink is not None:
            sink.last_prompt = bool(getattr(m, "last_prompt", False))
            sink.last_raw = getattr(m, "last_raw", b"") or b""
        return r_
    try:
        r = _send(port)
        if not (isinstance(r, str) and r.startswith(SYNC_FAILED)):
            _SILENT.discard(serial)
            return r
        why = "no pong"
    except Exception as e:
        if "write failed" not in str(e):
            raise
        why, r = str(e), None
    if serial in _SILENT:                    # it did not answer the last re-send either: this one stands as it is
        if r is None:
            raise BenchError("radio %s: `%s` not delivered (%s) — silent since an earlier re-send" % (serial, command, why))
        return r
    port2 = _await_reenumeration(serial, say=False)
    if port2 is None:
        if r is None:
            raise BenchError("radio %s: `%s` not delivered (%s) and the port did not come back" % (serial, command, why))
        return r
    run = _ACTIVE_RUN[0]
    if run is not None:
        run.log("  ⚠ USB: `%s` to %s not delivered (%s) — sent once more on %s" % (command, serial, why, port2))
    try:
        r2 = _send(port2)
    except Exception as e:
        if "write failed" in str(e):
            _SILENT.add(serial)
        raise
    if isinstance(r2, str) and r2.startswith(SYNC_FAILED):
        _SILENT.add(serial)
        if run is not None:
            run.log("  ⚠ USB: %s did not answer the re-send either — one send per command until it answers" % serial)
    else:
        _SILENT.discard(serial)
    return r2


class RadioMon:
    """A console to ONE bench radio, named by its SERIAL, for the helpers that take a connection object (knob_check,
    sct_version, sct_reinit, fh_clear_home, ts_quiet). Each cmd() finds the port NOW (port_wait) and goes through
    _cmd_delivered, the one retry mon() has — so a 1-2 s hub drop costs one re-send, not a refused preflight or an
    unsafe teardown. close() is a no-op: no port is held between commands. selftest T39 holds the preflight, the
    teardown and the recipes to it. last_prompt / last_raw describe the last reply exactly as mon_client's Mon does
    (False / b"" until a reply ends at the prompt), so knob_check can judge only a whole reply (#158)."""
    def __init__(self, serial):
        self.serial = serial
        self.last_prompt, self.last_raw = False, b""

    def cmd(self, command, **kw):
        return _cmd_delivered(self.serial, port_wait(self.serial), command, sink=self, **kw)

    def close(self):
        pass


def port_wait(serial):
    """The radio's port NOW, for any console connection: resolved per call and, through a transient USB drop, the
    bounded wait mon() has always used (_await_reenumeration). Raises BenchError when it does not come back — never
    returns None: `Mon(B.resolve(sid))` handed None to the client and crashed the run with an AttributeError (2026-12-02
    21:40Z, a third member's port dropping during con's keying preparation). selftest T39 holds every caller to it."""
    port = resolve(serial)
    if port is None:
        port = _await_reenumeration(serial)
    if port is None:
        raise BenchError("radio %s is not enumerated" % serial)
    return port


def mon(serial, command, read_secs=12, idle_gap=None):
    """One monitor command. argv only — there is no shell here, so failure 4 cannot recur.

    A DELIBERATE `fault clear` RE-BASELINES. Without this the teardown sees the
    count go BACKWARDS and reports a mid-run REBOOT — which is what it did on the first codecack run
    after the delta check shipped: codecack clears faults between phases (by design, to count them
    per phase), so a correct run was flagged SUSPECT. A guard that cannot tell a deliberate clear
    from a reset is a false-alarm generator, and this is the only place that sees every command."""
    port = port_wait(serial)
    if is_fault_clear(command) and serial in _FAULT_BASE:
        _FAULT_BASE[serial] = 0
    if is_fh_enable_write(command) and serial not in _FH_EN0:
        # read the persisted FH enable BEFORE this run's first `hop on|off` changes it (teardown restores it)
        mm = FH_EN_RE.search(_cmd_delivered(serial, port, "hop", read_secs=10) or "")
        if mm:
            _FH_EN0[serial] = mm.group(1); journal_save()
        else:
            r = _ACTIVE_RUN[0]
            if r is not None:
                r.log("  ⚠ FH enable of %s UNREADABLE before `%s` (firmware without fh= in `hop`?) — the teardown cannot "
                      "restore it" % (serial, command))
    _pwr_note(serial, command, lambda: _cmd_delivered(serial, port, "cfg show", read_secs=12, idle_gap=5))  # saved Tx Power
    _cc_note(serial, command, lambda: _cmd_delivered(serial, port, "dmr2 cc", read_secs=6))   # the saved colour code
    _note_cmd(serial, command)                            # what the teardown must put back
    if is_wipe(command):                                  # save the ring BEFORE it is destroyed
        _note_wipe(serial, save_fault_ring(serial, "reset" if "reset" in str(command).lower() else "dfu")[0])
    kw = {"read_secs": read_secs}
    if idle_gap:
        kw["idle_gap"] = idle_gap
    # No `cfg save` guard here: the run's time-sync pause is `rtc sync pause`, a RAM-only flag the settings store never
    # reads, so no save — the console's or the firmware's own auto-save (armed by any console setter, `chan tone`,
    # `audio ste`) — can persist it. (A pause that was the operator's saved Time Sync itself was persisted that way.)
    # A command that never reached the radio (the port vanished under the write, or the sync got no pong) is sent once
    # more by _cmd_delivered — the one retry, shared with every RadioMon.
    return _cmd_delivered(serial, port, command, **kw)


class BenchError(RuntimeError):
    pass


# ──────────────────────── invariant 3: always PA-safe ────────────────────────
def pa_state(serial):
    """-> (keyed:bool|None, raw). None means UNKNOWN, which is never treated as safe."""
    try:
        r = mon(serial, "rf r 30", read_secs=10)
    except Exception as e:
        return None, str(e)
    import re
    m = re.search(r"reg\s*30\s*=\s*([0-9a-fA-F]{4})", r or "")
    if not m:
        return None, (r or "").strip()[:60]
    v = int(m.group(1), 16)
    return bool(v & 0x40), "%04x" % v


BENCH_KHZ = 440000      # the bench channel every test runs on; the signal path restores it


# WHAT THE OPERATOR HAD, before the preflight's `hop clear` made every radio read N=0. hopidle inferred
# "FH was OFF" from N=0 AFTER the clear and its teardown sent a PERSISTED `hop off` — switching both radios' FH off on every
# run. Recipes that toggle the FH enable restore THIS, not their own read.
FH_PRE_ARMED = {}


PLAN_DIGEST = re.compile(r"digest=([0-9a-f]{16})")


def plan_net_check(digests, log):
    """THE BENCH RADIOS MUST BE ONE NET. One radio came back from a stock flash with NO hop plan
    (v0.0, digest f9899a77…) while the other kept v2.4 armed: between runs the master hopped 2000 channels and the slave sat
    on 440.000, so its background time asks went unanswered (served 0 in 35 idle minutes) — and every preflight printed
    "tx FH: ARMED / rx FH: off" without comparing them. digests: {sid: digest|None}. Returns True when they agree.
    A WARNING, not a VOID: a run clears FH and works on one fixed channel either way — the damage is between runs."""
    vals = {s: d for s, d in digests.items()}
    if None in vals.values():
        log("  PREFLIGHT plan net: a radio's plan digest did not read (%s) — cannot say the radios are one net" % vals)
        return False
    if len(set(vals.values())) == 1:
        log("  PREFLIGHT plan net: all %d radios on plan digest %s — one net" % (len(vals), next(iter(vals.values()))))
        return True
    log("  ⚠ PREFLIGHT plan net: the radios hold DIFFERENT hop plans (%s) — between runs they are NOT one net (FH on "
        "different hopsets; background time sync/Auto Power go unanswered). Restore: `benchctl run ctlqual what=plan "
        "plan_edit=0` (pushes + persists the master's plan)" % ", ".join("%s=%s" % kv for kv in sorted(vals.items())))
    return False


def ts_quiet(m, log, tag, sid):
    """PAUSE BACKGROUND TIME SYNC FOR THE RUN. The slave asks the master for the time every
    Auto Sync period (10 min), retrying up the power levels when unanswered, and the master KEYS ITS PA to answer each
    ask. Measured: one radio 40 asks / 104 retries / 21 unanswered since boot, the other served 21 (~1.2 s on air each).
    Two of those replies, ~20 dB above Low, landed seconds before a txcarrier key (the TinySA read -7.9 dBm BEFORE the
    fire; PA seq +3) — any measurement can be hit by one. `rtc sync pause` blocks the background ask
    at its gate (timesync_wire tsw_enabled). It is RAM only BY CONSTRUCTION: its own flag, never read
    by the settings store, cleared by every boot. (It used to be `rtc sync off` — the operator's Time Sync itself — and a
    firmware auto-save during a paused run persisted it: both radios lost Time Sync, drifted 2.76 s apart and FH lost
    ~31 % per dwell.) The teardown resumes it. ⚠ It also stops corrections being APPLIED, so a recipe that
    exercises time sync declares KEEP_TIMESYNC (True, or a function of its args). Returns False (VOID) if the radio will
    not confirm — including an older build, which has no RAM-only pause."""
    t = " ".join((m.cmd("rtc sync", read_secs=10) or "").split())
    st = re.search(r"time sync: (on|off)", t)
    if not st:
        log("  %s (%s): time-sync state UNREADABLE (got: %s)" % (tag, sid, t[:60] or "<no reply>"))
        return True
    if st.group(1) == "off":          # now truly the operator's: the bench's pause no longer touches this setting
        log("  %s time sync: off (the operator's setting — left alone)" % tag)
        return True
    if "PAUSED by a bench run" in t:  # an interrupted run's pause, read from the radio itself (no reboot since)
        _TS_QUIET.add(sid); journal_save()
        log("  %s time sync: on, ALREADY PAUSED (an interrupted run's, RAM only) — teardown resumes it" % tag)
        return True
    r = " ".join((m.cmd("rtc sync pause", read_secs=8) or "").split())
    if "time sync PAUSED" not in r:
        log("  ⛔ %s (%s): `rtc sync pause` not confirmed (%s) — VOID (an older build has no RAM-only pause)"
            % (tag, sid, r[:60] or "<no reply>"))
        return False
    _TS_QUIET.add(sid); journal_save()
    log("  %s time sync: PAUSED for the run (background asks/replies key the PA; teardown turns it back on)" % tag)
    return True


def restore_ts(log, _mon=None):
    """resume background time sync where this run paused it (`rtc sync resume`) — checked, never silent. A resume whose
    reply is missing or unconfirmed is judged by the radio's own status, read back (`rtc sync`, a read), never by the
    reply alone: a hub port that drops for 1-2 s as the command goes out loses the reply of a resume that landed (#127:
    four rc=4 teardowns in the #70 S3 series s_f70b, 2026-12-13 21:24Z -> 12-14 01:38Z — each a drop at exactly this
    command in journalctl, and each radio then reading on, not paused). Only a status that reads on or off and NOT
    paused by a bench run clears the mark; still paused, or unreadable, fails as before."""
    _mon = _mon or mon; ok = True
    for sid in sorted(_TS_QUIET):
        try:
            r = " ".join((_mon(sid, "rtc sync resume", read_secs=8) or "").split())
        except Exception as e:
            r = "raised %s" % (e,)
        if "time sync RESUMED" in r:
            log("  time sync %s: resumed (paused for the run)" % sid)
            _TS_QUIET.discard(sid)
            continue
        try:
            t = " ".join((_mon(sid, "rtc sync", read_secs=10) or "").split())
        except Exception as e:
            t = "raised %s" % (e,)
        st = re.search(r"time sync: (on|off)", t)
        if st and "PAUSED by a bench run" not in t:
            log("  time sync %s: resumed — its reply was lost (%s), and `rtc sync` reads %s, not paused"
                % (sid, r[:40] or "<no reply>", st.group(1)))
            _TS_QUIET.discard(sid)
        else:
            ok = False
            log("  ⚠ time sync %s: `rtc sync resume` NOT confirmed (%s) and `rtc sync` reads %s — the radio is NOT syncing "
                "until it reboots; run `rtc sync resume`" % (sid, r[:60] or "<no reply>",
                                                             "still PAUSED" if st else "nothing readable (%s)" % (t[:40] or "<no reply>")))
    return ok


def restore_pwr(log, _mon=None):
    """put every radio whose TX power this run changed back on its channel's SAVED Tx Power (read before the run's first
    power write): a fixed level with `rf pwr <level>` (RAM only, as the run's own write was), Auto with `txpwr auto` — each
    checked against its own reply; then `cfg show` must still read that saved value (a run whose `txpwr` change was SAVED moved
    it: logged and failed, not fixed — only the operator saves). A failed restore stays journalled for the next teardown."""
    _mon = _mon or mon; ok = True
    for sid in sorted(_PWR0):
        want = _PWR0[sid]
        cmd = "txpwr auto" if want == PWR_AUTO else "rf pwr %s" % PWR_NAMES[want]
        name = "Auto" if want == PWR_AUTO else PWR_NAMES[want]
        try:
            r = " ".join((_mon(sid, cmd, read_secs=8) or "").split())
            done = ("Tx Power = Auto" in r) if want == PWR_AUTO else (("TX power level=%s " % name) in (r + " "))
            if not done:
                ok = False
                log("  ⚠ TX power %s: restore to the saved %s NOT confirmed (%s) — run `%s`" % (sid, name, r[:60] or "<no reply>", cmd))
                continue
            m = FLASH_PWR_RE.search(_mon(sid, "cfg show", read_secs=12, idle_gap=5) or "")
            if m is None:
                log("  TX power %s: restored to the saved %s (⚠ the saved value did not re-read)" % (sid, name))
            elif int(m.group(1)) != want:
                ok = False
                log("  ⚠ TX power %s: restored live to %s, but the SAVED Tx Power now reads %s — this run's `txpwr` change was "
                    "saved; set Tx Power on the radio to put it back" % (sid, name, m.group(1)))
            else:
                log("  TX power %s: this run changed it -> restored to the channel's saved %s" % (sid, name))
            del _PWR0[sid]
        except Exception as e:
            ok = False
            log("  ⚠ TX power %s: restore FAILED (%s) — run `%s`" % (sid, e, cmd))
    journal_save()
    return ok


def restore_cc(log, _mon=None):
    """put every radio whose colour code this run changed back on its channel's SAVED colour code (read before the run's
    first write), with the run's own setter (`dmr2 cc <n>`, which store-on-change saves): its reply must say "colour code set" and
    `dmr2 cc` must then read it as the saved value. A failed restore stays journalled for the next teardown."""
    _mon = _mon or mon; ok = True
    for sid in sorted(_CC0):
        want = _CC0[sid]; cmd = "dmr2 cc %d" % want
        try:
            r = " ".join((_mon(sid, cmd, read_secs=6) or "").split())
            if "colour code set" not in r:
                ok = False
                log("  ⚠ colour code %s: restore to the saved %d NOT confirmed (%s) — run `%s`" % (sid, want, r[:60] or "<no reply>", cmd))
                continue
            back = " ".join((_mon(sid, "dmr2 cc", read_secs=6) or "").split())
            if ("saved as %d)" % want) not in back:             # the SAVED value (the live one applies on the next idle tick)
                ok = False
                log("  ⚠ colour code %s: set %d, but it reads back %s — run `%s`" % (sid, want, back[:60] or "<no reply>", cmd))
                continue
            log("  colour code %s: this run changed it -> restored to the channel's saved %d" % (sid, want))
            del _CC0[sid]
        except Exception as e:
            ok = False
            log("  ⚠ colour code %s: restore FAILED (%s) — run `%s`" % (sid, e, cmd))
    journal_save()
    return ok


def fh_clear_home(m, log, tag, sid):
    """Preflight FH guard: if a flash/power-cycle re-armed the saved hop plan, CLEAR it (RAM only — the saved plan and
    FH-on survive); armed or not, put the radio back on BENCH_KHZ (#170: an off radio can still sit on its last hop
    channel). `hop clear` does not retune, so a cleared
    radio stayed on its LAST HOP CHANNEL (one radio read khz=439525 against a TX on 440000) and every following "receiver
    delivers nothing" result was a radio 475 kHz away — read for a while as a deaf-after-boot bug. Returns False
    (VOID the run) if the plan will not clear or the bench channel will not lock. selftest T15 proves it on a radio."""
    hs = m.cmd("hop", read_secs=10) or ""
    hm = re.search(r"hop\s+(RANGE|LIST)\s+N=(\d+)", hs)
    if not hm:
        log("  %s (%s): FH state UNREADABLE (got: %s)" % (tag, sid, " ".join(hs.split())[:60] or "<no reply>"))
        return True
    # the FIRST read is the operator's state; a post-reboot re-read is not. a journalled plan restore means an
    # interrupted run cleared it — the operator's state was ARMED.
    FH_PRE_ARMED.setdefault(sid, int(hm.group(2)) > 0 or sid in _FH_TOUCHED)
    if int(hm.group(2)) == 0:
        # Off is not "on the bench channel" (#170): `hop clear` does not retune, so a radio whose plan was cleared
        # without the retune below (a recipe's own `hop clear`, an interrupted run) sits on its last hop channel with FH
        # off. Retune it as the armed branch does; a channel that will not lock VOIDs the run the same way. Who cleared
        # it is said from the right record: this run (_FH_RUN) or an interrupted earlier one (only in the journal).
        why = (" — cleared earlier in this run" if sid in _FH_RUN else
               " — CLEARED BY AN INTERRUPTED RUN (restore journal); teardown reloads the stored plan" if sid in _FH_TOUCHED
               else "")
        t = " ".join((m.cmd("rf freq %d" % BENCH_KHZ, read_secs=12) or "").split())
        if "LOCKED" not in t:
            log("  ⛔ %s (%s): FH off%s, but the bench channel %d kHz did NOT lock (%s) — VOID"
                % (tag, sid, why, BENCH_KHZ, t[:60]))
            return False
        log("  %s FH: off%s; on %d kHz (LOCKED)" % (tag, why, BENCH_KHZ))
        return True
    log("  %s FH: ARMED %s N=%s — CLEARING for the run (teardown reloads the stored plan)" % (tag, hm.group(1).lower(), hm.group(2)))
    _FH_TOUCHED.add(sid); _FH_RUN.add(sid); journal_save()
    m.cmd("hop clear", read_secs=8)
    hs2 = m.cmd("hop", read_secs=10) or ""
    hm2 = re.search(r"hop\s+(RANGE|LIST)\s+N=(\d+)", hs2)
    if not (hm2 and int(hm2.group(2)) == 0):
        log("  ⛔ %s (%s): FH STILL ARMED after `hop clear` (got: %s) — VOID" % (tag, sid, " ".join(hs2.split())[:60]))
        return False
    t = " ".join((m.cmd("rf freq %d" % BENCH_KHZ, read_secs=12) or "").split())
    if "LOCKED" not in t:
        log("  ⛔ %s (%s): FH cleared but the bench channel %d kHz did NOT lock (%s) — VOID" % (tag, sid, BENCH_KHZ, t[:60]))
        return False
    log("  %s FH: cleared -> off, back on %d kHz (LOCKED)" % (tag, BENCH_KHZ))
    return True


def _pa_first(log):
    """EVERY RADIO'S PA FIRST, THEN EACH RADIO'S FULL TEARDOWN. make_safe used to tear ONE radio down
    completely (abort, dmr2 stop, pa safe, pa, reg30, dash on, fault: ~18 s for the local one) before it touched the next, so
    the SECOND radio's PA was first addressed ~22 s after the signal. MEASURED (a vbert run): the sender was the second
    radio, and the `ptt sim` press due at +18 s keyed its PA DURING the teardown. This
    pass breaks every radio's console loop, cancels its press schedule and drops its PA before anything slow runs. make_safe's
    per-radio loop below repeats `pa safe` and reads the interlocks back: that loop is still the PROOF (pa_state); this pass
    only makes it FAST. Best-effort per command, but every reply is checked (R-C1)."""
    for sid in bench_serials():
        # BREAK ANY RUNNING LOOP FIRST. A radio inside `dmr2 rx`/`dmr2 rx ... ptt` is not
        # reading the REPL, so every command below is swallowed and make_safe reports "PA state
        # UNKNOWN" for a radio that is merely busy. Mon.abort() sends bare ESCs (no newline — a
        # newline is what defeated the abort when this was first tried) and enough of them for a
        # NESTED loop, which walkie is. Best-effort: a radio that is idle just discards them.
        try:
            _p = resolve(sid)
            if _p:
                from mon_client import Mon as _M
                _m = _M(_p)
                try:
                    _m.abort()
                finally:
                    _m.close()
        except Exception:
            pass
        # A PENDING `ptt sim` SCHEDULE OUTLIVED EVERY TEARDOWN: nothing in make_safe touched it (`dmr2 stop`, `pa`,
        # `pa safe` drop the PA NOW but leave the schedule), so a run killed mid-schedule (taps= up to 8 presses <= 295 s, gaps <= 60 s)
        # keyed the front-panel over again, UNSUPERVISED, after "PA forced OFF". Cancelled FIRST, checked by its success echo (R-C1):
        # `ptt sim 0` answers "held for 0 ms". (B1's firmware half: `pa safe` / `dmr2 stop` cancel it too and latch the lockout.)
        try:
            _r = mon(sid, "ptt sim 0", read_secs=6) or ""
            if "held for 0 ms" not in _r:
                log("  ⚠ SAFE-STOP: %s did not confirm `ptt sim 0` (no 'held for 0 ms') — a simulated press schedule may still "
                    "be pending. Got: %s" % (sid, " ".join(_r.split())[:70] or "<no reply>"))
        except Exception:
            pass
        try:
            _p = mon(sid, "pa safe", read_secs=10) or ""
            if "PA forced OFF" not in _p:
                log("  ⚠ SAFE-STOP: %s did not confirm its FIRST `pa safe` — the per-radio pass retries it and proves the "
                    "result. Got: %s" % (sid, " ".join(_p.split())[:70] or "<no reply>"))
        except Exception:
            log("  ⚠ SAFE-STOP: %s first `pa safe` raised — the per-radio pass retries it" % sid)


def make_safe(procs, log, journal=True):
    """Kill everything, then PROVE the PA is off. An unverifiable radio is reported loudly, never
    assumed safe: a silent assumption once let an unattended transmission go unnoticed."""
    procs.kill_all()
    kill_hackrf_all()                                  # the in-container captures/replays too (cmd_safe did; make_safe did not)
    ok = True
    _answered = []
    _pa_first(log)
    for sid in bench_serials():
        # BEST-EFFORT, BUT NOT UNCHECKED. This is the PA-safety teardown, and a command
        # placed here whose failure is swallowed can rot silently: if `dmr2 stop` is ever renamed or
        # missing from the flashed build, the REPL answers "? unknown", the except swallows it, and the
        # cleanup quietly stops cleaning up. (That is exactly how this line arrived: it replaced
        # `voice dmr stop`, which had itself decayed into a near no-op nobody noticed.) The pa_state
        # check below remains the real guarantee — this only makes the degradation VISIBLE.
        # ⚠ CHECK FOR THE SUCCESS RESPONSE, NOT A FAILURE STRING — the project's own rule, and this
        # line broke it. It used to look for "? unknown", which the REPL emits only when the TOP-LEVEL
        # command is absent. Fault injection proved that useless for the likelier case:
        # `dmr2 <bad-subcommand>` reaches cmd_dmr2 and prints its USAGE text, so a renamed or removed
        # `stop` would leave the cleanup silently doing nothing and the guard would say nothing.
        # `dmr2 stop` answers "DMR torn down" on success (outside DMR, "not in DMR — nothing torn down", also a
        # success — it leaves an FM receiver armed); anything else is a failure, whatever it says.
        try:
            _r = mon(sid, "dmr2 stop", read_secs=8) or ""
            if "torn down" not in _r:
                log("  ⚠ SAFE-STOP: %s did not confirm `dmr2 stop` (no 'torn down') — cleanup was a "
                    "NO-OP. Got: %s" % (sid, " ".join(_r.split())[:70] or "<no reply>"))
        except Exception:
            pass
        # DRIVE THE INTERLOCKS, DO NOT ONLY READ reg30. The operator reported the
        # radios "keying, low power" while this check said clear — and it WAS saying clear honestly,
        # because reg30 is the AT1846S MODE and nothing more. The firmware's own PA gate is `pa safe`
        # (misc_cmds.inc.c): PE5 low (external PA enable OFF), DAC0=0 (APC drive off), tx_on=0,
        # reg0x0A back to RX bias, PE6=RX. Those are the PRIMARY interlocks; reg30 is the SECONDARY one. A panic
        # button that asserts the secondary interlock and leaves the primary one untouched is not a panic button.
        try:
            _p = mon(sid, "pa safe", read_secs=10) or ""
            if "PA forced OFF" not in _p:
                log("  ⚠ SAFE-STOP: %s did not confirm `pa safe` — the PRIMARY interlocks (PE5/DAC0) "
                    "may be untouched. Got: %s" % (sid, " ".join(_p.split())[:70] or "<no reply>"))
                ok = False
        except Exception:
            log("  ⚠ SAFE-STOP: %s `pa safe` raised — PRIMARY interlocks UNVERIFIED" % sid); ok = False
        # and READ them back: `pa` status prints PE5 and DAC0, so the claim can be checked not assumed
        try:
            _st = mon(sid, "pa", read_secs=10) or ""
            # LOG THE VALUES, not just the absence of a warning. A safety claim that is only visible
            # when it FAILS cannot be audited afterwards — and this teardown is quoted in every run's
            # result. PE5 and DAC0 are the primary interlocks; print them every time.
            for _ln in _st.splitlines():
                _t = " ".join(_ln.split())
                if "DANGER" in _t:
                    log("  SAFE-CHECK %s: *** %s ***" % (sid, _t[:90])); ok = False
                elif "PE5" in _t or "DAC0" in _t:
                    log("  SAFE-CHECK %s: %s" % (sid, _t[:90]))
        except Exception:
            pass

        keyed, raw = pa_state(sid)
        if keyed is False:
            _answered.append(sid)                     # proven off: safe to retune in restore_chan below
        if keyed is None:
            log("  SAFE-CHECK %s: NO ANSWER (%s) — PA state UNKNOWN" % (sid, raw)); ok = False
        elif keyed:
            log("  SAFE-CHECK %s: *** STILL KEYED reg30=%s ***" % (sid, raw)); ok = False
        else:
            log("  SAFE-CHECK %s: reg30=%s tx_on clear" % (sid, raw))
            # GIVE THE OPERATOR THEIR SCREEN BACK. _common.run_call (and five recipes) send
            # `dash off` for capture hygiene and nothing turned it on again, so after a run the front panel
            # stayed FROZEN on its last frame — seen on a bench radio after fhrejoin: "IDLE TX" and AF 57 % on a
            # radio that `status` said was RX with the PA off. Only after the PA is proven off.
            try:
                mon(sid, "dash on", read_secs=5)
            except Exception:
                log("  ⚠ %s: `dash on` failed — the front panel may still show a frozen frame" % sid)

        # REPORT THE FAULT DELTA so the run can be QUALIFIED.
        # ⚠ This deliberately does NOT touch `ok`. "the measurement is suspect" and "the PA is not
        # proven off" are different verdicts; conflating them would return rc=4 (PA NOT PROVEN OFF) on
        # a perfectly safe teardown, which is the false alarm task already exists for.
        _ftxt = ""
        try:
            _ftxt = mon(sid, "fault", read_secs=10) or ""
            _fc, _fl = parse_faults(_ftxt)
        except Exception:
            _fc, _fl = None, ""
        _b = _FAULT_BASE.get(sid)
        _pre = _FAULT_PRE.get(sid, 0)          # raised before a deliberate wipe, saved at the time
        if _pre:
            log("  ⚠ FAULTS %s: +%d raised BEFORE a deliberate reboot this run (ring saved to the run dir) "
                "— ⚠ THIS MEASUREMENT IS SUSPECT" % (sid, _pre))
        if _fc is None:
            log("  FAULTS %s: UNREADABLE — run UNQUALIFIED (an absent measurement, not a zero)" % sid)
        elif _b is None:
            log("  FAULTS %s: %d since boot (no preflight baseline — per-run delta UNKNOWN)"
                % (sid, _fc))
            if _fc:   # no baseline (con, NO_PREFLIGHT recipes) = no delta to trigger the save below; keep the
                      # ring anyway (the text is already in hand — no extra serial read) so `benchctl faults` sees it
                save_fault_ring(sid, "teardown", _read=lambda _t=_ftxt: _t)
        elif _fc > _b:
            log("  ⚠ FAULTS %s: +%d RAISED DURING THIS RUN (total %d)%s — ⚠ THIS MEASUREMENT IS "
                "SUSPECT; the ring is saved to the run dir"
                % (sid, _fc - _b, _fc, (" last=E-%s" % _fl) if _fl else ""))
            save_fault_ring(sid, "teardown")          # the evidence, before the next run can wipe it
        elif _fc < _b:
            # The counter went BACKWARDS. A deliberate `fault clear` is already accounted for —
            # mon() re-baselines on it — so by elimination this is a RESET: the radio rebooted mid-run
            # and any fault raised before that point is GONE. Reporting "+0" here, which the plain else
            # branch would do, is the most misleading possible line: a clean bill of health for the one
            # event that most invalidates a run.
            log("  ⚠ FAULTS %s: counter went BACKWARDS %d -> %d with no `fault clear` — the radio "
                "RESET mid-run and earlier faults were LOST. ⚠ THIS MEASUREMENT IS SUSPECT" % (sid, _b, _fc))
        else:
            log("  FAULTS %s: +0 during this run (total since boot %d)" % (sid, _fc))
    if not restore_utc(log):
        ok = False                       # a clock left off UTC is not the radio the operator had
    if not restore_chan(log, sids=_answered):
        ok = False                       # nor is one left on the run's channel (BEFORE restore_fh: `plan load` re-arms FH)
    if not restore_fh(log):
        ok = False                       # nor is one off its saved hop plan / FH enable
    if not restore_ts(log):
        ok = False                       # a radio left not syncing is not the radio the operator had
    if not restore_pwr(log):
        ok = False                       # nor is one left on a run's TX power instead of its channel's saved one
    if not restore_cc(log):
        ok = False                       # nor on a run's colour code (a channel field: store-on-change saves it)
    if not restore_diag(log):
        ok = False                       # a test tone/pattern left ON is not a safe radio to hand back
    if journal:
        journal_save()                   # what is still pending (a failed resume) stays journalled
    return ok


def restore_chan(log, _mon=None, sids=None):
    """every teardown puts each radio whose PA was proven off back on BENCH_KHZ. It ran only on
    the SIGNAL path, so a recipe that RETURNED (or raised) off-channel — qualify/hrfsens freq=436325, vbert target=oracle
    freq=, accept stage 2 ending on 479.5 MHz — handed both radios back there (436.325 is the amateur-satellite
    sub-band), and restore_fh's `plan load` does not retune a radio whose FH is off. Checked: the reply must say LOCKED.
    Runs BEFORE restore_fh, so a radio the run's plan touched is re-armed onto its plan after this.
    a radio this run did NOT touch the plan of, and which is HOPPING (fh=on, N>0 — the operator's saved plan,
    the between-runs state relies on; a fresh flash re-arms it), is left on its hop: restore_fh would not re-arm it,
    so the retune would strand it on 440 and cost the next arm the full cold entry (R-R7)."""
    _mon = _mon or mon; ok = True
    for sid in (sids if sids is not None else bench_serials()):
        if sid not in _FH_TOUCHED:
            try:
                h = _mon(sid, "hop", read_secs=10) or ""
            except Exception:
                h = ""
            hm = re.search(r"\bhop\s+(?:RANGE|LIST)\s+N=(\d+)", h); fm = FH_EN_RE.search(h)
            # and FH was ON before this run: a radio a run turned on (hop on) is not the operator's hop
            if hm and fm and int(hm.group(1)) > 0 and fm.group(1) == "on" and _FH_EN0.get(sid, "on") == "on":
                log("  CHANNEL %s: hopping its saved plan (N=%s, fh=on) — left on it" % (sid, hm.group(1)))
                continue
        try:
            o = " ".join((_mon(sid, "rf freq %d" % BENCH_KHZ, read_secs=10) or "").split())
        except Exception as e:
            ok = False
            log("  ⚠ CHANNEL %s -> %d kHz: restore FAILED (%s)" % (sid, BENCH_KHZ, e)); continue
        if "PLL LOCKED" in o:                    # the `rf freq` reply: "-> PLL LOCKED" / "-> PLL unlock (...)"
            log("  CHANNEL %s -> %d kHz: LOCKED" % (sid, BENCH_KHZ))
        else:
            ok = False
            log("  ⚠ CHANNEL %s -> %d kHz: NOT CONFIRMED (%s) — the radio may still be on the run's channel"
                % (sid, BENCH_KHZ, o[:60] or "<no reply>"))
    return ok


def restore_diag(log, _mon=None):
    """switch OFF every test state this run left on (_DIAG_OFF), checked against the reply text. Returns False if
    any could not be confirmed off — the run is then NOT safe=True, because the radio would air a tone or a pattern."""
    _mon = _mon or mon; ok = True
    for sid in bench_serials():
        for key in sorted(_DIAG_ON.get(sid, ())):
            off, want = _DIAG_OFF[key]
            if key == "tape":
                _save_test_tape(sid, log, _mon)   # re-arming zeroes the tape: keep the run's evidence first
            try:
                r = " ".join((_mon(sid, off, read_secs=10) or "").split())
            except Exception as e:
                r = "raised %s" % e
            good = (want[0] in r and not any(x in r for x in want[1])) if isinstance(want, tuple) else want in r
            if good and "REJECTED" not in r:
                log("  TEST STATE %s: `%s` was left on by this run -> `%s` confirmed" % (sid, key, off))
            else:
                ok = False
                log("  ⚠ TEST STATE %s: `%s` left on and `%s` NOT confirmed (%s) — reboot the radio before use"
                    % (sid, key, off, r[:60] or "<no reply>"))
    _DIAG_ON.clear()
    return ok


def _save_test_tape(sid, log, _mon):
    """a test tape (qualify rxtape=, ctlrx, dmr2rx) left armed is often the ONLY record of why its run failed —
    an exception path never reached the recipe's own dump — and `sct tape fault` zeroes it. Dump it to the run dir first
    when it holds records. Never raises; no run dir (selftest stubs) = nothing to write to, so nothing is read."""
    run = _ACTIVE_RUN[0]
    if run is None:
        return
    try:
        st = _mon(sid, "sct tape stat", read_secs=10) or ""
        m = re.search(r"\brecords=(\d+)", st)
        if not m or int(m.group(1)) == 0:
            return
        dmp = _mon(sid, "sct tape dump 0 d3000", read_secs=180, idle_gap=40) or ""
        path = os.path.join(run.dir, "scttape-%s-%s-teardown.txt" % (sid, _now().strftime("%H%M%S")))
        with open(path, "w", newline="") as f:
            f.write(st + "\n" + dmp)
        log("  TEST TAPE %s: %s records saved before the re-arm -> %s" % (sid, m.group(1), os.path.basename(path)))
    except Exception as e:
        log("  TEST TAPE %s: could not be saved (%s)" % (sid, e))


def restore_fh(log, _mon=None):
    """hand the operator back the radio they SAVED: on every radio whose RAM hop plan this run changed, `plan
    load` re-reads the stored plan exactly as a boot does (validated; arms FH). Checked against its own reply and the
    `hop` read-back — never silent. A firmware without `plan load` (pre-) is told to power-cycle instead.
    first it drops a burst-FH bench override (`hop burst chan`): the radio follows its CHANNEL's Burst FH again. A reply
    still saying BENCH OVERRIDE fails the restore (journalled, retried); any other reply — a build without per-channel burst
    FH — is logged and passes (such a build's burst FH is RAM state a reboot clears). the same command drops the
    concealment override (`hop burst conceal on|off`) back to the radio's Hop Conceal setting; an active one prints BENCH
    OVERRIDE in the same words, so this one check covers both."""
    _mon = _mon or mon; ok = True
    for sid in bench_serials():
        if sid not in _FH_TOUCHED:
            continue
        try:
            rb = " ".join((_mon(sid, "hop burst chan", read_secs=8) or "").split())
            if "BENCH OVERRIDE" in rb:
                ok = False
                log("  ⚠ burst FH %s: `hop burst chan` did not drop the bench override (%s) — the radio is NOT on its channel's"
                    " Burst FH; run `hop burst chan`" % (sid, rb[:80]))
                continue
            log("  burst FH %s: %s" % (sid, ("back on the channel's setting" if "the channel's" in rb
                                             else "no per-channel burst FH on this build (%s)" % (rb[:50] or "<no reply>"))))
            # `plan load stored` = the saved record VERSION INCLUDED (a bare `plan load` keeps a newer live plan,
            #   which is what a run's `plan force` leaves); an older firmware ignores the word and loads as before
            r = " ".join((_mon(sid, "plan load stored", read_secs=10) or "").split())
            h = re.search(r"hop\s+(RANGE|LIST)\s+N=(\d+)", _mon(sid, "hop", read_secs=10) or "")
            n = h.group(2) if h else "?"
            if "plan loaded from flash" in r:
                log("  FH %s: this run changed the RAM hop plan -> stored plan reloaded, hop N=%s" % (sid, n))
            elif "no stored plan" in r:
                log("  FH %s: this run changed the RAM hop plan; NO stored plan on the radio — left as the run set it (N=%s)"
                    % (sid, n))
            else:
                ok = False
                log("  ⚠ FH %s: `plan load` not confirmed (%s) — the radio is NOT on its saved hop plan; power-cycle it"
                    % (sid, r[:60] or "<no reply>"))
                continue
        except Exception as e:
            ok = False
            log("  ⚠ FH %s: stored-plan reload FAILED (%s) — power-cycle it to re-arm FH" % (sid, e))
            continue
        _FH_TOUCHED.discard(sid)         # only a CONFIRMED reload leaves the journal; a failed one is retried
    _FH_TOUCHED.intersection_update(set(bench_serials()))
    # the persisted FH enable, put back where this run's `hop on|off` changed it
    for sid in sorted(_FH_EN0):
        want = _FH_EN0[sid]
        try:
            mm = FH_EN_RE.search(_mon(sid, "hop", read_secs=10) or "")
            if mm and mm.group(1) == want:
                log("  FH enable %s: %s (as the operator had it)" % (sid, want))
                del _FH_EN0[sid]; continue
            r = " ".join((_mon(sid, "hop " + want, read_secs=8) or "").split())
            if "Saved to flash" in r:
                log("  FH enable %s: this run changed it -> restored to %s and saved" % (sid, want))
                del _FH_EN0[sid]
            else:
                ok = False
                log("  ⚠ FH enable %s: `hop %s` not confirmed saved (%s) — the radio's SAVED FH enable is not the "
                    "operator's; run `hop %s`" % (sid, want, r[:60] or "<no reply>", want))
        except Exception as e:
            ok = False
            log("  ⚠ FH enable %s: restore FAILED (%s) — run `hop %s`" % (sid, e, want))
    journal_save()
    return ok


def restore_utc(log, _set=None):
    """A run that wrote any radio's clock leaves EVERY bench radio on host UTC (all: a slave follows the master over the
    air, so a skewed master drags the rest). Checked — the reply must say `rtc set`; never silent."""
    if not _RTC_TOUCHED:
        return True
    _set = _set or rtc_set_utc
    who = ", ".join(sorted(_RTC_TOUCHED)); ok = True
    for sid in bench_serials():
        try:
            v, r = _set(sid)
            good = "rtc set" in r.lower()
            ok = ok and good
            log("  RTC %s: this run moved a clock (%s) -> restored to UTC %s%s"
                % (sid, who, time.strftime("%H:%M:%S", time.gmtime(v)), "" if good else
                   "  ⚠ NOT CONFIRMED: " + (" ".join(r.split())[:50] or "<no reply>")))
        except Exception as e:
            ok = False
            log("  ⚠ RTC %s: UTC restore FAILED (%s) — run `benchctl run rtcskew set=now`" % (sid, e))
    if ok:
        _RTC_TOUCHED.clear()             # a failed restore stays journalled for the next teardown
    journal_save()
    return ok


_CLIENT_GONE = [False]


def client_gone(run):
    """the client that started this run has gone (stdout is a closed pipe). Treated exactly as a HANG-UP — the
    same path as SIGHUP over `ssh -tt` (cmd_run's _sig): stdout/stderr go to /dev/null so nothing else can raise on
    them, the fact goes into run.log, and the run's own SIGHUP handler is raised so it TEARS DOWN (PA off, restores,
    RUN END, rc=2). Once only. With no handler installed (not inside cmd_run) the run just carries on into its log."""
    if _CLIENT_GONE[0]:
        return
    _CLIENT_GONE[0] = True
    try:
        _dn = os.open(os.devnull, os.O_WRONLY); os.dup2(_dn, 1); os.dup2(_dn, 2)
        sys.stdout = sys.stderr = open(os.devnull, "w")
    except OSError:
        pass
    try:
        run._log.write("%s STDOUT LOST — the client that started this run is gone; treated as a hang-up\n"
                       % _now().strftime("%H:%M:%S")); run._log.flush()
    except (OSError, ValueError):
        pass
    if callable(signal.getsignal(signal.SIGHUP)):
        os.kill(os.getpid(), signal.SIGHUP)


# ──────────────────── invariants 5 & 6: provenance + immutable artifacts ────────────────────
class Run:
    def __init__(self, recipe, args):
        self.recipe, self.args = recipe, args
        self.stamp = _now().strftime("%Y%m%dT%H%M%SZ")
        self.dir = os.path.join(RUNS, "%s-%s" % (self.stamp, recipe))
        os.makedirs(self.dir, exist_ok=True)
        self.procs = Procs()
        self._jsonl = open(os.path.join(self.dir, "results.jsonl"), "a")
        self._log = open(os.path.join(self.dir, "run.log"), "a")
        _ACTIVE_RUN[0] = self                  # where a saved fault ring goes
        os.environ["MON_WIRELOG"] = self.dir   # every console byte of this run -> <run>/wire.log
                                               # (inherited by dfu_send & every child; mon_client._WireLog)

    def log(self, msg):
        line = "%s %s" % (_now().strftime("%H:%M:%S"), msg)
        # THE FILE FIRST, THEN THE TERMINAL. It was print-then-write: when the ssh client that started
        # the run went away (a local `timeout 590`) the print raised BrokenPipeError (Python ignores
        # SIGPIPE, so EPIPE surfaces as an exception), the line never reached run.log, and every later log — including
        # `teardown:` in cmd_run's finally — raised again, so make_safe never ran and there was no RUN END. The radios
        # carried the run's state (+90 s clock, APC caps, FH cleared) until the next run's journal repaired them.
        self._log.write(line + "\n"); self._log.flush()
        try:
            print(line, flush=True)
        except (OSError, ValueError):
            client_gone(self)


    def record(self, rx_required=True, **kw):
        """A call is SCORED only with positive evidence that it happened. Missing provenance =>
        INVALID, excluded from every statistic. Failure 5 was 16 non-calls counted as VOID.

        PROVENANCE MUST MATCH THE MEASUREMENT. The default demands an RX answer, because a call
        scored on sub-frames is only meaningful if the receiver spoke. But a TX-side measurement —
        RMS deviation off an IQ capture — does not involve the receiver at all, and requiring one
        throws away good data whenever the RX is unwell. That is not hypothetical: the RX SCT
        decays after 2-3 calls in a session, which would invalidate every deviation
        measurement taken after it, for a reason with no bearing on what was being measured.

        `rx_required=False` drops ONLY the RX-answered condition. Everything else still applies: the
        TX must have keyed and relayed, and the recipe is responsible for proving its own TX-side
        evidence (e.g. an IQ capture of adequate size) before it records anything.
        """
        need = ("relayed", "rx_answered", "sub_frames") if rx_required else ("relayed",)
        missing = [k for k in need if kw.get(k) in (None, "")]
        invalid = missing or (rx_required and not kw.get("rx_answered")) or (kw.get("relayed") or 0) <= 0
        kw["valid"] = not invalid
        kw["rx_required"] = rx_required
        kw["invalid_reason"] = ("missing:" + ",".join(missing)) if missing else (
            "rx_did_not_answer" if (rx_required and not kw.get("rx_answered")) else
            ("relayed=%s" % kw.get("relayed")) if (kw.get("relayed") or 0) <= 0 else "")
        kw["t"] = _now().isoformat()
        self._jsonl.write(json.dumps(kw) + "\n"); self._jsonl.flush()
        return kw

    def artifact(self, name):
        """Run-scoped path. Recipes never delete: failure 6 threw away the one capture that mattered."""
        return os.path.join(self.dir, name)

    def close(self):
        for f in (self._jsonl, self._log):
            try: f.close()
            except Exception: pass


# ────────────────────── invariant 8: preflight or refuse ──────────────────────
# ── STICKY KNOBS: (query command, the text a CLEAN radio prints, the command that restores it) ──
# Every expected value here was read out of the FIRMWARE SOURCE, not guessed:
#   g_sct_gap_us=0, g_sct_gap_relay=0 (sct.inc.c)
#   (the three g_dmr_tx* knobs once listed here were RETIRED by task — see the note below)
#   g_dmr_rearmup=0 (voice_paths.inc.c)  g_skipfld_n=0 (sct.inc.c)
#
# WHY LITERAL TEXT AND NOT A PARSED NUMBER: these knobs print in different bases and units (0x12b,
# "0 ms", "0 us every 10 writes", "OFF", "(empty"). Parsing them invites exactly the base confusion
# that made `sct gap 1000` mean 4096 us and `rf pb9duty d6` mean 6. The string a clean radio prints
# has no notation to get wrong.
#
# THIS IS THE SET OF KNOBS RECIPES ARM THAT THE PREP DOES NOT RE-SET EVERY CALL — i.e. exactly those
# that can survive one run and silently become the next run's baseline. Derived by diffing the command
# strings in recipes/ against oracle_prefill.py. ADD TO IT when a recipe learns to arm something new.
# The 4th field is the ROLE the knob is armed on. Every entry here is armed on the TX radio
# (recipes send them to B.TX_ID). The scoping exists because the two radios have historically run
# DIFFERENT builds, and querying a TX knob on an RX whose firmware never had the command returns a
# help dump or "bad type" — a BUILD DIFFERENCE, not a leaked arm. Scope the check, or it cries
# wolf on the radio nobody armed.
RF_KNOB_DEFAULTS = [
    # No `rf pb9duty`: it retired with the 868 "PB9 TX-bias" block — PB9 is stock's BEEP PWM output (beep.inc.c).
    ("sct gap",           "gap = 0 us",             "sct gap 0",           "tx"),
    ("sct skipfld",       "(empty",                 "sct skipfld clear",   "tx"),
    # No `hw txsettle`, `hw txmodout`, `hw txinject`: retired from the firmware (no dispatcher entry, no backing
    # variable). Preflight detects a listed knob the build does not support ("NOT SUPPORTED BY THIS BUILD — an arm on it
    # would change nothing") and FAILS THE RUN, so a stale entry blocks every recipe.
    # ⇒ The header above says "ADD TO IT when a recipe learns to arm something new". The other half: REMOVE FROM IT
    # WHEN A KNOB IS RETIRED, in the same change that retires it. A knob sweep and this table are one edit, not two.
    # eyesweep sweeps this (the reference-leg VAR6 override). Default 0 = per-unit cal;
    # a left-on literal (e.g. 0x1216) silently over-drives the modulator on the next run's baseline —
    # the exact leak this set exists to stop. eyesweep restores it itself, but that does not run if
    # the recipe is killed/timed out, so it belongs here too.
    # (formerly `voice dmr txtail`; `voice dmr rearmup` is not listed: g_dmr_rearmup has no reference in the drivers,
    # so it would guard a knob that cannot affect anything.)
    ("dmr2 txtail",       "(VAR6) = 0x0000",         "dmr2 txtail 0",       "tx"),
    # THE COEFFICIENT BANK IS STICKY BY DESIGN. `rf coef 868` selects the bank that
    # rf_init writes, so `rf full` in the per-call prep RE-APPLIES it rather than clearing it — which
    # is what makes a within-session A/B possible at all, and exactly what makes it a leak hazard.
    # Default is d878 (what the radio's own firmware writes); an 868 bank left armed would silently
    # become the next run's baseline.
    ("rf coef",           "coef bank = d878",       "rf coef d878",        "tx"),
    # paircap `txapc=` caps the TX's DAC0 APC for an RX-overload A/B. Default 0xFF
    # (rf.inc.c g_apc_cap: the per-unit cal flows through unclipped); a leaked low cap would silently
    # make the next run's TX weak.
    # "both": oraclecap, vbert, pairota, rearmrx and ctlqual cap the RX (or both) too, so a killed run
    # could leave the RECEIVER capped — and a role-scoped backstop never looked there.
    ("rf apccap",         "cap=0xff (255)",         "rf apccap ff",        "both"),
    # txcarrier's vcocal=/pwm= A/B knobs are RAM state that a killed run never restored: a forced
    # per-key VCO cal, or a forced PA6 varactor duty (which moves the carrier), became the next run's baseline.
    ("rf vcocal",         "every tune = OFF",       "rf vcocal 0",         "tx"),
    ("rf pwm",            "duty = CAL (not forced)", "rf pwm off",         "tx"),
    # `rf tape stream` BELONGS HERE and is deliberately NOT here yet. A left-on record
    # stream is not a harmless arm — it writes `#R` lines into the same console mon_client reads
    # replies from. But a knob entry cannot precede the firmware that implements it: on a build
    # WITHOUT the subcommand the radio answered with the generic `rf tape` status, which reads as a
    # LEAKED ARM rather than as an unsupported command, and preflight refused to flash the very build
    # that would have fixed it. Re-add once ccc82d62-or-later is on the TX. The firmware now makes an
    # unknown `rf tape` subcommand LOUD, so next time this fails as "NOT SUPPORTED" instead.
]


def knob_check(mon, log, tag, restore=True, role=None):
    """Verify every sticky knob is at its firmware default; restore any that drifted. Returns ok.

    Used by BOTH preflight and teardown. Teardown is what stops a leak ESCAPING (it runs even when a
    run is killed or times out, same as the PA safe-check); preflight is the backstop for a leak that
    escaped anyway — from a crash before teardown, or from a radio driven by hand.
    """
    ok = True
    checked = 0
    for cmd, expect, fix, knob_role in RF_KNOB_DEFAULTS:
        if role is not None and knob_role not in (role, "both"):
            continue                       # not armed on this radio; its build need not even have it
        checked += 1
        try:
            # JUDGE ONLY A WHOLE REPLY. A reply that did not end at the `> ` prompt is a
            # PARTIAL read (mon_client's idle fallback), and a partial `sct skipfld` reply lacks the "(empty"
            # that proves the default — 38 of 42 historical "leaks" were exactly that, restored when nothing
            # had been set. No prompt = UNREADABLE (no information, like an unreadable fault ring — never
            # "leaked"): ask again (each re-ask syncs first, which drains the late tail), and if it is still
            # unreadable, SAY SO and fail — without sending the fix for a state nobody saw.
            # A connection that cannot say whether its reply was whole is judged NOT whole (fail closed, #158): a
            # RadioMon once had no last_prompt, the old default here was True, and a reply lost to a hub drop was
            # judged whole and empty -> "NOT SUPPORTED". An EMPTY reply or a read error is the port going away under
            # the command: the re-ask waits 1 s for it (a drop lasts 1-2 s; the re-ask's port_wait covers the rest).
            r = ""
            for _try in range(3):
                if _try and not r:
                    time.sleep(1.0)
                try:
                    r = " ".join((mon.cmd(cmd, read_secs=10) or "").split())
                except Exception:
                    r = ""
                    if _try == 2:
                        raise
                    continue
                if getattr(mon, "last_prompt", False):
                    break
            else:
                log("  %s: `%s` UNREADABLE — no prompt-terminated reply in 3 reads (got: %s)"
                    % (tag, cmd, r[:70]))
                ok = False; continue
            # A firmware without the command answers with a help/usage dump or "bad type" rather than
            # the knob's own line. That is UNSUPPORTED, which is a different fact from LEAKED — and it
            # still fails, because a recipe arming a knob this build does not have would be arming
            # nothing at all (see stockshape.py and `hw rearmup`).
            if not r or "? unknown" in r or "bad type" in r or "usage:" in r or "Commands:" in r:
                # An arm the firmware does not implement is WORSE than a wrong one: it changes nothing
                # and the experiment silently runs its control twice. stockshape.py armed
                # `hw rearmup`, which does not exist — the command is `voice dmr rearmup`.
                log("  %s: `%s` NOT SUPPORTED BY THIS BUILD — an arm on it would change nothing" % (tag, cmd))
                ok = False; continue
            if expect in r:
                continue
            log("  %s: `%s` NOT AT DEFAULT — a previous run leaked this arm." % (tag, cmd))
            log("      got: %s" % r[:110])
            # THE RAW BYTES TOO. 38 of 42 historical skipfld "leaks" logged a reply cut to
            # `outbound field suppress`, the same run's preflight had already cleared it, and a read-only
            # `benchctl knobs` reproduced it 1 in 3 with nothing armed — a reader fault, not a leak. The
            # parsed text cannot say where the cut is; the wire bytes can.
            log("      raw: %r" % (getattr(mon, "last_raw", b"")[-200:],))
            if not restore:
                ok = False; continue
            mon.cmd(fix, read_secs=10)
            r2 = " ".join((mon.cmd(cmd, read_secs=10) or "").split())
            if expect in r2 and getattr(mon, "last_prompt", False):
                log("      restored via `%s`" % fix)
            else:
                log("      RESTORE FAILED via `%s` — refusing to measure with a leaked arm" % fix)
                ok = False
        except Exception as e:
            log("  %s: `%s` check failed (%s)" % (tag, cmd, e)); ok = False
    return ok


DMRID_RE = re.compile(r"src ID\s+(\d+)")      # `dmrid` (radio_id.inc.c): "  src ID  <decimal>"


def dmr_id_check(live, log, want=None):
    """THE MEMBERS ARE DISTINCT RADIOS TO THE NET. A member's voice key is derived from its DMR ID and mastership names a
    radio by the ID's low 16 bits, so two bench radios answering to one ID would share keystream and fight over
    mastership — and a radio whose ID is not the one the site records is not the radio the site describes. live:
    {serial: the DMR ID the radio reports, or None}; want: the site's {serial: DMR ID} (default the site's own). -> True
    when every ID read agrees with the site and the set passes benchlib.dmr_id_problems. An unread ID is said, and
    proves nothing either way."""
    want = _BL.site()["dmr_ids"] if want is None else want
    ok, read = True, {}
    for sid, v in live.items():
        if v is None:
            log("  PREFLIGHT DMR ID %s: UNREADABLE (`dmrid`) — not compared" % sid)
            continue
        read[sid] = v
        if sid in want and want[sid] != v:
            log("  ⛔ PREFLIGHT DMR ID %s: the radio says %d, the site file says %d — not the radio the site describes"
                % (sid, v, want[sid])); ok = False
    for p in _BL.dmr_id_problems(read):
        log("  ⛔ PREFLIGHT DMR IDs: %s — the radios would share keystream / mastership as one" % p); ok = False
    if ok and read:
        log("  PREFLIGHT DMR IDs: %s — distinct" % ", ".join("%s=%d" % kv for kv in sorted(read.items())))
    return ok


def disk_free_check(run, info):
    """The bench disk has room for a run's captures (>= 5 GB free under HOME) -> bool; logged, and recorded in info. Its
    own function so a self-test that drives preflight on stub radios does not depend on the disk of the host it runs on
    (a bench host's /tmp can be a small tmpfs)."""
    st = os.statvfs(HOME)
    free_gb = st.f_bavail * st.f_frsize / 1e9
    info["free_gb"] = round(free_gb, 1)
    run.log("  PREFLIGHT disk free %.1f GB" % free_gb)
    if free_gb < 5:
        run.log("  PREFLIGHT: less than 5 GB free")
        return False
    return True


def preflight(run, rx_required=True, stock_role=None, keep_ts=False, all_members=False):
    """Every bench radio is checked and put in the bench's known state before the recipe runs -> (ok, info). The tx and rx
    roles must be healthy (rx_required=False lets the receiver be absent or silent); a member the run does not use (not
    tx/rx, and all_members False) may be absent from USB or have a silent baseband — said, not refused — but is
    otherwise prepared like the others (FH cleared, time sync paused, knobs, clock), because its own transmissions would
    land in the run's measurement. A remote radio that cannot be reached is refused, whatever the recipe."""
    import benchlib as B
    ok, info = True, {}
    _DIGESTS = {}                         # each radio's plan digest, compared once every radio is read
    _LIVE_IDS = {}                        # each radio's DMR ID, as it reports it
    for role, sid in bench_ids():
        spare = role not in ("tx", "rx") and not all_members    # a member this run does not use
        # A recipe declaring STOCK_TARGET drives the radio named by its `target=` on a patched STOCK
        # image (`flash who=recover stock=1`), which has no monitor console to preflight. Skip THAT
        # role only, loudly; the other radio is preflighted as normal.
        if role == stock_role:
            run.log("  PREFLIGHT %s (%s): SKIPPED — deliberately on STOCK firmware for this recipe;"
                    " its PA state cannot be proven by the monitor (stock's own anti-stuck-key"
                    " timers bound the software key)" % (role, sid))
            continue
        port = resolve(sid)
        if port is None and not B.remote_of(sid):
            port = _await_reenumeration(sid)      # a transient local USB drop, logged (see REENUM_WAIT_S)
        if port is None:
            # ⚠ HONOUR rx_required HERE TOO. The SCT check below already tolerates a silent RX for a
            # recipe that does not measure the receiver; this branch did not, so a receiver that was
            # merely OFF THE BUS blocked every such recipe outright — including the read-only ones you
            # reach for precisely BECAUSE a radio is down (a radio that failed to enumerate after a power-cycle
            # once had `bootstate who=tx`, which only reads the OTHER radio, refused). Two presence checks with
            # opposite policies is one source of truth too many.
            # This does not weaken safety: teardown still reports the absent radio's PA as UNKNOWN and
            # marks the run unsafe, and a radio we have no serial link to is one we cannot key anyway.
            # A REMOTE RADIO THAT CANNOT BE REACHED IS REFUSED, WHATEVER THE RECIPE. A local radio
            # missing from USB is one the operator unplugged; a remote one is still powered and plugged in
            # on its host — perhaps still keyed by the last run — and the link is the only way to prove its
            # PA off. No link = no proof = no run (rx_required does not apply).
            if B.remote_of(sid):
                run.log("  PREFLIGHT %s (%s): REMOTE radio on %s UNREACHABLE (host down, ssh refused or radio"
                        " not enumerated there) — its PA state cannot be proven, REFUSED"
                        % (role, sid, B.remote_of(sid)["host"])); ok = False; continue
            if role == "rx" and not rx_required:
                run.log("  PREFLIGHT rx (%s): NOT ENUMERATED — but this recipe does not measure the"
                        " receiver, so the run continues. ⚠ NO sub-frames figure from this run may be"
                        " read as a receiver result, and its PA state cannot be proven." % sid)
                continue
            if spare:
                run.log("  PREFLIGHT %s (%s): NOT ENUMERATED — a member this run does not use, so the run continues."
                        " ⚠ its PA state cannot be proven" % (role, sid))
                continue
            run.log("  PREFLIGHT %s (%s): NOT ENUMERATED" % (role, sid)); ok = False; continue
        try:
            r = RadioMon(sid).cmd("id", read_secs=12)
        except Exception as e:
            run.log("  PREFLIGHT %s (%s): no answer (%s)" % (role, sid, e)); ok = False; continue
        build = ""
        for ln in (r or "").replace("\r", "\n").split("\n"):
            if ln.strip().startswith("build "):
                build = ln.split()[1]; break
        if not build:
            # SHOW WHAT IT ACTUALLY SAID. "answered but no build stamp" threw the
            # evidence away and left a dead end: the radio IS talking, and the one thing that would
            # identify what it is running was discarded, which turned a diagnosable console into an apparent
            # brick. Capture the failure, never just report it.
            raw = " | ".join(x.strip() for x in (r or "").replace("\r", "\n").split("\n") if x.strip())
            run.log("  PREFLIGHT %s (%s): answered but no build stamp — it said: %s"
                    % (role, sid, raw[:400] if raw else "(EMPTY: opened and read, got nothing)"))
            ok = False; continue
        info[role] = {"serial": sid, "port": port, "build": build}
        run.log("  PREFLIGHT %s (%s) %s build=%s%s" % (role, sid, port, build, "  (a member this run does not use)" if spare else ""))
        try:
            _dm = DMRID_RE.search(RadioMon(sid).cmd("dmrid", read_secs=8) or "")
        except Exception:
            _dm = None
        _LIVE_IDS[sid] = int(_dm.group(1)) if _dm else None
        # FAULT BASELINE — see parse_faults(). Without this, teardown cannot tell a
        # fault raised by THIS run from one left over from a previous one.
        try:
            _fc, _fl = parse_faults(RadioMon(sid).cmd("fault", read_secs=10))
        except Exception:
            _fc, _fl = None, ""
        _FAULT_BASE[sid] = _fc
        if _fc is None:
            run.log("  PREFLIGHT %s (%s): fault state UNREADABLE — this run cannot be qualified"
                    % (role, sid))
        elif _fc:
            run.log("  PREFLIGHT %s (%s): %d PRE-EXISTING fault(s)%s — only NEW ones count for this run"
                    % (role, sid, _fc, (" last=E-%s" % _fl) if _fl else ""))
        # ── THE SCT BASEBAND MUST ANSWER, ON BOTH RADIOS, BEFORE ANYTHING IS MEASURED ────────
        # oracle_prefill already gates on this per call, so a dead bank was caught — but only after
        # a run had committed minutes of prep, and only as a mid-run abort. Worse, a dead RX Modem
        # bank cannot demodulate, so it delivers sub-frames=0, and sub-frames=0 is precisely how the
        # recipes classify VOID. A bank that dies mid-session therefore manufactures VOIDs.
        # A receiver's bank that died between two healthy calls had the calls in between score VOID before the
        # per-call guard tripped. Check it up front, name
        # the radio, and refuse — a run that cannot produce an admissible call should not start.
        try:
            v = B.sct_version(RadioMon(sid))
            if v == B.SCT_REQUIRED:
                run.log("  PREFLIGHT %s SCT %s — OK" % (role, v))
            elif v is None and role == "rx" and not rx_required:
                run.log("  PREFLIGHT rx (%s): SCT boot-0 bank is SILENT — but this recipe does not"
                        " measure the receiver, so the run continues. ⚠ NO sub-frames figure from"
                        " this run may be read as a receiver result." % sid)
            elif spare:
                run.log("  PREFLIGHT %s (%s): SCT is %s, required %s — a member this run does not use, so the run"
                        " continues" % (role, sid, v or "SILENT", B.SCT_REQUIRED))
            elif v is None:
                # a bank found SILENT is a death nobody saw — capture the boot-armed HPI tape (the lead-up) BEFORE
                # the re-init below rewrites the wire. Saved + re-armed by the one helper.
                run.log("  PREFLIGHT %s (%s): SCT SILENT — saving the HPI tape before re-initialising" % (role, sid))
                save_sct_tape(sid, "silent-preflight", run)
                # ⚠ NOT "erased" — that diagnosis was wrong and its fix was destructive. A boot-0 bank
                # that answers nothing is usually HUNG, and selecting another bank and coming back
                # revives it (`sct reset` did not help on one radio; a bank cycle did).
                # Try the free, non-destructive thing before condemning a working baseband.
                run.log("  PREFLIGHT %s (%s): SCT boot-0 bank did not answer — re-initialising"
                        " (bank cycle, NOT a reflash)" % (role, sid))
                v = B.sct_reinit(RadioMon(sid))
                if v == B.SCT_REQUIRED:
                    run.log("  PREFLIGHT %s SCT %s — recovered by re-init" % (role, v))
                else:
                    run.log("  PREFLIGHT %s (%s): STILL silent after re-init (got %s). It cannot"
                            " demodulate, so it would deliver sub-frames=0 and every call would score"
                            " VOID." % (role, sid, v))
                    run.log("      only now consider (an operator decision): tools/sct_doflash.py <...V2_01_07BA...hex>,"
                            " then `benchctl run sctflash who=<tx|rx> probe=1` and image=<name> yes_erase=1 (%s)" % sid)
                    ok = False
            else:
                run.log("  PREFLIGHT %s (%s): SCT is %s, required %s — not comparable."
                        % (role, sid, v, B.SCT_REQUIRED)); ok = False
        except Exception as e:
            run.log("  PREFLIGHT %s (%s): SCT check failed (%s)" % (role, sid, e)); ok = False
        # ── FH STATE: a re-armed hopset silently poisons a fixed-freq measurement. A flash OR a
        # power-cycle RE-ARMS it from the saved plan, so the next run is contaminated and the
        # two radios hop onto DIFFERENT channels and cannot hear each other — the failure that ate a
        # whole session, unseen because nothing in preflight ever looked. The SCT baseband gets a
        # first-class check; FH did not. Report it EVERY run, and CLEAR it (RAM-only is enough within
        # a run). SAFE FOR FH RECIPES: preflight runs BEFORE the recipe body, and every FH recipe
        # (fhrejoin/fhreboot/hopauto/hopidle) arms its OWN `hop range` in its body — so a clear here
        # only drops a stale arm they were about to overwrite. Mirrors the require_sct guardrail.
        try:
            if not fh_clear_home(RadioMon(sid), run.log, "PREFLIGHT %s" % role, sid):
                ok = False
        except Exception as _fe:
            run.log("  PREFLIGHT %s (%s): FH check failed (%s)" % (role, sid, _fe)); ok = False
        try:
            _pd = PLAN_DIGEST.search(RadioMon(sid).cmd("plan", read_secs=10) or "")
            _DIGESTS[sid] = _pd.group(1) if _pd else None
        except Exception:
            _DIGESTS[sid] = None
        if not keep_ts:
            try:
                if not ts_quiet(RadioMon(sid), run.log, "PREFLIGHT %s" % role, sid):
                    ok = False
            except Exception as _te:
                run.log("  PREFLIGHT %s (%s): time-sync pause failed (%s)" % (role, sid, _te)); ok = False
    # ── invariant 8b: RF-CRITICAL KNOBS MUST BE AT THEIR DEFAULTS ────────────────
    # A recipe that arms a knob restores it on its LAST line — which never runs if the run is killed,
    # times out, or raises. The next run then inherits the arm and measures it as if it were baseline.
    # Not hypothetical: an aborted run once left the PA bias rail at 1.4% duty, and the next five calls — two of them a
    # `qualify` with no arms at all — came back relayed=8/SHORT. Two wrong causes were published off those calls before
    # anyone thought to query the knob.
    # So every run VERIFIES the RF-critical knobs itself and RESTORES any that drifted, loudly.
    for role, _sid in bench_ids():
        if role not in info:
            continue
        if not knob_check(RadioMon(_sid), run.log, "PREFLIGHT %s" % role, role=role):
            ok = False
    if len(_DIGESTS) >= 2:
        info["plan_net"] = plan_net_check(dict(_DIGESTS), run.log)     # a warning, never a refusal
    if not dmr_id_check(_LIVE_IDS, run.log):
        ok = False
    # ── invariant 8c: EVERY RADIO IS ON UTC, AND ON IT TOGETHER — see clock_check ──
    _roles = [(role, sid) for role, sid in bench_ids() if role in info]
    _cok, _offs = clock_check([(sid, "PREFLIGHT %s (%s)" % (role, sid)) for role, sid in _roles], run.log)
    for role, sid in _roles:
        info[role]["clock_off_s"] = _offs.get(sid)
    if not _cok:
        ok = False

    if not disk_free_check(run, info):
        ok = False
    with open(run.artifact("preflight.json"), "w") as f:
        json.dump(info, f, indent=2)
    return ok, info


# ─────────────────────────────────── CLI ───────────────────────────────────
def load_recipe(name):
    path = os.path.join(LAB, "recipes", name + ".py")
    if not os.path.exists(path):
        avail = sorted(f[:-3] for f in os.listdir(os.path.join(LAB, "recipes"))
                       if f.endswith(".py") and not f.startswith("_"))
        sys.exit("no such recipe: %s\navailable: %s" % (name, " ".join(avail)))
    # ONE MODULE, NOT TWO. benchctl runs as __main__, while every recipe does
    # `import benchctl as B` — which loads THIS FILE A SECOND TIME under a different module object,
    # with its own copy of every global. That silently split _FAULT_BASE: a recipe's `fault clear`
    # re-baselined the RECIPE's copy while preflight/make_safe read __main__'s, so the teardown
    # announced "counter went BACKWARDS ... with no `fault clear`" on a run that had plainly cleared —
    # the re-baseline was a no-op for every real recipe. Aliasing makes both names one object.
    # setdefault, so a genuine `import benchctl` from outside a run is untouched.
    sys.modules.setdefault("benchctl", sys.modules["__main__"])
    spec = importlib.util.spec_from_file_location("recipe_" + name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    if not hasattr(mod, "run"):
        sys.exit("recipe %s has no run(ctx, args)" % name)
    return mod


class BenchSignal(BaseException):
    """raised by the run's signal handler so the try/finally TEARS DOWN instead of os._exit skipping it.
    BaseException on purpose: recipes catch `Exception` broadly, and a signal must not be swallowed by one."""


def cmd_run(ns):
    args = {}
    for kv in ns.args or []:
        k, _, v = kv.partition("=")
        args[k] = v
    mod = load_recipe(ns.recipe)
    with BenchLock(ns.recipe):
        run = Run(ns.recipe, args)
        run.log("RUN %s args=%s -> %s" % (ns.recipe, args, run.dir))
        run.log("  bench code: %s" % bench_rev())   # which benchctl/recipes produced this run (P4 provenance)
        journal_load(run.log)              # restores a killed run could not finish, BEFORE the preflight reads state
        rc, safe = 1, False
        tearing = [False]                  # a second signal during the teardown must not abort the teardown
        def _sig(signum, _f):
            # SIGHUP: an operator interrupt over `ssh -tt` arrives as a HANG-UP. Untrapped, its default action
            # killed benchctl WITHOUT this teardown (worse than the orphan it replaced: a plain `ssh` left the run going
            # unattended). The terminal is gone by then, so a print here would raise and abort the teardown half-way —
            # send stdout/stderr to /dev/null first; run.log (a file) still records everything.
            if signum == getattr(signal, "SIGHUP", -1):
                try:
                    _dn = os.open(os.devnull, os.O_WRONLY); os.dup2(_dn, 1); os.dup2(_dn, 2)
                except OSError:
                    pass
            if tearing[0]:
                run.log("SIGNAL %d during teardown — ignored, the teardown finishes" % signum); return
            # MARK IT FIRST. tearing[] was set only in the outer finally, so a SECOND signal while
            # this handler sat in make_safe re-entered it (a nested make_safe on the same ports, raising out of the first),
            # and one during the recipe's own finally aborted its restores — the failure again.
            tearing[0] = True
            run.log("SIGNAL %d — tearing down" % signum)
            make_safe(run.procs, run.log)            # PA off FIRST, before anything else can run
            # RAISE, DO NOT os._exit. os._exit skipped the recipe's own `finally` (its channel
            # restore) AND the teardown below — the sticky-knob restore and the rc file. A killed txcarrier run
            # left a radio at Very Low power with encryption off, and the next run measured that. Raising unwinds
            # through mod.run's finally and then this function's, exactly as a crash does.
            raise BenchSignal(signum)
        signal.signal(signal.SIGINT, _sig); signal.signal(signal.SIGTERM, _sig); signal.signal(signal.SIGHUP, _sig)
        try:
            # A recipe declares whether its measurement uses the RECEIVER. A TX-side measurement
            # (RMS deviation off our own IQ capture) does not, and refusing to run it because the RX
            # SCT is unwell discards good data for a reason with no bearing on what is measured.
            # A FLASH-ONLY recipe may INTENTIONALLY have a radio out of monitor mode (held in the USB
            # bootloader to receive a stock/other image). It never keys the PA, so the monitor-health
            # preflight has no bearing on it and would refuse it forever. Such a recipe declares
            # NO_PREFLIGHT=True. (Teardown/PA-safe-check below still run — they no-op on an absent radio.)
            # NO_PREFLIGHT may also be a FUNCTION OF THE ARGS: a recipe mode that sends nothing to any monitor
            # (txcarrier ext=1 — the TinySA only LISTENS while an operator keys a stock radio) is per-run, not per-recipe.
            _np = getattr(mod, "NO_PREFLIGHT", False)
            if callable(_np): _np = bool(_np(args))
            if _np:
                run.log("  PREFLIGHT skipped (recipe declares NO_PREFLIGHT for these args — no monitor is driven or keyed)")
                ok, info = True, {}
            else:
                _kt = getattr(mod, "KEEP_TIMESYNC", False)     # a recipe that exercises time sync keeps it running
                if callable(_kt): _kt = bool(_kt(args))
                _am = getattr(mod, "ALL_MEMBERS", False)       # a recipe that drives every member needs every one healthy
                if callable(_am): _am = bool(_am(args))
                ok, info = preflight(run, rx_required=getattr(mod, "RX_REQUIRED", True),
                                     stock_role=(args.get("target") if getattr(mod, "STOCK_TARGET", False)
                                                 else None), keep_ts=_kt, all_members=_am)
            # a refusal is an OUTCOME, not an early return: `return 3` here left rc at its initial 1,
            # so the rc file and "RUN END" said 1 (recipe failed) while the process said 3, and — worse — the return
            # bypassed `rc if safe else 4`, so a refusal whose teardown could NOT prove the PA off still exited 3.
            if not ok:
                run.log("PREFLIGHT FAILED — refusing to run"); rc = 3
            else:
                rc = mod.run(run, args) or 0
        except BenchSignal as e:
            rc = 2
            # the channel restore that lived here (signal path only) is make_safe's restore_chan now:
            # every teardown runs it — a returned or raised recipe left the radios off-channel too.
            run.log("SIGNALLED (%s) — rc=2" % e)
        except Exception:
            run.log("RECIPE RAISED:\n" + traceback.format_exc()); rc = 1
        finally:
            tearing[0] = True
            # NB: no `return` in this block — a return inside finally SWALLOWS an in-flight exception
            # and silently overrides the result. Python warned about it; the fix is to record the
            # outcome and return it below, so a teardown failure cannot hide a recipe crash.
            run.log("teardown:")
            safe = make_safe(run.procs, run.log)
            # RESTORE THE STICKY KNOBS HERE, NOT IN THE RECIPE. A recipe's own restore is its last
            # statement and never runs when the run is killed, times out or raises — which is how an
            # aborted pb9void left the PA bias rail at 1.4% duty and the next five calls, two of them
            # a qualify with NO arms at all, came back SHORT. Teardown runs in all of
            # those cases, exactly like the PA safe-check, so a leak dies with the run that made it.
            for _role, _sid in bench_ids():
                _port = resolve(_sid)
                if _port is None:
                    continue
                # a knob left off its default is not the radio the operator had — the same
                # verdict make_safe gives an unconfirmed time-sync or test-tone restore. It used to be logged and dropped.
                try:
                    if not knob_check(RadioMon(_sid), run.log, "teardown %s" % _role, role=_role):
                        safe = False
                        run.log("  ⚠ teardown %s: a sticky knob is NOT confirmed at its default — run not safe" % _role)
                except Exception as _e:
                    safe = False
                    run.log("  ⚠ teardown %s: knob restore failed (%s) — run not safe" % (_role, _e))
            run.log("RUN END rc=%s safe=%s dir=%s" % (rc, safe, run.dir))
            # THE OUTCOME AS A FACT ON DISK. `benchctl watch` must be able to say DONE without
            # parsing a log tail and without an ssh session having stayed alive to see it — grepping
            # for "RUN END" cannot distinguish "still running" from "the connection dropped".
            try:
                with open(os.path.join(run.dir, "rc"), "w") as _f:
                    _f.write("%d\n" % (rc if safe else 4))
            except OSError:
                pass
            run.close()
        return rc if safe else 4


def cmd_start(ns):
    """Launch a run DETACHED and return immediately with its run directory.

    WHY THIS EXISTS. Driving the bench over ssh means every run longer than the client's patience
    becomes a background job whose output nobody is reading, and progress then has to be recovered by
    repeatedly opening new ssh sessions to tail a log. That is unreliable in both directions: a
    dropped connection looks like a hung run, and a slow run looks like a dropped connection.
    `start` moves the waiting to the LAB. The run is setsid'd so it survives the ssh session that
    launched it, and `watch` answers "is it done, and what happened" in one short call.

    ⚠ IT CHANGES NOTHING ABOUT SAFETY, and that is deliberate: the detached child is still the same
    cmd_run, so it still takes the exclusive lock, still installs the SIGINT/SIGTERM teardown, still
    runs make_safe in its finally block, and still restores the sticky knobs. `status` shows the lock
    holder and the live PA state; `safe` still kills it. Detaching changes WHO WAITS, not what runs.
    """
    argv = [sys.executable, os.path.abspath(__file__), "run", ns.recipe] + (ns.args or [])
    os.makedirs(RUNS, exist_ok=True)
    boot = os.path.join(RUNS, ".start.log")
    with open(boot, "ab") as f:
        p = subprocess.Popen(argv, start_new_session=True, stdout=f, stderr=subprocess.STDOUT)
    # Wait briefly for the run directory to appear, so the caller gets the real path rather than
    # having to guess it — and so an instant refusal (bench busy) is reported HERE, not silently.
    before = set(os.listdir(RUNS)) if os.path.isdir(RUNS) else set()
    for _ in range(40):
        time.sleep(0.25)
        now = set(os.listdir(RUNS)) if os.path.isdir(RUNS) else set()
        new = [d for d in (now - before) if d.endswith(ns.recipe)]
        if new:
            print("STARTED %s  pid=%d" % (os.path.join(RUNS, sorted(new)[-1]), p.pid))
            return 0
        if p.poll() is not None:
            print("FAILED TO START (rc=%s) — see %s" % (p.returncode, boot))
            return 1
    print("STARTED pid=%d (run dir not yet visible; use `watch`)" % p.pid)
    return 0


def cmd_watch(ns):
    """One short call: is the newest (or named) run finished, and what has it said?

    Prints RUNNING or DONE with the recorded rc, then the last N log lines. Exits immediately by
    default — safe to call from a client that times out.

    `--wait N` moves the WAITING TO THE LAB: block until the run records its outcome, up to N seconds,
    then print as usual. That is the useful half of a daemon without being one. A daemon would add a
    long-lived stateful process next to the PA — the exact shape that once left a killed wrapper's
    child keying the transmitter unattended — and it would need a lifecycle, a restart story, and an
    answer for "the daemon died mid-run". The durable state a daemon would hold is already on disk:
    the run directory, the `rc` file and the flock survive ssh drops, reboots and the client dying.
    So the lab waits, ssh stays stateless, and a dropped connection costs a re-query rather than the
    run.
    """
    if not os.path.isdir(RUNS):
        print("no runs directory"); return 1
    if ns.run:
        d = ns.run if os.path.isabs(ns.run) else os.path.join(RUNS, ns.run)
    else:
        cands = sorted(os.listdir(RUNS))
        cands = [c for c in cands if os.path.isdir(os.path.join(RUNS, c))]
        if ns.recipe:
            cands = [c for c in cands if c.endswith(ns.recipe)]
        if not cands:
            print("no matching run"); return 1
        d = os.path.join(RUNS, cands[-1])
    rcp = os.path.join(d, "rc")
    logp = os.path.join(d, "run.log")
    if ns.wait:
        # Poll on the LAB, where it is cheap, instead of over ssh where each check is a round trip.
        # Bounded, and it exits early on a run that died without teardown rather than waiting out the
        # full timeout for an outcome that will never be written.
        deadline = time.time() + ns.wait
        while time.time() < deadline and not os.path.exists(rcp):
            time.sleep(2)
            if not _lock_held():
                break
    if os.path.exists(rcp):
        state = "DONE rc=%s" % open(rcp).read().strip()
    else:
        # A run with no rc file is either alive or died without teardown. The lock tells them apart:
        # a dead run has released it, and reporting that as RUNNING would hide a crash.
        held = _lock_held()
        state = "RUNNING" if held else "NO rc AND LOCK FREE — the run died without teardown; check the log"
    print("%s  %s" % (os.path.basename(d), state))
    if os.path.exists(logp):
        lines = open(logp, errors="replace").read().splitlines()
        for ln in lines[-ns.lines:]:
            print("  " + ln)
    return 0


def _lock_held():
    """is a run holding the bench lock — by FLOCK, the one test that cannot lie. The lock file's SIZE (what
    `watch` used) survives a SIGKILLed or OOM-killed run: the JSON stays behind with the flock released, so watch said
    RUNNING forever and --wait sat out its whole deadline. Same probe as cmd_stop/cmd_status."""
    try:
        fd = os.open(LOCK_PATH, os.O_RDWR | os.O_CREAT, 0o666)
    except OSError:
        return False
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB); fcntl.flock(fd, fcntl.LOCK_UN)
        return False
    except BlockingIOError:
        return True
    finally:
        os.close(fd)


def cmd_knobs(ns):
    """Report every sticky knob on every bench radio: at-default or leaked. `--fix` restores.

    Read-only by default and it never keys the PA, so it is safe to run any time - including while
    deciding whether earlier numbers are trustworthy. Reports only; use --fix to restore.
    """
    bad = 0
    for role, sid in bench_ids():
        port = resolve(sid)
        if port is None:
            print("  %s (%s): NOT ENUMERATED" % (role, sid)); bad += 1; continue
        print("  %s (%s) %s" % (role, sid, port))
        n = len([k for k in RF_KNOB_DEFAULTS if k[3] in (role, "both")])
        if not knob_check(RadioMon(sid), lambda m: print(m), role, restore=ns.fix, role=role):
            bad += 1
        elif n:
            print("      all %d sticky knobs at their firmware defaults" % n)
        else:
            print("      no sticky knobs are armed on this radio")
    if bad and not ns.fix:
        print("\n  ⚠ run `benchctl knobs --fix` to restore, or a leaked arm becomes the next run's baseline.")
    return 1 if bad else 0


_RING_EV = re.compile(r"^\s*(\d+)ms\s+E-([0-9a-fA-F]{4})\s+(\S+)", re.M)
_RING_FN = re.compile(r"^faults-([0-9a-fA-F]{8})-\d{6}-[\w]+\.txt$")
# Runs before this one (named by their UTC start) ran firmware whose fault ring stamped its events on the lossy
# console-idle clock: the ORDER is right, the ms are not.
_CLOCK_FIXED_RUN = "20260930T072007Z"


def scan_fault_rings(runs_dir, since=""):
    """Read-only: every saved fault ring (faults-<serial>-*.txt, written by save_fault_ring) under runs_dir.

    Returns (events, rings, clean): events = {(serial, code, ms, ctx): first run dir} — deduplicated, because the
    same boot's ring is routinely saved twice (a teardown, then the next flash); rings = files read per serial;
    clean = files per serial that recorded NO fault. Opens no serial port (R-B4)."""
    events, rings, clean = {}, {}, {}
    for d in sorted(os.listdir(runs_dir)) if os.path.isdir(runs_dir) else []:
        if since and d < since:
            continue
        dp = os.path.join(runs_dir, d)
        if not os.path.isdir(dp):
            continue
        for fn in sorted(os.listdir(dp)):
            m = _RING_FN.match(fn)
            if not m:
                continue
            sid = m.group(1)
            try:
                text = open(os.path.join(dp, fn), errors="replace").read()
            except OSError:
                continue
            rings[sid] = rings.get(sid, 0) + 1
            evs = _RING_EV.findall(text)
            if not evs:
                clean[sid] = clean.get(sid, 0) + 1
            for ms, code, ctx in evs:
                events.setdefault((sid, code.lower(), int(ms), ctx), d)
    return events, rings, clean


def cmd_faults(ns):
    """Tally every fault ever saved to a run dir, per radio and code — the recurrence watch. Files only.

    Default codes 0303/0302 (the AT1846S retune/PLL pair under watch); `--code all` lists every code."""
    events, rings, clean = scan_fault_rings(RUNS, ns.since or "")
    want = None if "all" in ns.code else {c.lower().replace("e-", "") for c in ns.code}
    for sid in sorted(rings):
        mine = sorted((k, d) for k, d in events.items() if k[0] == sid)
        tally = {}
        for (s, code, ms, ctx), d in mine:
            tally[code] = tally.get(code, 0) + 1
        print("%s: %d rings saved (%d clean); distinct events: %s" % (
            sid, rings[sid], clean.get(sid, 0),
            ", ".join("E-%s x%d" % (c, n) for c, n in sorted(tally.items())) or "none"))
        for (s, code, ms, ctx), d in mine:
            if want is None or code in want:
                print("    %s  E-%s  %s  at %d ms since boot%s" % (
                    d, code, ctx, ms, "" if d >= _CLOCK_FIXED_RUN else "  (lossy older-firmware clock)"))
    if not rings:
        print("no saved fault rings under %s" % RUNS)
    return 0


def cmd_status(_ns):
    """Report the lock, and probe the radios ONLY when nothing else owns them.

    `status` MUST NOT OPEN A RADIO PORT WHILE A RUN HOLDS THE LOCK.
    It used to print "bench: BUSY" and then probe both radios anyway -- opening the very
    /dev/ttyACM* the running recipe was streaming over. Two readers on one CDC device SPLIT the
    byte stream between them, so each `status` silently stole bytes from the run.

    That corrupted every `dfu recv` it landed in: the transfer completed, each page verified
    against what the radio received, and the image CRC was wrong -- DIFFERENTLY each attempt,
    depending where the poll fell. pyserial named the cause in every traceback ("device
    disconnected or MULTIPLE ACCESS ON PORT?") and it read as a disconnect for hours. It also
    explains why bootloader flashes always worked: in update mode the radio does not enumerate
    as a monitor, pa_state cannot resolve it, and no second reader exists.

    This is the contention class that benchctl was built to make impossible -- the
    lock was CHECKED and PRINTED, then ignored one line later. Checking a lock and not honouring
    it is worse than not having one, because the output looks authoritative.

    ⚠ A skipped probe is NOT a safe reading. It is printed as UNKNOWN, loudly, so it can never be
    read as "PA off". The panic button is unaffected: `benchctl safe` KILLS the holder first and
    then probes, so it owns the ports by the time it opens them."""
    busy = False
    try:
        fd = os.open(LOCK_PATH, os.O_RDWR | os.O_CREAT, 0o666)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB); fcntl.flock(fd, fcntl.LOCK_UN)
            print("bench: IDLE (no run holds the lock)")
        except BlockingIOError:
            busy = True
            print("bench: BUSY  holder=%s" % os.read(fd, 4096).decode(errors="replace").strip())
        os.close(fd)
    except Exception as e:
        print("lock unreadable: %s" % e)
    if busy:
        for tag, sid in bench_ids():
            print("  %s %s: PA state UNKNOWN — probe SKIPPED, the running recipe owns this port" % (tag, sid))
        print("  ⚠ opening it here would steal bytes from that run's stream and corrupt it.")
        print("    The run reports its own PA state; `benchctl safe` stops the run and PROVES PA off.")
        return 0
    for tag, sid in bench_ids():
        keyed, raw = pa_state(sid)
        print("  %s %s: %s" % (tag, sid, "NO ANSWER (%s)" % raw if keyed is None
                            else ("*** KEYED reg30=%s ***" % raw if keyed else "reg30=%s PA off" % raw)))
    return 0


# how long `stop` lets a SIGTERMed run TEAR DOWN before it SIGKILLs. It was 30 s, which was enough only
# while the handler os._exit'ed straight after make_safe. Now the signal unwinds through the recipe's finally and the full
# teardown (PA proof on both radios ~27 s, channel + sticky-knob restore, plan reload, time-sync resume, rc file), MEASURED
# ~2 min on pairota (04:17:01 -> 04:18:57). At 30 s the first HW stop SIGKILLed qualify mid-teardown: FH plan and time
# sync left paused, no rc file. A SIGKILL is the escape for a HUNG teardown, not a deadline for a working one.
STOP_TEARDOWN_S = 300


def cmd_stop(_ns):
    """Stop the RUN that holds the lock, cleanly. `safe` is the panic button — it kills the keying
    CHILDREN but leaves the recipe looping, so it just starts another call. There was no sanctioned way
    to end a run early, which matters because the most common reason to want one is that the experiment
    has already answered itself (an arm is broken and every further call is wasted PA time).

    SIGTERM to the holder's PROCESS GROUP first: benchctl installs a handler that tears down, proves the
    PA is off and exits 2, so the run stops the same way a Ctrl-C would. Escalate only if it does not go.
    """
    try:
        fd = os.open(LOCK_PATH, os.O_RDWR | os.O_CREAT, 0o666)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB); fcntl.flock(fd, fcntl.LOCK_UN)
            os.close(fd)
            print("bench is IDLE — nothing to stop")
            return 0
        except BlockingIOError:
            raw = os.read(fd, 4096).decode(errors="replace").strip()
            os.close(fd)
    except Exception as e:
        print("lock unreadable: %s" % e, file=sys.stderr)
        return 1
    try:
        holder = json.loads(raw)
        pid = int(holder["pid"])
    except Exception:
        print("holder unparseable: %s" % raw, file=sys.stderr)
        return 1
    print("stopping %s (pid %d) — waiting up to %d s for its teardown" % (holder.get("recipe", "?"), pid, STOP_TEARDOWN_S))
    for sig, wait in ((signal.SIGTERM, STOP_TEARDOWN_S), (signal.SIGKILL, 10)):
        try:
            os.killpg(os.getpgid(pid), sig)
        except ProcessLookupError:
            break
        except Exception as e:
            print("  signal %s failed: %s" % (sig, e))
        for _ in range(wait * 2):
            time.sleep(0.5)
            try:
                os.kill(pid, 0)
            except ProcessLookupError:
                break
        else:
            print("  still alive after %s, escalating" % sig)
            continue
        break
    # The run's own handler should have proven the PA off; verify INDEPENDENTLY rather than trust it.
    return cmd_safe(_ns)


def cmd_safe(_ns):
    procs = Procs()
    subprocess.run(["pkill", "-9", "-f", "[o]racle_prefill.py"], capture_output=True)
    kill_hackrf_all()
    log = lambda m: print(m, flush=True)
    # THE JOURNAL A KILLED RUN LEFT IS NOT OURS TO DROP. make_safe() ends with journal_save(), and a
    # fresh `safe`/`stop` process had never LOADED the journal — its restore sets were empty, so the save DELETED the file:
    # `stop` on a run that died mid-teardown erased exactly the restores journals for the next run. Idle bench: load
    # it, so this teardown performs what the dead run could not (and keeps what still fails). A run still holding the lock
    # owns its journal: neither restore over it nor touch the file.
    held = _lock_held()
    if not held:
        journal_load(log)
    ok = make_safe(procs, log, journal=not held)
    # `safe` is the PANIC BUTTON — PA off NOW — and does not end a run (cmd_stop does). A run that still holds the
    # lock may key again on its next step, so a bare "SAFE" here read as "the bench is idle" when it was not.
    if ok and _lock_held():
        print("SAFE NOW (PA proven off) — but a run still holds the bench and may key again: `benchctl stop` ends it")
    else:
        print("SAFE" if ok else "NOT PROVEN SAFE")
    return 0 if ok else 4


def main():
    ap = argparse.ArgumentParser(prog="benchctl")
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run"); r.add_argument("recipe"); r.add_argument("args", nargs="*"); r.set_defaults(f=cmd_run)
    st = sub.add_parser("start"); st.add_argument("recipe"); st.add_argument("args", nargs="*")
    st.set_defaults(f=cmd_start)
    w = sub.add_parser("watch"); w.add_argument("recipe", nargs="?")
    w.add_argument("--run"); w.add_argument("--lines", type=int, default=12)
    w.add_argument("--wait", type=int, default=0,
                   help="block on the LAB until the run finishes, up to N seconds (0 = return now)")
    w.set_defaults(f=cmd_watch)
    sub.add_parser("status").set_defaults(f=cmd_status)
    sub.add_parser("stop").set_defaults(f=cmd_stop)
    sub.add_parser("safe").set_defaults(f=cmd_safe)
    k = sub.add_parser("knobs"); k.add_argument("--fix", action="store_true")
    fa = sub.add_parser("faults")   # read-only recurrence watch over the saved fault rings
    fa.add_argument("--code", nargs="*", default=["0303", "0302"]); fa.add_argument("--since", default="")
    fa.set_defaults(f=cmd_faults)
    k.set_defaults(f=cmd_knobs)
    l = sub.add_parser("list"); l.set_defaults(f=lambda n: (print("\n".join(sorted(
        f[:-3] for f in os.listdir(os.path.join(LAB, "recipes")) if f.endswith(".py") and not f.startswith("_")))), 0)[1])
    ns = ap.parse_args()
    sys.exit(ns.f(ns))


if __name__ == "__main__":
    main()
