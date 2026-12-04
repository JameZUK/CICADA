#!/usr/bin/env python3
"""benchlib.py — THE single source of truth for bench device resolution, gains and measurement guards.

WHY THIS EXISTS
  The recurring bench defect is not any one bug: it is the SAME check implemented differently in each tool, or not
  at all. Three concrete instances, all of which cost real time:

    * 18 tools hardcoded `/dev/ttyACM0` / `/dev/ttyACM1`. Ports SWAP between sessions, and even MID-SESSION (the
      receiver ACM0 -> ACM2, TinySA ACM2 -> ACM1). A tool that says
      `RXP = "/dev/ttyACM1"  # the receiver` then opens the TINYSA, or keys the WRONG RADIO.
    * gains were copied around by hand: `-l32 -g14` survived in pair_capture.py and txcheck.py long
      after it was measured to CLIP this bench at 12.2%, which makes every deviation number garbage.
    * only bench.py ever checked that the demodulator locked onto the transmitter rather than the
      receiver's own DC artefact — a failure that is otherwise COMPLETELY SILENT.

  Import from here. Do not re-implement any of it.

CANON — the validated configuration (devcal.py, validated three times):
    keyed radio bench      LNA=24  VGA=8      (target ampmax 60-120; -l32 -g14 CLIPS)
    deviation calibration  LNA=40  VGA=40     (needed so the tone beats the DC artefact)
    every deviation read   carrier lock asserted AND DC margin >= 6 dB
"""

import contextlib
import re
import time
import glob
import os
import subprocess
import json
import sys

# ---- THE BENCH SITE FILE -------------------------------------------------------------------------------------------
# Everything particular to ONE bench lives in its site file, never in code (R-S3): the radios' names and USB serials,
# which radio plays which role, the shared root seed, the bench host and the directory the harness runs from, and the
# HackRF gain and link level measured per radio. bench/site.example.json is the schema with fake values, and
# docs/bench/harness.md explains each key. check_radio_ids fails the build where a value from a site file appears in the
# public tree (RULE 3).
#
# Read ONCE, on first use, and validated (parse_site): a tool that never asks for a site value — the remote-host stream
# that only needs cps_read, say — needs no site file at all. The values keep the shapes and names they always had in
# this module, as attributes (module __getattr__):
#   SEED              the root seed, 64 lower-case hex digits
#   RADIOS            {name: serial}
#   GAIN              {serial: (lna, vga)}
#   LINK_APC          {serial: "0x.."}                          LINK_APC_KHZ, LINK_APC_TOL_KHZ  the channel it was measured on
#   LINK_APC_SPAN     {serial: ((lo_khz, hi_khz, "0x.."), ...)}
#   LAB_DIR           the bench directory (expanded); radios.json, radio_ports.json and runs/ live there
# The attributes ARE the site's own objects: a test that edits LINK_APC_SPAN edits what link_apc_for() reads.
# The bench's MONITOR RADIOS are the site's "members", in order (members(), member(i)): members[0] is the tx role and
# members[1] the rx role, so a site that names only tx and rx is a two-member bench and reads exactly as it always did.
#
# SEED is the bench's ONE shared root seed. AES is derived from it, so two radios with DIFFERENT seeds key, transmit and
# receive perfectly and decode nothing — indistinguishable from a broken radio. It used to live in a script, and
# importing the script to reach it opened both radios and ran a keying experiment; a library both sides import is its
# reader now. Any event that loses a radio's IV lease pages (a stock image or a bootloader re-stage over the app region)
# REQUIRES a new seed: re-provisioning the old one would replay old IVs, i.e. reuse keystream (flash.py
# `who=recover stock=1` refuses without ack=wipes-config for this reason).
SITE_ENV = "BENCH_SITE"
_HERE = os.path.dirname(os.path.abspath(__file__))
SITE_EXAMPLE = os.path.normpath(os.path.join(_HERE, "..", "bench", "site.example.json"))
_SITE = {}                                  # the loaded site (site()); empty until first use
_SERIAL_RE = re.compile(r"^[0-9a-f]{8}$")   # ID_SERIAL_SHORT as the monitor enumerates
_NAME_RE = re.compile(r"^R-[0-9A-Za-z]{4}$")
_LEVEL_RE = re.compile(r"^0x[0-9a-f]{2}$")  # a PA drive always carries its base (R-M5)
_HOST_RE = re.compile(r"^[A-Za-z0-9_.@-]+$")   # an ssh host name: it is put into ssh / scp command lines
_PATH_RE = re.compile(r"^[A-Za-z0-9_./~:+-]+$")
_MEMBER_KEYS = ("radio", "dmr_id", "gain", "link_apc", "link_apc_spans", "remote")
DMR_ID_MAX = 16776415      # the firmware's `dmrid` range (parse_dmrid: 1..16776415)
MS_RESERVED = (0x0000, 0xFFFF)   # mastership names a radio by its DMR ID's low 16 bits; 0xFFFF there means "no master known"


def dmr_id_problems(ids):
    """{serial: DMR ID} -> [problem], [] when the set is one a net can hold. A member's voice key is derived from its DMR
    ID, so two members on one ID would share keystream; mastership names a radio by the ID's low 16 bits, so those differ
    too, and are neither 0 nor 0xFFFF. The site's validation and the preflight's read of the radios' own IDs both judge
    by this one function."""
    out, seen, low = [], {}, {}
    for s, v in ids.items():
        if not isinstance(v, int) or isinstance(v, bool) or not 1 <= v <= DMR_ID_MAX:
            out.append("%s: DMR ID %r is not 1..%d" % (s, v, DMR_ID_MAX))
            continue
        if (v & 0xFFFF) in MS_RESERVED:
            out.append("%s: DMR ID %d has the low 16 bits 0x%04x, which mastership reserves" % (s, v, v & 0xFFFF))
        if v in seen:
            out.append("%s and %s: the same DMR ID %d" % (seen[v], s, v))
        elif (v & 0xFFFF) in low:
            out.append("%s and %s: DMR IDs %d and %d share their low 16 bits 0x%04x, which mastership names a radio by"
                       % (low[v & 0xFFFF][0], s, low[v & 0xFFFF][1], v, v & 0xFFFF))
        seen.setdefault(v, s)
        low.setdefault(v & 0xFFFF, (s, v))
    return out


class SiteError(SystemExit):
    """The bench site file is missing or does not validate. A SystemExit like every refusal here: the tool stops, and the
    message names the file and the key at fault."""


def site_candidates():
    """Where the site file is looked for, in order -> [path]. $BENCH_SITE alone when it is set: a file it names that is
    missing is an error, never a fall-through to another bench's values. Otherwise site.json BESIDE THIS FILE (on the
    bench host: deploy.sh installs both into lab.dir), then a checkout's own bench/site.json (git-ignored), then the
    maintainers' private copy."""
    env = (os.environ.get(SITE_ENV) or "").strip()
    if env:
        return [os.path.abspath(os.path.expanduser(env))]
    cands = [os.path.join(_HERE, "site.json"),
             os.path.normpath(os.path.join(_HERE, "..", "bench", "site.json")),
             _private_site()]
    return [p for p in cands if p]


def _private_site():
    """Where the maintainers' private copy of the site file sits (tools/private_ref.py names the private directory), or
    None where that helper is not installed beside this file (a remote host's stream copies benchlib.py alone and never
    asks for the site)."""
    try:
        import private_ref
    except ImportError:
        return None
    return private_ref.path("bench-site/site.json")


def site_files(example=True):
    """EVERY site file present -> [path]: the one $BENCH_SITE names, each default place that holds one, then (example=True)
    the public example — which is never counted as a real bench's file, even when $BENCH_SITE names it (the build's
    stubbed self-tests run on it). For the gates, which check them all rather than the one a tool would use."""
    env = (os.environ.get(SITE_ENV) or "").strip()
    saved = os.environ.pop(SITE_ENV, None)
    try:
        found = ([os.path.abspath(os.path.expanduser(env))] if env else []) + site_candidates()
    finally:
        if saved is not None:
            os.environ[SITE_ENV] = saved
    ex = os.path.realpath(SITE_EXAMPLE)
    out = []
    for p in [q for q in found if os.path.realpath(q) != ex] + ([SITE_EXAMPLE] if example else []):
        if os.path.exists(p) and os.path.realpath(p) not in [os.path.realpath(q) for q in out]:
            out.append(p)
    return out


def _uncomment(v):
    """Drop every key that starts with '_' (a comment in the site file), at every depth."""
    if isinstance(v, dict):
        return {k: _uncomment(x) for k, x in v.items() if not str(k).startswith("_")}
    if isinstance(v, list):
        return [_uncomment(x) for x in v]
    return v


def parse_site(raw, where="site file"):
    """Validate a decoded site file -> the site: {"lab_host", "lab_dir", "seed", "radios", "roles", "members", "dmr_ids",
    "remote", "gain", "link_apc", "link_apc_khz", "link_apc_tol_khz", "link_apc_span"}, in the shapes this module serves.
    Raises SiteError naming `where` and the key at fault. Pure: reads nothing but its arguments.

    "members" is the bench's monitor radios in order. A site may list them (each an object naming its radio, with that
    radio's optional DMR ID, SDR gain, link levels and the other host it is plugged into); without the list the members
    are roles.tx and roles.rx. Either way roles.tx is members[0] and roles.rx members[1] (a role given in both places
    must agree), a site has at least two members, each a distinct radio, and the stock-firmware ref radio is never one.
    A value about one radio is given once: in its member entry or in the top-level table, not both."""
    d = _uncomment(raw)

    def bad(key, why):
        raise SiteError("bench site %s: %s %s" % (where, key, why))

    def need(obj, key, typ, path=""):
        if not isinstance(obj, dict) or key not in obj:
            bad(path + key, "is missing")
        v = obj[key]
        if not isinstance(v, typ) or isinstance(v, bool):
            bad(path + key, "must be %s" % {str: "a string", dict: "an object", int: "an integer",
                                              list: "a list"}.get(typ, typ.__name__))
        return v

    def khz(v, key):
        if not isinstance(v, int) or isinstance(v, bool) or v <= 0:
            bad(key, "must be a frequency in kHz (a positive integer)")
        return v

    def gain_of(g, key):
        if not (isinstance(g, list) and len(g) == 2 and all(isinstance(x, str) and x.isdigit() for x in g)):
            bad(key, "must be [LNA, VGA], two numbers written as strings")
        return tuple(g)

    def level_of(v, key):
        if not isinstance(v, str) or not _LEVEL_RE.match(v):
            bad(key, "must be a PA drive in hex with its base, \"0x..\" (R-M5)")
        return v

    def spans_of(rs, key):
        if not isinstance(rs, list) or not rs:
            bad(key, "must be a list of [lo_khz, hi_khz, \"0x..\"]")
        out = []
        for r in rs:
            if not (isinstance(r, list) and len(r) == 3 and isinstance(r[2], str) and _LEVEL_RE.match(r[2])):
                bad(key, "entries must be [lo_khz, hi_khz, \"0x..\"]")
            lo, hi = khz(r[0], key), khz(r[1], key)
            if lo > hi:
                bad(key, "has a range whose low end is above its high end")
            out.append((lo, hi, r[2]))
        return tuple(out)

    if not isinstance(d, dict):
        bad("(top level)", "must be an object")
    lab = need(d, "lab", dict)
    host, ldir = need(lab, "host", str, "lab."), need(lab, "dir", str, "lab.")
    if not _HOST_RE.match(host):                            # deploy.sh puts both into ssh / scp command lines
        bad("lab.host", "must be an ssh host name (letters, digits, . _ - @)")
    if not re.match(r"^[A-Za-z0-9_./~-]+$", ldir):
        bad("lab.dir", "must be a plain path (letters, digits, . _ - / ~)")
    try:
        seed = bytes.fromhex(need(d, "seed", str))
    except ValueError:
        bad("seed", "is not hex digits")
    if len(seed) != 32:
        bad("seed", "must be 32 bytes (64 hex digits), not %d" % len(seed))
    radios = need(d, "radios", dict)
    for n, s in radios.items():
        if not _NAME_RE.match(n):
            bad("radios." + n, "is not a radio name (R- and four letters or digits)")
        if not isinstance(s, str) or not _SERIAL_RE.match(s):
            bad("radios." + n, "must be a USB serial: 8 lower-case hex digits")
    serials = set(radios.values())
    if len(serials) != len(radios):
        bad("radios", "names one serial twice")

    def known(s, key):
        if s not in serials:
            bad(key, "is not a serial listed under radios")
        return s

    roles = dict(need(d, "roles", dict))
    for r, v in roles.items():
        if r not in ("tx", "rx", "ref"):
            bad("roles." + r, "is not a role (tx, rx, ref)")
        if not isinstance(v, str) or radios.get(v, v) not in serials:
            bad("roles." + r, "must name a radio listed under radios (by serial or name)")
    members, dmr_ids, remote, inline = [], {}, {}, {"gain": {}, "link_apc": {}, "link_apc_spans": {}}
    if "members" in d:
        for i, m in enumerate(need(d, "members", list)):
            key = "members[%d]" % i
            if not isinstance(m, dict):
                bad(key, "must be an object naming its \"radio\"")
            extra = sorted(k for k in m if k not in _MEMBER_KEYS)
            if extra:
                bad(key, "has a key that is not a member field (%s; the fields are %s)" % (", ".join(extra), ", ".join(_MEMBER_KEYS)))
            r = need(m, "radio", str, key + ".")
            s = radios.get(r, r)
            if s not in serials:
                bad(key + ".radio", "must name a radio listed under radios (by serial or name)")
            if s in members:
                bad(key, "names members[%d]'s radio again: each member is a different radio" % members.index(s))
            members.append(s)
            if "dmr_id" in m:
                dmr_ids[s] = m["dmr_id"]
            for f in ("gain", "link_apc", "link_apc_spans"):
                if f in m:
                    inline[f][s] = (key + "." + f, m[f])
            if "remote" in m:
                rm = need(m, "remote", dict, key + ".")
                rh = need(rm, "host", str, key + ".remote.")
                if not _HOST_RE.match(rh):
                    bad(key + ".remote.host", "must be an ssh host name (letters, digits, . _ - @)")
                if sorted(k for k in rm if k not in ("host", "dev")):
                    bad(key + ".remote", "takes only host and dev")
                rd = rm.get("dev", "")
                if not isinstance(rd, str) or (rd and not _PATH_RE.match(rd)):
                    bad(key + ".remote.dev", "must be a plain device path (letters, digits, . _ - / ~ : +)")
                remote[s] = {"host": rh, "dev": rd}
        if len(members) < 2:
            bad("members", "must list at least two radios (members[0] is the tx role, members[1] the rx role)")
        for i, r in enumerate(("tx", "rx")):
            if r in roles and radios.get(roles[r], roles[r]) != members[i]:
                bad("roles." + r, "names a different radio from members[%d], which IS the %s role (give it once)" % (i, r))
            roles[r] = members[i]
    else:
        for r in ("tx", "rx"):
            need(roles, r, str, "roles.")
        members = [radios.get(roles[r], roles[r]) for r in ("tx", "rx")]
        if members[0] == members[1]:
            bad("roles", "tx and rx name the same radio: a bench has at least two members")
    if "ref" in roles and radios.get(roles["ref"], roles["ref"]) in members:
        bad("roles.ref", "is one of the members: the ref radio runs stock firmware, every member runs the monitor")
    probs = dmr_id_problems({"members[%d]" % members.index(s): v for s, v in dmr_ids.items()})
    if probs:
        bad("members", "DMR IDs: " + "; ".join(probs))
    gain = {}
    for s, g in need(d, "gain", dict).items():
        gain[known(s, "gain." + s)] = gain_of(g, "gain." + s)
    la = need(d, "link_apc", dict)
    levels = {}
    for s, v in need(la, "levels", dict, "link_apc.").items():
        levels[known(s, "link_apc.levels." + s)] = level_of(v, "link_apc.levels." + s)
    spans_raw = need(la, "spans", dict, "link_apc.")
    for s, (key, v) in inline["gain"].items():
        if s in gain:
            bad(key, "is also given under gain: a value is given once")
        gain[s] = gain_of(v, key)
    for s, (key, v) in inline["link_apc"].items():
        if s in levels:
            bad(key, "is also given under link_apc.levels: a value is given once")
        levels[s] = level_of(v, key)
    spans = {}
    for s, rs in spans_raw.items():
        if s not in levels:
            bad("link_apc.spans." + s, "has no link_apc.levels entry")
        spans[s] = spans_of(rs, "link_apc.spans." + s)
    for s, (key, rs) in inline["link_apc_spans"].items():
        if s in spans:
            bad(key, "is also given under link_apc.spans: a value is given once")
        if s not in levels:
            bad(key, "has no link level (the member's link_apc, or link_apc.levels)")
        spans[s] = spans_of(rs, key)
    return {"lab_host": host, "lab_dir": ldir, "seed": seed.hex(), "radios": dict(radios), "roles": roles,
            "members": members, "members_listed": "members" in d, "dmr_ids": dict(dmr_ids), "remote": remote,
            "gain": gain, "link_apc": levels, "link_apc_khz": khz(need(la, "khz", int, "link_apc."), "link_apc.khz"),
            "link_apc_tol_khz": khz(need(la, "tol_khz", int, "link_apc."), "link_apc.tol_khz"), "link_apc_span": spans}


def site_placeholder(s):
    """True when a site still holds the example's placeholder seed (32 zero bytes): it must never reach a bench."""
    return s["seed"] == bytes(32).hex()


_SITE_ATTRS = {"SEED": "seed", "RADIOS": "radios", "GAIN": "gain", "LINK_APC": "link_apc", "LINK_APC_SPAN": "link_apc_span",
               "LINK_APC_KHZ": "link_apc_khz", "LINK_APC_TOL_KHZ": "link_apc_tol_khz"}


def load_site(path):
    """Read and validate ONE site file and make it this process's site -> the site (with its "path"). A gate or a test
    names its file here; everything else lets site() find the bench's own."""
    try:
        with open(path, encoding="utf-8") as f:
            raw = json.load(f)
    except FileNotFoundError:
        raise SiteError("bench site file %s does not exist" % path)
    except (OSError, ValueError) as e:
        raise SiteError("bench site file %s cannot be read: %s" % (path, e))
    s = parse_site(raw, path)
    s["path"] = os.path.abspath(path)
    _SITE.clear()
    _SITE.update(s)
    g = globals()
    for attr, key in _SITE_ATTRS.items():
        g[attr] = _SITE[key]
    g["LAB_DIR"] = lab_dir()
    return _SITE


def site():
    """The bench site, read on first use and then kept -> dict (see parse_site). Raises SiteError, naming every place it
    looked, when there is none."""
    if _SITE:
        return _SITE
    looked = site_candidates()
    for p in looked:
        if os.path.exists(p):
            return load_site(p)
    if (os.environ.get(SITE_ENV) or "").strip():
        raise SiteError("bench site file %s (named by $%s) does not exist" % (looked[0], SITE_ENV))
    raise SiteError("no bench site file. Looked for: %s. Copy %s to bench/site.json, fill it in for your bench and "
                    "deploy it (bench/deploy.sh), or name one with $%s." % (", ".join(looked), SITE_EXAMPLE, SITE_ENV))


def lab_dir():
    """The bench directory the harness runs from (the site's lab.dir, ~ expanded): runs/, radios.json and
    radio_ports.json live there."""
    return os.path.expanduser(site()["lab_dir"])


def __getattr__(name):
    """The site values as module attributes (SEED, RADIOS, GAIN, LINK_APC, ...), read on first use."""
    if name in _SITE_ATTRS or name == "LAB_DIR":
        site()
        return globals()[name]
    raise AttributeError("module %r has no attribute %r" % (__name__, name))


# ---- CANONICAL GAINS -----------------------------------------------------------------------------
# Keyed-radio captures. Measured on this bench: -l24 -g8 -> ampmax ~57-78 (in band, no clipping);
# -l32 -g8 -> clip 5.6%; -l24 -g14 -> clip 0.02%; -l32 -g14 -> clip 12.2%. Anything that clips makes
# every deviation figure garbage, so these are not preferences.
LNA, VGA = "24", "8"

# PER-RADIO GAIN (the site file's "gain"). The canon above is a bench default, but coupling is a property of each radio
# AND its placement, and two radios on one bench have differed by ~24 dB: at one global gain one sat at the NOISE FLOOR
# (VOID) while the other CLIPPED, which silently blocked golden re-recording. So the gain is measured per radio, kept in
# the site file keyed by serial like the identity, and gain_for() falls back to the canon — visibly — for a radio with no
# measurement, rather than inheriting numbers measured on another unit in another position.
# ⚠ Coupling drifts between sessions. When a capture VOIDs high or low, re-sweep and update the site file rather than
#   passing a one-off --lna/--vga that leaves the next tool wrong. A sweep: step the LNA (8 dB) and the VGA, and keep the
#   pair whose ampmax sits mid-band (AMPMAX_MIN..AMPMAX_MAX) with 0 % clipping that also clears DC_MARGIN_DB — with the
#   carrier parked OFF DC (an IF offset): at ifo=0 every gain reads the LO leakage (see dc_guard_ok). One LNA step either
#   side of a good pair can leave the band, and a radio that hops must be parked first or the level wanders with it.

def gain_for(name_or_serial):
    """-> (lna, vga) for a radio, falling back to the bench canon. Resolve by serial, never by path."""
    s = site()
    serial = s["radios"].get(name_or_serial, name_or_serial)
    return s["gain"].get(serial, (LNA, VGA))


# Deviation CALIBRATION against a weak CW reference. Counter-intuitively HIGH: the HackRF's DC/LO
# artefact is a largely FIXED ADDITIVE term at the ADC, so MORE analog gain lifts the tone ABOVE it.
# Measured, same tone: 24/8 -> tone-DC = -50.2 dB; 32/24 -> -9.2 dB; 40/40 -> +15.5 dB.
CAL_LNA, CAL_VGA = "40", "40"

# ---- REALISTIC-LINK TX LEVEL (the site file's "link_apc") ---------------------------------------------------------
# AT FULL/LOW POWER THE BENCH OVERLOADS OUR RECEIVER. Two radios a bench apart are coupled so strongly that the
# receiver's front end saturates and drops a few per cent of sub-frames with DATA-DEPENDENT bit errors, while an
# independent receiver (HackRF -> dsd-fme) decodes the same air ~100 % clean. A kp/BER/decode figure measured at full power
# therefore measures OVERLOAD, not the link. Link-quality runs cap the sender's PA drive (`txapc=link`) at a level
# measured PER TRANSMITTING RADIO — the PA knee and the placement are both per-unit properties — that is clean in every
# mode the bench measures: above the weak edge (where the receiver starts to lose the signal) and below the overload /
# burst-FH cliff, with margin both ways. Data calls (pairing, Radio Check, control messages) fail FIRST under overload —
# a data message needs every block perfect, where voice FEC hides it — so they are measured at this level too.
# ⚠ The HackRF gain in the site's "gain" is set for FULL power and sees only its noise floor at a link level, so
#   ON-AIR/STRICT verdicts void there; the receiver's own known-pattern count is the evidence the key happened.
# A LEVEL HOLDS ONLY FOR THE FREQUENCIES IT WAS MEASURED ON, as well as for one placement. A level from the fixed bench
#   channel (LINK_APC_KHZ) proved too WEAK on the stored two-band hop plan, and a night was read as a firmware fault. So
#   link_apc_for() looks the level up FOR WHAT THE RUN WILL TRANSMIT ON, read from the radio itself (hop_ranges_khz):
#   within LINK_APC_TOL_KHZ of LINK_APC_KHZ the radio's LINK_APC entry holds; anywhere else only a level LINK_APC_SPAN
#   records as measured CLEAN on those frequencies — its own value, so a fixed-channel level is never changed by a
#   hop-plan measurement. Not recorded = not measured = the caller refuses.
# To measure a level: one over per PA drive step, both directions, the first step repeated last (the control); take a
#   level about two steps above the first clean one, inside a clean span; for a span, the same on THAT plan, then the
#   quick re-key at the chosen level. Write it with its base ("0x2c", R-M5) and record the runs it came from.


_HOP_LINE_RE = re.compile(r"^hop (RANGE|LIST) N=(\d+)\b([^\r\n]*)", re.M)


def hop_ranges_khz(hop_text):
    """What a radio's `hop` status line says it hops over -> [(lo_khz, hi_khz), ...], one per range IN its hop set;
    [] when it is NOT hopping (N=0: FH off, or an empty hop set — its tuned channel is then the whole answer);
    None when the line is missing or does not parse. None is never "not hopping" (R-C5: fail closed).
    The firmware's line (rtc_hop.inc.c): `hop RANGE N=3520 slot=0 ctr=0   [400000..479960 @40000Hz x2000] [136000..173975
    @25000Hz x1520]  bands=U+V ...` — a range in (round brackets) is NOT in this channel's hop set; LIST mode prints
    `ch: <kHz> <kHz> ...` instead."""
    m = _HOP_LINE_RE.search(hop_text or "")
    if not m:
        return None
    if int(m.group(2)) == 0:
        return []
    rest = m.group(3)
    if m.group(1) == "RANGE":
        r = [(int(a), int(b)) for a, b in re.findall(r"\[(\d+)\.\.(\d+) @\d+Hz x\d+\]", rest)]
        return r if r and all(a <= b for a, b in r) else None
    c = re.search(r"\bch:((?: \d+)+)", rest)
    return [(int(k), int(k)) for k in c.group(1).split()] if c else None


def link_apc_for(sid, ranges):
    """The measured bench-link TX APC cap of TX radio `sid` FOR WHAT THE RUN TRANSMITS ON -> (value, why).
    `ranges` = [(lo_khz, hi_khz), ...]: the radio's hop ranges (hop_ranges_khz), or its tuned channel as one (khz, khz).
    value = a "0x.." HEX string (R-M5): the radio's LINK_APC entry when EVERY range lies within LINK_APC_TOL_KHZ of
    LINK_APC_KHZ; else the ONE level its LINK_APC_SPAN records for every range (each range inside a recorded one, and all of
    them at the same level). Else None, and `why` says what is not measured."""
    s = site()          # the site's own tables, bound under the names this function was written with
    LINK_APC, LINK_APC_SPAN = s["link_apc"], s["link_apc_span"]
    LINK_APC_KHZ, LINK_APC_TOL_KHZ = s["link_apc_khz"], s["link_apc_tol_khz"]
    v = LINK_APC.get(sid)
    if not v:
        return None, "no LINK_APC measured for %s" % sid
    if not ranges:
        return None, "the frequencies %s transmits on were not given" % sid
    if all(LINK_APC_KHZ - LINK_APC_TOL_KHZ <= a and b <= LINK_APC_KHZ + LINK_APC_TOL_KHZ for a, b in ranges):
        return v, ""
    spans = tuple(LINK_APC_SPAN.get(sid, ()))
    got = [[lv for lo, hi, lv in spans if lo <= a and b <= hi] for a, b in ranges]
    out = [r for r, g in zip(ranges, got) if not g]
    if out:
        return None, ("%s's link level is measured on %s kHz only; this run transmits on %s kHz" % (
            sid, ", ".join(["%d..%d (%s)" % (LINK_APC_KHZ - LINK_APC_TOL_KHZ, LINK_APC_KHZ + LINK_APC_TOL_KHZ, v)]
                           + ["%d..%d (%s)" % s_ for s_ in spans]), ", ".join("%d..%d" % r for r in out)))
    lv = {g[0] for g in got}
    if len(lv) != 1:
        return None, "%s's measured levels differ across what this run transmits on (%s): one cap cannot hold them" % (
            sid, ", ".join(sorted(lv)))
    return lv.pop(), ""


def apc_fmt(v):
    """THE ONE WAY A TOOL PRINTS AN APC VALUE: "0x44 (68)" — both bases, always (R-M5). `rf apccap` and LINK_APC are
    HEX; `rf vlow`, `rf pwr`'s levels and the radio's data-key history are DECIMAL. A bare "44" in a run log (LINK_APC
    for one radio, logged as `txapc=link -> 44` / `APC cap 44`) was once set against the radio's decimal history and
    read as the pairing CONFIRM keying "above its 44 link level": it is 0x44 = 68. `v`: an int, or a hex string with or
    without "0x"; None -> "none". check_arg_notation fails any log line that formats an APC value without this."""
    if v is None:
        return "none"
    n = v if isinstance(v, int) else int(str(v).strip(), 16)
    return "0x%02x (%d)" % (n, n)


DC_MARGIN_DB = 6.0          # in-channel signal must beat the DC artefact by this much
AMPMAX_MIN, AMPMAX_MAX = 60, 120

# ---- RADIO IDENTITY (the site file's "radios" and "roles") -----------------------------------------------------
# ⚠ RESOLVE BY ID_SERIAL_SHORT, NEVER BY PATH. The serials are stable; the /dev paths are not.
# A RETIRED radio stays under the site's "radios" on purpose: run logs and artifacts name it, so a lookup must still
# resolve rather than KeyError when reading history. It will not be found on the bus.
#
# WHICH RADIO IS THE TX AND WHICH IS THE RX — ONE DEFINITION, CONFIGURABLE, NEVER A LITERAL (R-S3). When a faulty
# radio was swapped out, a grep found the OLD serial written literally into seven live files — including the call
# primitive every keyed recipe goes through. Updating benchctl's pair alone would have left the bench "green" while the
# primitive still opened a radio that was not there, failing as "VOID: radio not connected", which reads as a hardware
# fault. A constant with N copies fails at the copy nobody remembered; check_radio_ids fails the build on one.
#
# RESOLUTION ORDER, most explicit first:
#   1. env DMR_TX_ID / DMR_RX_ID / DMR_REF_ID      — a one-off override for a single run
#   2. <lab dir>/radios.json {"tx":..,"rx":..}   — the bench host's own persistent choice, not in git
#   3. the site file's "roles"                     — this bench's defaults
# Friendly names resolve too, so DMR_TX_ID=R-1A2B works.


def _ids_file():
    """<lab dir>/radios.json, the bench host's own role choice and remote radios -> dict ({} when absent or unreadable)."""
    try:
        with open(os.path.join(lab_dir(), "radios.json")) as f:
            return json.load(f)
    except Exception:
        return {}


def _resolve_id(env, key):
    """env var -> radios.json -> the site's roles; a friendly name ('R-1A2B') resolves to its serial."""
    s = site()
    v = (os.environ.get(env) or "").strip() or str(_ids_file().get(key, "")).strip() or s["roles"].get(key, "")
    if not v:
        raise SiteError("no %s radio: set %s, or name one under \"roles\" in %s" % (key, env, s["path"]))
    return s["radios"].get(v, v)


def tx_id():
    """The radio under test / the one that keys. NEVER hardcode this in a script."""
    return _resolve_id("DMR_TX_ID", "tx")


def rx_id():
    """The listening radio. NEVER hardcode this in a script."""
    return _resolve_id("DMR_RX_ID", "rx")


# The third role, and it is NOT interchangeable with the two above: the ref radio runs STOCK D878 firmware and is the
# permanent golden reference a capture is judged against (it does not run the monitor and cannot be keyed by serial). A
# tool that wants "a radio that behaves like the factory" wants this one; a tool that wants "the radio under test" wants
# tx_id().
def ref_id():
    """The STOCK-firmware golden reference rig. NEVER hardcode this in a script."""
    return _resolve_id("DMR_REF_ID", "ref")
# ⚠ Absolute deviation is comparable only WITHIN one radio at one coupling: the chain reproduces
# to ~8% across sessions (the same radio read 1204 Hz in one session and 1302 Hz in another).


# THE MEMBERS: every monitor radio on the bench, in the site's order (parse_site). tx and rx are members[0] and members[1]
# unless a run overrides a role (env / radios.json above), so a recipe written for the pair keeps working, and a net of
# three or more is the same list with more entries. The harness proves every member's PA off at every teardown, whether
# or not the run used it: a radio left keyed is a radio on the bench, not a radio in the experiment.
def _member_list():
    """The members, one rule for every accessor. A site that LISTS its members has exactly those. A site that does not
    is a two-radio bench, and its two radios are the pair as this host resolves it (tx_id(), rx_id(): env, then
    radios.json, then the site's roles), not the site's role names: a bench host's radios.json moves the pair without
    touching the site file, and a stale role name taken as a member is a radio that is not on the bench, whose PA no
    teardown can prove off (every run then ends "PA not proven off")."""
    s = site()
    if s.get("members_listed", True):
        return list(s["members"])
    out = []
    for x in (tx_id(), rx_id()):
        if x not in out:
            out.append(x)
    return out


def members():
    """The bench's monitor radios in order -> [serial]. On a site that lists them, members()[0] is the tx role and
    members()[1] the rx role as the site names them (tx_id()/rx_id() apply a run's override on top); on a site that does
    not, they are the pair as it resolves for this run (_member_list)."""
    return _member_list()


def member(i):
    """members()[i] -> serial. SiteError, naming the site file, when the site has no member i."""
    m = _member_list()
    if not isinstance(i, int) or isinstance(i, bool) or not 0 <= i < len(m):
        raise SiteError("no member %r: %s lists %d (members[0] .. members[%d])" % (i, site()["path"], len(m), len(m) - 1))
    return m[i]


def member_index(name_or_serial):
    """The member index of a radio (by serial or name) -> int, or None when it is not a member."""
    s = site()["radios"].get(name_or_serial, name_or_serial)
    m = _member_list()
    return m.index(s) if s in m else None


def member_dmr_id(name_or_serial):
    """The DMR ID the site records for a member -> int, or None when the site does not record one."""
    return site()["dmr_ids"].get(site()["radios"].get(name_or_serial, name_or_serial))


def tagged(tx, rx, others=()):
    """The radios a run must keep safe, each with the tag its log lines carry -> [(tag, serial)]: `tx` and `rx` (the roles
    as they resolve for the run), then `others` in order, each tagged m<its member index> ("m?" for one that is not a
    member). A radio listed twice appears once, under its first tag."""
    out, seen = [], set()
    for tag, s in [("tx", tx), ("rx", rx)] + [(None, o) for o in others]:
        if s in seen:
            continue
        seen.add(s)
        if tag is None:
            i = member_index(s)
            tag = "m%s" % ("?" if i is None else i)
        out.append((tag, s))
    return out


def _udev(dev):
    return subprocess.run(["udevadm", "info", "-q", "property", "-n", dev],
                          capture_output=True, text=True).stdout


# A RADIO ON ANOTHER HOST — e.g. a Raspberry Pi away from the bench, so it hears the bench without
# overloading it. radios.json says which, as CONFIG — never code (R-S3):
#     "remote": {"<serial>": {"host": "<ssh host>", "dev": "<optional device; default its by-id path>"}}
# and a site's member entry may say the same of its radio ("remote": {"host": ..., "dev": ...}); radios.json wins.
# User + key belong in ~/.ssh/config for that host. Such a radio resolves to an `ssh:<host>:<dev>`
# endpoint that mon_client.Mon opens exactly like a local port, so every recipe, the preflight and the
# PA-safety teardown reach it through the ONE path they already use. A remote radio has NO local USB
# port: known_radio_port() returns None for it, so no DFU/recovery lookup can resolve it to whatever is
# now plugged into the bench host's port it USED to occupy (radio_ports.json still remembers that port).
# Flashing a remote radio is therefore refused, not attempted.
def remote_of(serial):
    """-> {"host":..., "dev":...} for a radio on another host, else None: radios.json's "remote" entry (the bench host's
    own choice) first, then the site's member entry ("remote")."""
    s = site()["radios"].get(serial, serial)
    r = (_ids_file().get("remote") or {}).get(s)
    if not isinstance(r, dict) or not r.get("host"):
        r = site()["remote"].get(s)
    if not isinstance(r, dict) or not r.get("host"):
        return None
    return {"host": r["host"], "dev": r.get("dev") or "/dev/serial/by-id/usb-CICADA_D868_Monitor_%s-if00" % s}


def remote_port_of(serial, _run=None):
    """`ssh:<host>:<dev>` for a remote radio that is REACHABLE and ENUMERATED on its host, else None.

    None covers host down, auth refused and radio unplugged alike — the same answer port_of gives a local
    radio that is absent, so every caller's refusal path applies unchanged (benchctl: NOT ENUMERATED)."""
    r = remote_of(serial)
    if not r:
        return None
    try:
        from mon_client import ssh_argv
    except ImportError:          # run from a checkout rather than the deployed bench directory
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "firmware", "tools"))
        from mon_client import ssh_argv
    try:
        rc = (_run or subprocess.run)(ssh_argv(r["host"], connect_timeout=10) + ["test", "-e", r["dev"]],
                                      capture_output=True, timeout=30).returncode
    except Exception:
        return None
    return "ssh:%s:%s" % (r["host"], r["dev"]) if rc == 0 else None


def port_of(serial):
    """/dev path for a radio by ID_SERIAL_SHORT, or None. The ONLY correct way to find a radio.
    A radio configured as REMOTE resolves to its `ssh:` endpoint instead, and only that way."""
    if remote_of(serial):
        return remote_port_of(serial)
    for d in sorted(glob.glob("/dev/ttyACM*")):
        if f"ID_SERIAL_SHORT={serial}" in _udev(d):
            return d
    return None


# ── USB TOPOLOGY: IDENTIFYING A RADIO THAT IS IN UPDATE MODE ────────────────────────────────
# ⚠ A radio held in update mode enumerates as the GD32 bootloader with a FIXED serial 000000010000 —
# THE SAME on every radio, and the same as the ORACLE shows in stock PC mode. So port_of() above,
# which is the right way to find a RUNNING radio, cannot find a radio in DFU at all, and any code
# that picks "the first GD32 port" is choosing between our two monitors and the oracle by luck.
# It has happened: all three were GD32 devices simultaneously with ONE serial between them, and the recovery writer
# would have taken ttyACM0 (one monitor) while being asked for the other — or flashed the oracle.
#
# The PHYSICAL PORT identifies it. It is a property of which cable the radio is plugged into, not of
# the firmware, so it survives the radio changing identity when it enters DFU. Learn each radio's
# port whenever it IS enumerated normally, remember it, and use it to address that radio in DFU.
# The map lives in the bench directory, beside radios.json.


def usb_port_of(dev):
    """'/dev/ttyACM1' -> '3-1': which PHYSICAL USB port this node is plugged into.

    Taken from DEVPATH's interface component ('.../3-9.4/3-9.4:1.0/tty/ttyACM0' -> '3-9.4'), the one
    part present for both root-port devices ('3-1:1.0') and hub-attached ones ('3-9.4:1.0').
    """
    for ln in _udev(dev).splitlines():
        if ln.startswith("DEVPATH="):
            for part in reversed(ln.split("=", 1)[1].split("/")):
                if ":" in part:
                    return part.split(":")[0]
    return None


def _portmap_path():
    return os.path.join(lab_dir(), "radio_ports.json")


def _portmap_load():
    import json
    try:
        with open(_portmap_path()) as f:
            return json.load(f)
    except Exception:
        return {}


def learn_radio_port(serial, dev=None):
    """Record which port a RUNNING radio sits on. Cheap, and called wherever one resolves normally,
    so the map maintains itself and is already correct by the time a radio disappears into DFU."""
    import json
    if remote_of(serial):
        return None          # no local USB port to learn
    dev = dev or port_of(serial)
    if not dev:
        return None
    port = usb_port_of(dev)
    if port:
        m = _portmap_load()
        if m.get(serial) != port:
            m[serial] = port
            try:
                with open(_portmap_path(), "w") as f:
                    json.dump(m, f, indent=1, sort_keys=True)
            except Exception:
                pass
    return port


def known_radio_port(serial):
    """Where this radio is, or was last seen: live > remembered > kernel log.

    The kernel-log fallback exists so this works the FIRST time, before the map has any history: every
    enumeration logs 'usb <port>: SerialNumber: <serial>', which is exactly this mapping and is
    already on disk before anyone thought to record it.
    """
    if remote_of(serial):
        return None          # its remembered port on the bench host now belongs to some other device
    port = learn_radio_port(serial)
    if port:
        return port
    port = _portmap_load().get(serial)
    if port:
        return port
    # ⚠ TWO SOURCES, AND PERSIST WHAT WE LEARN. The first version read only `dmesg`, which is
    # CURRENT-BOOT ONLY and is permission-restricted on this host after a fresh boot — and it did not
    # SAVE the answer. So it worked once, then the bench host rebooted and the mapping evaporated exactly
    # when it was needed: three GD32 bootloaders on the bus, all serial 000000010000, and nothing left
    # to tell them apart. The journal keeps previous boots, which is where the mapping actually lives.
    # ⚠ GREP SERVER-SIDE AND ALWAYS TIME OUT. Scanning the whole journal in Python took long enough to
    # stall the caller outright (a bench command hung past 120 s on the first try). journalctl -g does
    # the match itself, and the timeout means a slow or huge journal degrades to "unknown port" —
    # which the caller already handles by refusing — instead of hanging the tool.
    pat = "SerialNumber: %s" % serial
    found = None
    for cmd in (["dmesg"],
                ["journalctl", "-k", "--no-pager", "-g", pat],
                ["journalctl", "-k", "--no-pager", "-b", "-1", "-g", pat]):
        try:
            out = subprocess.run(cmd, capture_output=True, text=True, timeout=20).stdout
        except Exception:
            continue
        hits = re.findall(r"usb ([0-9]+-[0-9.]+): SerialNumber: %s\b" % re.escape(serial), out)
        if hits:
            found = hits[-1]
            break
    if found:
        # Persist it: a fallback that is not written down has to be rediscovered, and the log it came
        # from is the thing that rotates away.
        import json
        m = _portmap_load()
        if m.get(serial) != found:
            m[serial] = found
            try:
                with open(_portmap_path(), "w") as f:
                    json.dump(m, f, indent=1, sort_keys=True)
            except Exception:
                pass
    return found


def dfu_dev_for(serial):
    """-> (dev, None) for the GD32 bootloader that IS this radio, else (None, why).

    Identified by PORT, never by the bootloader serial, which is identical on every radio. This
    REFUSES TO GUESS: unknown port, nothing on it, or a non-GD32 on it all return None with a reason.
    It never falls back to "some other GD32" — that fallback is exactly how a recovery aimed at a
    monitor would overwrite the oracle.
    """
    want = known_radio_port(serial)
    if not want:
        return None, "no known USB port for %s (it has never enumerated on this host)" % serial
    for d in sorted(glob.glob("/dev/ttyACM*")):
        if usb_port_of(d) != want:
            continue
        if "GD32Microelectronics" in _udev(d):
            return d, None
        return None, ("%s's port (%s) holds a device that is NOT a GD32 bootloader — it is not in "
                      "update mode" % (serial, want))
    return None, "nothing is enumerated on %s, which is %s's port" % (want, serial)


def oracle_dfu_dev(monitor_serials):
    """-> (dev, None) for the GD32 that is NOT one of our monitors, i.e. the oracle BY ELIMINATION.

    The oracle has no unique serial of its own to match on (in PC mode it is 000000010000, the same
    as any bootloader), so it is identified negatively: the GD32 on a port that belongs to none of
    our radios. Ambiguity is refused rather than resolved by ordering.
    """
    ours = {known_radio_port(s) for s in monitor_serials}
    ours.discard(None)
    cands = [d for d in sorted(glob.glob("/dev/ttyACM*"))
             if "GD32Microelectronics" in _udev(d) and usb_port_of(d) not in ours]
    if len(cands) == 1:
        return cands[0], None
    if not cands:
        return None, "no GD32 port outside our radios' ports (%s) — the oracle is not present" % (
            " ".join(sorted(ours)) or "none known")
    return None, ("%d GD32 ports are outside our radios' ports (%s) — cannot say which is the oracle"
                  % (len(cands), " ".join(usb_port_of(d) or "?" for d in cands)))


def tinysa_port():
    """/dev path of the TinySA, resolved by USB descriptor (ID_MODEL=tinySA4)."""
    for d in sorted(glob.glob("/dev/ttyACM*")):
        if "tinySA" in _udev(d):
            return d
    return None


def degraded_dev_for(serial):
    """-> dev for a radio that enumerated WITHOUT readable descriptor strings, else None.

    ⚠ A REAL FAILURE MODE: the host logged "can't read configurations, error -110"
    and "string descriptor 0 read error: -110", so the device came up as a bare 0483:5740 with NO
    manufacturer/product/serial. It is running and its CDC port works — but port_of() cannot find it,
    because port_of matches on ID_SERIAL_SHORT, which is exactly what is missing. The radio was
    therefore unreachable by every tool while being perfectly alive.

    Resolved by PORT, and ONLY when the device there has no serial string at all. That restriction is
    what makes it safe: a device WITH a serial is matched normally, so this can never silently
    re-address a different radio — it only rescues the one case where identity is unreadable.
    """
    want = known_radio_port(serial)
    if not want:
        return None
    for d in sorted(glob.glob("/dev/ttyACM*")):
        if usb_port_of(d) != want:
            continue
        u = _udev(d)
        if "ID_SERIAL_SHORT=" in u:
            return None          # it HAS an identity; if it is not ours, it is not ours
        return d
    return None


def radio(name_or_serial, required=True):
    """Resolve 'R-1A2B' / '<serial>' -> /dev path. Exits with a clear message if absent."""
    serial = site()["radios"].get(name_or_serial, name_or_serial)
    p = port_of(serial)
    if p is None:
        p = degraded_dev_for(serial)
    if p is None and required:
        raise SystemExit(f"VOID: radio {name_or_serial} ({serial}) not connected. "
                         f"Present: {inventory()}")
    return p


# SCT BASEBAND VERSION GATE — A HARD PREREQUISITE FOR EVERY RX MEASUREMENT.
#
# WHY THIS EXISTS. A full day of RX work was measured on one radio while its SCT ran the OLDER
# baseband V2.01.05NJ, and scored on field 0x77 (DMR_CC) — which V2.01.07BA does not emit at all.
# Result: essentially every "elimination" was scored on a dead counter and had to be re-run.
# Re-run on V2.01.07BA the verdicts CHANGED: cr=02 "clearly worse" -> NULL, SYNC_MISS_CNT
# "null" -> unresolved, and the "held re-arm capability gain" -> buys nothing. Separately, the
# same radio's Modem bank later erased itself, so `sct boot 0` answered NOTHING while still
# printing "APP LOADED" — a silent, total loss of DMR reception that cost hours to localise.
#
# BOTH failure modes are caught by asking the chip what it is BEFORE trusting a measurement.
# The encrypted AMBE relay is a NEWER baseband feature, so V2.01.07BA is a REQUIREMENT, not a
# preference. Upgrade path (no Windows, no button-holding — it runs over our own monitor):
#     python3 tools/sct_doflash.py <the vendor's SCT3258TD_UpdateFlash_V2_01_07BA_20190822.hex>   (builds + stages)
#     benchctl run sctflash who=<tx|rx> probe=1        (non-destructive: the radio is quiet)
#     benchctl run sctflash who=<tx|rx> image=SCT3258TD_UpdateFlash_V2_01_07BA_20190822 yes_erase=1
#   (the driver is tools/sct_flashdrv.py, run only by the benchctl recipe — R-B1)
# Recovery net: erase mode 7 leaves System (V2.01.06PE) bootable via `sct boot 1`, which is the
# mode the flasher itself runs in, so a partial write is simply re-run from step 1.
SCT_REQUIRED = "V2.01.07BA"


def sct_version(mon, boot_mode=0):
    """Ask the SCT what it is: `sct boot <n>` then Q_SW_VER (field 0x32 via TYPE 0x23).

    Returns the ASCII version (e.g. 'V2.01.07BA'), or None if the bank does not answer.
    ⚠ None is MEANINGFUL, not a probe failure — but it does NOT prove the image is erased. A bank
    that boots ('17 01: APP LOADED') yet answers no field query may simply be HUNG: a receiver has
    shown exactly this, and a bank cycle (`sct boot 1` then `sct boot 0`) restored it,
    answering V2.01.07BA. Use sct_reinit() before concluding anything, and never erase on this alone.
    """
    import re as _re

    def _ask():
        r = mon.cmd("sct send 0x23 0x32", read_secs=16, idle_gap=6)
        m = _re.search(r"32 0[0-9a-f] ([0-9a-f ]+)\]", r)
        if not m:
            return None
        try:
            return bytes(int(x, 16) for x in m.group(1).split()).decode("ascii", "replace").strip()
        except Exception:
            return None

    # ⚠ ASK BEFORE RE-BOOTING. `sct boot` re-streams the whole loader blob and restarts the baseband;
    # doing that merely to read a version number is gratuitous, and the RX SCT on one radio has twice
    # ended a session with bank 0 refusing to start (bank 3 still answering, so the chip and HPI bus
    # are fine). Whether the boot count is causal is NOT established — the evidence is mixed — but
    # re-loading a baseband to ask what it is has no upside either way.
    # If the answer is already the required version, the bank is up and there is nothing to do.
    # A QUESTION, NOT A REPAIR. This used to fall through to `sct boot` whenever the first ask
    # failed — so every preflight that found a dead SCT quietly REBOOTED it and reported a healthy version: a death
    # drill watched it erase a death with no fault, no log line and no tape. A silent bank now
    # returns None, and the caller's EXPLICIT, logged recovery (sct_reinit; benchctl preflight; sctrecover) runs.
    # boot_mode is kept for callers that pass it; asking never selects a bank.
    return _ask()


def sct_reinit(mon):
    """Re-initialise a non-answering boot-0 bank by CYCLING banks, and report whether it came back.

    WHY THIS EXISTS. A bank that boots but answers no field query is NOT "ERASED/absent — reflash --yes-erase", and
    that fix is destructive. A receiver hit this state mid-session; a plain `sct reset` did NOT recover it (RDY/PD5
    stayed low), but simply selecting another bank and coming back — `sct boot 1` then `sct boot 0` — restored it
    immediately, answering V2.01.07BA as normal. Nothing had been erased: it was a HUNG bank (one of our commands had
    crashed it). Erasing would have destroyed a perfectly good baseband.

    So: try the cheap, non-destructive re-init FIRST, and only escalate if it truly does not come back.
    """
    mon.cmd("sct boot 1", read_secs=30, idle_gap=8)      # any other bank will do; System is always present
    mon.cmd("sct boot 0", read_secs=30, idle_gap=8)
    return sct_version(mon)


def require_sct(mon, want=SCT_REQUIRED, fatal=True):
    """Gate a measurement on the SCT baseband version. Call this BEFORE any RX/TX run.

    Raises SystemExit (fatal=True) or returns False, with a message that says what to do.
    A boot-0 bank that does not answer gets ONE non-destructive re-init attempt before it is failed.
    """
    got = sct_version(mon)
    if got is None:
        print("  SCT boot-0 bank did not answer — re-initialising via a bank cycle (NOT a reflash)",
              flush=True)
        got = sct_reinit(mon)
        if got == want:
            print("  SCT baseband %s — recovered by re-init" % got, flush=True)
    if got == want:
        print("  SCT baseband %s — OK" % got, flush=True)
        return True
    if got is None:
        msg = ("VOID: SCT boot-0 (Modem/DMR) bank answers NOTHING **and a bank-cycle re-init did not "
               "bring it back**. Only NOW is an erased/absent image plausible. ⚠ Do NOT reach for "
               "--yes-erase before the re-init has been tried: this same signature has been a HUNG bank that "
               "`sct boot 1` + `sct boot 0` restored in seconds, and erasing would have destroyed a working "
               "baseband. If it is still silent after the re-init, THEN: tools/sct_doflash.py "
               "<...V2_01_07BA...hex> (stages it) + `benchctl run sctflash who=<tx|rx> probe=1`, then image=<name> yes_erase=1")
    else:
        msg = ("VOID: SCT baseband is %s, required %s. Measurements on the older baseband are NOT "
               "comparable — 0x77/DMR_CC is emitted by V2.01.05 and NOT by V2.01.07, and the "
               "encrypted AMBE relay is a newer feature. Upgrade: tools/sct_doflash.py <...V2_01_07BA...hex> (stages it), "
               "then `benchctl run sctflash who=<tx|rx> probe=1` and image=<name> yes_erase=1" % (got, want))
    if fatal:
        raise SystemExit(msg)
    print("  " + msg, flush=True)
    return False


def inventory():
    """-> {dev: serial} for everything currently attached. Print this in any failure message."""
    out = {}
    for d in sorted(glob.glob("/dev/ttyACM*")):
        p = _udev(d)
        s = next((l.split("=", 1)[1] for l in p.splitlines() if l.startswith("ID_SERIAL_SHORT=")), "?")
        out[d] = s
    for s in sorted(set(_ids_file().get("remote") or {}) | set(site()["remote"])):
        out["ssh:%s" % (remote_of(s) or {}).get("host", "?")] = s     # configured; reachability is port_of's job
    return out


def describe():
    inv = inventory()
    named = {v: k for k, v in site()["radios"].items()}
    return "  ".join(f"{d}={named.get(s, s)}" for d, s in inv.items())


# ---- MEASUREMENT GUARDS --------------------------------------------------------------------------
def dc_vs_signal(iq, rate, carrier_hz):
    """(signal_dB, dc_dB) above the far-noise median: the in-channel peak, and the DC artefact.

    THE DC-LOCK GUARD. The HackRF is ZERO-IF, so its LO leakage sits at 0 Hz as a large STATIC
    vector. If it exceeds the wanted signal, gr_demod's carrier search locks onto the ARTEFACT and
    every downstream number describes the receiver rather than the transmission — silently. Measured: at
    lna32/vga24 a known 1944 Hz-deviation tone sat 9.2 dB BELOW the DC spike and the chain then reported a flat
    ~1000 Hz RMS while the true deviation swept over 12:1. The only symptom was the carrier offset reading
    +250..+320 Hz where the tone was at +5000 Hz.
    """
    import numpy as np
    d = np.fromfile(iq, dtype=np.int8).astype(np.float32)
    x = (d[0::2] + 1j * d[1::2])
    if len(x) < (1 << 17):
        return None, None
    # GATE ON CARRIER PRESENCE — do not assume WHERE the burst is, and do not
    # average over silence.
    #   v1 analysed a fixed middle-third slice. Works for a 25 s capture with the key-down ~2 s in,
    #     but FAILS the moment the burst moves: with the 0x70 ACK budget raised entry takes ~18 s
    #     longer, the burst lands ~20 s into a 50 s capture, the middle third is SILENCE, and the
    #     guard reported margin -76.8 dB and VOIDed a good run.
    #   v2 picked the highest-energy WINDOW. Also wrong: DMR is TDMA-bursted (~17% duty), so a window
    #     whose head catches a burst can still be mostly silence — margin fell 9.0 -> 3.0 dB on a run
    #     that had previously passed, i.e. it voided valid data.
    #   v3 (this): score every block, keep only blocks with carrier, average the spectrum over THOSE.
    # The DC artefact is present during silence but the signal is not, so averaging over silence
    # dilutes the signal against DC and manufactures a failure. Gating is what the decode chain does.
    N = 1 << 16
    nb = len(x) // N
    if nb < 4:
        return None, None
    energy = np.array([float(np.abs(x[k * N:(k + 1) * N]).mean()) for k in range(nb)])
    thr = 0.5 * float(energy.max())
    keep = [k for k in range(nb) if energy[k] >= thr]
    if len(keep) < 2:
        keep = list(range(nb))
    acc = np.zeros(N)
    for k in keep:
        acc += np.abs(np.fft.fftshift(np.fft.fft(x[k * N:(k + 1) * N] * np.hanning(N)))) ** 2
    P = 10 * np.log10(acc + 1e-20)
    f = np.fft.fftshift(np.fft.fftfreq(N, 1 / rate))
    nf = np.median(P[(np.abs(f) > 500e3) & (np.abs(f) < 1500e3)])
    dc = float(P[np.abs(f) < 300].max() - nf)
    w = (np.abs(f - carrier_hz) < 8e3) & (np.abs(f) > 1500)
    sig = float(P[w].max() - nf) if w.any() else None
    return sig, dc


def dc_guard_ok(iq, rate, carrier_hz, verbose=True, min_offset_hz=1000.0):
    """True if the measurement is locked on the TRANSMITTER, not the receiver's DC artefact.

    WHAT IS GATED, AND WHY IT IS NOT THE MARGIN.
    The unambiguous symptom in EVERY real instance of this failure was the reported CARRIER OFFSET
    collapsing toward 0 Hz — the calibration run locked at +250..+320 Hz where the tone was at
    +5000 Hz, and the long-capture run had no signal in the analysed window at all. That is a direct,
    windowing-independent observation, so it is the GATE.

    The spectral margin is REPORTED but only gates when it is NEGATIVE (DC actually exceeds the
    signal — measured -76.8 dB and -9.2 dB in the two real failures). A positive-but-small margin is
    a WARNING, not a VOID, because its exact value depends on which blocks are analysed and three
    successive windowing schemes gave +9.0, +3.0 and +4.6 dB on the SAME healthy signal. Gating on a
    number that unstable would mean tuning the threshold until the run I wanted passed — which is the
    value-fitting this project forbids. Gate on what is unambiguous; report what is indicative.
    """
    sig, dc = dc_vs_signal(iq, rate, carrier_hz)
    margin = None if (sig is None or dc is None) else sig - dc
    if verbose and margin is not None:
        note = "" if margin >= DC_MARGIN_DB else "  (low — see the docstring; advisory only)"
        print(f"  DC-lock guard: signal {sig:+.1f} dB, DC artefact {dc:+.1f} dB -> margin "
              f"{margin:+.1f} dB{note}")
    if abs(carrier_hz) < min_offset_hz:
        if verbose:
            print(f"  VOID: carrier offset {carrier_hz:+.0f} Hz is within {min_offset_hz:.0f} Hz of DC")
            print("        — the demodulator has locked onto the RECEIVER's own artefact, not the")
            print("        transmitter. RAISE the gain: the DC term is a fixed additive offset at the")
            print("        ADC, so more analog gain lifts the signal above it (24/8 -> -50.2 dB,")
            print("        32/24 -> -9.2 dB, 40/40 -> +15.5 dB on the same tone).")
        return False
    # Warning: READ THIS BEFORE WEAKENING THIS RULE. It was once scoped away: off-DC captures were VOIDing at margin
    # -41 dB, and it looked as though the rule could not apply with the signal parked 250 kHz away (the channel filter
    # rejects DC, so the artefact cannot be locked) and was unsatisfiable anyway (closing 41 dB needs ~40/40, which
    # clips). Both arguments were plausible and both were beside the point: THE GUARD WAS CORRECTLY DETECTING THAT THE
    # DEMODULATOR WAS LOCKED ON THE WRONG THING. bench.py tuned the receiver to f+ifo, putting the
    # signal at -ifo, while gr_demod selected +ifo — the IQ-imbalance MIRROR IMAGE, measured 47.5 dB
    # below the real signal (-253.4 kHz +84.2 dB vs +253.4 kHz +36.7 dB). The low margin WAS the
    # symptom. With the sign fixed the same capture geometry reads margin +6.5 dB and decodes 26 calls.
    # THE LESSON: a guard firing on a run you expected to pass is evidence about the run, not about
    #   the guard. Disabling a working detector instead of investigating what it detected left the decode to catch
    #   the same bug a second time.
    if margin is not None and margin < 0:
        if verbose:
            print(f"  VOID: the DC artefact EXCEEDS the in-channel signal by {-margin:.1f} dB. Every")
            print("        deviation number from this capture is untrustworthy. RAISE the gain.")
        return False
    return True


def amp_scan(iq):
    """-> (ampmax, clip_pct) for an int8 IQ capture. The measurement half of amp_verdict().

    It lives here, beside amp_verdict — the RULE that judges it. Measurement and verdict in different
    modules is how a caller ends up with one and not the other: `paircap` read a decode straight
    out of `bench.py file` with NO capture-health check at all, and so reported a DC-artefact
    capture as "NOTHING DECODABLE ON AIR — a TX finding" on an over the receiver had DELIVERED.
    """
    import numpy as np
    amax, clip, tot = 0, 0, 0
    with open(iq, "rb") as f:
        while True:
            b = f.read(1 << 24)
            if not b:
                break
            a = np.abs(np.frombuffer(b, dtype=np.int8).astype(np.int16))
            amax = max(amax, int(a.max()))
            clip += int((a >= 126).sum())
            tot += a.size
    return amax, (100.0 * clip / max(tot, 1))


def amp_verdict(ampmax, clip_pct):
    """-> (ok, message). The standard capture-health rules, in ONE place."""
    if clip_pct > 0:
        return False, (f"VOID: capture CLIPPED ({clip_pct:.3f}%) — every deviation number would be "
                       f"garbage. The LNA is the clipping stage; cutting VGA alone will not fix it.")
    if ampmax < 25:
        return False, "VOID: ampmax at the noise floor — nothing radiated, or gain far too low."
    if ampmax < AMPMAX_MIN:
        return True, (f"⚠ ampmax {ampmax} below the {AMPMAX_MIN}-{AMPMAX_MAX} band — usable but "
                      f"SNR-degraded, and low SNR biases RMS deviation UPWARD.")
    return True, ""


def check_known(cmd, reply, fatal=True):
    """A knob the firmware does not implement is a SILENT NO-OP, and silence reads as "pinned".

    The monitor answers an unrecognised sub-command with its `usage:` banner instead of an echo,
    so an arm that sets a RETIRED knob looks exactly like an arm that set it successfully. This
    turns that into a loud failure. WARNING - EARNED: thirteen harnesses were once still
    sending five knobs that had been retired from the firmware days earlier (extenc, rxcallopt,
    rxownid, rxrearm, rxspec) - every "pinned to a clean baseline" claim in those runs was false
    for those five, and nothing anywhere said so. Same family as ECHO-THE-KNOB-AND-READ-IT.
    -> True if the command was understood."""
    if "usage:" not in reply:
        return True
    msg = ("UNKNOWN COMMAND - the firmware answered `%s` with its usage banner, i.e. this knob "
           "DOES NOT EXIST in the flashed build and the arm did NOT set it." % cmd)
    if fatal:
        raise SystemExit(msg + "\n   Fix the harness (or flash a build that has it) - do not score this run.")
    print(msg)
    return False


@contextlib.contextmanager
def use_site(raw, ids=None):
    """A TEST'S SITE: `raw` (a decoded site file) is this process's site inside the block, with the environment's role
    overrides and the bench host's radios.json kept out (`ids` is what radios.json reads as, default {}); the previous
    site, overrides and radios.json are back on exit. For self-tests, which must never read a bench's own values."""
    import tempfile
    prev, keep_ids = dict(_SITE), globals()["_ids_file"]
    keep_env = {k: os.environ.pop(k) for k in ("DMR_TX_ID", "DMR_RX_ID", "DMR_REF_ID") if k in os.environ}
    fd, p = tempfile.mkstemp(suffix=".json")
    try:
        with os.fdopen(fd, "w") as f:
            json.dump(raw, f)
        globals()["_ids_file"] = lambda: dict(ids or {})
        yield load_site(p)
    finally:
        globals()["_ids_file"] = keep_ids
        for k in ("DMR_TX_ID", "DMR_RX_ID", "DMR_REF_ID"):
            os.environ.pop(k, None)
        os.environ.update(keep_env)
        os.remove(p)
        _SITE.clear()
        _SITE.update(prev)
        for attr, key in _SITE_ATTRS.items():
            if prev:
                globals()[attr] = prev[key]
            else:
                globals().pop(attr, None)
        if prev:
            globals()["LAB_DIR"] = os.path.expanduser(prev["lab_dir"])
        else:
            globals().pop("LAB_DIR", None)


# ---- SELFTEST: the members, the aliases and every refusal, on a synthetic site (no radio, no real site value) ----------
_ST_SITE = {
    "lab": {"host": "st-bench", "dir": "~/st-bench"},
    "seed": bytes(range(32)).hex(),
    "radios": {"R-5E01": "5e1f0001", "R-5E02": "5e1f0002", "R-5E03": "5e1f0003", "R-5E09": "5e1f0009"},
    "roles": {"ref": "R-5E09"},
    "members": [{"radio": "R-5E01", "dmr_id": 2300001}, {"radio": "R-5E02", "dmr_id": 2300002},
                {"radio": "5e1f0003", "dmr_id": 2300003, "gain": ["16", "20"], "link_apc": "0x24",
                 "link_apc_spans": [[400000, 480000, "0x28"]], "remote": {"host": "st-pi"}}],
    "gain": {"5e1f0001": ["24", "8"]},
    "link_apc": {"khz": 440000, "tol_khz": 1000, "levels": {"5e1f0001": "0x30", "5e1f0002": "0x20"}, "spans": {}},
}


def _st_refusals():
    """(label, edit) pairs: each edit makes the synthetic site one a bench must refuse."""
    def m(i, **kw):
        def f(d):
            d["members"][i].update(kw)
        return f

    def legacy_one(d):
        del d["members"]
        d["roles"].update(tx="R-5E01", rx="5e1f0001")
    return [
        ("one member", lambda d: d.update(members=d["members"][:1])),
        ("a radio twice, by name then by serial", m(1, radio="5e1f0001")),
        ("a member not listed under radios", m(2, radio="R-5E07")),
        ("a repeated DMR ID", m(2, dmr_id=2300001)),
        ("two DMR IDs sharing their low 16 bits", m(2, dmr_id=2300001 + 0x10000)),
        ("a DMR ID whose low 16 bits are 0xFFFF", m(2, dmr_id=0x23FFFF)),
        ("a DMR ID above the firmware's range", m(2, dmr_id=DMR_ID_MAX + 1)),
        ("a DMR ID written as a string", m(2, dmr_id="2300003")),
        ("roles.tx naming a radio other than members[0]", lambda d: d["roles"].update(tx="R-5E02")),
        ("the ref radio as a member", m(2, radio="R-5E09")),
        ("a member's gain also under gain", lambda d: d["gain"].update({"5e1f0003": ["8", "8"]})),
        ("a member's link level also under link_apc.levels", lambda d: d["link_apc"]["levels"].update({"5e1f0003": "0x24"})),
        ("a member's link level without its base", m(2, link_apc="24")),
        ("a member's spans with no link level", lambda d: d["members"][2].pop("link_apc")),
        ("a misspelt member field", m(2, dmrid=2300003)),
        ("a remote host that is not a host name", m(2, remote={"host": "st-pi;reboot"})),
        ("a site without members whose tx and rx are one radio", legacy_one),
    ]


def _st_unrefused(parse):
    """-> the labels of _st_refusals() that `parse` let through (it must refuse every one)."""
    import copy
    out = []
    for label, edit in _st_refusals():
        d = copy.deepcopy(_ST_SITE)
        edit(d)
        try:
            parse(d, "selftest")
        except SiteError:
            continue
        except Exception as e:                      # a crash is not a refusal: the tool would die without naming the key
            out.append("%s (raised %s, not a SiteError)" % (label, type(e).__name__))
            continue
        out.append(label)
    return out


def _selftest():
    """members / member / the role aliases / tagged / remote_of on a synthetic three-member site, every validation refusal,
    and each refusal's check proven by removing it from parse_site (a mutant that must let its bad site through)."""
    import copy, inspect
    fails, prev_path = [], _SITE.get("path")

    def check(label, ok):
        print("  %-70s %s" % (label, "ok" if ok else "*** WRONG"))
        if not ok:
            fails.append(label)
    s = parse_site(copy.deepcopy(_ST_SITE), "selftest")
    check("a three-member site parses: members in order, tx/rx = members[0]/[1]",
          s["members"] == ["5e1f0001", "5e1f0002", "5e1f0003"] and s["roles"]["tx"] == "5e1f0001" and s["roles"]["rx"] == "5e1f0002")
    check("a member's own fields land in the tables every tool reads",
          s["gain"] == {"5e1f0001": ("24", "8"), "5e1f0003": ("16", "20")} and s["link_apc"].get("5e1f0003") == "0x24"
          and s["link_apc_span"] == {"5e1f0003": ((400000, 480000, "0x28"),)}
          and s["dmr_ids"] == {"5e1f0001": 2300001, "5e1f0002": 2300002, "5e1f0003": 2300003}
          and s["remote"] == {"5e1f0003": {"host": "st-pi", "dev": ""}})
    d = copy.deepcopy(_ST_SITE)
    del d["members"]
    d["roles"].update(tx="R-5E01", rx="R-5E02")
    check("a site without members is its tx and rx (the two-radio bench)", parse_site(d, "selftest")["members"] == ["5e1f0001", "5e1f0002"])
    d = copy.deepcopy(_ST_SITE)
    d["roles"].update(tx="R-5E01", rx="5e1f0002")
    check("roles that agree with members[0]/[1] are accepted", parse_site(d, "selftest")["roles"]["rx"] == "5e1f0002")
    left = _st_unrefused(parse_site)
    check("every bad site is refused (%d cases)" % len(_st_refusals()), not left)
    for label in left:
        print("      let through: %s" % label)
    check("dmr_id_problems: distinct IDs pass; a repeat, a low-16 clash and 0xFFFF fail",
          not dmr_id_problems({"a": 1, "b": 2}) and len(dmr_id_problems({"a": 5, "b": 5})) == 1
          and len(dmr_id_problems({"a": 5, "b": 5 + 0x10000})) == 1 and len(dmr_id_problems({"a": 0xFFFF})) == 1)
    src = inspect.getsource(parse_site)
    for label, anchor in (("one member", "if len(members) < 2:"),
                          ("a radio twice, by name then by serial", "if s in members:"),
                          ("a repeated DMR ID", "if probs:"),
                          ("roles.tx naming a radio other than members[0]",
                           "if r in roles and radios.get(roles[r], roles[r]) != members[i]:"),
                          ("a member's gain also under gain", "if s in gain:"),
                          ("the ref radio as a member", 'if "ref" in roles and radios.get(roles["ref"], roles["ref"]) in members:')):
        if src.count(anchor) != 1:
            check("mutant anchor present: %s" % anchor, False)
            continue
        ns = dict(globals())
        exec(src.replace(anchor, "if False:"), ns)
        check("the check is proven: without `%s` the selftest flags '%s'" % (anchor[:34], label),
              any(x.startswith(label) for x in _st_unrefused(ns["parse_site"])))
    # the accessors, on the synthetic site loaded as this process's site (env / radios.json kept out), then put back
    with use_site(_ST_SITE):
        check("tx_id()/rx_id() are members[0]/[1]; member(2) is the third radio",
              tx_id() == member(0) == "5e1f0001" and rx_id() == member(1) == "5e1f0002" and member(2) == "5e1f0003")
        try:
            member(3)
            check("member(3) on a three-member site is refused", False)
        except SiteError:
            check("member(3) on a three-member site is refused", True)
        check("member_index / member_dmr_id by name and by serial",
              member_index("R-5E03") == 2 and member_index("5e1f0009") is None and member_dmr_id("R-5E02") == 2300002)
        check("tagged: tx, rx, then m2; an override of tx onto m2 tags members[0] as m0; a repeat is listed once",
              tagged("5e1f0001", "5e1f0002", ["5e1f0003"]) == [("tx", "5e1f0001"), ("rx", "5e1f0002"), ("m2", "5e1f0003")]
              and tagged("5e1f0003", "5e1f0002", ["5e1f0001"]) == [("tx", "5e1f0003"), ("rx", "5e1f0002"), ("m0", "5e1f0001")]
              and tagged("5e1f0001", "5e1f0001", ["5e1f0001"]) == [("tx", "5e1f0001")])
        os.environ["DMR_TX_ID"] = "R-5E03"
        check("an env override still moves a role (tx -> the third member)", tx_id() == "5e1f0003")
        del os.environ["DMR_TX_ID"]
        r = remote_of("R-5E03")
        check("a member's remote host is used, its device the by-id default",
              r == {"host": "st-pi", "dev": "/dev/serial/by-id/usb-CICADA_D868_Monitor_5e1f0003-if00"} and remote_of("R-5E01") is None)
    d = copy.deepcopy(_ST_SITE)
    del d["members"]
    d["roles"].update(tx="R-5E01", rx="R-5E02")
    with use_site(d, ids={"tx": "5e1f0003", "rx": "5e1f0002"}):
        got = members()
        check("a site that lists no members is the pair as this host resolves it (radios.json moved tx): no stale role",
              got == ["5e1f0003", "5e1f0002"] and member(0) == "5e1f0003" and member_index("5e1f0001") is None)
        os.environ["DMR_RX_ID"] = "R-5E01"
        check("...and a one-run env override moves it too", members() == ["5e1f0003", "5e1f0001"])
        del os.environ["DMR_RX_ID"]
        ns = dict(globals())
        exec(inspect.getsource(_member_list).replace('if s.get("members_listed", True):', "if True:"), ns)
        check("the rule is proven: reading the site's role names instead lets the stale radio in",
              ns["_member_list"]() == ["5e1f0001", "5e1f0002"])
    with use_site(_ST_SITE, ids={"remote": {"5e1f0003": {"host": "st-other", "dev": "/dev/ttyACM9"}}}):
        check("radios.json's remote entry wins over the site's", remote_of("5e1f0003")["host"] == "st-other")
    check("use_site puts the previous site back", _SITE.get("path") == prev_path)
    try:
        ex = parse_site(json.load(open(SITE_EXAMPLE, encoding="utf-8")), SITE_EXAMPLE)
        check("the public example site parses (%d members)" % len(ex["members"]), len(ex["members"]) >= 2)
    except SiteError as e:
        check("the public example site parses (%s)" % e, False)
    print("benchlib selftest: %s" % ("PASSED" if not fails else "FAILED (%d)" % len(fails)))
    return 1 if fails else 0


if __name__ == "__main__":
    if sys.argv[1:2] == ["--selftest"]:
        sys.exit(_selftest())
    if sys.argv[1:2] == ["--site"]:
        # For bench/deploy.sh: the site file this checkout ships, and where -> "<path>\t<lab host>\t<lab dir>" (the dir
        # unexpanded: it is a path on the bench host). Refuses — exit 1, the reason on stderr — a missing or invalid
        # site, and one that still holds the example's placeholder seed.
        _s = site()
        if site_placeholder(_s):
            raise SiteError("bench site file %s still holds the example's placeholder seed (32 zero bytes): put this "
                            "bench's own 32 random bytes there before deploying it" % _s["path"])
        print("%s\t%s\t%s" % (_s["path"], _s["lab_host"], _s["lab_dir"]))
        sys.exit(0)
    print("bench inventory:", describe())
    for n, s in site()["radios"].items():
        print(f"  {n:8s} {s} -> {port_of(s)}")
    print(f"  {'tinySA':8s} {'(descriptor)':9s} -> {tinysa_port()}")
    print(f"\n  canonical gains: keyed lna{LNA}/vga{VGA}   calibration lna{CAL_LNA}/vga{CAL_VGA}")

# ─────────────────────────────────────────────────────────────────────────────────────────────────────
def knob_value(reply):
    """The numeric value a monitor knob echoes, or None.

    ⚠ WHY THIS EXISTS: FOUR separate runs in one day were aborted or voided by harnesses that assumed
    a knob echoes `= <digits>` immediately after the equals sign. The monitor's replies are not uniform:
        `pireps=1`                                                  bare
        `DMR RX trust off = 17`                                     plain
        `txilv = 1 stock`                                           value then a word
        `0x43 per-slot pump = first 0 slots then STOP (stock-shaped)` a WORD then the value
        `DMR TX relay VOCODER_SEL = 0x0c`                           hex
        `DMR RX request-silence fill = ON`                           boolean, no number at all
        `DMR RX comfort_run = 3 (0=mute-on-miss; ~20% byte-8 BER)`   value then MORE numbers
    A bare digit scan from the start of the reply picks up address-like text; an "equals then digits"
    scan misses the
    'first 0 slots' form and mis-fires on the boolean one. So: take the FIRST integer after the FIRST '=',
    allowing intervening words, and accept 0x-prefixed hex. Returns None when the reply carries no number
    (a boolean knob) — the caller must then check the word, not a value.
    """
    if not reply:
        return None
    flat = " ".join(reply.split())
    eq = flat.find("=")
    if eq < 0:
        return None
    m = re.search(r'0x([0-9a-fA-F]+)|(\d+)', flat[eq + 1:])
    if not m:
        return None
    return int(m.group(1), 16) if m.group(1) else int(m.group(2))


def expect_knob(mon, cmd, want, read_secs=8, tries=3):
    """Send a knob command, verify the echoed value, and raise if it disagrees. Returns the reply.

    ⚠ AN EMPTY REPLY IS A READ GLITCH, NOT A WRONG VALUE — and telling them apart matters. Twice in one day
    a transient empty serial read aborted a run at setup (`hw pumpslots d5` -> ''), once
    a 75-minute n=20 experiment that had already flashed both radios. So: an empty/unparseable reply is
    RETRIED (the knob is idempotent — re-sending it is harmless), while a reply that arrives and carries the
    WRONG number still fails immediately and loudly, because that is a real disagreement and scoring
    through it is how arms get silently voided.
    """
    last = ""
    for attempt in range(max(1, tries)):
        r = mon.cmd(cmd, read_secs=read_secs)
        last = r
        check_known(cmd, r)
        if "RETIRED" in r:
            raise SystemExit("RETIRED knob: `%s` -> %r" % (cmd, " ".join(r.split())[:70]))
        got = knob_value(r)
        if got == want:
            return r
        if r.strip():                       # a real reply with the wrong value -> not a glitch
            raise SystemExit("knob did not take: `%s` -> %r (parsed %r, wanted %r)"
                             % (cmd, " ".join(r.split())[:70], got, want))
        time.sleep(0.5)                     # empty read -> settle and re-ask
    raise SystemExit("knob unreadable after %d tries: `%s` -> %r" % (tries, cmd, last[:70]))


# ══════════════════════════════════════════════════════════════════════════════════════════════════
# PORT + CPS DISCIPLINE — THE ONLY SUPPORTED WAY TO RUN A CPS SESSION
#
# Every one of these guards is a bug that actually happened, in one morning, each "fixed" locally in
# whichever tool hit it — which is how the same failure kept coming back somewhere else:
#
#   1. A tool OPENED AND HELD the port, then ran read_codeplug on that same port to arm. Two openers
#      on one tty, so the handshake never landed: "no PROGRAM ACK" x3, while a read one second later
#      with nothing holding the port worked fine.      -> refuse to start if the port is BUSY
#   2. The FIRST CPS attempt after the device re-enumerates fails routinely. Measured: a header read
#      errored at "0/96 done" and the identical read 4 s later returned all 96 B at 54 kB/s.
#                                                       -> retry with a settle, do not treat 1 as fatal
#   3. A CPS session ends with END and the device CYCLES ITS USB. Opening in that window gets an fd
#      onto the dying device, which throws "device reports readiness to read but returned no data"
#      a few records in.                                -> wait out the re-enumeration before returning
#   4. read_codeplug sent END only on the SUCCESS path, so any failed read left the radio in PC MODE
#      (the radio showed PC MODE, repeatedly). PC mode also FREEZES the SCT conversation,
#      so a stranded radio captures nothing.            -> END is unconditional in read_codeplug now
#
# Use cps_read() and nothing else. If it is missing something, add it HERE so every caller gets it.
# ══════════════════════════════════════════════════════════════════════════════════════════════════

def port_busy(dev):
    """pid of a process holding `dev` open, or None. Own-user processes only, which is what matters."""
    real = os.path.realpath(dev)
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            for fd in os.listdir("/proc/%s/fd" % pid):
                try:
                    if os.path.realpath("/proc/%s/fd/%s" % (pid, fd)) == real:
                        return int(pid)
                except OSError:
                    continue
        except OSError:
            continue
    return None


def wait_reenumerate(dev, gone_s=5.0, back_s=20.0, settle_s=1.5):
    """Wait for the USB node to disappear and come back after a CPS session's END, then settle.

    If it never disappears we simply fall through — some sessions do not cycle — but the settle is
    always applied, because opening too early is how an fd ends up on the dying device.
    """
    t = time.time()
    while time.time() - t < gone_s:
        if not os.path.exists(dev):
            break
        time.sleep(0.25)
    t = time.time()
    while time.time() - t < back_s:
        if os.path.exists(dev):
            break
        time.sleep(0.25)
    time.sleep(settle_s)
    return os.path.exists(dev)


def cps_read(dev, start, length, out, attempts=3, settle_s=4.0, timeout=300, quiet=True):
    """Run ONE CPS read, safely. Returns (ok, last_output).

    Refuses if another process holds the port, retries the known first-attempt failure, and waits out
    the re-enumeration afterwards so the caller can open the port immediately on return.
    """
    import subprocess
    pid = port_busy(dev)
    if pid is not None:
        raise SystemExit("REFUSING CPS read: %s is held by pid %d. A second opener makes the "
                         "handshake fail in a way that looks like a dead radio." % (dev, pid))
    rk = None
    _here = os.path.dirname(os.path.abspath(__file__))
    for c in (os.path.join(_here, "read_codeplug.py"),                     # the bench host (deployed beside it)
              os.path.join(_here, "..", "firmware", "tools", "read_codeplug.py")):  # the REPO home
        if os.path.exists(c):
            rk = c
            break
    if rk is None:
        raise SystemExit("read_codeplug.py not found next to benchlib.py (the bench host) or in firmware/tools/ (a checkout)")
    last = ""
    for attempt in range(1, attempts + 1):
        r = subprocess.run(["python3", rk, out, dev, "--start", hex(start), "--len", hex(length)],
                           capture_output=True, text=True, timeout=timeout)
        last = (r.stdout or "") + (r.stderr or "")
        if r.returncode == 0:
            wait_reenumerate(dev)
            return True, last
        if not quiet:
            print("  cps_read attempt %d failed, settling" % attempt, file=sys.stderr)
        wait_reenumerate(dev)
        time.sleep(settle_s)
    return False, last


def hexarg(v):
    """Format an integer for a monitor command argument, UNAMBIGUOUSLY.

    The monitor's parser (mp_parse_num) is hex-by-default BUT treats a leading 'd' as a DECIMAL
    prefix: "d6" is 6, not 0xD6. So "%x" % 0xD6 -> "d6" -> the radio sets 6. That has now cost two
    separate investigations:
      * `sct gap 1000` set 4096 us (hex-default read of a decimal-looking number);
      * `rf pb9duty %x` % 0xD6 sent "d6" = 1.4% PA bias instead of 50%, wrecking a whole run AND
        every call after it.
    Both disappear if the prefix is always explicit. Use this for EVERY numeric monitor argument.
    """
    return "0x%x" % int(v)


def _load_read_codeplug():
    """Load read_codeplug.py as a module to REUSE its Conn + handshake — the single CPS-framing source.
    cps_read() shells out to it for R-reads; the live-channel commands need to drive Conn directly, so we
    import the SAME framing rather than re-implementing it (that duplication is exactly what this file
    exists to prevent)."""
    import importlib.util
    _here = os.path.dirname(os.path.abspath(__file__))
    for c in (os.path.join(_here, "read_codeplug.py"),
              os.path.join(_here, "..", "firmware", "tools", "read_codeplug.py")):
        if os.path.exists(c):
            spec = importlib.util.spec_from_file_location("read_codeplug", c)
            m = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(m)
            return m
    raise SystemExit("read_codeplug.py not found (needed for CPS framing)")


def cps_active_channel(dev):
    """Read the LIVE active-channel struct (48 bytes) over CPS, safely. Returns (ok, struct48|None, log).

    Sequence (the stock D878 CPS dispatcher's actions):
        PROGRAM            -> mode 1  (handshake, reused from read_codeplug)
        FALTORY            -> action 0x0a -> CPS mode 2 (the gate for 0x82/C/A/B)
        \\x82 \\x00 \\x06    -> action 0x22 -> reply [0x43][48 struct bytes][0x06]  (read 0x200049b8)
        END                -> leave PC mode  (UNCONDITIONAL)

    THE only supported way to run this session — if it is missing something, add it HERE (see the
    cps_read discipline note). Refuses on a busy port; sends END even on failure; waits out the
    re-enumeration so the caller can reopen immediately.

    ⚠ SIDE EFFECTS: FALTORY/mode-2 entry forces the radio to ANALOG (and runs a further stock routine in one state),
    and END REBOOTS the oracle (same reboot as cps_read's coldkey path). Non-TX."""
    pid = port_busy(dev)
    if pid is not None:
        raise SystemExit("REFUSING CPS active-channel read: %s is held by pid %d. A second opener makes "
                         "the handshake fail in a way that looks like a dead radio." % (dev, pid))
    rc = _load_read_codeplug()
    log, struct48, c = [], None, None
    try:
        c = rc.Conn(dev)
        flood = c.read(8192, 1.5)                        # flood detector: is the streaming image pouring
        log.append("pre-drain=%dB%s" % (len(flood),      # bytes into the CDC (which breaks the handshake)?
                                        (" head=" + flood[:16].hex()) if flood else ""))
        rc.handshake(c)                                  # PROGRAM + 0x02 device-info; raises on no ACK
        log.append("PROGRAM ok")
        pre = rc.read_block(c, 0x02F00000, 4)            # liveness: an R read works in MODE 1
        log.append("R.pre=%s" % (pre.hex() if pre else "FAIL"))
        c.write(b'FALTORY'); r = c.read(16, 3.0)         # -> mode 2; case 10 replies QX\6
        log.append("FALTORY->%s" % (r.hex() or "(none)"))
        post = rc.read_block(c, 0x02F00000, 4)           # liveness AFTER FALTORY: session still alive?
        log.append("R.post=%s" % (post.hex() if post else "FAIL"))
        c.write(b'\x82\x00\x06'); r = c.read(50, 3.0)    # -> [0x43][48][0x06]
        log.append("0x82->%dB:%s" % (len(r), r.hex()))
        if len(r) >= 49 and r[0] == 0x43:
            struct48 = r[1:49]
            if not (len(r) == 50 and r[49] == 0x06):
                log.append("(trailer!=0x06; took bytes 1..48)")
    except Exception as e:
        log.append("EXC:%s" % e)
    finally:
        if c is not None:
            try: c.write(b'END'); c.read(1, 0.5)
            except Exception as e: log.append("END-warn:%s" % e)
            try: c.close()
            except Exception: pass
    wait_reenumerate(dev)
    return (struct48 is not None), struct48, " | ".join(log)
