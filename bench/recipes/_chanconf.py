"""_chanconf — the channel configuration contract: ONE reader of `chan get`, ONE builder of `chan set`, the JSON form.

The console channel setter is meant to be easy to drive from a configuration tool. The firmware prints a channel as ONE
line of DECIMAL key=value (`chan get <n>`) in exactly the form `chan set` takes (channels.inc.c), so a tool needs the
key NAMES, never the record layout. This module is that tool contract for the host side, used by `provision chans=`
and importable by any configuration tool (no benchctl, no serial: pure functions):

  JSON  a list of channels  [{"slot": 13, "rx": 440000, "tx": 440000, "type": 0, "pwr": 1, "cc": 1, "ts": 0, "call": 1,
        "tg": 9, "enc": 1, "bw": 0, "sq": 0, "ttone": 0, "rtone": 0, "burst": 1, "fh": 1, "name": "DMR ENC"}, ...]
        optionally wrapped as {"channels": [...], "in_use": 13}. `chans_export=1` writes exactly this; an import accepts it,
        or a settings snapshot (bench/snapshots/*.json: decoded records, mapped by from_record()).
  keys  rx tx (kHz) · type 0 DMR 1 FM · pwr = Tx Power index · cc · ts 0 TS1 1 TS2 · call 0 private 1 group · tg · enc 0/1 ·
        bw 0 wide 1 narrow · sq 0 carrier 1 CTC/DCS · ttone rtone = subaudio.h codes · burst 0 Off 1..4 (every 1/2/3/6) ·
        fh the channel's Freq Hop 0 Off 1 On. An older export has no fh: it imports as 1 (On), which is what every
        channel of an FH-on radio meant.
        `band` (Hop Bands) is RETIRED: each channel has its own hop plan, which IS its bands. An older export that
        carries `band` imports with the key dropped (RETIRED below).
KEYS mirrors the firmware's CHK[] table; selftest() reads channels.inc.c and FAILS when they differ (a gated mirror, R-S1).

TWO NUMBERINGS, ONE BOUNDARY: the console numbers channels as the screen does. A channel's NUMBER (the glass, the
console's `chan <n>|get|del|new|list`, every report) is its storage SLOT + 1 (chanrec.h cs_no_of_slot). The JSON's
"slot" and "in_use" stay the storage slot (0..63), which is what the snapshots and older exports already mean, so no
file changes meaning. Tools cross the boundary ONLY through con_no() / slot_of() below.
"""
import os
import re

KEYS = ("rx", "tx", "type", "pwr", "cc", "ts", "call", "tg", "enc", "bw", "sq", "ttone", "rtone", "burst", "fh")
RETIRED = ("band",)     # keys an older export may carry that the firmware no longer has: dropped on import
DEFAULTS = {"fh": 1}    # keys an older export may lack, and the value it means (chanrec.h: bit 5 clear = On)
NAME_MAX = 12                                    # chanrec.h CS_NAME_LEN
LINE_MAX = 95        # the console line (main.c repl char line[96]); a longer `chan set` is REFUSED, so set_cmds() splits

_GET = re.compile(r"^chan (\d+) (.*?) name=(.*)$")


def con_no(slot):
    """A storage slot (0..63) -> the channel's NUMBER, as the screen and the console show it (1..64)."""
    return int(slot) + 1


def slot_of(no):
    """A channel NUMBER from the console (1..64) -> its storage slot (0..63)."""
    return int(no) - 1


def parse_get(line):
    """One `chan get <n>` line -> {"slot": slot_of(n), <every key>: int, "name": str}, or None when it is not exactly that line
    (a missing, unknown, repeated or non-decimal key is refused: a tool must never import a channel it only half read;
    so is channel 0, which only a 0-based firmware prints)."""
    m = _GET.match((line or "").strip())
    if not m or int(m.group(1)) < 1:
        return None
    ch, seen = {"slot": slot_of(m.group(1))}, []
    for tok in m.group(2).split():
        k, eq, v = tok.partition("=")
        if not eq or k not in KEYS or k in seen or not v.isdigit():
            return None
        ch[k] = int(v); seen.append(k)
    if tuple(seen) != KEYS:
        return None
    ch["name"] = m.group(3).rstrip("\r")
    return ch


def keyvals(ch):
    """Every key=value of one channel, in the firmware's order (the text `chan get` prints before name=)."""
    return " ".join("%s=%d" % (k, int(ch[k])) for k in KEYS)


def set_cmds(ch):
    """The `chan set` command(s) for one channel: every key, in the firmware's order (rx before tx, so the split is taken
    from the new receive frequency), packed into as few lines as fit the console's LINE_MAX. One 14-key line is ~103
    characters, and the console refuses a line it cannot hold (a console that silently runs the first 95 characters
    drops burst=1 and answers OK). A configuration tool sends these in order."""
    out, cur = [], "chan set"
    for kv in keyvals(ch).split():
        if len(cur) + 1 + len(kv) > LINE_MAX:
            out.append(cur); cur = "chan set"
        cur += " " + kv
    out.append(cur)
    return out


def same(a, b):
    """1 when two channels agree on every key and the name (the import's read-back check)."""
    return all(int(a[k]) == int(b[k]) for k in KEYS) and (a.get("name") or "") == (b.get("name") or "")


def from_record(slot, r):
    """A decoded channel record (the S0 snapshot's fields: rx_khz tx_khz tg type power cc flags tx_tone rx_tone name) -> a
    channel. The flag bits are chanrec.h's CS_F_* (TS2 0x01, GROUP 0x02, ENC 0x04, NARROW 0x08, SQTONE 0x10, BFH bits 5-7); the
    cc byte is chanrec.h's cc_hb: Colour Code in bits 0-3 (bit 4, the retired Hop Bands, is not a key)."""
    f, bfh, cc_hb = int(r["flags"]), (int(r["flags"]) >> 5) & 7, int(r["cc"])
    return {"slot": int(slot), "rx": r["rx_khz"], "tx": r["tx_khz"] or r["rx_khz"], "type": r["type"], "pwr": r["power"],
            "cc": cc_hb & 0x0F, "ts": 1 if f & 0x01 else 0, "call": 1 if f & 0x02 else 0, "tg": r["tg"],
            "enc": 1 if f & 0x04 else 0, "bw": 1 if f & 0x08 else 0, "sq": 1 if f & 0x10 else 0,
            "ttone": r["tx_tone"], "rtone": r["rx_tone"], "burst": bfh if bfh <= 4 else 0, "fh": 0 if cc_hb & 0x20 else 1,
            "name": r["name"][:NAME_MAX]}


def name_ok(n):
    """A name `chan name` stores exactly: 1..12 printable ASCII, single spaces only, none at either end (the console splits
    the line on spaces and `chan name` re-joins the words with one)."""
    return (isinstance(n, str) and 0 < len(n) <= NAME_MAX and n == n.strip() and "  " not in n
            and all(0x20 <= ord(ch) < 0x7f for ch in n))


def from_json(obj, dmr_id=None):
    """-> (channels sorted by slot, the slot in use or None). obj = an export ({"channels": [...], "in_use": n} or a bare
    list; any radio's: a channel list is portable) or a settings snapshot ({"snapshot": {role: {"rid": {"dmr_id"},
    "chan": {"slots"}, "ch_page"}}}), whose entry is the one with THIS radio's DMR ID (`dmrid`; the snapshot roles are
    not trusted to still name the same radio). Raises ValueError on anything it would not import exactly."""
    if isinstance(obj, list):
        obj = {"channels": obj}
    if "snapshot" in obj:
        role = next((r for r, v in obj["snapshot"].items() if dmr_id is not None and (v.get("rid") or {}).get("dmr_id") == dmr_id),
                    None)
        if role is None:
            raise ValueError("the snapshot has no radio with DMR ID %s (it has %s)" % (dmr_id, ", ".join(
                "%s=%s" % (r, (v.get("rid") or {}).get("dmr_id")) for r, v in obj["snapshot"].items())))
        snap = obj["snapshot"][role]
        chans = [from_record(sl, r) for sl, r in snap["chan"]["slots"].items()]
        page = snap.get("ch_page") or []
        in_use = int(page[2]) if len(page) > 2 else None
    else:
        chans, in_use = [dict(c) for c in obj["channels"]], obj.get("in_use")
    if not chans:
        raise ValueError("no channels (a radio keeps at least one)")
    seen = set()
    for c in chans:
        for k in RETIRED:
            c.pop(k, None)                       # an export from before the key retired
        for k, v in DEFAULTS.items():
            c.setdefault(k, v)                   # an export from before the key existed
        missing = [k for k in ("slot",) + KEYS if k not in c]
        if missing:
            raise ValueError("channel %s lacks %s" % (c.get("slot"), ",".join(missing)))
        if not 0 <= int(c["slot"]) < 64 or int(c["slot"]) in seen:
            raise ValueError("channel %s: slot must be 0..63 and appear once" % c.get("slot"))
        c["slot"] = int(c["slot"]); seen.add(c["slot"])
        if not name_ok(c.get("name")):
            raise ValueError("channel %s: name %r — 1..%d printable chars, single spaces, none at the ends"
                             % (c["slot"], c.get("name"), NAME_MAX))
        if any(not isinstance(c[k], int) or isinstance(c[k], bool) or c[k] < 0 for k in KEYS):
            raise ValueError("channel %s: every key is a non-negative integer" % c["slot"])
    if in_use is not None and int(in_use) not in seen:
        raise ValueError("in_use=%s is not one of the channels" % in_use)
    return sorted(chans, key=lambda c: int(c["slot"])), (int(in_use) if in_use is not None else None)


def to_json(chans, in_use):
    return {"channels": [dict(c) for c in sorted(chans, key=lambda c: int(c["slot"]))], "in_use": in_use}


def selftest():
    bad = 0
    def ck(cond, what):
        nonlocal bad
        print("  %-62s %s" % (what, "ok" if cond else "FAILED")); bad += not cond
    line = ("chan 14 rx=440000 tx=440000 type=0 pwr=1 cc=1 ts=0 call=1 tg=9 enc=1 bw=0 sq=0 ttone=0 rtone=0 burst=1 fh=1 "
            "name=DMR ENC")
    ch = parse_get(line)
    ck(ch is not None and ch["slot"] == 13 and ch["burst"] == 1 and ch["name"] == "DMR ENC",
       "`chan get 14` (the screen's channel 14) parses as slot 13")
    ck(con_no(13) == 14 and slot_of(14) == 13 and con_no(0) == 1, "number = slot + 1, both ways")
    ck(parse_get(line.replace("chan 14 ", "chan 0 ", 1)) is None, "channel 0 (a 0-based firmware) is REFUSED")
    ck(ch is not None and " ".join(c[9:] for c in set_cmds(ch)) == line.split(" ", 2)[2].rsplit(" name=", 1)[0],
       "set_cmds = the get keys, in order")
    big = dict(ch or {}, rx=479995, tx=479995, type=1, pwr=4, cc=15, ts=1, call=1, tg=16776415, enc=1, bw=1, sq=1, ttone=999,
               rtone=999, burst=4, fh=1)
    cmds = set_cmds(big)
    ck(all(len(c) <= LINE_MAX for c in cmds) and len(cmds) >= 2, "every `chan set` fits the %d-char console line, even at the "
       "widest values (%s)" % (LINE_MAX, "/".join(str(len(c)) for c in cmds)))
    ck(cmds[0].startswith("chan set rx=479995 tx=479995 "), "rx and tx go in the FIRST line (the split is taken from the new rx)")
    ck(parse_get(line.replace("cc=1 ", "")) is None, "a line missing a key is REFUSED")
    ck(parse_get(line.replace("cc=1", "cc=x")) is None, "a non-decimal value is REFUSED")
    ck(parse_get(line.replace("cc=1", "zz=1")) is None, "an unknown key is REFUSED")
    ck(parse_get(line.replace("tx=440000 type", "type")) is None, "keys out of the firmware's order are REFUSED")
    # a snapshot's decoded records (one bench radio): slot 13 DMR ENC flags 0x26, slot 11 FM TEST flags 0x0e
    s13 = from_record(13, {"rx_khz": 440000, "tx_khz": 440000, "tg": 9, "type": 0, "power": 1, "cc": 1, "flags": 38,
                           "tx_tone": 0, "rx_tone": 0, "name": "DMR ENC"})
    ck(ch is not None and same(s13, ch), "S0 slot 13 (flags 0x26) = enc + group + burst Every 1")
    s11 = from_record(11, {"rx_khz": 440000, "tx_khz": 440000, "tg": 9, "type": 1, "power": 1, "cc": 1, "flags": 14,
                           "tx_tone": 0, "rx_tone": 0, "name": "FM TEST"})
    ck(s11["type"] == 1 and s11["enc"] == 1 and s11["bw"] == 1 and s11["call"] == 1 and s11["ts"] == 0 and s11["burst"] == 0,
       "S0 slot 11 (flags 0x0e) = FM, enc, narrow, group, TS1")
    ck(not same(s13, dict(s13, ts=1)), "same() sees one key differ")
    # Hop Bands retired: the cc byte's bit 4 is not a key, an export carrying `band` imports without it, and a
    # `chan get` line from a firmware that still prints band= is REFUSED (an unknown key), never half-read
    s16 = from_record(16, dict({"rx_khz": 440000, "tx_khz": 440000, "tg": 9, "type": 0, "power": 1, "flags": 38, "tx_tone": 0,
                                "rx_tone": 0, "name": "BFH U+V"}, cc=0x13))
    ck(s16["cc"] == 3 and "band" not in s16, "a record with cc byte 0x13 = Cc 3 (bit 4, the retired Hop Bands, is no key)")
    cs_old, _ = from_json({"channels": [dict(s13, band=1)]})
    ck("band" not in cs_old[0] and same(cs_old[0], s13), "an older export (with `band`) imports, the key dropped")
    # Freq Hop: the cc byte's bit 5 (clear = On), and an export from before the key existed imports as On
    s17 = from_record(17, dict({"rx_khz": 440000, "tx_khz": 440000, "tg": 9, "type": 0, "power": 1, "flags": 38, "tx_tone": 0,
                                "rx_tone": 0, "name": "NO FH"}, cc=0x21))
    ck(s17["fh"] == 0 and s17["cc"] == 1 and s13["fh"] == 1, "a record with cc byte 0x21 = Cc 1, Freq Hop Off (0x01 = On)")
    cs_nofh, _ = from_json({"channels": [{k: v for k, v in s13.items() if k != "fh"}]})
    ck(cs_nofh[0]["fh"] == 1 and same(cs_nofh[0], s13), "an older export (no `fh`) imports as On")
    ck(parse_get(line.replace(" fh=1 ", " band=0 fh=1 ")) is None,
       "a `chan get` line with band= (older firmware) is REFUSED, not half-read")
    def refused(obj, what):
        try:
            from_json(obj, 16194091); ck(False, what)
        except ValueError:
            ck(True, what)
    refused({"channels": [{"slot": 1}]}, "an incomplete channel is REFUSED")
    refused({"channels": [dict(s13), dict(s13)]}, "a slot given twice is REFUSED")
    refused({"channels": [dict(s13, name="DMR  ENC")]}, "a name the console would re-space is REFUSED")
    refused({"channels": [dict(s13, name="")]}, "an empty name is REFUSED")
    refused({"channels": [dict(s13, cc="1")]}, "a non-integer value is REFUSED")
    refused({"channels": [dict(s13)], "in_use": 4}, "an in_use that is not a channel is REFUSED")
    refused({"channels": []}, "an empty list is REFUSED")
    rec13 = {"rx_khz": 440000, "tx_khz": 440000, "tg": 9, "type": 0, "power": 1, "cc": 1, "flags": 38, "tx_tone": 0,
             "rx_tone": 0, "name": "DMR ENC"}
    snap = {"radios": ["tx", "rx"], "snapshot": {
        "tx": {"rid": {"dmr_id": 16194091}, "ch_page": [0, 2, 13, 0], "chan": {"slots": {"13": rec13}}},
        "rx": {"rid": {"dmr_id": 16530509}, "ch_page": [0, 2, 0, 0], "chan": {"slots": {"0": dict(rec13, name="X")}}}}}
    cs, iu = from_json(snap, 16194091)
    ck(len(cs) == 1 and iu == 13 and same(cs[0], s13), "from_json picks the snapshot entry by THIS radio's DMR ID (slot 13 in use)")
    cs_rx, iu_rx = from_json(snap, 16530509)
    ck(len(cs_rx) == 1 and cs_rx[0]["name"] == "X" and iu_rx == 0, "...and the other radio's entry by its own")
    refused(dict(snap, snapshot={"rx": snap["snapshot"]["rx"]}), "a snapshot without this radio's DMR ID is REFUSED")
    cs2, iu2 = from_json(to_json(cs, iu))
    ck(iu2 == 13 and same(cs2[0], cs[0]), "to_json -> from_json round-trips")
    mainc = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "firmware", "monitor", "main.c")
    if os.path.exists(mainc):
        mm = re.search(r"static void repl\(void\)\s*\{\s*char line\[(\d+)\]", open(mainc, errors="ignore").read())
        ck(mm is not None and int(mm.group(1)) - 1 == LINE_MAX, "LINE_MAX == the firmware's repl line[] - 1 (%s)"
           % (mm.group(1) if mm else "not found"))
    # the gated mirror: KEYS must be the firmware's CHK[] table, in its order (R-S1)
    src = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "firmware", "monitor", "src", "ui", "channels.inc.c")
    if os.path.exists(src):
        m = re.search(r"static const char\s+CHK\[\]\[\d+\]\s*=\s*\{([^}]*)\}", open(src, errors="ignore").read())
        fw = tuple(re.findall(r'"(\w+)"', m.group(1))) if m else ()
        ck(fw == KEYS, "KEYS == the firmware's CHK[] (%s)" % ("same" if fw == KEYS else "firmware %s" % (fw,)))
    else:
        print("  (firmware source not here — the CHK[] mirror check runs in the repo's make)")
    print("_chanconf selftest: %s" % ("PASS" if not bad else "FAILED (%d)" % bad))
    return 1 if bad else 0


if __name__ == "__main__":
    import sys
    sys.exit(selftest() if "--selftest" in sys.argv else 0)
