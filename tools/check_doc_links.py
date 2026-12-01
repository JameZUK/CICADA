#!/usr/bin/env python3
"""check_doc_links — every relative link, image and #anchor in the published documentation resolves.

The documentation is split across many pages (README.md, the root pages, docs/**), and they link to each other, to
screenshots in assets/ and to anchors inside pages. A renamed page, a moved image or a reworded heading breaks a link
silently; this gate fails the build instead. Checked: README.md, CONTRIBUTING.md, SECURITY.md, CHANGELOG.md,
DISCLAIMER.md, THIRD-PARTY.md, docs/**/*.md, and the public CLAUDE.md (staged privately until export; its links resolve
from the repository root, where the export places it). Not checked: http(s)/mailto links, and anything inside a fenced
code block.
    --selftest  plant a broken page link, a bad anchor and a missing image and require each to be caught
"""
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import private_ref   # where the maintainer keeps the public CLAUDE.md; a public tree has it at its root

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
ROOT_PAGES = ["README.md", "CONTRIBUTING.md", "SECURITY.md", "CHANGELOG.md", "DISCLAIMER.md", "THIRD-PARTY.md"]
PUBLIC_CLAUDE = os.path.join("release", "public", "CLAUDE.md")    # under the private directory, in the maintainer's tree
LINK = re.compile(r'!?\[[^\]]*\]\(\s*<?([^)\s>]+)>?(?:\s+"[^"]*")?\s*\)|<img[^>]*\bsrc="([^"]+)"')
FENCE = re.compile(r"^\s*(```|~~~)")


def pages(root=ROOT):
    """(path on disk, the directory its links resolve from) for every checked page."""
    out = [(os.path.join(root, p), root) for p in ROOT_PAGES if os.path.isfile(os.path.join(root, p))]
    for d, dn, fn in os.walk(os.path.join(root, "docs")):
        dn[:] = sorted(x for x in dn if x != "_archive")
        out += [(os.path.join(d, f), d) for f in sorted(fn) if f.endswith(".md")]
    # the public CLAUDE.md: kept under the private directory in the maintainer's tree (whose root CLAUDE.md is private),
    # placed at the root of a public one
    pc = private_ref.path(PUBLIC_CLAUDE, root) if private_ref.is_private(root) else os.path.join(root, "CLAUDE.md")
    if os.path.isfile(pc):
        out.append((pc, root))
    return out


def slug(heading):
    """GitHub's anchor for a heading: lower case, punctuation dropped (but - and _ kept), spaces -> -."""
    h = re.sub(r"[`*_]{1,2}(.+?)[`*_]{1,2}", r"\1", heading.strip().lower())
    h = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", h)
    return re.sub(r"[^\w\- ]", "", h).replace(" ", "-")


def anchors(text):
    out, seen = set(), {}
    infence = False
    for line in text.splitlines():
        if FENCE.match(line):
            infence = not infence
            continue
        m = None if infence else re.match(r"^#{1,6}\s+(.*?)\s*#*\s*$", line)
        if m:
            a = slug(m.group(1))
            n = seen.get(a, 0)
            out.add(a if n == 0 else "%s-%d" % (a, n))
            seen[a] = n + 1
    out |= set(re.findall(r'<a\s+(?:name|id)="([^"]+)"', text))
    return out


def check_text(path, text, base, read=None):
    """Broken links in one page's text. `read(path)` returns a page's text (or None) for anchor checks."""
    read = read or (lambda p: open(p, encoding="utf-8").read() if os.path.isfile(p) else None)
    bad, infence = [], False
    for n, line in enumerate(text.splitlines(), 1):
        if FENCE.match(line):
            infence = not infence
            continue
        if infence:
            continue
        for m in LINK.finditer(line):
            target = m.group(1) or m.group(2)
            if re.match(r"^(https?:|mailto:|tel:)", target):
                continue
            file_part, _, frag = target.partition("#")
            dest = path if not file_part else os.path.normpath(os.path.join(base, file_part))
            if file_part and not os.path.exists(dest):
                bad.append("%s:%d: %s -> missing %s" % (path, n, target, os.path.relpath(dest, ROOT)))
                continue
            if frag and dest.endswith(".md"):
                t = text if dest == path else read(dest)
                if t is not None and frag.lower() not in anchors(t):
                    bad.append("%s:%d: %s -> no heading #%s in %s" % (path, n, target, frag,
                                                                     os.path.relpath(dest, ROOT)))
    return bad


def run(root=ROOT):
    bad, nlinks = [], 0
    for path, base in pages(root):
        text = open(path, encoding="utf-8").read()
        nlinks += sum(1 for line in text.splitlines() for _ in LINK.finditer(line))
        bad += check_text(path, text, base)
    return bad, nlinks


def selftest():
    good = os.path.join(ROOT, "README.md")
    text = open(good, encoding="utf-8").read()
    base = ROOT
    if check_text(good, text, base):
        print("SELFTEST: README.md is not clean, cannot inject"); return 1
    cases = [("a page link that goes nowhere", "\n[gone](docs/no-such-page.md)\n", "missing"),
             ("an anchor with no heading", "\n[x](DISCLAIMER.md#no-such-heading-here)\n", "no heading"),
             ("an image that does not exist", "\n![x](assets/screens/no_such_screen.png)\n", "missing"),
             ("an <img> that does not exist", '\n<img src="assets/no_such_logo.svg">\n', "missing")]
    ok = True
    for name, plant, want in cases:
        hit = [b for b in check_text(good, text + plant, base) if want in b]
        print("  %-32s -> %s" % (name, "CAUGHT" if hit else "!! MISSED !!"))
        ok = ok and bool(hit)
    inside = check_text(good, text + "\n```\n[not a link](nowhere.md)\n```\n", base)
    print("  %-32s -> %s" % ("a link inside a code block", "ignored" if not inside else "!! FLAGGED !!"))
    ok = ok and not inside
    print("SELFTEST:", "PASSED" if ok else "FAILED")
    return 0 if ok else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    bad, n = run()
    if bad:
        print("check_doc_links: FAIL — %d broken of %d links" % (len(bad), n))
        for b in bad:
            print("  " + os.path.relpath(b, ROOT) if b.startswith(ROOT) else "  " + b)
        return 1
    print("check_doc_links: PASS — %d links and images across %d pages resolve" % (n, len(pages())))
    return 0


if __name__ == "__main__":
    sys.exit(main())
