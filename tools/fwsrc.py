"""fwsrc.py — find a firmware file BY NAME, wherever the folder layout puts it. The one place that knows the firmware tree's
layout: every gate and host tool asks here instead of joining a name onto a directory, so moving a unit between folders
cannot leave a gate reading a file that is no longer there.

  fwsrc.ROOT / FIRMWARE / MON / BLINK / CRYPTO   the repository, the firmware tree, the application (Makefile, main.c),
                         the proof-of-life image (shared startup + linker files), the crypto library
  fwsrc.path(name)       the ONE file whose path ends in `name` ("rf.inc.c", "testdata/cal/a.bin"); MON/<name> if none
                         (a build output, or a file a selftest is about to create); ValueError if two
  fwsrc.glob(pattern)    every file under the tree matching a basename pattern ("*.inc.c", "*.h"), sorted
  fwsrc.exists(name)     whether `name` resolves to exactly one file
  fwsrc.names()          every file's BASENAME (they are unique across the tree), sorted — what os.listdir(MON) gave when the
                         tree was flat
  fwsrc.incdirs()        every folder holding a .c or .h, sorted — the -I list a host compile of the units needs (the
                         Makefile's SRCINC + tests/), so a gate's compile finds a header BY NAME in the tree it judges
The search covers MON itself and its src/, tests/ and tools/ subtrees; build outputs (monitor.elf, monitor.bin, monitor.map)
live in MON and are found there. Each call takes an optional `root`: the same search under another directory — a gate whose
check(root) is also run on a scratch copy of the tree (its selftest) asks fwsrc.path(name, root) for either one."""
import fnmatch, os, time

_HERE = os.path.dirname(os.path.abspath(__file__))


def _root(start):
    """The repository root: the nearest directory above `start` that holds crypto-core/ and a firmware application."""
    d = start
    while True:
        for fw in ("firmware", "firmware-src"):
            if os.path.isdir(os.path.join(d, "crypto-core")) and os.path.isfile(os.path.join(d, fw, "monitor", "main.c")):
                return d, os.path.join(d, fw)
        up = os.path.dirname(d)
        if up == d:
            raise ImportError("fwsrc: no repository root (crypto-core/ + firmware*/monitor/main.c) above %s" % start)
        d = up


ROOT, FIRMWARE = _root(_HERE)
MON = os.path.join(FIRMWARE, "monitor")     # the application: Makefile, main.c, and its src/ tests/ tools/
BLINK = os.path.join(FIRMWARE, "blink")     # the proof-of-life image, and the startup / clock / linker files the app shares
CRYPTO = os.path.join(ROOT, "crypto-core")

_SKIP = {".git", "__pycache__"}
# `make release`'s output folders in MON, and only there: build products like monitor.bin, and the release's own
# monitor.bin would make every basename lookup ambiguous (names() raises) for every gate run after a release
_SKIP_TOP = {"release", "release.tmp", ".ztext",    # .ztext: the image's preprocessed, text-compressed unit (tools/ztext.py)
             ".mlkemkat"}                           # .mlkemkat: the ML-KEM gate's scratch (qemu ELFs, OpenSSL cross-check files)


_trees = {}       # root -> ([(directory, mtime_ns)], [files]); reused while no directory under it has changed
_SETTLE_NS = 50_000_000   # a directory touched this recently is re-listed on the next call: the filesystem's mtime is coarse,
                          # so a file created in the same tick as the last listing would not move it


def _files(root=None):
    """Every file under `root` (MON), relative to it. The listing is reused until a directory's mtime changes, so a file a
    gate's selftest has just written is seen (creating it changes its directory's mtime) without walking the tree on every
    call — a gate can ask thousands of times."""
    base = root or MON
    hit = _trees.get(base)
    if hit:
        try:
            if all(os.stat(d).st_mtime_ns == m for d, m in hit[0]):
                return hit[1]
        except OSError:
            pass
    stamps, out, stack = [], [], [""]
    while stack:
        rel = stack.pop()
        d = os.path.join(base, rel) if rel else base
        stamps.append((d, os.stat(d).st_mtime_ns))
        files, subs = [], []
        with os.scandir(d) as it:
            for e in it:
                if e.is_dir(follow_symlinks=False):
                    if e.name not in _SKIP and (rel or e.name not in _SKIP_TOP):
                        subs.append(e.name)
                else:
                    files.append(e.name)
        out.extend(os.path.join(rel, f) if rel else f for f in sorted(files))
        stack.extend(os.path.join(rel, x) if rel else x for x in sorted(subs, reverse=True))
    now = time.time_ns()
    _trees[base] = None if any(now - m < _SETTLE_NS for _, m in stamps) else (stamps, out)
    return out


_names = {}       # root -> (the listing it indexes, {basename: [relative paths]})


def _index(base):
    files = _files(base)
    hit = _names.get(base)
    if hit and hit[0] is files:
        return hit[1]
    idx = {}
    for r in files:
        idx.setdefault(os.path.basename(r), []).append(r)
    _names[base] = (files, idx)
    return idx


def path(name, root=None):
    """The one file under `root` (MON) whose relative path is `name` or ends in "/<name>". A name that matches NOTHING
    returns root/<name> — where a build output (monitor.bin, monitor.elf) is written and where a gate's selftest creates
    its scratch file — so opening it fails loudly if it really is absent. Two matches raise: never silently the wrong one.
    Only a leading "./" is dropped: ".bindiff" is a name, and "../blink/x" stays a climb out of the tree."""
    base = root or MON
    name = name.replace(os.sep, "/")
    while name.startswith("./"):
        name = name[2:]
    if os.path.isfile(os.path.join(base, name)) or name.startswith("../"):
        return os.path.normpath(os.path.join(base, name))
    hits = [r for r in _index(base).get(name.rsplit("/", 1)[-1], ())
            if r.replace(os.sep, "/") == name or r.replace(os.sep, "/").endswith("/" + name)]
    if not hits:
        return os.path.join(base, name)
    if len(hits) > 1:
        raise ValueError("fwsrc: %r is ambiguous under %s: %s" % (name, base, ", ".join(sorted(hits))))
    return os.path.join(base, hits[0])


def exists(name, root=None):
    try:
        return os.path.isfile(path(name, root))
    except ValueError:
        return False


def glob(pattern, root=None):
    """Every file under `root` (MON) whose BASENAME matches `pattern`, as absolute paths, sorted."""
    base = root or MON
    return sorted(os.path.join(base, r) for r in _files(base) if fnmatch.fnmatch(os.path.basename(r), pattern))


def names(root=None):
    """Every file's basename under `root` (MON), sorted; raises if two files share one (path() would then be ambiguous)."""
    seen = {}
    for r in _files(root):
        b = os.path.basename(r)
        if b in seen:
            raise ValueError("fwsrc: basename %r is not unique: %s and %s" % (b, seen[b], r))
        seen[b] = r
    return sorted(seen)


def incdirs(root=None):
    """Every directory under `root` (MON) that holds a .c or .h file, absolute, sorted — given as -I flags, a compile of a
    unit or host test finds every header and unit by name, in THIS tree (a selftest's copy, not the CPATH make exports)."""
    base = root or MON
    return sorted({os.path.dirname(os.path.join(base, r)) for r in _files(base) if r.endswith((".c", ".h"))})
