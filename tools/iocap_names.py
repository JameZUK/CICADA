"""iocap_names.py — the SINGLE ACCESSOR for iocap capture semantics.

ONE external constant, no per-tool lookup tables (R-S1). This module holds NO lookup data of its own — every name comes
from `capture_legend.json` (the single source of truth), and every tool (iocap_decode --names, iodiff, canon_extract,
...) imports THIS module instead of keeping its own table. Edit the JSON, never the tools.

Two confidence tiers (kept honest — the never-guess rule):
  proven    -> rendered plain:  [MODE_CTRL =enc-DMR-TX]
  inferred  -> rendered marked: [?~2pt-mod-route]        (a guess, shown only because it is labelled one)
No entry -> left RAW (no annotation). AT1846S regs (RF-WR/RF-RD) and SCT/HPI fields (HPI-TX/HPI-RX) are
SEPARATE namespaces.

Usage:  import iocap_names; iocap_names.annotate("RF-WR", "reg 30 = 4096")  -> "  [MODE_CTRL =enc-DMR-TX]"
CLI:    iocap_names.py --dump    (print the legend)   |   --regen TABLE   (refresh the vendor SCT fields from the vendor's
        command table TABLE, a text file that is not distributed, preserving the RE/curated entries)
"""
import os
import re as _re
import json
import sys

_HERE = os.path.dirname(os.path.abspath(__file__))
_LEGEND_CANDIDATES = [
    os.path.join(_HERE, "capture_legend.json"),      # beside this file, in a checkout and on the bench host alike
]
VENDOR_SRC = "vendor command table"                  # the `src` of every entry --regen derives (and may overwrite)


def _legend_path():
    return next((p for p in _LEGEND_CANDIDATES if os.path.exists(p)), None)


def _load():
    p = _legend_path()
    if not p:
        sys.stderr.write("iocap_names: WARNING — capture_legend.json not found; names disabled.\n")
        return {}
    return json.load(open(p))


_L = _load()
_SCT = _L.get("sct_fields", {})
_AT = _L.get("at1846s_regs", {})
_RANGES = _L.get("at1846s_ranges", [])
_VALS = _L.get("rf_values", {})


def _tag(name, proven):
    return "[%s]" % name if proven else "[?~%s]" % name


def sct_field(fid):
    """(annotation, proven) for an HPI/SCT field id, or (None, False)."""
    e = _SCT.get("0x%02x" % fid)
    if not e:
        return None, False
    return _tag(e["name"], e.get("conf") == "proven"), e.get("conf") == "proven"


def ack_code(code):
    """SCT 0x17 ACK_MESSAGE failure code -> (name, is_benign). Legend-backed; NEVER hardcode this table.

    `benign` is the load-bearing part: per CT3258 Table 1-20 the codes 0x00 (ok), 0x01 (reset-ready) and
    0x0a (far-end send complete) are NOT failures — the spec says of the latter outright that it "does
    not indicate an error condition". Any caller that treats "nonzero errcode" as a NAK cries wolf on
    every `sct boot 0`. Unknown codes degrade gracefully: reported, and NOT claimed benign."""
    e = (_load().get("sct_ack_codes") or {}).get("0x%02x" % (code & 0xFF))
    if not e:
        return ("reserved/unknown code 0x%02x" % (code & 0xFF), False)
    return (e.get("name", "?"), bool(e.get("benign", False)))


def sct_type(t):
    """SCT HPI packet TYPE byte -> (name, note), or (None, None) if unknown. Legend-backed.

    The type is NOT decoration: it selects what the SCT does with the same field id. 0x23 turns a
    field write into a READ, and 0x40 turns field 0 into an AIC3204 register write. A capture that
    reports the field without the type is ambiguous."""
    e = (_load().get("sct_types") or {}).get("0x%02x" % (t & 0xFF))
    if not e:
        return (None, None)
    return (e.get("name"), e.get("note"))


def field_len(fid):
    """Stock's ON-WIRE length for an SCT field (field id + payload), or None if the field is unknown.

    This is what sct_hpi_frame_build uses to decide how many payload bytes to copy, so a packet whose
    byte count disagrees with it is malformed at the source. Returns the BASE length: the fields in
    sct_field_len["_dynamic"] get a runtime adjust on top (notably 0x43 CHAN_D, whose real payload is
    2 + payload[1]). QUERY/relay types (bit 0x20) bypass the table entirely - see "_query_types"."""
    e = (_load().get("sct_field_len") or {}).get("0x%02x" % (fid & 0xFF))
    return e if isinstance(e, int) else None


def field_len_is_dynamic(fid):
    """True if this field's on-wire length is adjusted at runtime, so field_len() is only a floor."""
    return ("0x%02x" % (fid & 0xFF)) in ((_load().get("sct_field_len") or {}).get("_dynamic") or {})


def rf_reg(reg, val=None):
    """Annotation for an AT1846S register (+ optional value decode), or None. The whole tag is marked
    inferred if ANY of its parts (name or value) is inferred."""
    parts, proven = [], True
    e = _AT.get("0x%02x" % reg)
    if e:
        parts.append(e["name"]); proven &= (e.get("conf") == "proven")
    else:
        for r in _RANGES:
            if int(r["lo"], 16) <= reg <= int(r["hi"], 16):
                parts.append(r["name"]); proven &= (r.get("conf") == "proven"); break
    if val is not None:
        ve = _VALS.get("0x%02x" % reg, {}).get("0x%04x" % val)
        if ve:
            parts.append("=" + ve["name"]); proven &= (ve.get("conf") == "proven")
    if not parts:
        return None
    return _tag(" ".join(parts), proven)


def is_tx_on(val):
    """Is this AT1846S reg30 value a tx_on (transmitter keyed)? Legend-driven, so it covers BOTH
    plain-DMR (0x4046, bit6 set) AND encrypted-DMR (0x4096, bit6 CLEAR). Note: the bit6-only test misses the encrypted
    key (a trap several tools have fallen into); this is the ONE place every tool should ask. Falls back to bit6 only if
    the legend is unavailable."""
    a = rf_reg(0x30, val)
    if a is not None:
        return "tx_on" in a
    return bool(val & 0x40)


def annotate(bus, detail):
    """A ' [NAME]' suffix for a decoded event line, or '' if nothing is known. Additive; never alters
    the raw detail. bus in {RF-WR, RF-RD, HPI-TX, HPI-RX}."""
    if bus in ("RF-WR", "RF-RD"):
        m = _re.search(r"reg ([0-9a-f]{2})(?:\s*(?:=|->)\s*([0-9a-f]{4}))?", detail)
        if not m:
            return ""
        a = rf_reg(int(m.group(1), 16), int(m.group(2), 16) if m.group(2) else None)
        return "  " + a if a else ""
    if bus in ("HPI-TX", "HPI-RX"):
        m = _re.search(r"field=([0-9a-f]{2})", detail)
        if not m:
            return ""
        a, _ = sct_field(int(m.group(1), 16))
        return "  " + a if a else ""
    return ""


def _regen(doc):
    """Re-derive the vendor SCT fields from the command table `doc` and write them back into the legend JSON,
    PRESERVING every RE/curated entry (anything whose src is not VENDOR_SRC). The JSON stays the single source of
    truth; this only refreshes the auto-derived part."""
    import collections
    path = _legend_path()
    if not doc or not os.path.exists(doc) or not path:
        sys.exit("regen: need both the vendor command table (iocap_names.py --regen TABLE) and capture_legend.json")
    by = collections.OrderedDict()
    for ln in open(doc, errors="replace"):
        t = ln.split()
        if len(t) < 7 or t[1] != "61":
            continue
        try:
            fid = int(t[5], 16)
        except ValueError:
            continue
        by.setdefault(fid, []).append(_re.sub(r"^READ_", "", t[0]))

    def stem(names):
        ps = [n.split("_") for n in names]; s = ps[0]
        for p in ps[1:]:
            i = 0
            while i < len(s) and i < len(p) and s[i] == p[i]:
                i += 1
            s = s[:i]
        return "_".join(s) if s else sorted(names, key=len)[0]

    legend = json.load(open(path))
    sct = legend.get("sct_fields", {})
    vendor_src = VENDOR_SRC
    kept = {k: v for k, v in sct.items()                                 # preserve RE/curated (and the _rw_doc note)
            if not isinstance(v, dict) or v.get("src") != vendor_src}
    for fid in sorted(by):
        key = "0x%02x" % fid
        if key in kept:                                                   # RE overrides vendor
            continue
        new = {"name": stem(by[fid]), "conf": "proven", "src": vendor_src}
        if "rw" in sct.get(key, {}):                                      # the read/write code (CT3258 Table 1-5)
            new["rw"] = sct[key]["rw"]                                    #   is not in the vendor txt: carry it across
        sct[key] = new
    legend["sct_fields"] = sct
    with open(path, "w") as f:   # the committed layout (literal UTF-8, 2-space indent, final newline): a regen of
        json.dump(legend, f, indent=2, ensure_ascii=False)   # unchanged sources leaves the file byte-identical
        f.write("\n")
    print("regen: %d vendor SCT fields refreshed; %d RE/curated entries preserved" % (len(by), len(kept)))


if __name__ == "__main__":
    if "--regen" in sys.argv:
        i = sys.argv.index("--regen")
        _regen(sys.argv[i + 1] if i + 1 < len(sys.argv) else None)
    else:
        print("legend: %s" % (_legend_path() or "NOT FOUND"))
        print("SCT/HPI fields (%d):" % len(_SCT))
        for k in sorted(k for k in _SCT if not k.startswith("_")):     # a "_" key is a note, not a field
            a, _ = sct_field(int(k, 16)); print("  %s %s  (%s)" % (k, a, _SCT[k].get("src", "")))
        print("AT1846S registers (%d) + ranges:" % len(_AT))
        for k in sorted(_AT):
            print("  %s %s  (%s)" % (k, rf_reg(int(k, 16)), _AT[k].get("src", "")))
        for r in _RANGES:
            print("  %s-%s %s" % (r["lo"], r["hi"], rf_reg(int(r["lo"], 16))))
        print("value decodes:")
        for reg, vv in sorted(_VALS.items()):
            for val in sorted(vv):
                print("  reg %s = %s %s" % (reg[2:], val[2:], rf_reg(int(reg, 16), int(val, 16))))
        assert len(_SCT) >= 20, "legend looks unpopulated (%d SCT fields) — is capture_legend.json present?" % len(_SCT)
        print("\nself-check OK — %d SCT fields, %d AT1846S regs loaded from the single legend" % (len(_SCT), len(_AT)))
