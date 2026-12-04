#!/usr/bin/env python3
"""nandlib — the one host implementation of a radio's NAND backup / arm / verify protocol and of the font-table load.

WHO USES IT. nandtool.py (the stand-alone user tool: a USB cable and this folder, no bench harness) and the bench recipes
bench/recipes/nandbackup.py (backup, arm=1, verify=1) and bench/recipes/provision.py (font=1). They differ only in how they
reach the radio and how they report; every command sent, every reply check and every verdict is here, once. On the bench
host bench/deploy.sh ships this file beside benchctl.py, which the recipes put on their import path.

THE RADIO. Any object with `cmd(command, read_secs=..., idle_gap=...) -> text`, answering as mon_client.reply_text returns
it (lines stripped, our echo and the prompt dropped): mon_client.Mon itself (nandtool.py), or ViaMon(benchctl.mon, serial)
(the recipes). Every number on the wire is HEX (R-M5).

WHY THE BACKUP COMES FIRST. The NAND holds the radio's irreplaceable factory calibration (blocks 379/380), its identity
records (381/382), stock's bad-block table (block 0) and the stock codeplug. The firmware's NAND writer (flash.inc.c, the
settings store's only way to program or erase) refuses every write until the radio carries an ARM RECORD, and the record
can only be written for a verified whole-chip image of that very chip:
  backup()  `flash backup <block> <n>` streams PHYSICAL pages (no bad-block remap: the image is the chip, so a restore can
            put any block back where it came from), the 2048-B main area of each, every page that is not erased-and-clean as
            `P <page> <status> <base64>`, a `B <block> <data pages>` line per block and an `NBEND ... crc=` line carrying the
            MCU CRC unit's CRC-32 of every page in order. Per chunk: parse_chunk() rebuilds it (0xFF for every page not sent)
            and checks the header, every block line and count, page order, line lengths and the radio's CRC against its own;
            `flash bkhash` over the same blocks (a SECOND PHYSICAL READ, checked on the radio) must give the same CRC; a chunk
            that fails either is read again (TRIES), and the run stops if it never agrees. The CRC answers "did both reads
            and the wire carry the same bytes"; the IMAGE's identity is the host's SHA-256 in the manifest.
  arm()     `nv arm <crc>`, <crc> = fingerprint(): the CRC unit over block 0 and blocks 376..383 OF THE VERIFIED IMAGE. The
            radio recomputes it from its own chip and refuses any difference, so the record says "a verified backup of THIS
            chip, as it is now, exists". The WRONG fingerprint (fp ^ 1) is sent first and must be refused with the armed
            state unchanged: the control, every time.
  verify()  "nothing outside the settings store changed": `flash bkhash` over every block outside the store region (what the
            radio's `nv` says) against the image; the region itself is reported, never failed (the store writes there).
The chip size comes from its JEDEC id (CHIP_BLOCKS); a part not listed is refused, never guessed.

THE FONT TABLES. font_load() erases the radio's font window (MCU flash, font.inc.c), streams the blob in FONT_CHUNK-byte
`font w` lines and commits; after a reboot, font_confirm() requires `font` to report OK with the blob's CRC. Never the NAND.

`python3 nandlib.py --selftest` (the firmware Makefile runs it): the CRC against a bit-by-bit model, the chunk parser
against every corruption a transfer can produce, the fingerprint's block set, the `nv` parser, the image loader's refusals
(incomplete, another radio, another JEDEC / UID, wrong size or hash), the arm control (a radio that arms on a wrong
fingerprint, one whose refusal changes state, a chip that changed since the backup), a whole-chip backup of SimRadio, and
the font load (a bad blob, a failed write, a wrong commit CRC, tables lost across the reboot).
"""
import array, base64, binascii, hashlib, json, os, re, shutil, struct, subprocess, sys, tempfile, time, zlib

PAGE = 0x800
PPB = 64                      # pages per 128 KB block
BLOCK = PAGE * PPB
TRIES = 3
# JEDEC (mfr, dev) -> blocks: Toshiba TC58CVG0S3 1 Gbit (D878UV), Kioxia TC58CVG1S3 2 Gbit (D878UVII Plus) — the parts
# flash.inc.c knows (nvregion.h); any other id is refused rather than guessed.
CHIP_BLOCKS = {("98", "c2"): 1024, ("98", "eb"): 2048}
_HDR = re.compile(r"^NANDBK v2 jedec=([0-9a-f]{4}) blocks=([0-9a-f]{3}) first=([0-9a-f]{3}) n=([0-9a-f]{3}) mode=(data|hash)$")
_P = re.compile(r"^P ([0-9a-f]{5}) ([0-9a-f]{2}) ([A-Za-z0-9+/=]*)$")
B64LEN = (PAGE + 2) // 3 * 4                                # 2732 chars a page
_B = re.compile(r"^B ([0-9a-f]{3}) ([0-9a-f]{2})$")
_END = re.compile(r"^NBEND first=([0-9a-f]{3}) n=([0-9a-f]{3}) data=([0-9a-f]{5}) ecc1=([0-9a-f]{5}) ecc2=([0-9a-f]{5})"
                  r" oip=([0-9a-f]{5}) ms=([0-9a-f]{8}) crc=([0-9a-f]{8})$")
_REV8 = bytes(int("{:08b}".format(i)[::-1], 2) for i in range(256))
# GATED MIRROR of flash.inc.c NVK_FP_FIRST / NVK_FP_END (nvk_fingerprint): block 0 then 376..383 — nandwritecheck R6.
FP_FIRST, FP_END = 376, 384
FP_BLOCKS = [0] + list(range(FP_FIRST, FP_END))
_NV = re.compile(r"^nv: jedec=([0-9a-f]{2})/([0-9a-f]{2}) blocks=(\d+) first=(\d+) n=(\d+) armed=([01]) lock=0x([0-9a-f]{2})"
                 r" progs=(\d+) erases=(\d+) refused=(\d+) pfail=(\d+) efail=(\d+) tmo=(\d+) relockfail=(\d+)$", re.M)
# `nv`'s second line (flash.inc.c cmd_nv): the store's put failures and the puts refused because the radio was not armed,
# both DECIMAL and SINCE BOOT — the evidence finish_setup() reads (#113)
_NVS = re.compile(r"^nv store: .*?\bputfail=(\d+) unarmed=(\d+) ", re.M)
_ARMED = re.compile(r"^nv arm: ARMED fp=0x([0-9a-f]{8})$", re.M)
_REFUSED = re.compile(r"^nv arm: REFUSED fp=0x([0-9a-f]{8}) backup=0x([0-9a-f]{8})$", re.M)
_FLASH_ID = re.compile(r"mfr=([0-9a-f]{2}) dev=([0-9a-f]{2})")
_BUILD = re.compile(r"build (\S+)")
_UID = re.compile(r"UID (\S+)")
_TAG = re.compile(r"by-id \S*?_([0-9a-f]{8})\b")             # cmd_id: "by-id <USB product>_<8 hex>" = the USB serial
# bytes per `font w` (80 hex digits): the line stays inside the console's 95 chars — font.inc.c FONT_W_MAX
FONT_CHUNK = 40


def gd32_crc(data):
    """The GD32F30x CRC unit over `data` written as little-endian 32-bit words (fl_backup's CRC_DATA = w[i]): CRC-32 poly
    0x04C11DB7, init 0xFFFFFFFF, each word MSB first, no reflection, no final XOR (UM ch.9). Computed with zlib: a REFLECTED
    CRC fed each word's bytes in reverse order, each byte bit-reversed, gives the bit-reverse of the plain CRC (zlib's
    final XOR undone). len(data) must be a multiple of 4. _crc_ref() is the bit-by-bit definition it is tested against."""
    a = array.array("I", data)
    if sys.byteorder == "little":
        a.byteswap()
    r = zlib.crc32(a.tobytes().translate(_REV8)) ^ 0xFFFFFFFF
    return int("{:032b}".format(r)[::-1], 2)


def _crc_ref(data):
    crc = 0xFFFFFFFF
    for i in range(0, len(data), 4):
        crc ^= int.from_bytes(data[i:i + 4], "little")
        for _ in range(32):
            crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if crc & 0x80000000 else (crc << 1) & 0xFFFFFFFF
    return crc


class BadChunk(Exception):
    pass


class ViaMon:
    """A radio reached through a `mon(serial, command, read_secs=, idle_gap=)` function — benchctl.mon, the recipes'
    transport (it resolves the port per call and keeps the run's bookkeeping). idle_gap=None = the client's default."""
    def __init__(self, mon, sid):
        self.mon, self.sid = mon, sid

    def cmd(self, command, read_secs=8.0, idle_gap=None):
        return self.mon(self.sid, command, read_secs=read_secs, idle_gap=idle_gap) or ""


def fingerprint(img):
    """What `nv arm` must be given: the CRC unit over block 0 then blocks 376..383 of the image, page by page in order —
    exactly nvk_fingerprint() on the radio (which reads them through fl_crc_page, the same CRC as `flash backup`)."""
    return gd32_crc(b"".join(img[b * BLOCK:(b + 1) * BLOCK] for b in FP_BLOCKS))


def parse_nv(text):
    """The radio's `nv` status line -> dict (blocks/first/n are DECIMAL on this line), or None if absent or garbled."""
    m = _NV.search(text.replace("\r", ""))
    if not m:
        return None
    g = m.groups()
    d = {"jedec": g[0] + g[1], "blocks": int(g[2]), "first": int(g[3]), "n": int(g[4]), "armed": g[5] == "1",
         "lock": int(g[6], 16)}
    d.update(zip(("progs", "erases", "refused", "pfail", "efail", "tmo", "relockfail"), (int(x) for x in g[7:])))
    if not (0 < d["n"] and d["first"] + d["n"] <= d["blocks"]):
        return None
    return d


def parse_store(text):
    """The `nv` reply's store line -> {"putfail": n, "unarmed": n} (DECIMAL, since boot), or None if absent or garbled."""
    m = _NVS.search(text.replace("\r", ""))
    return {"putfail": int(m.group(1)), "unarmed": int(m.group(2))} if m else None


def identify(radio):
    """`id` then `flash id` -> {"id_text", "flash_id_text", "build", "uid", "tag" (the USB serial, nand_<tag>.bin), "mfr",
    "dev", "jedec", "total"}. mfr/dev/jedec are None when `flash id` named no NAND; total is None for a part not in
    CHIP_BLOCKS. The caller says which, in its own words."""
    ident = radio.cmd("id", read_secs=12, idle_gap=4) or ""
    jed = radio.cmd("flash id", read_secs=12, idle_gap=4) or ""
    m = _FLASH_ID.search(jed)
    bm, um, tm = _BUILD.search(ident), _UID.search(ident), _TAG.search(ident)
    mfr, dev = (m.group(1), m.group(2)) if m else (None, None)
    return {"id_text": ident, "flash_id_text": jed, "build": bm.group(1) if bm else None, "uid": um.group(1) if um else None,
            "tag": tm.group(1) if tm else None, "mfr": mfr, "dev": dev, "jedec": (mfr + dev) if m else None,
            "total": CHIP_BLOCKS.get((mfr, dev)) if m else None}


def load_image(path, sid, uid, jedec):
    """A previous run's VERIFIED image of THIS radio, and its manifest. Raises ValueError on anything that does not hold:
    the manifest beside it (nand_<sid>.json) must say complete, this radio, this JEDEC (and this UID when the radio printed
    one), the image must be the whole chip and hash to the manifest's sha256_image."""
    man_path = os.path.join(os.path.dirname(path), "nand_%s.json" % sid)
    if not os.path.basename(path).startswith("nand_%s.bin" % sid):
        raise ValueError("%s is not nand_%s.bin[.zst]" % (os.path.basename(path), sid))
    try:
        man = json.load(open(man_path))
    except (OSError, ValueError) as e:
        raise ValueError("manifest %s: %s" % (man_path, e))
    if man.get("radio") != sid:
        raise ValueError("manifest is of radio %s, not %s" % (man.get("radio"), sid))
    if not man.get("complete"):
        raise ValueError("manifest says the backup was not complete")
    if man.get("jedec") != jedec:
        raise ValueError("manifest JEDEC %s, the radio's is %s" % (man.get("jedec"), jedec))
    if uid and man.get("uid") != uid:
        raise ValueError("manifest UID %s, the radio's is %s" % (man.get("uid"), uid))
    if path.endswith(".zst"):
        r = subprocess.run(["zstd", "-dc", path], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if r.returncode:
            raise ValueError("zstd -dc %s failed: %s" % (path, r.stderr.decode(errors="replace").strip()))
        data = r.stdout
    else:
        data = open(path, "rb").read()
    if len(data) != man.get("blocks_total", 0) * BLOCK:
        raise ValueError("image is %d bytes, the manifest's chip is %s blocks" % (len(data), man.get("blocks_total")))
    if hashlib.sha256(data).hexdigest() != man.get("sha256_image"):
        raise ValueError("image does not hash to the manifest's sha256_image")
    return data, man


def verify_chunks(total, first, n, chunk):
    """[(block, count, in_region)] covering 0..total exactly once; no chunk straddles the store region [first, first+n)."""
    out, b = [], 0
    for lo, hi, inreg in ((0, first, False), (first, first + n, True), (first + n, total, False)):
        b = lo
        while b < hi:
            k = min(chunk, hi - b)
            out.append((b, k, inreg)); b += k
    return out


def parse_chunk(text, first, n, mode):
    """Decode one `flash backup|bkhash` reply for blocks [first, first+n). Returns a dict with the rebuilt bytes (data mode),
    the radio's CRC, counts and the non-zero page statuses. Raises BadChunk on ANY inconsistency — never a partial result."""
    lines = [l.strip() for l in text.replace("\r", "").split("\n")]
    hdr = [m for m in (_HDR.match(l) for l in lines) if m]
    if len(hdr) != 1:
        raise BadChunk("expected one NANDBK header, got %d" % len(hdr))
    h = hdr[0]
    if int(h.group(3), 16) != first or int(h.group(4), 16) != n or h.group(5) != mode:
        raise BadChunk("header %s does not match the request first=%x n=%x mode=%s" % (h.group(0), first, n, mode))
    img = bytearray(b"\xff" * (n * BLOCK)) if mode == "data" else None
    pages_in_blk, seen_blk, statuses, last_page = {}, [], {}, -1
    end = None
    for l in lines:
        mp = _P.match(l)
        if mp:
            if mode != "data":
                raise BadChunk("P line in a hash-only reply")
            pg, st, bx = int(mp.group(1), 16), int(mp.group(2), 16), mp.group(3)
            if len(bx) != B64LEN:
                raise BadChunk("page %x: %d base64 chars, want %d" % (pg, len(bx), B64LEN))
            try:
                pb = base64.b64decode(bx, validate=True)
            except (binascii.Error, ValueError) as e:
                raise BadChunk("page %x: not base64 (%s)" % (pg, e))
            if len(pb) != PAGE:
                raise BadChunk("page %x: %d bytes after base64, want %d" % (pg, len(pb), PAGE))
            if not (first * PPB <= pg < (first + n) * PPB):
                raise BadChunk("page %x outside the chunk" % pg)
            if pg <= last_page:
                raise BadChunk("page %x out of order / duplicated (after %x)" % (pg, last_page))
            if end is not None:
                raise BadChunk("P line after NBEND")
            last_page = pg
            off = (pg - first * PPB) * PAGE
            img[off:off + PAGE] = pb
            pages_in_blk[pg // PPB] = pages_in_blk.get(pg // PPB, 0) + 1
            if st:
                statuses[pg] = st
            continue
        mb = _B.match(l)
        if mb:
            seen_blk.append((int(mb.group(1), 16), int(mb.group(2), 16)))
            continue
        me = _END.match(l)
        if me:
            if end is not None:
                raise BadChunk("two NBEND lines")
            end = me
    if end is None:
        raise BadChunk("no NBEND line (reply truncated?)")
    if int(end.group(1), 16) != first or int(end.group(2), 16) != n:
        raise BadChunk("NBEND range does not match the request")
    if [b for b, _ in seen_blk] != list(range(first, first + n)):
        raise BadChunk("block lines %s, want %x..%x in order" % ([hex(b) for b, _ in seen_blk][:6], first, first + n - 1))
    data = int(end.group(3), 16)
    if sum(c for _, c in seen_blk) != data:
        raise BadChunk("block counts sum %d != NBEND data=%d" % (sum(c for _, c in seen_blk), data))
    if mode == "data":
        for b, c in seen_blk:
            if pages_in_blk.get(b, 0) != c:
                raise BadChunk("block %x: %d P lines, radio says %d" % (b, pages_in_blk.get(b, 0), c))
        if "%08x" % gd32_crc(bytes(img)) != end.group(8):
            raise BadChunk("rebuilt chunk CRC != the radio's (a line was corrupted in transit)")
    return {"img": bytes(img) if img is not None else None, "crc": end.group(8), "data": data,
            "ecc1": int(end.group(4), 16), "ecc2": int(end.group(5), 16), "oip": int(end.group(6), 16),
            "ms": int(end.group(7), 16), "statuses": statuses, "jedec": h.group(1), "blocks": int(h.group(2), 16)}


def bad_marked(img, first0):
    """Blocks carrying the datasheet's bad-block mark. Toshiba SPI-NAND 6.6: "the bad block mark is in the whole pages.
    Please read one column of any page in each block. If the data of the column is 00 (Hex), define the block as a bad
    block" — that test is for a part nobody has written; on a used chip a data page may start with 0x00, so the mark is
    taken as what the sentence says it is: the WHOLE block reads 0x00. History: "one page's col 0 is 0x00"
    flagged block 1 (data); "every page's col 0 is 0x00" flagged one radio's block 35 (data, 145 distinct byte values)
    beside its two real ones, 3 and 768 — all-0x00 and exactly stock's bad-block table."""
    out = []
    z = bytes(BLOCK)
    for i in range(len(img) // BLOCK):
        if img[i * BLOCK:(i + 1) * BLOCK] == z:
            out.append(first0 + i)
    return out


def parse_bbt(blk0):
    """Stock's bad-block table from block 0 (the firmware's fl_bbt_load, transcribed): the LATEST slot with 'U' at +500
    of slot*0x400; 125 ushort bad numbers, 125 ushort substitutes, ushort count at +502. Returns (slot, [(bad, sub)])."""
    slot = 0
    while slot < 0x7D and blk0[slot * 0x400 + 500] == ord("U"):
        slot += 1
    if slot == 0:
        slot = 1
    b = blk0[(slot - 1) * 0x400:(slot - 1) * 0x400 + 0x1F8]
    cnt = b[502] | (b[503] << 8)
    if cnt > 125:
        return slot - 1, None
    return slot - 1, [(b[i * 2] | (b[i * 2 + 1] << 8), b[250 + i * 2] | (b[251 + i * 2] << 8)) for i in range(cnt)]


def new_manifest(sid, role, info, first0, last):
    """The manifest a backup() fills: the radio (its USB serial), the caller's role label, build, UID, JEDEC, chip size and
    the block span read. Field order is the file's (json.dump keeps it)."""
    return {"radio": sid, "role": role, "build": info["build"], "uid": info["uid"],
            "jedec": info["jedec"], "blocks_total": info["total"], "first": first0, "last": last,
            "utc_start": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "chunks": [], "statuses": {}}


def backup(radio, log, img_path, man_path, man, chunk, name="nandbackup"):
    """Read blocks man["first"]..man["last"]-1 of the radio into img_path, `chunk` blocks a call, every chunk twice (see the
    module docstring); then finish the manifest (whole-image SHA-256, page statuses, totals, the blocks that carry the bad
    mark, stock's bad-block table from block 0, complete = every chunk agreed AND the whole chip), write it to man_path and
    log the summary. Read-only: only `flash backup` and `flash bkhash` are sent. Returns (image bytes, done)."""
    sid, first0, last, total = man["radio"], man["first"], man["last"], man["blocks_total"]
    tot = {"data": 0, "ecc1": 0, "ecc2": 0, "oip": 0, "ms": 0}
    whole = hashlib.sha256()
    blk0 = None
    with open(img_path, "wb") as f:
        b = first0
        while b < last:
            n = min(chunk, last - b)
            got, why = None, []
            for t in range(1, TRIES + 1):
                try:
                    r1 = parse_chunk(radio.cmd("flash backup 0x%x 0x%x" % (b, n), read_secs=900, idle_gap=60) or "", b, n, "data")
                    r2 = parse_chunk(radio.cmd("flash bkhash 0x%x 0x%x" % (b, n), read_secs=900, idle_gap=60) or "", b, n, "hash")
                    if r2["crc"] != r1["crc"] or r2["data"] != r1["data"]:
                        raise BadChunk("second read differs (crc %s vs %s, data %d vs %d)"
                                       % (r1["crc"], r2["crc"], r1["data"], r2["data"]))
                    got = (r1, r2, t)
                    break
                except BadChunk as e:
                    why.append(str(e)); log("  blocks 0x%x+0x%x try %d: %s" % (b, n, t, e))
            if not got:
                log("  ⛔ blocks 0x%x+0x%x never agreed in %d tries — STOP (the image so far is kept, NOT complete)" % (b, n, TRIES))
                man["incomplete_at"] = b; man["errors"] = why
                break
            r1, r2, t = got
            f.write(r1["img"]); whole.update(r1["img"])
            if b == 0:
                blk0 = r1["img"][:BLOCK]
            for k in tot:
                tot[k] += r1[k]
            man["statuses"].update({"%05x" % p: "%02x" % s for p, s in r1["statuses"].items()})
            man["chunks"].append({"first": b, "n": n, "crc_read1": r1["crc"], "crc_read2": r2["crc"], "data_pages": r1["data"],
                                  "tries": t, "ms_read1": r1["ms"], "ms_read2": r2["ms"]})
            log("  blocks 0x%03x..0x%03x ok (try %d): data pages %d, ecc corrected %d, failed %d, oip %d, %.1f s + %.1f s"
                % (b, b + n - 1, t, r1["data"], r1["ecc1"], r1["ecc2"], r1["oip"], r1["ms"] / 1000.0, r2["ms"] / 1000.0))
            b += n
    done = man.get("incomplete_at") is None
    img = open(img_path, "rb").read()
    man["image_bytes"] = len(img)
    man["sha256_image"] = whole.hexdigest()
    man["totals"] = tot
    man["bad_marked_blocks"] = bad_marked(img, first0)
    if blk0 is not None:
        slot, pairs = parse_bbt(blk0)
        man["stock_bbt"] = {"slot": slot, "pairs": pairs}
    man["complete"] = done and first0 == 0 and last == total
    man["utc_end"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    with open(man_path, "w") as jf:
        json.dump(man, jf, indent=1)
    ms_page = tot["ms"] / max(1, (len(img) // PAGE))
    log("%s %s: %s — %d bytes, sha256 %s; data pages %d / %d; ecc corrected %d, failed %d, oip %d; %.2f ms/page read"
        % (name, sid, "COMPLETE" if man["complete"] else ("PARTIAL (blocks=)" if done else "INCOMPLETE"), len(img),
           man["sha256_image"][:16], tot["data"], len(img) // PAGE, tot["ecc1"], tot["ecc2"], tot["oip"], ms_page))
    if "stock_bbt" in man:
        log("  stock bad-block table (block 0, slot %d): %s" % (man["stock_bbt"]["slot"], man["stock_bbt"]["pairs"]))
    log("  blocks that read 0x00 throughout (datasheet 6.6 bad mark): %s" % (man["bad_marked_blocks"] or "none"))
    return img, done


def arm(radio, img, log, sid, name="nandbackup"):
    """`nv arm` with the WRONG fingerprint (must be refused, armed state unchanged), then the right one (must arm). Writes
    nothing but the radio's arm record. Returns (rc, record): record = the run record's fields (verified, note[, fp]), or
    None when the radio could not be asked."""
    t0 = radio.cmd("nv", read_secs=12, idle_gap=4) or ""
    nv0, st0 = parse_nv(t0), parse_store(t0)
    if not nv0:
        log("%s arm: `nv` did not answer with a status line — VOID (a firmware without the NAND store writer?)" % name)
        return 1, None
    fp = fingerprint(img)
    log("%s arm %s: image fingerprint (blocks 0 + %d..%d) 0x%08x; radio store blocks %d..%d, armed=%d before"
        % (name, sid, FP_FIRST, FP_END - 1, fp, nv0["first"], nv0["first"] + nv0["n"] - 1, nv0["armed"]))
    bad = radio.cmd("nv arm 0x%08x" % (fp ^ 1), read_secs=60, idle_gap=10) or ""
    mr = _REFUSED.search(bad.replace("\r", ""))
    nv1 = parse_nv(radio.cmd("nv", read_secs=12, idle_gap=4) or "")
    if not mr or int(mr.group(2), 16) != fp ^ 1 or not nv1 or nv1["armed"] != nv0["armed"]:
        log("  ⛔ CONTROL FAILED: a wrong fingerprint was not refused cleanly (%s; armed %s -> %s) — not arming"
            % (" ".join(bad.split())[-120:], nv0["armed"], nv1 and nv1["armed"]))
        return 1, {"verified": False, "note": "control: wrong fp not refused"}
    log("  control: wrong fingerprint REFUSED (the radio's own is 0x%s), armed state unchanged" % mr.group(1))
    if int(mr.group(1), 16) != fp:
        log("  ⛔ the radio's fingerprint 0x%s != the image's 0x%08x — this image is not of this chip as it is now" % (mr.group(1), fp))
        return 1, {"verified": False, "note": "fingerprint differs from the image"}
    rep = radio.cmd("nv arm 0x%08x" % fp, read_secs=60, idle_gap=10) or ""
    ma = _ARMED.search(rep.replace("\r", ""))
    nv2 = parse_nv(radio.cmd("nv", read_secs=12, idle_gap=4) or "")
    ok = bool(ma and int(ma.group(1), 16) == fp and nv2 and nv2["armed"])
    log("  %s" % ("ARMED: fingerprint 0x%08x matches; `nv` armed=1" % fp if ok else
                  "⛔ arm FAILED: %s" % " ".join(rep.split())[-160:]))
    return (0 if ok else 1), {"verified": ok, "fp": "%08x" % fp, "unarmed": st0["unarmed"] if st0 else None,
                              "note": "control (wrong fp) refused first; armed only on the radio's own fingerprint match"}


def finish_setup(radio, reboot, log, sid, unarmed, name="nandbackup"):
    """#113 — after a successful arm, finish what the radio could not save before it. Until the arm the store refuses every
    write, and the radio retries none of them: a first boot's channel list (channels.inc.c chan_migrate, run only at boot
    when the store holds no channel) and its saved config stay unsaved until the next boot. `unarmed` is arm()'s count of
    writes the store refused before the arm (`nv store: ... unarmed=`, since boot; None = the line was not there):
      0     nothing was refused — nothing to finish, no reboot;
      else  reboot once (reboot() -> the radio's console again, or None when it did not come back), then require `nv` to
            say armed=1 AND that no write has been refused since that boot (unarmed=0, putfail=0) — the first-boot
            setup ran again on an armed store and every write it made was taken.
    Returns (rc, radio): radio = the console to use afterwards (reboot()'s, when it rebooted)."""
    if unarmed == 0:
        log("  store: no write was refused before the arm — nothing to finish, no reboot")
        return 0, radio
    log("  store: %s write(s) were refused before the arm (the radio retries none) — rebooting once so its first-boot setup "
        "runs again on the armed store" % ("an unknown number of" if unarmed is None else unarmed))
    radio = reboot()
    if radio is None:
        log("  ⛔ the radio did not come back from the reboot — its first-boot setup is NOT known to be saved")
        return 1, None
    t = radio.cmd("nv", read_secs=12, idle_gap=4) or ""
    nv, st = parse_nv(t), parse_store(t)
    ok = bool(nv and nv["armed"] and st and st["unarmed"] == 0 and st["putfail"] == 0)
    log("  %s" % ("after the reboot: armed=1, no write refused (unarmed=0 putfail=0, %d page programs) — setup saved" % nv["progs"]
                  if ok else "⛔ after the reboot the store is not taking every write: %s"
                  % (" ".join(t.split())[-200:] or "no `nv` answer")))
    return (0 if ok else 1), radio


def verify(radio, img, chunk, log, sid, name="nandbackup"):
    """bkhash every chunk outside the store region against the image; the region is reported, not failed. Read-only.
    Returns (rc, record) as arm() does."""
    nv = parse_nv(radio.cmd("nv", read_secs=12, idle_gap=4) or "")
    if not nv:
        log("%s verify: `nv` did not answer with a status line — VOID" % name)
        return 1, None
    total = len(img) // BLOCK
    if nv["blocks"] != total:
        log("%s verify: the radio says %d blocks, the image holds %d — VOID" % (name, nv["blocks"], total))
        return 1, None
    log("%s verify %s: every block outside the store (%d..%d) against the image, 0x%x blocks a call"
        % (name, sid, nv["first"], nv["first"] + nv["n"] - 1, chunk))
    changed, region, checked = [], [], 0
    for b, k, inreg in verify_chunks(total, nv["first"], nv["n"], chunk):
        want = "%08x" % gd32_crc(img[b * BLOCK:(b + k) * BLOCK])
        seen = []
        for t in range(1, TRIES + 1):
            try:
                r = parse_chunk(radio.cmd("flash bkhash 0x%x 0x%x" % (b, k), read_secs=900, idle_gap=60) or "", b, k, "hash")
            except BadChunk as e:
                seen.append("bad reply: %s" % e); continue
            seen.append(r["crc"])
            if r["crc"] == want or inreg:
                break
        last = seen[-1] if seen else None
        if inreg:
            region.append((b, k, last == want))
            log("  store blocks %d..%d: %s (image %s, radio %s)" % (b, b + k - 1, "same as the image" if last == want else "CHANGED",
                                                                    want, last))
            continue
        checked += k
        if last != want:
            changed.append((b, k, seen))
            log("  ⛔ blocks 0x%03x..0x%03x DIFFER from the image in %d reads: image %s, radio %s" % (b, b + k - 1, len(seen), want, seen))
        elif len(seen) > 1:
            log("  blocks 0x%03x..0x%03x match on read %d (earlier: %s)" % (b, b + k - 1, len(seen), seen[:-1]))
    ok = not changed and checked == total - nv["n"]
    log("%s verify %s: %s — %d blocks outside the store checked, %d chunk(s) differ"
        % (name, sid, "PASS: nothing outside the store changed" if ok else "FAIL", checked, len(changed)))
    return (0 if ok else 1), {"verified": ok, "checked": checked, "changed": [[b, k] for b, k, _ in changed],
                              "store": [[b, k, same] for b, k, same in region]}


# ===================== the font tables (font.inc.c's window in MCU flash) =====================
def font_crc(blob):
    """The blob's CRC (its last 4 bytes, little-endian) when it is a CFN1 blob whose CRC-32 over everything before them
    matches; None otherwise — such a blob is never loaded."""
    if len(blob) < 20 or blob[:4] != b"CFN1" or zlib.crc32(blob[:-4]) & 0xFFFFFFFF != struct.unpack_from("<I", blob, len(blob) - 4)[0]:
        return None
    return struct.unpack_from("<I", blob, len(blob) - 4)[0]


def _font_pad(blob):
    return blob + b"\xff" * (-len(blob) % 4)                 # `font w` programs whole words; 0xFF = left erased


def font_banner(sid, blob):
    """The line that opens a load: radio, size, CRC and how many `font w` lines it takes."""
    return "=== %s: loading the font tables (%d B, crc=0x%08x, %d lines) ===" % (
        sid, len(blob), font_crc(blob) or 0, -(-len(_font_pad(blob)) // FONT_CHUNK))


def font_load(radio, blob, log, sid):
    """`font erase`, the blob in FONT_CHUNK-byte `font w` lines, `font commit` — each reply checked, the commit's CRC
    against the blob's. Writes nothing but the font window. Returns None, or the failure in one line."""
    crc = font_crc(blob)
    if crc is None:
        return "%s: not a valid CFN1 blob (magic/CRC) — refusing to load it" % sid
    crc = "crc=0x%08x" % crc
    pad = _font_pad(blob)
    log("  before: %s" % " ".join((radio.cmd("font", read_secs=8) or "").split())[:140])
    r = radio.cmd("font erase", read_secs=20) or ""
    if "font erase: OK" not in r:
        return "%s: `font erase` -> %s" % (sid, " ".join(r.split())[:120])
    for off in range(0, len(pad), FONT_CHUNK):
        r = radio.cmd("font w 0x%x %s" % (off, pad[off:off + FONT_CHUNK].hex()), read_secs=6) or ""
        if "font w: OK" not in r:
            return "%s: `font w 0x%x` -> %s" % (sid, off, " ".join(r.split())[:120])
    r = radio.cmd("font commit", read_secs=10) or ""
    if "font commit: OK" not in r or crc not in r.lower():
        return "%s: `font commit` -> %s" % (sid, " ".join(r.split())[:160])
    log("  committed: %s" % " ".join(r.split())[:160])
    return None


def font_confirm(radio, blob, log, sid):
    """After the reboot: `font` must say OK with the blob's CRC. Returns None, or the failure in one line."""
    crc = "crc=0x%08x" % (font_crc(blob) or 0)
    r = radio.cmd("font", read_secs=8) or ""
    ok = "font: OK" in r and crc in r.lower()
    log("  %s after a reboot: %s" % ("✅" if ok else "❌", " ".join(r.split())[:160]))
    return None if ok else "%s: after a reboot `font` -> %s" % (sid, " ".join(r.split())[:160])


# ===================== SimRadio: the synthetic radio the selftests answer from =====================
def _reply_text():
    """mon_client.reply_text — the ONE post-processing of a reply — loaded BY PATH from beside this file (a stub mon_client
    in sys.modules, or another copy on the path, must not stand in for it: a fake that answers in a shape Mon never returns
    tests nothing)."""
    import importlib.util
    p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "mon_client.py")
    spec = importlib.util.spec_from_file_location("_nandlib_mon_client", p)
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
    return m.reply_text


class SimRadio:
    """A synthetic D878UV (1 Gbit NAND) for the selftests: an in-memory chip answering every console command nandlib and
    nandtool.py send, in the firmware's own words (cmd_id, uptime, reset, flash.inc.c cmd_flash / fl_backup / cmd_nv /
    nvk_arm, font.inc.c). It is the MODEL the host code is tested against, so it computes on its own: the arm fingerprint
    over its own literal block list, the font verdict from the blob's own header. Model limits: no store writes (progs and
    erases stay 0), the font check stops at the CRC (fb_check's face / index / bitmap walk is fonthost's), and `ms=` is a
    made-up 3 ms a page. `faults` (a dict) makes it misbehave the ways a host check must catch:
      corrupt_always=<block>  every `flash backup` of the chunk holding it carries a flipped base64 character
      corrupt_once=<block>    only the first one does (a transient: the retry must recover)
      hash_wrong=<block>      every `flash bkhash` of that chunk reports another CRC (the second read disagrees)
      arm_any=1               `nv arm` arms on ANY value (the control must catch it)
      refusal_flips=1         a refused `nv arm` still changes the armed state
      refusal_other=1         a refused `nv arm` names another value than the one sent (backup=)
      arm_mute=1              a wrong `nv arm` is answered with nothing at all (state unchanged)
      font_w_fails=<offset>   `font w` at that offset reports a read-back failure
      commit_crc=1            `font commit` reports OK with another CRC
      font_lost=1             the reset erases the font window
      reset_ignored=1         `reset` prints but the radio does not reboot (uptime keeps counting)
      pre_arm_writes=<n>      the store refused n writes before the arm (`unarmed=n`); a reboot of an ARMED radio clears it
                              (its first-boot setup saved), of an unarmed one restores it (#113)
      store_refuses=<n>       even armed, every boot ends with n refused writes (the setup did not save: finish_setup must
                              catch it)"""
    BLOCKS = 1024

    def __init__(self, faults=None, tag="a1b2c3d4", uid="0123456789abcdef01234567"):
        import random
        self.faults, self.tag, self.uid = dict(faults or {}), tag, uid
        self.chip = bytearray(b"\xff") * (self.BLOCKS * BLOCK)
        self.status = {}
        rnd = random.Random(98)
        def put(page, data):
            self.chip[page * PAGE:page * PAGE + len(data)] = data
        for s in range(2):                                    # stock's BBT: slots 0 and 1 used, slot 1 is the latest
            self.chip[s * 0x400 + 500] = ord("U")
        for i, (bad, sub) in enumerate(((3, 1000), (768, 1001))):
            self.chip[0x400 + 2 * i:0x400 + 2 * i + 2] = bad.to_bytes(2, "little")
            self.chip[0x400 + 250 + 2 * i:0x400 + 252 + 2 * i] = sub.to_bytes(2, "little")
        self.chip[0x400 + 502:0x400 + 504] = (2).to_bytes(2, "little")
        for bad in (3, 768):                                  # the bad mark: the whole block reads 0x00
            self.chip[bad * BLOCK:(bad + 1) * BLOCK] = bytes(BLOCK)
        for blk in range(376, 384):                           # cal / identity / Cal-2: data in the first pages
            for pg in range(3):
                put(blk * PPB + pg, bytes(rnd.getrandbits(8) for _ in range(256)))
        for page in (1 * PPB, 1 * PPB + 1, 100 * PPB + 63, 600 * PPB + 10, 1020 * PPB):   # codeplug + store data
            put(page, bytes(rnd.getrandbits(8) for _ in range(64)))
        self.status[5 * PPB + 9] = 0x10                       # an ERASED page whose load corrected bits: it must be sent
        self.status[100 * PPB + 63] = 0x20                    # a data page whose ECC failed
        self.armed = False
        self.unarmed = int(self.faults.get("pre_arm_writes", 0))   # `nv store` unarmed=, since boot
        self.font = bytearray(b"\xff") * 0x8000
        self.font_st = None                                   # None = not checked yet; "loading" after a write
        self.t_boot = time.time() - 1000                      # up for a while already
        self.epoch = 0                                        # +1 per reboot: a connection from before it reads EOF
        self.sent = []                                        # every command line received, in order
        self._reads = {}
        self._rt = None

    # ---- the transport faces -------------------------------------------------------------------------------------
    def raw(self, command):
        """The console's bytes for one command line: our echo, the reply lines, the prompt (none after a reset)."""
        self.sent.append(command)
        lines = self.answer(command)
        out = command.encode() + b"\r\n" + b"".join(l.encode() + b"\r\n" for l in lines)
        return out if command == "reset" and not self.faults.get("reset_ignored") else out + b"> "

    def cmd(self, command, read_secs=8.0, idle_gap=None):
        """The radio as Mon.cmd returns it (the text through mon_client.reply_text)."""
        if self._rt is None:
            self._rt = _reply_text()
        return self._rt(self.raw(command), command)

    # ---- the firmware --------------------------------------------------------------------------------------------
    def uptime(self):
        return int(time.time() - self.t_boot)

    def _fp(self):
        return gd32_crc(b"".join(bytes(self.chip[b * BLOCK:(b + 1) * BLOCK]) for b in (0, 376, 377, 378, 379, 380, 381, 382, 383)))

    @staticmethod
    def _num(s):                                              # parse_num: hex by default, 0x hex, d<digits> decimal
        s = s.lower()
        return int(s[1:], 10) if s.startswith("d") else int(s[2:] if s.startswith("0x") else s, 16)

    def _font_why(self):
        b = self.font
        if b[:4] == b"\xff\xff\xff\xff":
            return "erased"
        if b[:4] != b"CFN1":
            return "bad magic"
        if struct.unpack_from("<H", b, 4)[0] != 1:
            return "version"
        n = struct.unpack_from("<I", b, 8)[0]
        if n < 20 or n > len(b):
            return "length"
        if zlib.crc32(bytes(b[:n - 4])) & 0xFFFFFFFF != struct.unpack_from("<I", b, n - 4)[0]:
            return "CRC"
        return "ok"

    def _font_status(self):
        if self.font_st is None:
            self.font_st = self._font_why()
        why = {"loading": "loading (written since the last commit)"}.get(self.font_st, self.font_st)
        if self.font_st == "ok":
            n = struct.unpack_from("<I", self.font, 8)[0]
            crc = struct.unpack_from("<I", self.font, n - 4)[0] ^ (1 if self.faults.get("commit_crc") else 0)
            faces = "/".join(str(self.font[16 + 16 * f]) for f in range(min(self.font[6], 4)))
            return ["font: OK (%s) window 0x080f8000 +0x00008000 len=%d crc=0x%08x faces %spx" % (why, n, crc, faces)]
        return ["font: ABSENT (%s) window 0x080f8000 +0x00008000%s" % (why, " (blank)" if self.font[:4] == b"\xff" * 4 else ""),
                "  the main screen draws the 5x7 fallback; load: benchctl run provision font=1"]

    def _backup(self, first, n, emit):
        total = self.BLOCKS
        if n == 0 or first >= total or n > total - first:
            return ["flash backup: blocks outside the chip (this one has 0x%03x)" % total]
        out = ["NANDBK v2 jedec=98c2 blocks=%03x first=%03x n=%03x mode=%s" % (total, first, n, "data" if emit else "hash")]
        ff = b"\xff" * PAGE
        data = ecc1 = ecc2 = oip = 0
        for blk in range(first, first + n):
            bd = 0
            for pg in range(PPB):
                page = blk * PPB + pg
                st = self.status.get(page, 0)
                if st & 0x01: oip += 1
                elif (st & 0x30) == 0x20: ecc2 += 1
                elif st & 0x30: ecc1 += 1
                buf = bytes(self.chip[page * PAGE:(page + 1) * PAGE])
                if not (buf == ff and st == 0):
                    data += 1; bd += 1
                    if emit:
                        out.append("P %05x %02x %s" % (page, st, base64.b64encode(buf).decode()))
            out.append("B %03x %02x" % (blk, bd))
        crc = gd32_crc(self.chip[first * BLOCK:(first + n) * BLOCK])
        held = lambda k: k in self.faults and first <= int(self.faults[k]) < first + n
        key = (first, n, emit)
        self._reads[key] = self._reads.get(key, 0) + 1
        if emit and (held("corrupt_always") or (held("corrupt_once") and self._reads[key] == 1)):
            i = next(i for i, l in enumerate(out) if l.startswith("P "))
            l = out[i]; out[i] = l[:13] + ("S" if l[13] != "S" else "T") + l[14:]
        if not emit and held("hash_wrong"):
            crc ^= 0x00010000
        out.append("NBEND first=%03x n=%03x data=%05x ecc1=%05x ecc2=%05x oip=%05x ms=%08x crc=%08x"
                   % (first, n, data, ecc1, ecc2, oip, 3 * n * PPB, crc))
        return out

    def answer(self, command):
        """The firmware's reply lines (no echo, no prompt) to one command line."""
        p = command.split()
        if command == "ping":
            return ["pong"]
        if command == "id":
            return ["build 0123abcd (2026-12-01 00:00)   <- flashed image; VERIFY this matches after every dfu install",
                    "IDCODE 0x10030041  flashKB 1024  UID %s" % self.uid, "board D878UV",
                    "name R-1A2B  by-id CICADA_D868_Monitor_%s" % self.tag, "reset SOFT",
                    "faults 0 total, 0 recovered on the service thread"]
        if command == "uptime":
            return ["uptime %d s (resets on reboot — use to detect reboots / confirm reliable bench data)" % self.uptime()]
        if command == "reset":
            if not self.faults.get("reset_ignored"):
                self.t_boot, self.epoch, self.font_st = time.time(), self.epoch + 1, None
                self.unarmed = (int(self.faults.get("store_refuses", 0)) if self.armed
                                else int(self.faults.get("pre_arm_writes", 0)))
                if self.faults.get("font_lost"):
                    self.font = bytearray(b"\xff") * 0x8000
            return ["", "resetting (soft system reset — .noinit + saved config survive; saved mode re-arms)..."]
        if command == "flash id":
            return ["JEDEC: dummy=00 mfr=98 dev=c2  (Toshiba TC58CVG0S3, 1 Gbit = D878UV, 2KB pages -> reads via page-load)"]
        if p[:1] == ["flash"] and len(p) == 4 and p[1] in ("backup", "bkhash"):
            return self._backup(self._num(p[2]), self._num(p[3]), p[1] == "backup")
        if command == "nv":
            return ["nv: jedec=98/c2 blocks=%d first=1020 n=4 armed=%d lock=0x38 progs=0 erases=0 refused=0 pfail=0 efail=0"
                    " tmo=0 relockfail=0" % (self.BLOCKS, self.armed),
                    "nv store: bank=- gen=0 next=0 objects=0x0000000000 dead=0x00 torn=0 invalid=0 compactions=0 putfail=0"
                    " unarmed=%d sealfail=0 retired-erased=0/0/0" % self.unarmed]
        if p[:2] == ["nv", "arm"]:
            if len(p) != 3:
                return ["usage: nv arm <crc, HEX>"]
            want, fp = self._num(p[2]), self._fp()
            if self.faults.get("arm_any"):
                self.armed = True
                return ["nv arm: ARMED fp=0x%08x" % want]
            if fp != want:
                if self.faults.get("refusal_flips"):
                    self.armed = not self.armed
                if self.faults.get("arm_mute"):
                    return []
                return ["nv arm: REFUSED fp=0x%08x backup=0x%08x" % (fp, want ^ (0x10 if self.faults.get("refusal_other") else 0))]
            self.armed = True
            return ["nv arm: ARMED fp=0x%08x" % fp]
        if p[:1] == ["font"]:
            if len(p) == 1:
                return self._font_status()
            if p[1] == "erase" and len(p) == 2:
                self.font, self.font_st = bytearray(b"\xff") * 0x8000, "loading"
                return ["font erase: OK — 8 sectors blank (verified)"]
            if p[1] == "w" and len(p) == 4:
                off, hx = self._num(p[2]), p[3]
                try:
                    data = bytes.fromhex(hx)
                except ValueError:
                    data = b""
                if not data or len(data) % 4 or len(data) > FONT_CHUNK or off % 4 or off + len(data) > len(self.font):
                    return ["font w: refused — the offset and length must be 4-aligned and inside the 32 KB window, data hex <= 40 B"]
                if self.font[off:off + len(data)] != b"\xff" * len(data):
                    return ["font w: refused — the target is not erased (`font erase` first)"]
                self.font_st = "loading"
                if "font_w_fails" in self.faults and int(self.faults["font_w_fails"]) == off:
                    return ["font w: FAILED — read-back differs at +0x%08x" % off]
                self.font[off:off + len(data)] = data
                return ["font w: OK +0x%08x n=%d" % (off, len(data))]
            if p[1] == "commit" and len(p) == 2:
                self.font_st = self._font_why()
                return ["font commit: %s%s" % ("OK — " if self.font_st == "ok" else "REFUSED — ", self.font_st)] + self._font_status()
            return ["usage: font | font erase | font w <off> <hex> | font commit"]
        return ["? unknown command: %s" % command]


def sim_font_blob(px=(24, 16, 8)):
    """A small valid CFN1 blob for the selftests (header, face records, a 4-byte body, the CRC): what font_load streams."""
    body = bytearray(16 + 16 * len(px) + 4)
    body[0:4] = b"CFN1"; struct.pack_into("<H", body, 4, 1); body[6] = len(px)
    for f, s in enumerate(px):
        body[16 + 16 * f] = s
    struct.pack_into("<I", body, 8, len(body) + 4)
    return bytes(body) + struct.pack("<I", zlib.crc32(bytes(body)) & 0xFFFFFFFF)


# ===================== selftest =====================
_REF = {}


def _reply(img, first, n, mode, statuses=None, corrupt=None):
    """A model of the firmware's reply (flash.inc.c fl_backup) for the selftest. Its CRC is the bit-by-bit model, NOT
    gd32_crc() — the parser's — so the faithful case is a test of gd32_crc too (computed once per image: it is slow)."""
    if img not in _REF:
        _REF[img] = _crc_ref(img)
    statuses = statuses or {}
    out = ["flash %s %x %x" % ("backup" if mode == "data" else "bkhash", first, n),
           "NANDBK v2 jedec=98c2 blocks=400 first=%03x n=%03x mode=%s" % (first, n, mode)]
    data = 0
    for bi in range(n):
        bd = 0
        for pg in range(PPB):
            page = (first + bi) * PPB + pg
            buf = img[(bi * PPB + pg) * PAGE:(bi * PPB + pg + 1) * PAGE]
            st = statuses.get(page, 0)
            if not (buf == b"\xff" * PAGE and st == 0):
                bd += 1; data += 1
                if mode == "data":
                    out.append("P %05x %02x %s" % (page, st, base64.b64encode(buf).decode()))
        out.append("B %03x %02x" % (first + bi, bd))
    out.append("NBEND first=%03x n=%03x data=%05x ecc1=00000 ecc2=00000 oip=00000 ms=00000400 crc=%08x"
               % (first, n, data, _REF[img]))
    out.append("> ")
    t = "\r\n".join(out)
    return corrupt(t) if corrupt else t


def _selftest_chunks():
    """The verifier must accept a faithful reply and REJECT every corruption a transfer can produce (R-C3, R-C5); the CRC,
    the bad-block table and the bad mark. Returns (problems, mutants caught)."""
    first, n = 2, 2
    img = bytearray(b"\xff" * (n * BLOCK))
    img[5 * PAGE:5 * PAGE + 4] = b"\x12\x34\x56\x78"          # block 2 page 5
    img[(PPB + 63) * PAGE] = 0x00                             # block 3 page 63
    img = bytes(img)
    st = {first * PPB + 9: 0x10}                              # an erased page whose ECC corrected: must be SENT
    good = _reply(img, first, n, "data", st)
    bad = []
    try:
        r = parse_chunk(good, first, n, "data")
        if r["img"] != img or r["data"] != 3 or r["statuses"] != st:
            bad.append("faithful reply decoded wrong")
    except BadChunk as e:
        bad.append("faithful reply rejected: %s" % e)
    try:
        parse_chunk(_reply(img, first, n, "hash"), first, n, "hash")
    except BadChunk as e:
        bad.append("faithful hash reply rejected: %s" % e)

    def p85(t, f):                     # rewrite the P line of page 0x85 (block 2 page 5, payload "EjRWeP//...")
        return "\r\n".join(f(l) if l.startswith("P 00085 ") else l for l in t.split("\r\n"))
    mutants = {
        "flipped base64 char": lambda t: p85(t, lambda l: l[:13] + ("S" if l[13] != "S" else "T") + l[14:]),
        "non-base64 char": lambda t: p85(t, lambda l: l[:13] + "*" + l[14:]),
        "padding inside the payload": lambda t: p85(t, lambda l: l[:15] + "=" + l[16:]),
        "dropped P line": lambda t: "\r\n".join(l for l in t.split("\r\n") if not l.startswith("P 000ff")),
        "duplicated P line": lambda t: t.replace("B 002", [l for l in t.split("\r\n") if l.startswith("P 00085")][0] + "\r\nB 002", 1),
        "truncated P line": lambda t: p85(t, lambda l: l[:-4]),
        "missing block line": lambda t: t.replace("B 003 ", "X 003 ", 1),
        "wrong block count": lambda t: t.replace("B 002 02", "B 002 01", 1),
        "no NBEND": lambda t: "\r\n".join(l for l in t.split("\r\n") if not l.startswith("NBEND")),
        "radio crc differs": lambda t: re.sub(r"crc=([0-9a-f])", lambda m: "crc=" + ("0" if m.group(1) != "0" else "1"), t),
        "header for another range": lambda t: t.replace("first=002 n=002 mode", "first=003 n=002 mode", 1),
        "reordered pages": lambda t: "\r\n".join(sorted(t.split("\r\n"), key=lambda l: (l[:2] != "P ", l))[::-1]),
    }
    for name, mut in mutants.items():
        try:
            parse_chunk(_reply(img, first, n, "data", st, mut), first, n, "data")
            bad.append("NOT caught: %s" % name)
        except BadChunk:
            pass
    other = bytearray(img); other[7] = 0x00
    try:                               # a second read that disagrees: backup() compares the two CRCs
        r1 = parse_chunk(good, first, n, "data"); r2 = parse_chunk(_reply(bytes(other), first, n, "hash"), first, n, "hash")
        if r1["crc"] == r2["crc"]:
            bad.append("NOT caught: second read differs")
    except BadChunk as e:
        bad.append("second-read fixture rejected: %s" % e)
    if _crc_ref((0x12345678).to_bytes(4, "little")) != 0xDF8A8A2B:   # the published STM32/GD32 unit value for 0x12345678
        bad.append("CRC reference model wrong: %08x" % _crc_ref((0x12345678).to_bytes(4, "little")))
    if gd32_crc(img) != _crc_ref(img) or gd32_crc(img[4 * PAGE:5 * PAGE]) == gd32_crc(img[5 * PAGE:6 * PAGE]):
        bad.append("gd32_crc() disagrees with the bit-by-bit model")
    blk0 = bytearray(b"\xff" * BLOCK)
    for s in range(2):
        blk0[s * 0x400 + 500] = ord("U")
    blk0[0x400:0x402] = (0x123).to_bytes(2, "little"); blk0[0x400 + 250:0x400 + 252] = (0x3f0).to_bytes(2, "little")
    blk0[0x400 + 502:0x400 + 504] = (1).to_bytes(2, "little")
    if parse_bbt(bytes(blk0)) != (1, [(0x123, 0x3f0)]):
        bad.append("bbt parse wrong: %s" % (parse_bbt(bytes(blk0)),))
    marked = bytearray(b"\xff" * (4 * BLOCK))
    marked[0] = 0x00                                          # block 0: one page's col 0 is 0x00 -> data, NOT bad
    for p in range(PPB):
        marked[BLOCK + p * PAGE] = 0x00                       # block 1: every page's col 0 is 0x00, data after it
    marked[BLOCK + 5] = 0x19                                  #   (a real radio's block 35 had this shape) -> data, NOT bad
    marked[2 * BLOCK:3 * BLOCK] = bytes(BLOCK)                # block 2: the whole block 0x00 -> the bad mark
    marked[4 * BLOCK - 1] = 0x00                              # block 3: one 0x00 byte at the very end -> NOT bad
    if bad_marked(bytes(marked), 5) != [7]:
        bad.append("bad-mark detection wrong: %s" % bad_marked(bytes(marked), 5))
    return bad, len(mutants)


def _selftest_arm_inputs():
    """The `nv` parser, the fingerprint's block set, the verify chunking and the image loader each REJECT bad input —
    an incomplete backup and a manifest naming another radio among them."""
    bad = []
    nvline = ("nv: jedec=98/c2 blocks=1024 first=1020 n=4 armed=0 lock=0x38 progs=0 erases=0 refused=2 pfail=0 efail=0"
              " tmo=0 relockfail=0")
    d = parse_nv("nv\r\n" + nvline + "\r\n> ")
    if not d or (d["jedec"], d["first"], d["n"], d["armed"], d["refused"], d["lock"]) != ("98c2", 1020, 4, False, 2, 0x38):
        bad.append("parse_nv decoded the status line wrong: %s" % d)
    for name, line in {"hex region": nvline.replace("first=1020", "first=3fc"), "region past the chip": nvline.replace("first=1020", "first=1022"),
                       "truncated": nvline[:-14], "n=0": nvline.replace(" n=4 ", " n=0 "), "unknown part": "nv: jedec=98/e2 unknown part: no store"}.items():
        if parse_nv(line):
            bad.append("parse_nv accepted: %s" % name)
    chip = bytearray(b"\xff" * ((FP_END + 1) * BLOCK))
    fp0 = fingerprint(bytes(chip))
    # LITERAL block numbers (R-C5): a test derived from FP_FIRST/FP_END would follow a wrong constant and still pass
    for blk, off, must in ((0, 7, True), (376, 0, True), (379, 0x1234, True), (383, BLOCK - 1, True),
                           (1, 0, False), (375, BLOCK - 1, False), (384, 0, False)):
        c = bytearray(chip); c[blk * BLOCK + off] = 0x00
        if (fingerprint(bytes(c)) != fp0) != must:
            bad.append("fingerprint %s a change in block %d" % ("missed" if must else "covers", blk))
    for total, first, n, chunk in ((1024, 1020, 4, 0x40), (2048, 1788, 4, 0x40), (100, 10, 4, 7), (64, 0, 4, 0x40), (64, 60, 4, 0x40)):
        ch = verify_chunks(total, first, n, chunk)
        if [b for c in ch for b in range(c[0], c[0] + c[1])] != list(range(total)):
            bad.append("verify chunks do not cover 0..%d once (first=%d)" % (total, first))
        if any(c[2] != (first <= c[0] < first + n) or c[0] < first < c[0] + c[1] or c[0] < first + n < c[0] + c[1] or c[1] > chunk for c in ch):
            bad.append("a verify chunk straddles the store or is mislabelled (total=%d first=%d)" % (total, first))
    with tempfile.TemporaryDirectory() as td:
        sid = "a1b2c3d4"          # a made-up id: the loader is radio-agnostic (R-S3: no bench serials in code)
        data = bytes(range(256)) * (2 * BLOCK // 256)
        man = {"radio": sid, "complete": True, "jedec": "98c2", "uid": "U1", "blocks_total": 2,
               "sha256_image": hashlib.sha256(data).hexdigest()}
        def case(mutate_man=None, mutate_data=None, name="nand_%s.bin" % sid, uid="U1", jedec="98c2", rehash=False):
            for f in os.listdir(td):
                os.unlink(os.path.join(td, f))
            m = dict(man); dd = data
            if mutate_man: mutate_man(m)
            if mutate_data: dd = mutate_data(dd)
            if rehash: m["sha256_image"] = hashlib.sha256(dd).hexdigest()   # the hash agrees: only the size is wrong
            json.dump(m, open(os.path.join(td, "nand_%s.json" % sid), "w"))
            open(os.path.join(td, name), "wb").write(dd)
            return load_image(os.path.join(td, name), sid, uid, jedec)
        try:
            if case()[0] != data:
                bad.append("load_image returned other bytes")
        except ValueError as e:
            bad.append("load_image refused a faithful image: %s" % e)
        refusals = {
            "another radio's manifest": dict(mutate_man=lambda m: m.update(radio="e5f6a7b8")),
            "incomplete backup": dict(mutate_man=lambda m: m.update(complete=False)),
            "another JEDEC": dict(jedec="98eb"),
            "another UID": dict(uid="U2"),
            "image shorter than the chip": dict(mutate_data=lambda d: d[:-PAGE]),
            "image hashes right, chip size wrong": dict(mutate_data=lambda d: d[:-BLOCK], rehash=True),
            "image does not hash to the manifest": dict(mutate_data=lambda d: d[:5] + b"\x00" + d[6:]),
            "another radio's file name": dict(name="nand_e5f6a7b8.bin"),
        }
        for name, kw in refusals.items():
            try:
                case(**kw); bad.append("load_image accepted: %s" % name)
            except ValueError:
                pass
        if shutil.which("zstd"):
            try:
                case()
                subprocess.run(["zstd", "-q", "-f", os.path.join(td, "nand_%s.bin" % sid)], check=True)
                os.unlink(os.path.join(td, "nand_%s.bin" % sid))
                if load_image(os.path.join(td, "nand_%s.bin.zst" % sid), sid, "U1", "98c2")[0] != data:
                    bad.append("load_image .zst returned other bytes")
            except (ValueError, subprocess.CalledProcessError) as e:
                bad.append("load_image refused a faithful .zst: %s" % e)
    return bad


def _selftest_sim():
    """The protocol functions against SimRadio: a whole-chip backup (the image IS the chip; the bad mark and stock's table
    read back), the arm with its control, verify, and the font load — then each fault the checks exist for (R-C3)."""
    bad, logs = [], []
    log = logs.append
    with tempfile.TemporaryDirectory() as td:
        def run_backup(sim, chunk=0x100):
            info = identify(sim)
            man = new_manifest(info["tag"], None, info, 0, info["total"])
            return backup(sim, log, os.path.join(td, "i.bin"), os.path.join(td, "i.json"), man, chunk, name="selftest"), man
        sim = SimRadio(faults={"corrupt_once": 0x150})
        (img, done), man = run_backup(sim)
        if not (done and man["complete"] and img == sim.chip):
            bad.append("whole-chip backup of the sim: done=%s complete=%s, image %s the chip" % (done, man["complete"], "IS" if img == sim.chip else "is NOT"))
        if man["sha256_image"] != hashlib.sha256(sim.chip).hexdigest() or man["bad_marked_blocks"] != [3, 768]:
            bad.append("manifest wrong: sha256 / bad marks %s" % man["bad_marked_blocks"])
        if man["stock_bbt"] != {"slot": 1, "pairs": [(3, 1000), (768, 1001)]} or man["statuses"].get("%05x" % (5 * PPB + 9)) != "10":
            bad.append("manifest wrong: stock_bbt %s / the corrected erased page not recorded" % man["stock_bbt"])
        if [c["tries"] for c in man["chunks"] if c["first"] == 0x100] != [2]:
            bad.append("a transient corruption was not retried and recovered (tries %s)" % [c["tries"] for c in man["chunks"]])
        if any(not c.startswith(("id", "flash ")) for c in sim.sent):
            bad.append("backup sent a command that is not a read: %s" % sorted(set(sim.sent)))
        rc, rec = arm(sim, img, log, "sim", name="selftest")
        if rc or not rec["verified"] or not sim.armed or "control: wrong fingerprint REFUSED" not in "\n".join(logs):
            bad.append("faithful arm failed: rc=%s rec=%s" % (rc, rec))
        rc, rec = verify(sim, img, 0x100, log, "sim", name="selftest")
        if rc or rec["checked"] != 1020:
            bad.append("verify of an unchanged chip failed: rc=%s checked=%s" % (rc, rec and rec["checked"]))
        sim.chip[1021 * BLOCK + 5] = 0x00                     # the store wrote: reported, never failed
        rc, rec = verify(sim, img, 0x100, log, "sim", name="selftest")
        if rc or [s[2] for s in rec["store"]] != [False]:
            bad.append("verify failed a change INSIDE the store (or missed it): rc=%s store=%s" % (rc, rec and rec["store"]))
        # ---- each fault the checks exist for: the call must FAIL ----
        for fault in ({"corrupt_always": 0x10}, {"hash_wrong": 0x50}):
            (img2, done2), man2 = run_backup(SimRadio(faults=fault))
            if done2 or man2["complete"] or man2.get("incomplete_at") is None:
                bad.append("NOT caught: backup with %s came out complete" % fault)
        for fault, why in (({"arm_any": 1}, "a radio that arms on a wrong fingerprint"),
                           ({"refusal_flips": 1}, "a refusal that changes the armed state"),
                           ({"refusal_other": 1}, "a refusal of a value we did not send"),
                           ({"arm_mute": 1}, "no answer to a wrong fingerprint")):
            s = SimRadio(faults=fault)
            rc, rec = arm(s, img, log, "sim", name="selftest")
            if rc == 0 or not rec or rec["note"] != "control: wrong fp not refused":
                bad.append("NOT caught: %s (rc=%s rec=%s)" % (why, rc, rec))
            if any(c == "nv arm 0x%08x" % fingerprint(img) for c in s.sent):
                bad.append("the real arm was SENT after a failed control (%s)" % why)
        s = SimRadio(); s.chip[380 * BLOCK + 7] ^= 0xFF          # the cal changed since the backup
        rc, rec = arm(s, img, log, "sim", name="selftest")
        if rc == 0 or s.armed or not rec or rec["note"] != "fingerprint differs from the image":
            bad.append("NOT caught: an image of the chip as it WAS armed it (rc=%s armed=%s)" % (rc, s.armed))
        s = SimRadio(); s.chip[200 * BLOCK] = 0x00               # a block outside the store changed: verify must fail
        rc, rec = verify(s, img, 0x100, log, "sim", name="selftest")
        if rc == 0 or not rec or rec["changed"] != [[0, 0x100]]:
            bad.append("NOT caught: verify passed a change outside the store (rc=%s rec=%s)" % (rc, rec and rec["changed"]))
    # ---- the font tables ----
    blob = sim_font_blob()
    s = SimRadio()
    r1 = font_load(s, blob, log, "sim")
    s.cmd("reset")
    r2 = font_confirm(s, blob, log, "sim")
    if r1 or r2:
        bad.append("a faithful font load failed: %s / %s" % (r1, r2))
    if bytes(s.font[:len(blob)]) != blob:
        bad.append("the font window does not hold the blob after the load")
    if any(c.split()[0] not in ("font", "reset") for c in s.sent):
        bad.append("the font load sent a command outside `font` / `reset`: %s" % sorted(set(s.sent)))
    broken = blob[:-1] + bytes([blob[-1] ^ 1])
    if font_crc(broken) is not None or font_crc(b"XFN1" + blob[4:]) is not None:
        bad.append("NOT caught: font_crc accepted a blob with a bad CRC / magic")
    s = SimRadio()
    if font_load(s, broken, log, "sim") is None or s.sent:
        bad.append("NOT caught: a bad blob was loaded (or a command was sent: %s)" % s.sent)
    s = SimRadio(faults={"font_w_fails": FONT_CHUNK})      # the load stops AT the failed write: no later write, no commit
    r = font_load(s, blob, log, "sim")
    if r is None or "`font w 0x%x`" % FONT_CHUNK not in r or s.sent[-1] != "font w 0x%x %s" % (FONT_CHUNK, blob[FONT_CHUNK:2 * FONT_CHUNK].hex()):
        bad.append("NOT caught: a failed `font w` (the load went on: %s)" % (r, ))
    if font_load(SimRadio(faults={"commit_crc": 1}), blob, log, "sim") is None:
        bad.append("NOT caught: a commit with another CRC")
    s = SimRadio(faults={"font_lost": 1})
    if font_load(s, blob, log, "sim") is not None:
        bad.append("font_lost: the load itself failed")
    s.cmd("reset")
    if font_confirm(s, blob, log, "sim") is None:
        bad.append("NOT caught: the tables were lost across the reboot")
    return bad


def selftest():
    t0 = time.time()
    bad, n = _selftest_chunks()
    bad += _selftest_arm_inputs()
    bad += _selftest_sim()
    print("nandlib selftest:", "PASSED (%d chunk mutants caught, + arm/verify/fonts on SimRadio and their faults, %.1f s)"
          % (n, time.time() - t0) if not bad else "FAILED %s" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(selftest())
    print(__doc__)
    sys.exit(2)
