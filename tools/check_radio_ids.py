#!/usr/bin/env python3
"""check_radio_ids — no bench's radio identity, seed or host in the public tree, and no radio id hardcoded in code.

STANDING ORDER (R-S3): radio identities are never hardcoded in scripts — a variable or command-line option names them.
Everything particular to one bench lives in its SITE FILE (bench/site.example.json is the schema; tools/benchlib.py
reads it), and tools resolve radios through benchlib.tx_id() / rx_id() / ref_id().

WHY THIS EXISTS. A radio declared faulty was physically swapped for another in the SAME bench port. The pair in
benchctl.py was updated and the bench came up green — and a grep then found the retired serial still written as a
literal in twenty-one more live files, including the call primitive every keyed recipe runs through, and a shell script
that pinned a whole by-id path, hardcoding the retired radio and a USB product string in one line. A constant with N
copies fails at the copy nobody remembered, and it fails SILENTLY: benchlib.radio() raises "VOID: radio not connected",
which reads as a hardware problem, not as a stale literal. And a value that names one bench — its radios, its root
seed, its host — has no place in a public tree at all.

WHAT IT CHECKS (three INDEPENDENT rules, so no one of them has to be complete)

  RULE 1 — KNOWN SERIALS IN CODE.  No radio serial or name from a real site file may be used as an identity in
      executable code (Python, shell, C) — exact, no heuristic.

  RULE 2 — SHAPE + CONTEXT IN CODE.  A bare 8-lowercase-hex literal used in a RADIO CONTEXT fails even if no site file
      knows it, so a radio bought tomorrow is covered. Context is classified by BEHAVIOUR, never by a pinned file list:
        * assigned to a name like *SERIAL*, *_ID, *IDS, *RADIO*
        * passed to radio() / Mon() / port_of() / degraded_dev_for() / require_sct()
        * the default of opt("--serial"|"--serials"|"--tx"|"--rx"|"--ref"|"--radio", <lit>)
        * any string that resolves a device (/dev/, by-id, ttyACM)
      Rule 2 is what stops this gate rotting into a blocklist that only knows the past.

  RULE 3 — NOTHING PUBLIC NAMES THE SITE.  No value from a real site file — a radio serial, a radio name, the root seed
      in ANY written form (a hex string of either case or alignment, grouped hex, a C or Python byte list, backslash-x
      escapes, separated pairs, decimal bytes, or raw bytes in a binary), the bench host, or the other host a member radio
      is plugged into (its "remote") — may appear ANYWHERE in the
      public tree: code, comment, docstring, data or file name. The public tree is what the release exports: firmware/,
      crypto-core/, tools/, bench/, docs/, assets/, .github/ and the root pages, without _archive/ trees and
      git-ignored files (a bench's own bench/site.json is ignored, and is a site file). The values are GATHERED AT RUN
      TIME from the real site files present (benchlib.site_files): this gate holds none of them. The example's fake
      values are not a real site's and are never gathered.
      PENDING lists the files whose own clean-up has not landed yet: their findings are counted, not failed, and an
      entry whose file is clean FAILS until it is deleted, so the list only shrinks. A finding anywhere else fails.

In a checkout with no real site file (the public tree), rules 1 and 3 have nothing to gather and say so; in this
repository the maintainers' private site file is REQUIRED. Exit 0 clean, 1 on any violation. `--selftest` proves every
rule fires on its fault, in a scratch tree with a synthetic site, and that the allowances hold.
"""
import ast
import io
import json
import os
import re
import subprocess
import sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fwsrc      # firmware files BY NAME (the layout lives there)
import benchlib   # the site file's one reader: site_files() finds them, parse_site() validates and decodes
import private_ref   # names the private directory, so this file does not

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))   # the repository: tools/ and bench/ sit at its root
REPO = ROOT
PRIVATE = os.path.join(ROOT, private_ref.PRIVATE_DIR)              # present only in the maintainers' repository
SELF = os.path.abspath(__file__)   # rules 1-2 skip this file: its selftest cases are radio-shaped literals by design

# RULE 3: the public tree, as the release exports it (the release export's PUBLIC roots and EXCLUDE patterns).
PUBLIC = ["README.md", "LICENSE", "NOTICE", "THIRD-PARTY.md", "DISCLAIMER.md", "CONTRIBUTING.md", "SECURITY.md",
          "CHANGELOG.md", ".gitignore", ".github", "docs", "firmware", "crypto-core", "tools", "bench", "assets"]
SKIP_PARTS = {"_archive", "__pycache__", ".git"}
SKIP_EXT = (".pyc", ".o")
# Files whose own clean-up is still to land, each with what is left in it. Each is checked: its findings are COUNTED (not
# failed) while it is here, and an entry that has none left FAILS until it is deleted, so the list only shrinks. A new
# file is never pending. "comments": the Python comment pass over tools/ and bench/; "the lab dir in code": a
# `~/<lab dir>` path that should come from benchctl.HOME / benchlib.lab_dir(). A directory entry ends in "/".
PENDING = {
}


# ── the site's values ─────────────────────────────────────────────────────────────────────────────────────────────
def gather(paths=None):
    """The real site values -> {"serials", "names", "seeds", "hosts", "files"}, read from each real site file present
    (or `paths`) through benchlib.parse_site. Never printed: a finding carries a class and a position only."""
    paths = benchlib.site_files(example=False) if paths is None else paths
    out = {"serials": set(), "names": set(), "seeds": [], "hosts": set(), "files": list(paths)}
    for p in paths:
        with io.open(p, encoding="utf-8") as f:
            s = benchlib.parse_site(json.load(f), p)
        out["serials"] |= set(s["radios"].values()) | set(s["gain"]) | set(s["link_apc"]) | set(s["link_apc_span"])
        out["names"] |= {n.upper() for n in s["radios"]}
        seed = bytes.fromhex(s["seed"])
        if seed not in out["seeds"] and seed != bytes(32):
            out["seeds"].append(seed)
        out["hosts"].add(s["lab_host"].lower())
        out["hosts"] |= {r["host"].lower() for r in s["remote"].values()}
    return out


def known_serials(site=None):
    """Rules 1-2: the serials AND friendly names of the real site files (a name is as much an identity as a serial)."""
    site = gather() if site is None else site
    return {s.lower() for s in site["serials"]} | {n.upper() for n in site["names"]}


# ── rules 1 and 2: identities in code ─────────────────────────────────────────────────────────────────────────────
HEX8 = re.compile(r"^[0-9a-f]{8}$")
NAME = re.compile(r"^R-[0-9a-z]{4}$", re.I)   # friendly bench names, e.g. R-1A2B
CTX_NAME = re.compile(r"(SERIAL|RADIO|_IDS?$|^IDS?$|_SER$|^SER$)", re.I)
CTX_CALL = {"radio", "Mon", "port_of", "degraded_dev_for", "require_sct"}
CTX_OPT = {"--serial", "--serials", "--tx", "--rx", "--ref", "--radio"}
# A string that RESOLVES a device is an identity use however it is spelled: a by-id path, where the serial is a
# substring of a path rather than a value of its own.
DEVPATH = re.compile(r"/dev/|by-id|ttyACM")


def _is_known(t, known):
    return t.lower() in known or t.upper() in known


def _docstring_nodes(tree):
    """Every Constant node that is a docstring (rule 3 covers what they may say)."""
    out = set()
    for node in ast.walk(tree):
        if isinstance(node, (ast.Module, ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
            body = getattr(node, "body", None)
            if body and isinstance(body[0], ast.Expr) and isinstance(body[0].value, ast.Constant) \
                    and isinstance(body[0].value.value, str):
                out.add(id(body[0].value))
    return out


def _contexts(tree):
    """Map id(Constant node) -> why it looks like a radio id (or None)."""
    why = {}

    def mark(node, reason):
        for sub in ast.walk(node):
            if isinstance(sub, ast.Constant) and isinstance(sub.value, str):
                why.setdefault(id(sub), reason)

    for node in ast.walk(tree):
        if isinstance(node, ast.Assign):
            names = []
            for t in node.targets:
                if isinstance(t, ast.Name):
                    names.append(t.id)
                elif isinstance(t, ast.Tuple):
                    names += [e.id for e in t.elts if isinstance(e, ast.Name)]
            if any(CTX_NAME.search(n) for n in names):
                mark(node.value, "assigned to %s" % ",".join(names))
        if isinstance(node, ast.Call):
            fn = node.func
            name = fn.id if isinstance(fn, ast.Name) else (fn.attr if isinstance(fn, ast.Attribute) else "")
            if name in CTX_CALL:
                for a in node.args:
                    mark(a, "passed to %s()" % name)
            if name == "opt" and node.args:
                first = node.args[0]
                if isinstance(first, ast.Constant) and first.value in CTX_OPT:
                    for a in node.args[1:]:
                        mark(a, "default of opt(%r)" % first.value)
    return why


def scan_py(path, known):
    bad = []
    try:
        src = open(path, encoding="utf-8", errors="replace").read()
        tree = ast.parse(src)
    except Exception:
        return bad
    docs = _docstring_nodes(tree)
    ctx = _contexts(tree)
    for node in ast.walk(tree):
        if not (isinstance(node, ast.Constant) and isinstance(node.value, str)) or id(node) in docs:
            continue
        val = node.value
        toks = [t.strip() for t in re.split(r"[,\s]+", val) if t.strip()]
        # An IDENTITY use — the string IS the radio, or is used to reach one. Prose in a runtime string is rule 3's.
        identity = (all(HEX8.match(t) or NAME.match(t) for t in toks) if toks else False) \
            or id(node) in ctx or bool(DEVPATH.search(val))
        for t in toks:
            if _is_known(t, known) and identity:
                bad.append((path, node.lineno, "RULE 1: known bench serial in code"))
            elif HEX8.match(t) and id(node) in ctx:
                bad.append((path, node.lineno, "RULE 2: hex id %s" % ctx[id(node)]))
        if identity and DEVPATH.search(val):
            low = val.lower()
            for s_ in known:                      # serial embedded in a device path
                if s_.lower() in low and not any(_is_known(t, {s_}) for t in toks):
                    bad.append((path, node.lineno, "RULE 1: known bench serial in a device path"))
    return bad


def _strip_c_comments(src):
    src = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), src, flags=re.S)
    return re.sub(r"//[^\n]*", "", src)


def scan_text(path, known, kind):
    """Shell / C: strip comments, then any known serial left is executable."""
    bad = []
    try:
        src = open(path, encoding="utf-8", errors="replace").read()
    except Exception:
        return bad
    if kind == "c":
        src = _strip_c_comments(src)
    else:
        src = re.sub(r"(?m)^\s*#[^\n]*", "", src)
    for i, line in enumerate(src.splitlines(), 1):
        low = line.lower()
        if any(s.lower() in low for s in known):
            bad.append((path, i, "RULE 1: known bench serial in %s code" % kind))
    return bad


def walk(known):
    bad = []
    targets = [(PRIVATE, (".py", ".sh")),
               (os.path.join(REPO, "tools"), (".py", ".sh")),
               (os.path.join(REPO, "bench"), (".py", ".sh")),
               (fwsrc.FIRMWARE, (".c", ".h", ".py"))]
    for base, exts in targets:
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d != "_archive" and not d.startswith(".")]
            for fn in filenames:
                if not fn.endswith(exts):
                    continue
                p = os.path.join(dirpath, fn)
                if os.path.abspath(p) == SELF:
                    continue
                if fn.endswith(".py"):
                    bad += scan_py(p, known)
                elif fn.endswith(".sh"):
                    bad += scan_text(p, known, "shell")
                else:
                    bad += scan_text(p, known, "c")
    return bad


# ── rule 3: the site's values anywhere public ─────────────────────────────────────────────────────────────────────
_TOKENS = [(re.compile(r"(?i)0x([0-9a-f]{1,2})u?(?![0-9a-z])"), 16),          # C / Python byte lists: 0xbb, 0xbbu
           (re.compile(r"(?i)\\x([0-9a-f]{2})"), 16),                          # \x escapes
           (re.compile(r"(?i)(?<![0-9a-z])([0-9a-f]{2})(?![0-9a-z])"), 16),   # separated pairs: "bb bb", "bb:bb"
           (re.compile(r"(?<![0-9A-Za-z.])(\d{1,3})(?![0-9A-Za-z.])"), 10)]   # decimal lists: [187, 187, ...]
_HEXRUN = re.compile(r"(?i)[0-9a-f]{2,}(?:[ \t:_-]?[0-9a-f]{2,})+")             # a hex string, plain or grouped


def seed_positions(text, seeds):
    """Offsets in `text` where any seed is written, in any of the forms rule 3 names (the value is never kept)."""
    hits = set()
    for rx, base in _TOKENS:
        ms = [m for m in rx.finditer(text) if int(m.group(1), base) < 256]
        vals = bytes(int(m.group(1), base) for m in ms)
        for seed in seeds:
            k = vals.find(seed)
            while k >= 0:
                hits.add(ms[k].start())
                k = vals.find(seed, k + 1)
    for m in _HEXRUN.finditer(text):
        body = re.sub(r"[ \t:_-]", "", m.group(0))
        if len(body) < 64:
            continue
        for off in (0, 1):
            b = body[off:]
            raw = bytes.fromhex(b[:len(b) // 2 * 2])
            if any(seed in raw for seed in seeds):
                hits.add(m.start())
    return hits


def _patterns(site):
    w = lambda xs: re.compile(r"(?i)(?<![0-9a-z])(?:%s)(?![0-9a-z])" % "|".join(re.escape(x) for x in sorted(xs))) if xs else None
    return {"radio serial": w(site["serials"]),
            "radio name": re.compile(r"(?i)\b(?:%s)\b" % "|".join(re.escape(n) for n in sorted(site["names"])))
            if site["names"] else None,
            "bench host": w(site["hosts"])}


def public_files(root):
    """-> [relative path]: the public tree's files as the release exports them, plus new files not yet committed
    (tracked + untracked, git-ignored left out; a tree without git is walked)."""
    try:
        r = subprocess.run(["git", "-C", root, "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--"] + PUBLIC,
                           capture_output=True, check=True)
        files = sorted(set(f for f in r.stdout.decode("utf-8", "replace").split("\0") if f))
    except (OSError, subprocess.CalledProcessError):
        files = []
        for top in PUBLIC:
            p = os.path.join(root, top)
            if os.path.isfile(p):
                files.append(top)
            for dp, dn, fn in os.walk(p):
                dn[:] = [d for d in dn if d not in SKIP_PARTS]
                files += [os.path.relpath(os.path.join(dp, f), root) for f in fn]
    return [f for f in files if not (set(f.split("/")) & SKIP_PARTS) and not f.endswith(SKIP_EXT)
            and os.path.isfile(os.path.join(root, f))]


def scan_public(root, site, files=None):
    """RULE 3 -> [(relpath, line, class)] for every site value found in the public tree (never the value itself)."""
    pats = _patterns(site)
    hits = []
    for rel in (public_files(root) if files is None else files):
        for cls, rx in pats.items():
            if rx is not None and rx.search(rel):
                hits.append((rel, 0, "%s in the FILE NAME" % cls))
        try:
            raw = open(os.path.join(root, rel), "rb").read()
        except OSError:
            continue
        text = raw.decode("utf-8", "ignore")
        for cls, rx in pats.items():
            if rx is not None:
                hits += [(rel, text.count("\n", 0, m.start()) + 1, cls) for m in rx.finditer(text)]
        if site["seeds"]:
            hits += [(rel, text.count("\n", 0, k) + 1, "bench seed") for k in seed_positions(text, site["seeds"])]
            for seed in site["seeds"]:
                k = raw.find(seed)
                while k >= 0:
                    hits.append((rel, raw.count(b"\n", 0, k) + 1, "bench seed (raw bytes)"))
                    k = raw.find(seed, k + 1)
    return sorted(set(hits))


def _pending_key(rel, pending):
    """The PENDING entry a file falls under (its own path, else the longest directory entry), or None."""
    if rel in pending:
        return rel
    dirs = [k for k in pending if k.endswith("/") and rel.startswith(k)]
    return max(dirs, key=len) if dirs else None


def rule3(root, site, pending=PENDING, files=None):
    """-> (failures [(rel, line, class)], pending counts {entry: findings}, stale entries [entry]). With no real site
    value gathered (a checkout without a site file) there is nothing to look for: no finding, and no entry is stale."""
    if not (site["serials"] or site["names"] or site["seeds"] or site["hosts"]):
        return [], {}, []
    fails, counts = [], {k: 0 for k in pending}
    for rel, ln, cls in scan_public(root, site, files):
        k = _pending_key(rel, pending)
        if k is None:
            fails.append((rel, ln, cls))
        else:
            counts[k] += 1
    stale = [k for k, n in counts.items() if n == 0]
    return fails, counts, stale


# ── selftest ──────────────────────────────────────────────────────────────────────────────────────────────────────
def selftest():
    import tempfile
    bad = 0

    def check(label, ok):
        nonlocal bad
        bad += not ok
        print("  %-66s %s" % (label, "ok" if ok else "*** WRONG"))

    # rules 1-2 on synthetic identities (never a real bench's)
    known = {"0a1b2c3d", "4e5f6a7b", "R-2C3D", "R-6A7B"}
    cases = [
        ('tx = Mon(B.radio("0a1b2c3d"))\n', "py", True, "RULE 1 call primitive"),
        ('S = opt("--serial", "4e5f6a7b")\n', "py", True, "RULE 1 opt default"),
        ('TX_SERIAL = "9c8d7e6f"\n', "py", True, "RULE 2 unknown id, SERIAL name"),
        ('x = Mon(B.radio("9c8d7e6f"))\n', "py", True, "RULE 2 unknown id, radio() call"),
        ('s = opt("--serials", "9c8d7e6f,8b7a6f5e")\n', "py", True, "RULE 2 comma list"),
        ('tx = Mon(B.radio(B.tx_id()))\n', "py", False, "resolved accessor CLEAN"),
        ('STAMP = "1234abcd"\n', "py", False, "build stamp, no radio context, CLEAN"),
        ('mon_client.py /dev/serial/by-id/usb_0a1b2c3d-if00\n', "sh", True, "RULE 1 shell"),
        ('# a comment: rules 1-2 read code only\n', "sh", False, "shell comment, no identity"),
        ('char *s = "0a1b2c3d";\n', "c", True, "RULE 1 C code"),
        ('/* measured on 0a1b2c3d */\nint x;\n', "c", False, "C comment: rules 1-2 read code only (rule 3 reads it)"),
        ('P = "/dev/serial/by-id/usb-CICADA_Monitor_0A1B2C3D-if00"\n', "py", True, "RULE 1 serial in a device path (upper case)"),
        ('S = "4e5f6a7b"\n', "py", True, "RULE 1 bare serial literal"),
        ('S = opt("--serial", "R-6a7b")\n', "py", True, "RULE 1 friendly NAME in code (any case)"),
        ('S = "0a1b2c3d,4e5f6a7b"\n', "py", True, "RULE 1 serial list literal"),
    ]
    for src, kind, must_fail, label in cases:
        with tempfile.NamedTemporaryFile("w", suffix="." + ("py" if kind == "py" else kind), delete=False) as f:
            f.write(src)
            p = f.name
        got = bool(scan_py(p, known) if kind == "py" else scan_text(p, known, kind))
        os.unlink(p)
        check("%s -> %s" % (label, "violation" if must_fail else "clean"), got == must_fail)

    # rule 3: a scratch repository with a synthetic site file
    seed = bytes(range(0x40, 0x60))
    with tempfile.TemporaryDirectory() as d:
        ex = json.load(open(benchlib.SITE_EXAMPLE, encoding="utf-8"))
        real = json.loads(json.dumps(ex))
        real.update(seed=seed.hex(), lab={"host": "testbench-7", "dir": "~/tb7"},
                    radios={"R-2C3D": "0a1b2c3d", "R-6A7B": "4e5f6a7b"}, roles={"tx": "0a1b2c3d", "rx": "4e5f6a7b"},
                    members=[{"radio": "R-2C3D"}, {"radio": "R-6A7B", "remote": {"host": "testpi-9"}}],
                    gain={"0a1b2c3d": ["16", "20"]},
                    link_apc={"khz": 440000, "tol_khz": 1000, "levels": {"4e5f6a7b": "0x30"}, "spans": {}})
        sp = os.path.join(d, "site.json")
        json.dump(real, open(sp, "w"))
        site = gather([sp])
        check("gather() reads every kind from the site file",
              site["serials"] == {"0a1b2c3d", "4e5f6a7b"} and site["names"] == {"R-2C3D", "R-6A7B"}
              and site["seeds"] == [seed] and site["hosts"] == {"testbench-7", "testpi-9"})
        check("gather() never takes the example's placeholder seed", gather([benchlib.SITE_EXAMPLE])["seeds"] == [])
        check("known_serials() = serials + names", known_serials(site) == {"0a1b2c3d", "4e5f6a7b", "R-2C3D", "R-6A7B"})
        pub = os.path.join(d, "repo")
        os.makedirs(os.path.join(pub, "docs"))
        os.makedirs(os.path.join(pub, "tools", "_archive"))
        os.makedirs(os.path.join(pub, private_ref.PRIVATE_DIR))
        clean = "# a clean page\nThe transmitter (tx_id()) keys; R-1A2B is an example name; 0x2c is a level.\n"
        plants = {
            "a serial in a comment": "# measured on 0a1b2c3d\n",
            "a serial in upper case": "the receiver 4E5F6A7B\n",
            "a radio name in prose": "swapped R-6a7b for another\n",
            "the seed as a hex string": 'SEED = "%s"\n' % seed.hex(),
            "the seed in upper case, odd alignment": 'x = "f%s"\n' % seed.hex().upper(),
            "the seed as grouped hex": "seed %s\n" % " ".join(seed.hex()[i:i + 8] for i in range(0, 64, 8)),
            "the seed as a C byte list": "uint8_t k[] = {%s};\n" % ", ".join("0x%02x" % b for b in seed),
            "the seed as escapes": 'k = b"%s"\n' % "".join("\\x%02x" % b for b in seed),
            "the seed as decimal bytes": "k = bytes([%s])\n" % ", ".join(str(b) for b in seed),
            "the bench host": "ssh testbench-7 'ls'\n",
            "the bench host in a path": "scp x TESTBENCH-7:~/tb7/\n",
            "a member's remote host": "ssh testpi-9 'ls'\n",
        }
        misses = {
            "31 bytes of the seed": "k = [%s]\n" % ", ".join("0x%02x" % b for b in seed[:31]),
            "the example's fake values": open(benchlib.SITE_EXAMPLE, encoding="utf-8").read(),
            "a longer hex word holding a serial": "commit 90a1b2c3d1\n",
            "a host name inside a longer word": "testbench-71 and xtestbench-7\n",
        }

        def run(files_text, pending=None, raw=None):
            for top in ("docs", "tools"):
                for f in os.listdir(os.path.join(pub, top)):
                    p = os.path.join(pub, top, f)
                    if os.path.isfile(p):
                        os.remove(p)
            for rel, txt in files_text.items():
                io.open(os.path.join(pub, rel), "w", encoding="utf-8").write(txt)
            if raw:
                open(os.path.join(pub, "docs", "blob.bin"), "wb").write(raw)
            return rule3(pub, site, pending or {})

        f0, _, _ = run({"docs/page.md": clean})
        check("RULE 3 a clean public tree passes", not f0)
        for label, txt in plants.items():
            f1, _, _ = run({"docs/page.md": clean + txt})
            check("RULE 3 %s -> caught" % label, bool(f1) and all(r == "docs/page.md" for r, _, _ in f1))
        f2, _, _ = run({"docs/page.md": clean}, raw=b"\x7fELF\x00" + seed + b"\x00")
        check("RULE 3 the seed as raw bytes in a binary -> caught", any(c == "bench seed (raw bytes)" for _, _, c in f2))
        f3, _, _ = run({"docs/run_0a1b2c3d.log": "x\n"})
        check("RULE 3 a serial in a FILE NAME -> caught", any("FILE NAME" in c for _, _, c in f3))
        for label, txt in misses.items():
            f4, _, _ = run({"docs/page.md": txt})
            check("RULE 3 %s -> not flagged" % label, not f4)
        io.open(os.path.join(pub, "tools", "_archive", "old.py"), "w").write("# 0a1b2c3d\n")
        io.open(os.path.join(pub, private_ref.PRIVATE_DIR, "notes.md"), "w").write("0a1b2c3d R-2C3D\n")
        f5, _, _ = run({"docs/page.md": clean})
        check("RULE 3 _archive/ and the private tree are not public", not f5)
        f6, cnt, stale = run({"docs/page.md": clean, "tools/x.py": "# on R-2C3D\n"}, pending={"tools/x.py": "pass"})
        check("RULE 3 a PENDING file's finding is counted, not failed", not f6 and cnt == {"tools/x.py": 1} and not stale)
        f7, _, stale = run({"docs/page.md": clean, "tools/x.py": "# clean now\n"}, pending={"tools/x.py": "pass"})
        check("RULE 3 a PENDING entry with nothing left is STALE (fails)", stale == ["tools/x.py"])
        f8, cnt, _ = run({"docs/page.md": "# R-2C3D\n", "tools/x.py": "# R-2C3D\n"}, pending={"tools/": "pass"})
        check("RULE 3 PENDING covers only its own files", [r for r, _, _ in f8] == ["docs/page.md"] and cnt == {"tools/": 1})
        n = len(public_files(pub))
        check("public_files() walks a tree without git (%d files)" % n, n >= 1)
        none = {"serials": set(), "names": set(), "seeds": [], "hosts": set(), "files": []}
        f9, cnt9, stale9 = rule3(pub, none, {"tools/x.py": "pass"})
        check("RULE 3 with no real site file: nothing gathered, nothing failed or stale", not f9 and not cnt9 and not stale9)
    # the real repository: the private site must be found here, and every value kind gathered from it
    if os.path.isdir(PRIVATE):
        s = gather()
        check("this repository's real site file is gathered (%d file(s))" % len(s["files"]),
              bool(s["files"]) and bool(s["serials"]) and bool(s["names"]) and bool(s["seeds"]) and bool(s["hosts"]))
    print("check_radio_ids selftest: %s" % ("PASSED" if not bad else "FAILED (%d)" % bad))
    return 1 if bad else 0


def main():
    if "--selftest" in sys.argv:
        return selftest()
    try:
        site = gather()
    except benchlib.SiteError as e:
        print("check_radio_ids: FAIL — a site file does not load: %s" % e)
        return 1
    if not site["files"]:
        if os.path.isdir(PRIVATE):
            print("check_radio_ids: FAIL — no real bench site file found (looked: %s); this repository's private one is "
                  "REQUIRED here" % ", ".join(os.path.relpath(p, ROOT) for p in benchlib.site_candidates()))
            return 1
        print("check_radio_ids: NOTE — no real bench site file in this checkout: rules 1 and 3 have no values to look for "
              "(rule 2 still runs)")
    known = known_serials(site)
    bad = walk(known)
    fails, counts, stale = rule3(ROOT, site)
    for p, ln, why in sorted(bad):
        print("  %s:%d  (%s)" % (os.path.relpath(p, REPO), ln, why))
    for rel, ln, cls in fails:
        print("  %s:%d  RULE 3: %s in the public tree" % (rel, ln, cls))
    for k in stale:
        print("  RULE 3: PENDING entry %r has no finding left — delete it from PENDING in tools/check_radio_ids.py" % k)
    pend = sum(counts.values())
    if bad or fails or stale:
        print("check_radio_ids: FAIL — %d hardcoded radio id(s) in code, %d site value(s) in the public tree, %d stale "
              "PENDING entr%s" % (len(bad), len(fails), len(stale), "y" if len(stale) == 1 else "ies"))
        print("  Radio identity is RESOLVED, never written: benchlib.tx_id() / rx_id() / ref_id(); override per run with")
        print("  DMR_TX_ID / DMR_RX_ID / DMR_REF_ID, or <lab dir>/radios.json on the bench host. A bench's serials, names,")
        print("  seed and host live in its site file only (bench/site.example.json is the schema).")
        return 1
    print("check_radio_ids: OK — %d site file(s), %d identities known: none hardcoded in code; none in the public tree "
          "outside PENDING (%d finding(s) pending in %d entr%s)" % (len(site["files"]), len(known), pend, len(counts),
                                                                   "y" if len(counts) == 1 else "ies"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
