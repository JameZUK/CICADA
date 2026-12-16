#!/usr/bin/env python3
"""check_arg_notation — HEX vs DECIMAL: every monitor argument must be unambiguous (R-M5).

THE HAZARD. The monitor parses arguments as HEX BY DEFAULT (`mp_parse_num`: bare digits are hex, `0x` is hex, a leading
`d` is decimal). Some argument slots use `mp_parse_dec` instead, which is decimal-first. So the SAME literal means
different things depending on which slot it lands in, and a host tool that writes `12` gets 0x12 = 18 wherever the slot
is hex-parsed. Example: a tool that formats codec register numbers with "%d" sends `audio crd 1 12`, which reads page 1
register 0x12 when the target is 0x0C — every register in its table is read from the wrong address, and the tool prints
confident values for the wrong registers.

THE INVARIANT ENFORCED HERE. Every numeric argument in a host-side monitor command must be UNAMBIGUOUS, by one of:
  (a) its hex and decimal readings are IDENTICAL  (single digits 0-9, and 0);
  (b) it carries an explicit base marker          ("0x..", or "d.." for decimal);
  (c) its (command, argument-position) is in ALLOW below, naming the DECIMAL-parsing slot it lands in
      — and the firmware is re-checked to confirm that slot really still uses parse_dec.
Anything else is reported. An argument this tool cannot attribute is reported as UNRESOLVED, never as a pass: "I could
not tell" and "it is fine" are different answers.

Note: (c) IS CROSS-CHECKED, NOT TRUSTED. An allow-list that merely asserts "this one is decimal" rots the moment someone
changes the parser. Each entry is verified against the monitor source, so flipping a slot from parse_dec to parse_num
turns its allow-entry into a FAILURE rather than a silent exemption.

THE SAME HAZARD ON THE WAY OUT — REPORTING. A link level held as the bare string "44" (= 0x44 = 68) and logged bare
(`txapc=link -> 44`, `APC cap 44`) reads as decimal 44 beside the radio's data-key history, which prints APC in DECIMAL
("152/68/50"): levels of 53-85 then look "above 44" when they are below 68. Three more invariants, each fault-injected
in --selftest:
  (d) every benchlib.LINK_APC value carries its base ("0x44");
  (e) a host log/print literal that formats an APC VALUE (`APC %s`, `APC cap %s`, `APC=%d` ...) goes through
      benchlib.apc_fmt() ("0x44 (68)") — or the line says `NOTATION-OK: <why>`;
  (f) a firmware print of an APC value is put_apc() ("0x44(68)"), or its label names the base (ends "0x", or says dec/hex).

Usage:  python3 check_arg_notation.py [--verbose]
        python3 check_arg_notation.py --selftest      # proves it end to end on the register-number fault above
"""
import os
import os, sys; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import fwsrc   # firmware files BY NAME (the layout lives there)
import private_ref   # the private directory's name lives there (a public tree has no such directory)
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, ".."))
MON = fwsrc.MON
SCAN_ROOTS = [os.path.join(REPO, "bench"),
              os.path.join(REPO, "tools"),
              fwsrc.FIRMWARE,
              private_ref.path("firmware-private")]   # the lab scripts and test runners that left firmware/

# Host-side sites that send a monitor command line.
CALL = re.compile(r'(?:B\.mon\s*\([^,]+,\s*|\.cmd\s*\(\s*|\.fire\s*\(\s*)(["\'])(.+?)\1')
FMT = re.compile(r'%[-#0-9.*]*([diouxXeEfgGcrs])')

# (command, arg-position) -> the SUBCOMMAND TOKEN whose slot it lands in, plus why decimal is right.
# Position is the index into the whitespace-split command line (0 = the command itself).
# Re-verified against the monitor source on every run (see check_allow).
ALLOW = {
    ("rf", "freq", 2): "kHz frequency — parse_dec",
    ("rf", "rxwatch", 2): "seconds — parse_dec",
    ("hw", "arx", 2): "kHz frequency — parse_dec",
    ("voice", "modscale", 2): "MOD_GAIN scale /256 — parse_dec",
}


def firmware_slots():
    """-> {(command, subcommand_token, argidx): 'HEX'|'DEC'} scraped from the monitor sources.

    Note: ATTRIBUTION IS FUNCTION-SCOPED, AND THAT IS THE WHOLE POINT. Keyed on the subcommand token alone within a
    file, "tx" — defined in FIVE files (rf, mode_dmr, audio, rtc_hop, engine) — would let `rf tx`'s decimal kHz slot
    inherit `dmr2 tx`'s hex slot, and the gate would report the correct `rf tx 439000 32 6` as a defect. A check that
    rejects good data is worse than no check, so the key is (COMMAND, subcommand, argpos).

    The command comes from the enclosing `cmd_<name>` handler, which is this codebase's convention; the subcommand from
    the nearest preceding streq() inside that handler, which is how the handlers are written (one long else-if chain,
    each arm followed by its own argument parsing)."""
    slots = {}
    if not os.path.isdir(MON):
        return slots
    fn_start = re.compile(r'^static\s+\w+[\w\s\*]*\bcmd_([a-z0-9_]+)\s*\(', re.M)
    streq = re.compile(r'streq\(\s*(?:argv\[\d\]|s|sub)\s*,\s*"([A-Za-z0-9_]+)"\s*\)')
    parse = re.compile(r'(parse_num|parse_dec)\(\s*argv\[(\d)\]')
    for fname in fwsrc.names():
        if not fname.endswith((".inc.c", ".c")):
            continue
        src = open(fwsrc.path(fname), errors="replace").read()
        lines = src.split("\n")
        # locate each cmd_ handler body by brace depth, column-0 style as everywhere else here
        bodies = []
        i = 0
        while i < len(lines):
            m = fn_start.match(lines[i])
            if m:
                # Note: `cmd_audio_inner` IS STILL THE `audio` COMMAND. cmd_audio is a wrapper plus cmd_audio_inner;
                # keyed ("audio_inner", ...) every `audio <sub>` slot (20 of 225) would be unreachable by every lookup
                # and the whole audio family, `audio crd` included, would silently stop being notation-checked.
                name = re.sub(r"_inner$", "", m.group(1))
                depth, j, started = 0, i, False
                while j < len(lines):
                    depth += lines[j].count("{") - lines[j].count("}")
                    if lines[j].count("{"):
                        started = True
                    if started and depth <= 0:
                        break
                    j += 1
                bodies.append((name, "\n".join(lines[i:j + 1])))
                i = j + 1
                continue
            i += 1
        for cmd, body in bodies:
            events = [(m.start(), "sub", m.group(1)) for m in streq.finditer(body)]
            events += [(m.start(), m.group(1), int(m.group(2))) for m in parse.finditer(body)]
            events.sort()
            cur = None
            for _, kind, val in events:
                if kind == "sub":
                    cur = val
                elif cur is not None:
                    key = (cmd, cur, val)
                    base = "HEX" if kind == "parse_num" else "DEC"
                    # a slot parsed both ways in one arm is ambiguous; the strict reading wins
                    slots[key] = base if slots.get(key) in (None, base) else "HEX"
    return slots


def check_allow(slots):
    """Every ALLOW entry must still be a parse_dec slot in the firmware. -> [problems]"""
    bad = []
    for (cmd, sub, pos), why in sorted(ALLOW.items()):
        got = slots.get((cmd, sub, pos))
        if got is None:
            bad.append("ALLOW %s %s arg%d (%s): cannot find that slot in the monitor source any more "
                       "— re-verify or remove the entry" % (cmd, sub, pos, why))
        elif got != "DEC":
            bad.append("ALLOW %s %s arg%d claims decimal (%s) but the firmware now parses it as %s "
                       "— the exemption is WRONG and hides a real defect" % (cmd, sub, pos, why, got))
    return bad


def ambiguous(tok):
    """Does this literal read differently as hex than as decimal?"""
    if not re.fullmatch(r"[0-9]+", tok):
        return False            # contains a-f, or is not numeric: hex-only or not a number
    return int(tok, 16) != int(tok, 10)


def scan_hosts(roots=None):
    """-> [(path, lineno, cmdline, pos, token, kind)] for every questionable numeric argument."""
    out = []
    for root in (roots if roots is not None else SCAN_ROOTS):
        for dirpath, dirnames, filenames in os.walk(root):
            # _archive holds retired recipes that call retired commands; they are not shipped and
            # fixing them would be churn on dead code.
            dirnames[:] = [d for d in dirnames if d != "_archive" and d != "__pycache__"]
            for fn in filenames:
                if not fn.endswith(".py"):
                    continue
                # ...including THIS file: its selftest fixtures are deliberate wrong-notation
                # examples (`audio crd %d %d`), and a gate that fails on its own test data is a
                # gate nobody can keep green.
                if fn == os.path.basename(__file__):
                    continue
                path = os.path.join(dirpath, fn)
                for ln, line in enumerate(open(path, errors="replace").read().split("\n"), 1):
                    for m in CALL.finditer(line):
                        cmd = m.group(2)
                        toks = cmd.split()
                        if not toks:
                            continue
                        for pos, tok in enumerate(toks):
                            if pos == 0:
                                continue
                            f = FMT.search(tok)
                            if f:
                                # a %d/%i in an argument slot substitutes a DECIMAL literal
                                if f.group(1) in ("d", "i") and not tok.startswith("d"):
                                    out.append((path, ln, cmd, pos, tok, "decimal-format"))
                            elif ambiguous(tok):
                                out.append((path, ln, cmd, pos, tok, "bare"))
    return out


def classify(hits, slots):
    fails, unresolved = [], []
    for path, ln, cmd, pos, tok, kind in hits:
        toks = cmd.split()
        head = toks[0]
        sub = toks[1] if len(toks) > 1 else ""
        if (head, sub, pos) in ALLOW:
            continue
        # rightmost-first: `voice dmr tx tone 1 %d` is parsed under "tone", not under "dmr"
        base = None
        for t in reversed(toks[1:pos]):
            b = slots.get((head, t, pos))
            if b:
                base = b
                break
        rec = (os.path.relpath(path, REPO), ln, cmd, pos, tok, kind)
        if base == "HEX":
            fails.append(rec + ("the monitor parses this slot as HEX",))
        elif base == "DEC":
            continue                              # decimal slot, decimal literal: correct
        else:
            unresolved.append(rec)
    return fails, unresolved


# the slots that KEY or TUNE: decimal, and a token that does not parse REFUSES the command (MP_DEC_BAD) — a default that
# is a live value would turn `hw atx 439.000` into an over on g_cur_khz, and `dmr2 tx 10` would key 16 s.
KEYED_DEC = [
    ("engine.inc.c",   "hw atx kHz",       r"khz=parse_dec\(argv\[2\],MP_DEC_BAD\); if\(khz==MP_DEC_BAD\)\{ puts_\(\"hw atx: bad kHz"),
    ("engine.inc.c",   "hw atx secs",      r"secs=parse_dec\(argv\[3\],MP_DEC_BAD\); if\(secs==MP_DEC_BAD\)"),
    ("engine.inc.c",   "hw arx kHz",       r"khz=parse_dec\(argv\[2\],MP_DEC_BAD\);\s*if\(khz==MP_DEC_BAD\)\{ puts_\(\"hw arx: bad kHz"),
    ("rf.inc.c",       "rf txprobe kHz",   r"parse_dec\(argv\[2\],MP_DEC_BAD\):145500u;[^\n]*\n\s*if\(khz==MP_DEC_BAD\)"),
    ("rf.inc.c",       "rf tx secs",       r"parse_dec\(argv\[4\],MP_DEC_BAD\):5u;[^\n]*\n\s*if\(secs==MP_DEC_BAD\)"),
    ("main.c",         "ptt secs",         r"uint32_t ps = parse_dec\(argv\[2\],MP_DEC_BAD\);[^\n]*\n\s*if\(ps == MP_DEC_BAD\)"),
    ("rtc_hop.inc.c",  "hop tx count/dwell", r"if\(count==MP_DEC_BAD \|\| dwell==MP_DEC_BAD\)"),
    ("mode_dmr.inc.c", "dmr2 tx secs",     r"if\(v == MP_DEC_BAD\)\{ puts_\(\"dmr2 tx: bad seconds"),
    ("mode_dmr.inc.c", "dmr2 walkone",     r"if\(v == MP_DEC_BAD\)\{ puts_\(\"dmr2 walkone: bad"),
    ("mode_dmr.inc.c", "dmr2 ber secs",    r"secs = parse_dec\(argv\[3\], MP_DEC_BAD\);"),
    # the rest of the bad-number-as-0 family: a slot, a grant target (TRANSMITS), the PTT profile
    ("bandplan_store.inc.c", "plan on/off/del slot", r"uint32_t i = parse_dec\(argv\[2\],MP_DEC_BAD\);[^\n]*\n\s*if\(i == MP_DEC_BAD \|\| i >= plan_shown\(\)->n\)"),
    ("bandplan_store.inc.c", "plan grant id",  r"uint32_t to = parse_dec\(argv\[2\],MP_DEC_BAD\);(?:[^\n]*\n)+?\s*if\(to == MP_DEC_BAD \|\| to > 0x00FFFFFFu \|\| "
                                               r"\(uint16_t\)to == 0u \|\| \(uint16_t\)to == 0xFFFFu\)"),   # the DMR ID, mapped as ms_init maps it
    ("main.c",         "ptt freq",         r"uint32_t v=parse_dec\(argv\[2\],MP_DEC_BAD\);(?:[^\n]*\n)+?\s*if\(v == MP_DEC_BAD \|\| \(v && "),
    ("main.c",         "ptt cc",           r"if\(v == MP_DEC_BAD \|\| v > 15u\)\{ puts_\(\"ptt cc: bad"),
    ("main.c",         "ptt enc",          r"if\(ev == MP_DEC_BAD \|\| ev > 1u\)\{ puts_\(\"ptt enc:"),
    # the APC that KEYS `rf tx`, the measured VLO, the squelch level, and dmrid's call type (any other letter would mean
    # "private")
    ("rf.inc.c",       "rf tx apc",        r"if\(!o\)\{ puts_\(\"rf tx: bad APC"),
    ("rf.inc.c",       "rf vlow",          r"if\(v==MP_DEC_BAD \|\| v>0xFFu\)\{ puts_\(\"rf vlow: bad"),
    ("rf.inc.c",       "rf sql",           r"if\(v==MP_DEC_BAD \|\| v>9u\)\{ puts_\(\"rf sql: bad"),
    ("radio_id.inc.c", "dmrid g|p",        r"puts_\(\"bad call type \(g = group, p = private\)"),
    # `pair beacon <secs>` KEYS THE PA: a bad token must not run the 30 s default, nor `ptt mode` read a typo as keep
    ("crypto_cmds.inc.c", "pair beacon secs", r"secs = mp_parse_dec\(argv\[2\], MP_DEC_BAD\);\s*if \(secs == MP_DEC_BAD\) \{ puts_\(\"usage: pair beacon"),
    ("crypto_cmds.inc.c", "pair join code",   r"if \(\*d < '0' \|\| \*d > '9' \|\| \+\+nd > 6\) \{ ok = 0; break; \}[\s\S]{0,120}?if \(!ok \|\| code >= 1000000u\) "),   # to the guard
    ("main.c",         "ptt mode",         r"if\(!streq\(argv\[2\],\"analog\"\) && !streq\(argv\[2\],\"dmr\"\) && !streq\(argv\[2\],\"keep\"\)\)\{"),
    # hex slots that would otherwise be MASKED: the reference trim and the bench APC safety cap refuse
    ("rf.inc.c",       "rf dac1",          r"if\(!o \|\| v > 0x0FFFu\)\{ puts_\(\"rf dac1: bad"),
    ("rf.inc.c",       "rf apccap",        r"if\(!o \|\| v > 0xFFu\)\{ puts_\(\"rf apccap: bad"),
    # the rest of the masked hex writers
    ("rf.inc.c",       "rf pwm",           r"if\(!o \|\| v > 0x0FFFu\)\{ puts_\(\"rf pwm: bad"),
    ("rf.inc.c",       "rf w",             r"if\(o1&&o2&&reg<=0x7Fu&&val<=0xFFFFu\)\{ at1846_write\(reg,val\);"),
    ("audio.inc.c",    "i2cw",             r"if\(!o \|\| addr > 0x7Fu\)\{ puts_\(\"i2cw: bad addr7[\s\S]*?if\(!oo \|\| b > 0xFFu\)\{ puts_\(\"i2cw: bad byte"),
    # the masked / truncated / defaulted writers
    ("rf.inc.c",       "rf wv",            r"if\(o1&&o2&&reg<=0x7Fu&&val<=0xFFFFu\)\{ int p=at1846_write_v\(reg,val,&rb\);"),
    ("rf.inc.c",       "rf mic",           r"if\(!o1 \|\| !o2 \|\| r32 > 0x7Fu \|\| v32 > 0xFFFFu\)\{ puts_\(\"rf mic: bad"),
    ("mode_dmr.inc.c", "dmr2 role",        r"if\(!o \|\| v > 1u\)\{ puts_\(\"dmr2 role: bad role"),
    ("audio.inc.c",    "audio vol",        r"if\(!o \|\| v > 0x0Fu\)\{ puts_\(\"audio vol: bad"),
    ("audio.inc.c",    "audio cw",         r"if\(!o \|\| !o2 \|\| !o3 \|\| pg32 > 0xFFu \|\| rg32 > 0x7Fu \|\| vl32 > 0xFFu\)\{"),
    ("voice_cmds.inc.c", "voice txapc",    r"if\(o && v > 0xFFu\)\{ puts_\(\"voice txapc: bad"),
    ("voice_cmds.inc.c", "voice modgain",  r"if\(!o \|\| v >= 0xFFFFu\)\{ puts_\(\"voice modgain: bad"),
    ("voice_cmds.inc.c", "voice txdev",    r"if\(!o \|\| v >= 0xFFFFu\)\{ puts_\(\"voice txdev: bad"),
    ("engine.inc.c",   "hw set range",     r"if\(\(g_hwd\[i\]\.type == HW_T_U16 && v > 0xFFFFu\) \|\| \(g_hwd\[i\]\.type != HW_T_U32 && g_hwd\[i\]\.type != HW_T_U16 && v > 0xFFu\)\)\{\s*puts_\(\"hw set: value wider than the field"),
    ("engine.inc.c",   "hw gain",          r"if\(!o \|\| g > 0x3Fu\)\{ puts_\(\"hw gain: bad"),
    ("rf.inc.c",       "rf full",          r"parse_dec\(argv\[2\],MP_DEC_BAD\) : 439000u;[^\n]*\n\s*if\(k == MP_DEC_BAD\)\{ puts_\(\"rf full: bad"),
    ("rf.inc.c",       "rf tbst",          r"if\(at == MP_DEC_BAD \|\| len == MP_DEC_BAD\)\{ puts_\(\"rf tbst: bad"),
    ("audio.inc.c",    "fmradio",          r"if\(f == MP_DEC_BAD \|\| vol == MP_DEC_BAD \|\| vol > 15u(?: \|\| f < FM_F_MIN \|\| f > FM_F_MAX)?\)\{"),
    ("cmd_sys.inc.c",  "wb/wh",            r"if\(\(sz==1 && v > 0xFFu\) \|\| \(sz==2 && v > 0xFFFFu\)\)\{ puts_\(\"value wider than the access"),
    ("voice.inc.c",    "parse_hexbuf",     r"(?:#ifndef HEXBUF_FAULT_TRAILING_ACCEPTED[^\n]*\n\s*)if\(h\[0\]\) return -1;"),
    ("mode_dmr.inc.c", "dmr2 walkone",     r"(?:#ifndef WALK_FAULT_UNKNOWN_TOKEN[^\n]*\n\s*)else \{ puts_\(\"dmr2 walkone: unknown word"),
    ("mode_dmr.inc.c", "dmr2 tx words",    r"secs = v; continue; \}\s*(?:/\*[^*]*\*+(?:[^/*][^*]*\*+)*/\s*)?puts_\(\"dmr2 tx: unknown word '\"\); puts_\(argv\[a\]\);[^\n]*return;"),
    ("mode_dmr.inc.c", "dmr2 rx words",    r"secs = v; continue; \}\s*puts_\(\"dmr2 rx: unknown word '\"\); puts_\(argv\[a\]\);[^\n]*return;"),
    ("engine.inc.c",   "hw tot",           r"uint32_t v=parse_dec\(argv\[2\],MP_DEC_BAD\);\s*if\(v==MP_DEC_BAD \|\| v % 30u \|\| v > 240u\)\{ puts_\(\"hw tot: bad"),   # seconds, stock's steps
    ("engine.inc.c",   "hw ambecap",       r"if\(!o \|\| v > 1u\)\{ puts_\(\"hw ambecap: bad pa[\s\S]{0,200}?if\(!o \|\| v > 0xFFu\)\{ puts_\(\"hw ambecap: bad ioset"),
    ("engine.inc.c",   "hw mic",           r"if\(g > 0xFFu\)\{ puts_\(\"hw mic: bad"),
    ("rf.inc.c",       "rf w tx_on",       r"if\(o1&&o2&&reg==0x30u&&\(val&0x0040u\)\)\{ puts_\(\"rf w: REFUSED"),
    ("rf.inc.c",       "rf wv tx_on",      r"if\(o1&&o2&&reg==0x30u&&\(val&0x0040u\)\)\{ puts_\(\"rf wv: REFUSED[^;]*; return; \}"),
    ("rf.inc.c",       "rf mic tx_on",     r"if\(r32 == 0x30u && \(v32 & 0x0040u\)\)\{ puts_\(\"rf mic: REFUSED[^;]*; return; \}"),
    ("audio.inc.c",    "fmradio range",    r"vol > 15u \|\| f < FM_F_MIN \|\| f > FM_F_MAX\)\{"),
    # the SCT Debug byte of a PA-keying command
    ("mode_dmr.inc.c", "dmr2 ber dbg",     r"if\(!o \|\| v > 0xFFu\)\{ puts_\(\"dmr2 ber: bad debug byte"),
    ("engine.inc.c",   "hw vocarm",        r"if\(v==MP_DEC_BAD \|\| v>15u\)\{ puts_\(\"hw vocarm: bad phase"),
    ("engine.inc.c",   "hw txpat",         r"if\(!o \|\| v>7u\)\{ puts_\(\"hw txpat: bad mode"),   # 7 = the speech clip
    ("engine.inc.c",   "hw encparts",      r"if\(!oe \|\| !ol \|\| ve>1u \|\| vl>1u\)\{ puts_\(\"hw encparts: bad"),
    ("engine.inc.c",   "hw hop",           r"if\(n==MP_DEC_BAD \|\| n==0u \|\| n>20u\)\{ puts_\(\"hw hop: bad count"),
    ("sct.inc.c",      "sct echo fid",     r"if\(!o \|\| v > 0xFFu\)\{ puts_\(\"sct echo: bad fid"),
    ("sct.inc.c",      "sct echo value",   r"if\(!o \|\| v > 0xFFu\)\{ puts_\(\"sct echo: bad value"),
    ("sct.inc.c",      "sct byte parser",  r"if\(!ok \|\| v > 0xFFu\)\{ puts_\(who\); puts_\(\": bad byte '\"\);[^}]*return 0; \}"),
    ("sct.inc.c",      "sct send bytes",   r"if\(!sct_parse_bytes\(argc, argv, 3, f, sizeof f, &n, \"sct send\"\)\) return;"),
    ("sct.inc.c",      "sct raw bytes",    r"if\(!sct_parse_bytes\(argc, argv, 2, f, sizeof f, &n, \"sct\"\)\) return;"),
    ("arm_table.inc.c", "diag raw bytes",  r"if\(!sct_parse_bytes\(argc, argv, 3, buf, sizeof buf, &n, \"diag raw\"\)\) return;"),
    ("sct.inc.c",      "sct boot mode",    r"if\(!o \|\| mode > 6u\)\{ puts_\(\"sct: bad mode"),
    # `hw arx` with no kHz = the current channel, substituted BEFORE the window check
    ("engine.inc.c",   "hw arx window",    r"if\(!khz\) khz=g_cur_khz;[^\n]*\n(?:[^\n]*\n){0,3}?\s*if\(!var_rx_ok\(BP_VARIANT\(\), khz\)\)\{ puts_\(\"hw arx: REFUSED"),
    ("devcheck.inc.c", "paproof escape",   r"if\(escape == MP_DEC_BAD \|\| escape < PA_HOT_MAX_MS \+ 2000u \|\| escape > \(PA_HOT_MAX_MS \+ 30000u\)\)\{\s*puts_\(\"paproof: REFUSED"),
    ("audio.inc.c",    "i2crd args",       r"if\(!oa \|\| addr > 0x7Fu \|\| !orr \|\| reg > 0xFFu \|\| cnt == MP_DEC_BAD \|\| cnt < 1u \|\| cnt > 32u\)\{\s*puts_\(\"i2crd: REFUSED"),
    ("call_wire.inc.c", "call to idx",     r"if \(!o \|\| idx >= AESFH_REG_IDX_END \|\| idx == g_my_idx\) \{ puts_\(\"call to: REFUSED"),
    ("sct.inc.c",      "sct wflash addr",  r"if\(addr > 0xFFFFFFu \|\| addr \+ n > 0x1000000u\)\{ puts_\(\"sct wflash: REFUSED"),
    ("sct.inc.c",      "sct skipfld",      r"if\(!o \|\| v > 0xFFu\)\{ puts_\(\"sct skipfld: REFUSED"),
    ("sct.inc.c",      "hpi wr byte",      r"if\(!o \|\| v > 0xFFu\)\{ puts_\(\"hpi wr: REFUSED"),
    ("engine.inc.c",   "hw set FREQ band", r"if\(i == F_FREQ && !var_rx_ok\(BP_VARIANT\(\), v\)\)\{ puts_\(\"hw set FREQ: REFUSED"),
    ("mode_dmr.inc.c", "walkone 3rd number", r"if\(npos > 1\)\{ puts_\(\"dmr2 walkone: a third number"),
    ("ctl_msg.inc.c",  "ctl send dst first", r"if \(!dst \|\| dst > 0xFFFFFFu\) \{ puts_\(\"ctl send: dst must be a DECIMAL 24-bit dmrid — nothing keyed"),
    ("sct.inc.c",      "sct boot blob",    r"if\(!o \|\| !sct_blob_addr_ok\(a\)\)\{ puts_\(\"sct: bad blob"),
    ("sct.inc.c",      "sct ensure mode",  r"if\(!o \|\| mode > 6u\)\{ puts_\(\"sct ensure: bad mode"),
    ("sct.inc.c",      "sct ensure blob",  r"if\(!o \|\| !sct_blob_addr_ok\(a\)\)\{ puts_\(\"sct ensure: bad blob"),
    ("adc.inc.c",      "adc avg owned pin", r"if\(ach > 17u \|\| \(adc_ch_pin\(ach, &po, &pi\) && \(pin_probe_drive_forbidden\(po, pi\) \|\| \(po == 1 && pi == 0\)\)\)\)\{\s*puts_\(\"adc avg: REFUSED"),
    ("adc.inc.c",      "adc channel",      r"if\(!o \|\| ch > 17u\)\{ puts_\(\"adc: REFUSED"),
    ("mode_dmr.inc.c", "dmr2 walkone n",   r"if\(n < 1 \|\| n > 20 \|\| secs < 2 \|\| secs > MP_PA_INTERLOCK_S\)\{\s*puts_\(\"dmr2 walkone: NOT keyed — n 1\.\.20"),
    ("mode_dmr.inc.c", "dmr2 txtail",      r"if\(!o \|\| v > 0xFFFFu\)\{ puts_\(\"dmr2 txtail: bad"),
    ("voice_cmds.inc.c", "voice modscale", r"if\(v==MP_DEC_BAD \|\| v==0u \|\| v>=4096u\)\{ puts_\(\"voice modscale: bad"),
    # ONE checked console field writer, used by `hw set` AND `diag field`
    ("engine.inc.c",   "hw set TX_ON",     r"if\(i == F_TXON\)\{ puts_\(\"TX_ON is not settable[^;]*; return 0; \}"),
    ("engine.inc.c",   "hw set via writer", r"if\(!o\)\{ puts_\(\"bad number\\n\"\); return; \}\s*if\(!hw_set_console\(i, v\)\) return;"),
    ("arm_table.inc.c", "diag field",      r"if\(!o \|\| !o2\)\{ puts_\(\"diag field: bad[^;]*; return; \}\s*if\(!hw_set_console\(\(int\)f, v\)\) return;"),
    # the 0|1 audio knobs and the codec readback refuse a bad parse
    ("audio.inc.c",    "audio boot",       r"if\(!o \|\| v>1u\)\{ puts_\(\"audio boot: bad"),
    ("audio.inc.c",    "audio pure",       r"if\(!o \|\| v>1u\)\{ puts_\(\"audio pure: bad"),
    ("audio.inc.c",    "audio order",      r"if\(!o \|\| v>1u\)\{ puts_\(\"audio order: bad"),
    ("audio.inc.c",    "audio route",      r"if\(!o \|\| v>1u\)\{ puts_\(\"audio route: bad"),
    ("audio.inc.c",    "audio clean",      r"if\(!o \|\| v>1u\)\{ puts_\(\"audio clean: bad"),
    ("audio.inc.c",    "audio crd",        r"if\(!o \|\| !o2 \|\| !o3 \|\| pg32 > 0xFFu \|\| rg32 > 0x7Fu \|\| ad32 > 0x7Fu\)\{\s*puts_\(\"audio crd: bad"),
    ("audio.inc.c",    "audio crdraw",     r"if\(!o \|\| !o2 \|\| !o3 \|\| !o4 \|\| pg32 > 0xFFu \|\| rg32 > 0x7Fu \|\| ad32 > 0x7Fu \|\| sm32 > 0x3E8u\)\{\s*puts_\(\"audio crdraw: bad"),
    ("rtc_hop.inc.c",  "hop tx range",     r"if\(count==0u \|\| count>64u \|\| dwell<20u \|\| dwell>400u\)\{\s*puts_\(\"hop tx: count 1\.\.64"),
]


def _strip_c_comments(t):
    """the rules read CODE: a block or line comment quoting the guarded line must not satisfy them. Newlines are kept so
    the multi-line patterns still span the same lines. STRING-AWARE: a `//` or `/*` inside a string literal
    ("http://...") is not a comment — taking it as one eats the rest of the line and unbalances the brace walk
    _refusal_exits relies on."""
    def _sub(m):
        g = m.group(0)
        if g[0] in "\"'":
            return g
        return "\n" * g.count("\n")
    return re.sub(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|/\*.*?\*/|//[^\n]*', _sub, t, flags=re.S)


_REFUSAL_MSG = re.compile(r'puts_\("[^"]*(?:bad|REFUSED|refused|REJECTED|rejected|usage|no such|NOT keyed|nothing (?:sent|written|keyed)|not hopped|unknown|wider|not settable|unchanged|outside)')


# rules with no refusal message of their own to judge: the `return -1` / `return 0` helpers and their callers (the
#   helper prints), and the guarded-write form `if(ok){ write } else puts_("bad...")` (the write is inside the guard)
_NO_MSG_RULES = {"parse_hexbuf", "sct send bytes", "sct raw bytes", "diag raw bytes", "rf w", "rf wv"}


def _skip_str(src, j):
    """index just past the string / char literal starting at src[j]"""
    q = src[j]; j += 1
    while j < len(src) and src[j] != q:
        j += 2 if src[j] == "\\" else 1
    return j + 1


def _enclosing_block(src, pos):
    """(start, end) of the innermost { } block containing pos, string- and char-literal aware; None if none."""
    stack, j = [], 0
    while j < len(src):
        c = src[j]
        if c in "\"'":
            j = _skip_str(src, j); continue
        if c == "{":
            stack.append(j)
        elif c == "}":
            if stack:
                st = stack.pop()
                if st < pos < j:
                    return st, j
        j += 1
    return None


def _refusal_exits(src, m):
    """a refusal REFUSES: every refusal message (`puts_("...bad...` / REFUSED / NOT keyed ...) the rule matched — or
    that starts within 160 chars after the match, for rules whose span ends at the guard's `{` — sits in a block that
    ends in return / continue / break, or is followed by `else`. Looking only for the literal `{ puts_(` inside the span
    would leave ~25 rules (`{\\s*puts_`, a match ending before the brace) unchecked."""
    hi = min(len(src), m.end() + 160)
    seen = 0
    for pm in _REFUSAL_MSG.finditer(src, m.start(), hi):
        if pm.start() > m.end() and src.rfind(";", m.end(), pm.start()) >= 0:
            break                                    # past the guarded statement: not this rule's refusal
        blk = _enclosing_block(src, pm.start())
        if blk is None:
            return False
        body = src[blk[0]:blk[1]]
        after = src[blk[1] + 1:blk[1] + 40].lstrip()
        if not (re.search(r"\b(?:return|continue|break)\b[^;]*;\s*$", body) or after.startswith("else")):
            return False
        seen += 1
    # FAIL CLOSED: a rule whose refusal message is none of the words above would check NOTHING and pass (`ptt freq`
    #   "REJECTED", `fmradio` "usage:", `plan on/off/del` "no such slot" — each return deletable). A rule with no
    #   message of its own (a `return -1` helper, the sct_parse_bytes call) is named in _NO_MSG_RULES instead.
    return seen > 0


def keyed_rules(read=None):
    read = read or (lambda f: open(fwsrc.path(f), encoding="utf-8", errors="replace").read())
    out = []
    for f, what, rx in KEYED_DEC:
        try:
            src = _strip_c_comments(read(f))
            m = re.search(rx, src)
            if not m:
                out.append("%s: `%s` is not a DECIMAL slot that refuses a bad token (MP_DEC_BAD) — a refused number "
                           "keys/tunes the default instead" % (f, what))
            elif what not in _NO_MSG_RULES and not _refusal_exits(src, m):
                out.append("%s: `%s` prints its refusal and then carries on — the block neither returns nor guards the write "
                           "with else" % (f, what))
        except OSError:
            out.append("%s missing" % f)
    return out


# (d)-(f): APC values must be reported with their base (see the docstring)
APC_VAL = re.compile(r'["\'][^"\'\n]*\bAPC(?:\s+cap)?\s*[=:]?\s*%[-#0-9.]*[sdixX]')
FW_APC = re.compile(r'puts_\("((?:[^"\\]|\\.)*)"\);\s*(putdec|puthex)\(')


def scan_apc_reports(roots=None):
    """(e) -> [(path, lineno, line)] for each host literal that formats an APC VALUE without benchlib.apc_fmt (the statement's
    next 3 lines are searched too: a log call wraps)."""
    out = []
    for root in (roots if roots is not None else SCAN_ROOTS):
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = [d for d in dirnames if d != "_archive" and d != "__pycache__"]
            for fn in filenames:
                if not fn.endswith(".py") or fn == os.path.basename(__file__):
                    continue
                path = os.path.join(dirpath, fn)
                lines = open(path, errors="replace").read().split("\n")
                for i, line in enumerate(lines):
                    if line.lstrip().startswith("#") or not APC_VAL.search(line):
                        continue
                    stmt = "\n".join(lines[i:i + 4])
                    if "apc_fmt(" in stmt or "NOTATION-OK" in line:
                        continue
                    out.append((path, i + 1, line.strip()))
    return out


def check_link_apc(sites=None):
    """(d) -> [problem] for each bench site file whose link levels are not written with their base, read through
    benchlib.parse_site — the loader that serves them as benchlib.LINK_APC / LINK_APC_SPAN, so the rule and the reader
    cannot drift. sites: {label: decoded JSON}; default every site file present (benchlib.site_files: the public example
    and each real one)."""
    import json
    sys.path.insert(0, HERE)
    import benchlib
    if sites is None:
        sites = {}
        for p in benchlib.site_files():
            try:
                sites[os.path.relpath(p, REPO)] = json.load(open(p, encoding="utf-8"))
            except (OSError, ValueError) as e:
                return ["bench site file %s cannot be read: %s" % (p, e)]
    if not sites:
        return ["no bench site file found (not even bench/site.example.json) — the table the notation rule guards has moved"]
    bad = []
    for label, raw in sites.items():
        try:
            benchlib.parse_site(raw, label)
        except benchlib.SiteError as e:
            bad.append("%s (R-M5 — a bare value is read as decimal)" % e)
    return bad


def scan_fw_apc_prints(read=None, files=None):
    """(f) -> [(file, literal, printer)] for each firmware puts_("...APC...") followed by putdec/puthex whose label does not
    name the base. put_apc() (both bases) is the answer; a list may instead say "(dec)" / "(hex)" in its label."""
    read = read or (lambda f: open(fwsrc.path(f), encoding="utf-8", errors="replace").read())
    files = files if files is not None else sorted(f for f in fwsrc.names() if f.endswith(".inc.c"))
    out = []
    for f in files:
        src = _strip_c_comments(read(f))
        for m in FW_APC.finditer(src):
            lit, fn = m.group(1), m.group(2)
            if not re.search(r"\bAPC\b[^A-Za-z0-9]*$", lit, re.I):
                continue                       # the number printed next is an APC only if the literal ENDS with its label
            if lit.endswith("0x") or re.search(r"\b(dec|hex)\b", lit, re.I):
                continue
            out.append((f, lit, fn))
    return out


def reporting_rules():
    """(d)+(e)+(f) -> [message]"""
    msgs = list(check_link_apc())
    for path, ln, line in scan_apc_reports():
        msgs.append("%s:%d formats an APC value without benchlib.apc_fmt (R-M5: \"0x44 (68)\", never a bare number): %s"
                    % (os.path.relpath(path, REPO), ln, line[:110]))
    for f, lit, fn in scan_fw_apc_prints():
        msgs.append("%s: puts_(\"%s\") then %s() — an APC printed with no base; use put_apc() (both bases) or name the base "
                    "in the label" % (f, lit, fn))
    return msgs


def main(verbose=False):
    rep = reporting_rules()
    for e in rep:
        print("check_arg_notation: FAIL " + e)
    if rep:
        return 1
    for e in keyed_rules():
        print("check_arg_notation: FAIL " + e)
    if keyed_rules():
        return 1
    slots = firmware_slots()
    if not slots:
        print("check_arg_notation: monitor sources absent — skipping")
        return 0
    bad_allow = check_allow(slots)
    hits = scan_hosts()
    fails, unresolved = classify(hits, slots)

    for b in bad_allow:
        print("check_arg_notation: %s" % b)
    for path, ln, cmd, pos, tok, kind, why in fails:
        print("check_arg_notation: FAIL %s:%d" % (path, ln))
        print("    `%s`  argument %d = %r (%s) — %s" % (cmd, pos, tok, kind, why))
        print("    A bare/decimal literal here is read as HEX. Write 0x.. for hex, or d%s for decimal."
              % (tok if kind == "bare" else "%d"))
    if unresolved and verbose:
        print("\n  UNRESOLVED (could not attribute a parser — check by hand, do not assume):")
        for path, ln, cmd, pos, tok, kind in unresolved:
            print("    %s:%d  `%s` arg%d = %r" % (path, ln, cmd, pos, tok))

    if bad_allow or fails:
        return 1
    print("arg notation: %d monitor arg site(s) checked, %d slot(s) mapped from the firmware, "
          "0 ambiguous%s" % (len(hits), len(slots),
                             "" if not unresolved else
                             " (%d unresolved — run --verbose)" % len(unresolved)))
    return 0


def _probe(tmp, body, slots):
    """Write a one-line recipe and run the REAL scan+classify over it. -> (n_fail, n_unresolved)"""
    open(os.path.join(tmp, "probe.py"), "w").write(body)
    fails, unres = classify(scan_hosts([tmp]), slots)
    return len(fails), len(unres)


def selftest():
    """Prove it END TO END on the register-number fault, through scan_hosts + classify.

    Note: it must run the detector. A selftest that passes classify() tuples it wrote itself never runs the detector,
    and can report the CORRECT `%x` form as a failure because the hand-written tuple says "decimal-format". A test that
    skips a layer cannot tell you that layer works."""
    import shutil
    import tempfile
    slots = firmware_slots()
    ok = True
    crd = slots.get(("audio", "crd", 2)), slots.get(("audio", "crd", 3))
    print("  firmware says `audio crd` arg2/arg3 parse as %s/%s" % crd)
    if crd[0] != "HEX" or crd[1] != "HEX":
        print("  !! expected both HEX — the scraper is not finding the real slots")
        ok = False

    tmp = tempfile.mkdtemp(prefix="argnot")
    try:
        cases = [
            # (what,                          source line,                              want_fail)
            ("a decimal APC read as hex",  'B.mon(sid, "audio crd %d %d" % (p, r))',        2),
            ("the fix",               'B.mon(sid, "audio crd %x %x" % (p, r))',        0),
            ("bare hex-slot literal", 'B.mon(sid, "audio crd 1 12")',                  1),
            ("unambiguous literal",   'B.mon(sid, "audio crd 1 9")',                   0),
            ("explicit 0x",           'B.mon(sid, "audio crd 0x1 0x0C")',              0),
            ("decimal slot",          'B.mon(sid, "rf freq %d" % k)',                  0),
            ("decimal slot, literal", 'B.mon(sid, "rf freq 440000")',                  0),
            ("d-prefixed decimal",    'B.mon(sid, "dmr2 rx d%d" % secs)',              0),
        ]
        for what, body, want in cases:
            got, _ = _probe(tmp, body + "\n", slots)
            mark = "ok" if got == want else "<<< WRONG"
            print("  %-24s -> %d failure(s), want %d  %s" % (what, got, want, mark))
            ok &= (got == want)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    # the keyed slots: clean on the tree, and two reintroduced defaults must be caught
    rd = lambda f: open(fwsrc.path(f), encoding="utf-8", errors="replace").read()
    ok &= not keyed_rules(rd)
    for f, a_, b_ in (("engine.inc.c", "khz=parse_dec(argv[2],MP_DEC_BAD); if(khz==MP_DEC_BAD){ puts_(\"hw atx: bad kHz",
                                       "khz=parse_dec(argv[2],0); if(0){ puts_(\"hw atx: bad kHz"),
                      ("mode_dmr.inc.c", "if(v == MP_DEC_BAD){ puts_(\"dmr2 tx: bad seconds", "if(0){ puts_(\"dmr2 tx: bad seconds"),
                      ("bandplan_store.inc.c", "uint32_t to = parse_dec(argv[2],MP_DEC_BAD);", "uint32_t to = parse_dec(argv[2],0);"),
                      ("bandplan_store.inc.c", "if(i == MP_DEC_BAD || i >= plan_shown()->n)", "if(i >= plan_shown()->n)"),
                      ("main.c", "if(v == MP_DEC_BAD || v > 15u){ puts_(\"ptt cc: bad", "if(0){ puts_(\"ptt cc: bad"),
                      ("main.c", "if(ev == MP_DEC_BAD || ev > 1u){ puts_(\"ptt enc:", "if(0){ puts_(\"ptt enc:"),
                      ("main.c", "if(v == MP_DEC_BAD || (v && ", "if((v && "),
                      ("rf.inc.c", "if(!o){ puts_(\"rf tx: bad APC", "if(0){ puts_(\"rf tx: bad APC"),
                      ("rf.inc.c", "if(v==MP_DEC_BAD || v>9u){ puts_(\"rf sql: bad", "if(0){ puts_(\"rf sql: bad"),
                      ("radio_id.inc.c", "puts_(\"bad call type (g = group, p = private)", "puts_(\"call type"),
                      ("bandplan_store.inc.c", "to > 0x00FFFFFFu || (uint16_t)to == 0u || (uint16_t)to == 0xFFFFu",
                       "to == 0u || to > 0xFFFFu"),
                      ("crypto_cmds.inc.c", "if (secs == MP_DEC_BAD) { puts_(\"usage: pair beacon",
                       "if (0) { puts_(\"usage: pair beacon"),
                      ("crypto_cmds.inc.c", "|| ++nd > 6) { ok = 0; break; }", ") { ok = 0; break; }"),
                      ("main.c", "!streq(argv[2],\"keep\")){", "0){"),
                      ("rf.inc.c", "if(!o || v > 0x0FFFu){ puts_(\"rf dac1: bad", "if(0){ puts_(\"rf dac1: bad"),
                      ("rf.inc.c", "if(!o || v > 0xFFu){ puts_(\"rf apccap: bad", "if(!o){ puts_(\"rf apccap: bad"),
                      ("rf.inc.c", "if(!o || v > 0x0FFFu){ puts_(\"rf pwm: bad", "if(!o){ puts_(\"rf pwm: bad"),
                      ("rf.inc.c", "if(o1&&o2&&reg<=0x7Fu&&val<=0xFFFFu){ at1846_write(reg,val);", "if(o1&&o2){ at1846_write(reg,val);"),
                      ("audio.inc.c", "if(!oo || b > 0xFFu){ puts_(\"i2cw: bad byte", "if(0){ puts_(\"i2cw: bad byte"),
                      ("rf.inc.c", "if(o1&&o2&&reg<=0x7Fu&&val<=0xFFFFu){ int p=at1846_write_v(reg,val,&rb);", "if(o1&&o2){ int p=at1846_write_v(reg,val,&rb);"),
                      ("rf.inc.c", "if(!o1 || !o2 || r32 > 0x7Fu || v32 > 0xFFFFu){ puts_(\"rf mic: bad", "if(0){ puts_(\"rf mic: bad"),
                      ("mode_dmr.inc.c", "if(!o || v > 1u){ puts_(\"dmr2 role: bad role", "if(!o){ puts_(\"dmr2 role: bad role"),
                      ("audio.inc.c", "if(!o || v > 0x0Fu){ puts_(\"audio vol: bad", "if(!o || v > 0xFFu){ puts_(\"audio vol: bad"),
                      ("voice_cmds.inc.c", "if(o && v > 0xFFu){ puts_(\"voice txapc: bad", "if(0){ puts_(\"voice txapc: bad"),
                      ("voice_cmds.inc.c", "if(!o || v >= 0xFFFFu){ puts_(\"voice txdev: bad", "if(!o){ puts_(\"voice txdev: bad"),
                      ("engine.inc.c", "if(!o || g > 0x3Fu){ puts_(\"hw gain: bad", "if(!o){ puts_(\"hw gain: bad"),
                      ("rf.inc.c", "if(k == MP_DEC_BAD){ puts_(\"rf full: bad", "if(0){ puts_(\"rf full: bad"),
                      ("voice.inc.c", "    if(h[0]) return -1;", "    /* trailing ignored */"),
                      ("mode_dmr.inc.c", "            else { puts_(\"dmr2 walkone: unknown word '", "            else if(0){ puts_(\"dmr2 walkone: unknown word '"),
                      # one mutant per rule that had none
                      ("audio.inc.c", "if(!o || !o2 || !o3 || pg32 > 0xFFu || rg32 > 0x7Fu || vl32 > 0xFFu){", "if(!o || !o2 || !o3){"),
                      ("engine.inc.c", "(g_hwd[i].type == HW_T_U16 && v > 0xFFFFu) || ", ""),
                      ("rf.inc.c", "if(at == MP_DEC_BAD || len == MP_DEC_BAD){ puts_(\"rf tbst: bad", "if(0){ puts_(\"rf tbst: bad"),
                      ("audio.inc.c", "if(f == MP_DEC_BAD || vol == MP_DEC_BAD || vol > 15u ||", "if(vol > 15u ||"),
                      ("cmd_sys.inc.c", "if((sz==1 && v > 0xFFu) || (sz==2 && v > 0xFFFFu)){", "if(0){"),
                      ("mode_dmr.inc.c", "NOT keyed\\n\"); return; } secs = v; continue; }", "NOT keyed\\n\"); return; } secs = v; }"),
                      ("mode_dmr.inc.c", "secs = v; continue; }\n            puts_(\"dmr2 rx: unknown word", "secs = v; }\n            if(0) puts_(\"dmr2 rx: unknown word"),
                      ("engine.inc.c", "if(v==MP_DEC_BAD || v % 30u || v > 240u){ puts_(\"hw tot: bad", "if(v % 30u || v > 240u){ puts_(\"hw tot: bad"),
                      ("engine.inc.c", "if(!o || v > 1u){ puts_(\"hw ambecap: bad pa", "if(!o){ puts_(\"hw ambecap: bad pa"),
                      ("engine.inc.c", "if(g > 0xFFu){ puts_(\"hw mic: bad", "if(0){ puts_(\"hw mic: bad"),
                      ("rf.inc.c", "if(o1&&o2&&reg==0x30u&&(val&0x0040u)){ puts_(\"rf w: REFUSED", "if(0){ puts_(\"rf w: REFUSED"),
                      ("rf.inc.c", "if(o1&&o2&&reg==0x30u&&(val&0x0040u)){ puts_(\"rf wv: REFUSED", "if(0){ puts_(\"rf wv: REFUSED"),
                      ("rf.inc.c", "if(r32 == 0x30u && (v32 & 0x0040u)){ puts_(\"rf mic: REFUSED", "if(0){ puts_(\"rf mic: REFUSED"),
                      ("audio.inc.c", " || f < FM_F_MIN || f > FM_F_MAX){", "){"),
                      ("mode_dmr.inc.c", "if(!o || v > 0xFFu){ puts_(\"dmr2 ber: bad debug byte", "if(0){ puts_(\"dmr2 ber: bad debug byte"),
                      ("engine.inc.c", "if(v==MP_DEC_BAD || v>15u){ puts_(\"hw vocarm: bad", "if(0){ puts_(\"hw vocarm: bad"),
                      ("engine.inc.c", "if(!o || v>7u){ puts_(\"hw txpat: bad", "if(!o){ puts_(\"hw txpat: bad"),
                      ("engine.inc.c", "if(!oe || !ol || ve>1u || vl>1u){ puts_(\"hw encparts: bad", "if(!oe || !ol){ puts_(\"hw encparts: bad"),
                      ("engine.inc.c", "if(n==MP_DEC_BAD || n==0u || n>20u){ puts_(\"hw hop: bad count", "if(n==MP_DEC_BAD){ puts_(\"hw hop: bad count"),
                      ("rtc_hop.inc.c", "if(count==0u || count>64u || dwell<20u || dwell>400u){", "if(count==0u){"),
                      ("engine.inc.c", "if(i == F_TXON){ puts_(\"TX_ON is not settable", "if(0){ puts_(\"TX_ON is not settable"),
                      ("arm_table.inc.c", "if(!hw_set_console((int)f, v)) return;", "hw_set((int)f, (uint8_t)v);"),
                      # the refusals whose rule match ends BEFORE the brace
                      ("rtc_hop.inc.c", "hop tx: bad count/dwell (decimal) — NOT keyed\\n\"); return; }", "hop tx: bad count/dwell (decimal) — NOT keyed\\n\"); }"),
                      ("rtc_hop.inc.c", "dwell 20..400 ms (decimal) — NOT keyed\\n\"); return; }", "dwell 20..400 ms (decimal) — NOT keyed\\n\"); }"),
                      ("engine.inc.c", "hw atx: bad seconds (decimal) — NOT keyed\\n\"); return; }", "hw atx: bad seconds (decimal) — NOT keyed\\n\"); }"),
                      ("mode_dmr.inc.c", "dmr2 ber: bad seconds (decimal) — NOT keyed\\n\"); return; }", "dmr2 ber: bad seconds (decimal) — NOT keyed\\n\"); }"),
                      ("rf.inc.c", "rf txprobe: bad kHz (decimal) — NOT keyed\\n\"); return; }", "rf txprobe: bad kHz (decimal) — NOT keyed\\n\"); }"),
                      ("sct.inc.c", "if(!o || v > 0xFFu){ puts_(\"sct echo: bad fid", "if(0){ puts_(\"sct echo: bad fid"),
                      ("sct.inc.c", "if(!ok || v > 0xFFu){ puts_(who);", "if(0){ puts_(who);"),
                      ("sct.inc.c", "if(!sct_parse_bytes(argc, argv, 2, f, sizeof f, &n, \"sct\")) return;", "for(int i=2;i<argc;i++){ int ok=1; f[n++]=(uint8_t)parse_num(argv[i],&ok); }"),
                      ("sct.inc.c", "if(!o || mode > 6u){ puts_(\"sct: bad mode", "if(0){ puts_(\"sct: bad mode"),
                      ("sct.inc.c", "if(!o || mode > 6u){ puts_(\"sct: bad mode", "if(!o || mode > 0xFFu){ puts_(\"sct: bad mode"),
                      ("sct.inc.c", "if(!o || !sct_blob_addr_ok(a)){ puts_(\"sct: bad blob", "if(!o){ puts_(\"sct: bad blob"),
                      ("sct.inc.c", "if(!o || !sct_blob_addr_ok(a)){ puts_(\"sct ensure: bad blob", "if(!o){ puts_(\"sct ensure: bad blob"),
                      ("sct.inc.c", "if(!o || mode > 6u){ puts_(\"sct ensure: bad mode", "if(!o || mode > 0xFFu){ puts_(\"sct ensure: bad mode"),
                      ("adc.inc.c", "if(ach > 17u || (adc_ch_pin(ach, &po, &pi) && (pin_probe_drive_forbidden(po, pi) || (po == 1 && pi == 0)))){", "if(ach > 17u){"),
                      ("adc.inc.c", "(pin_probe_drive_forbidden(po, pi) || (po == 1 && pi == 0))", "pin_no_reconfig(po, pi)"),
                      ("adc.inc.c", "if(!o || ch > 17u){ puts_(\"adc: REFUSED", "if(0){ puts_(\"adc: REFUSED"),
                      ("mode_dmr.inc.c", "if(n < 1 || n > 20 || secs < 2 || secs > MP_PA_INTERLOCK_S){", "if(n < 1){"),
                      ("mode_dmr.inc.c", "if(!o || v > 0xFFFFu){ puts_(\"dmr2 txtail: bad", "if(!o){ puts_(\"dmr2 txtail: bad"),
                      ("voice_cmds.inc.c", "if(v==MP_DEC_BAD || v==0u || v>=4096u){ puts_(\"voice modscale", "if(v==MP_DEC_BAD){ puts_(\"voice modscale"),
                      ("devcheck.inc.c", "if(escape == MP_DEC_BAD || escape < PA_HOT_MAX_MS + 2000u || escape > (PA_HOT_MAX_MS + 30000u)){", "if(escape == MP_DEC_BAD || escape <= PA_HOT_MAX_MS || escape > (PA_HOT_MAX_MS + 30000u)){"),
                      ("audio.inc.c", "if(!oa || addr > 0x7Fu || !orr || reg > 0xFFu ||", "if(!oa || !orr ||"),
                      ("call_wire.inc.c", "if (!o || idx >= AESFH_REG_IDX_END || idx == g_my_idx) {", "if (!o || idx > 0xFFFFu) {"),
                      ("sct.inc.c", "if(addr > 0xFFFFFFu || addr + n > 0x1000000u){ puts_(\"sct wflash: REFUSED", "if(0){ puts_(\"sct wflash: REFUSED"),
                      ("sct.inc.c", "if(!o || v > 0xFFu){ puts_(\"sct skipfld: REFUSED", "if(!o){ puts_(\"sct skipfld: REFUSED"),
                      ("sct.inc.c", "if(!o || v > 0xFFu){ puts_(\"hpi wr: REFUSED", "if(!o){ puts_(\"hpi wr: REFUSED"),
                      ("engine.inc.c", "if(i == F_FREQ && !var_rx_ok(BP_VARIANT(), v)){ puts_(\"hw set FREQ: REFUSED", "if(0){ puts_(\"hw set FREQ: REFUSED"),
                      ("mode_dmr.inc.c", "if(npos > 1){ puts_(\"dmr2 walkone: a third number", "if(0){ puts_(\"dmr2 walkone: a third number"),
                      ("ctl_msg.inc.c", "if (!dst || dst > 0xFFFFFFu) { puts_(\"ctl send: dst must be a DECIMAL 24-bit dmrid — nothing keyed", "if (0) { puts_(\"ctl send: dst must be a DECIMAL 24-bit dmrid — nothing keyed"),
                      # refusals whose words the message list must know ("REJECTED", "usage:") — return deleted
                      ("engine.inc.c", "not tuned\\n\"); return; } }\n        if(!khz) khz=g_cur_khz;", "not tuned\\n\"); return; } }\n        (void)0;"),
                      ("main.c", "(decimal kHz, inside this radio's calibrated TX bands)\\n\"); return; }", "(decimal kHz, inside this radio's calibrated TX bands)\\n\"); }"),
                      ("audio.inc.c", "[vol 0-15]\\n\"); return; }", "[vol 0-15]\\n\"); }"),
                      # the refusal prints and carries on: its return / its else deleted
                      ("audio.inc.c", "8..F used) — this is 0x44[11:8] gain_tx\\n\"); return; }", "8..F used) — this is 0x44[11:8] gain_tx\\n\"); }"),
                      ("rf.inc.c", "(use rf tx / dmr2 tx)\\n\"); }\n        else if(o1&&o2", "(use rf tx / dmr2 tx)\\n\"); }\n        if(o1&&o2"),
                      ("audio.inc.c", "if(!o || v>1u){ puts_(\"audio boot: bad", "if(0){ puts_(\"audio boot: bad"),
                      ("audio.inc.c", "if(!o || v>1u){ puts_(\"audio clean: bad", "if(!o){ puts_(\"audio clean: bad"),
                      ("audio.inc.c", "audio route: bad value (0|1) — unchanged\\n\"); return; }", "audio route: bad value (0|1) — unchanged\\n\"); }"),
                      ("audio.inc.c", "if(!o || !o2 || !o3 || pg32 > 0xFFu || rg32 > 0x7Fu || ad32 > 0x7Fu){\n                puts_(\"audio crd: bad", "if(!o2){\n                puts_(\"audio crd: bad"),
                      ("audio.inc.c", "!o4 || pg32 > 0xFFu || rg32 > 0x7Fu || ad32 > 0x7Fu || sm32 > 0x3E8u){", "!o4){"),
                      # the guarded line moved into a comment, the code gone: must be caught
                      ("main.c", "if(v == MP_DEC_BAD || v > 15u){ puts_(\"ptt cc: bad",
                       "/* if(v == MP_DEC_BAD || v > 15u){ puts_(\"ptt cc: bad */ if(0){ puts_(\"ptt cc:")):
        src = rd(f)
        if a_ not in src:
            print("  keyed-slot mutant anchor missing in %s" % f); ok = False; continue
        hit = keyed_rules(lambda g, f=f, src=src: src.replace(a_, b_) if g == f else rd(g))
        print("  keyed-slot mutant (%s) -> %s" % (f, "caught" if hit else "<<< NOT CAUGHT"))
        ok &= bool(hit)
    # (d)-(f): each reporting rule FAILS on the fault it exists for, and passes the fixed form
    t2 = tempfile.mkdtemp(prefix="apcnot")
    try:
        open(os.path.join(t2, "probe.py"), "w").write('ctx.log("  %s APC cap %s -> %s" % (sid, spec, ok))\n')
        hit = scan_apc_reports([t2])
        open(os.path.join(t2, "probe.py"), "w").write('ctx.log("  %s APC cap %s -> %s" % (sid, BL.apc_fmt(spec), ok))\n')
        clean = not scan_apc_reports([t2])
        open(os.path.join(t2, "probe.py"), "w").write('ctx.log("  ⛔ the APC cap did not restore on %s" % sids)\n')
        noval = not scan_apc_reports([t2])
    finally:
        shutil.rmtree(t2, ignore_errors=True)
    print("  (e) bare `APC cap %%s` -> %s; through apc_fmt -> %s; a radio list after `APC cap ... on %%s` -> %s"
          % ("caught" if hit else "<<< NOT CAUGHT", "clean" if clean else "<<< FLAGGED", "clean" if noval else "<<< FLAGGED"))
    ok &= bool(hit) and clean and noval
    import json, copy
    sys.path.insert(0, HERE)
    import benchlib
    ex = json.load(open(benchlib.SITE_EXAMPLE, encoding="utf-8"))
    lev = ex.get("link_apc", {}).get("levels", {})
    spn = ex.get("link_apc", {}).get("spans", {})
    sid = next((k for k in lev if not k.startswith("_")), None)
    ssid = next((k for k in spn if not k.startswith("_")), None)
    if sid is None or ssid is None:
        print("  (d) mutant anchor missing: bench/site.example.json has no link_apc level or span"); ok = False
    else:
        m1 = copy.deepcopy(ex); m1["link_apc"]["levels"][sid] = m1["link_apc"]["levels"][sid][2:]          # "0x30" -> "30"
        m2 = copy.deepcopy(ex); m2["link_apc"]["spans"][ssid][0][2] = m2["link_apc"]["spans"][ssid][0][2][2:]
        hit1, hit2 = check_link_apc({"mutant": m1}), check_link_apc({"mutant": m2})
        clean = check_link_apc()
        print("  (d) a site link level written without its base -> %s; a span level -> %s; the site files present -> %s"
              % ("caught" if hit1 else "<<< NOT CAUGHT", "caught" if hit2 else "<<< NOT CAUGHT",
                 "clean (%d)" % len(benchlib.site_files()) if not clean else "<<< FLAGGED %s" % clean))
        ok &= bool(hit1) and bool(hit2) and not clean
    rd2 = lambda f: open(fwsrc.path(f), encoding="utf-8", errors="replace").read()
    for f, a_, b_ in (("rf.inc.c", 'puts_(" kHz APC="); put_apc(', 'puts_(" kHz APC="); puthex('),
                      ("rf.inc.c", 'puts_("\\n  DAC0(APC)=0x"); puthex(', 'puts_("\\n  DAC0(APC)="); puthex('),
                      ("ctl_msg.inc.c", 'DAC APC=");\n    put_apc(', 'DAC APC=");\n    putdec(')):
        src = rd2(f)
        if a_ not in src:
            print("  (f) mutant anchor missing in %s: %r" % (f, a_)); ok = False; continue
        hit = scan_fw_apc_prints(lambda g, f=f, src=src: src.replace(a_, b_, 1) if g == f else rd2(g), [f])
        print("  (f) firmware mutant %s %r -> %s" % (f, b_[:30], "caught" if hit else "<<< NOT CAUGHT"))
        ok &= bool(hit)
    fp = scan_fw_apc_prints(lambda g: 'puts_("TX PROBE: keying PA APC=0x30 @"); putdec(khz);', ["probe.inc.c"])
    print("  (f) an APC inside the label, a kHz printed next -> %s" % ("clean" if not fp else "<<< FLAGGED"))
    ok &= not fp
    fwnow = scan_fw_apc_prints()
    print("  (f) the shipped firmware -> %s" % ("clean" if not fwnow else fwnow))
    ok &= not fwnow
    bad = check_allow(slots)
    print("  ALLOW entries re-verified against the firmware -> %s" % (bad if bad else "all agree"))
    ok &= not bad
    print("SELFTEST", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    sys.exit(main("--verbose" in sys.argv))
