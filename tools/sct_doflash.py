#!/usr/bin/env python3
"""sct_doflash.py — BUILD and STAGE an SCT3258 baseband image for `benchctl run sctflash` (it no longer touches a radio).

THE DRIVER IS tools/sct_flashdrv.py (one copy, with a fault-injected --selftest), and the ONLY thing that runs it on a
radio is bench/recipes/sctflash.py (R-B1: a driver copied to the lab and run there directly is a bench action outside
benchctl). This tool keeps the half that needs the dev box: the vendor .hex is gitignored and lives here, so the
WritFlash blocks are built here (sct_flash.build — the validated vendor-derived stream) and copied to the lab's staging
directory (STAGE) as <name>.json + .bin.

  sct_doflash.py <fw.hex> [--erase-mode 7] [--name <stage name>]
      -> prints the probe and flash commands, e.g.
         benchctl run sctflash who=rx probe=1
         benchctl run sctflash who=rx image=SCT3258TD_UpdateFlash_V2_01_07BA_20190822 yes_erase=1

Erase mode 7 (EraseUserFlashNoVocode) is the proven one: it leaves the System bank (V2.01.06PE) bootable — the recovery
net — and the vocoder blobs and Activation. The full sequence, and why each gate exists, is in sct_flashdrv.py.
"""
import json
import os
import re
import shlex
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchlib as _B
import private_ref   # the vendor-derived image parsers are not distributed
sys.path.insert(0, private_ref.path("re/sct3258-vendor-update"))
from sct_flash import build, ERASE_NAMES

# The bench host and the harness directory there, from the site file (lab.host / lab.dir; benchlib reads it)
LAB = _B.site()["lab_host"]
STAGE = _B.site()["lab_dir"] + "/sctflash"      # where `benchctl run sctflash image=<name>` looks


def opt(n, d):
    return sys.argv[sys.argv.index(n) + 1] if n in sys.argv else d


def ssh(cmd, t=600):
    return subprocess.run(f"ssh {LAB} {shlex.quote(cmd)}", shell=True,
                          capture_output=True, text=True, timeout=t).stdout


def main():
    if len(sys.argv) < 2 or sys.argv[1].startswith("--"):
        print(__doc__)
        return 2
    path = sys.argv[1]
    mode = int(opt("--erase-mode", "7"))
    name = opt("--name", re.sub(r"[^A-Za-z0-9_]+", "_", os.path.splitext(os.path.basename(path))[0]))
    frames, st = build(path, mode)
    blocks, blob = [], bytearray()
    for nm, ty, b in frames:
        if nm != "WritFlash":
            continue
        addr = (b[1] << 16) | (b[2] << 8) | b[3]
        blocks.append([addr, len(blob), b[4]])
        blob += b[5:]
    if not blocks:
        print("REFUSING: %s produced no WritFlash blocks" % path)
        return 1
    import hashlib
    meta = {"blocks": blocks, "erase": 0x01 | (mode << 1), "erase_mode": mode,
            "erase_name": ERASE_NAMES.get(mode, "?"), "source": os.path.basename(path),
            "source_sha256": hashlib.sha256(open(path, "rb").read()).hexdigest(),
            "blob_sha256": hashlib.sha256(bytes(blob)).hexdigest(), "bytes": len(blob)}
    print(f"BUILT {os.path.basename(path)}: {len(blocks)} WritFlash blocks, {len(blob)} B, span "
          f"0x{blocks[0][0]:06x}..0x{blocks[-1][0]:06x}; erase mode {mode} = {meta['erase_name']} "
          f"(frame 93 {meta['erase']:02x})")
    import tempfile
    tdir = tempfile.mkdtemp(prefix="sctflash_")
    tmp = os.path.join(tdir, name)                    # the staged files carry exactly <name>: the recipe's image=<name>
    json.dump(meta, open(tmp + ".json", "w"))
    open(tmp + ".bin", "wb").write(bytes(blob))
    ssh(f"mkdir -p {STAGE}")
    rc = subprocess.run(f"scp -q {shlex.quote(tmp)}.json {shlex.quote(tmp)}.bin {LAB}:{STAGE}/", shell=True).returncode
    os.remove(tmp + ".json"); os.remove(tmp + ".bin"); os.rmdir(tdir)
    if rc:
        print("STAGING FAILED (scp rc=%d)" % rc)
        return 1
    print(f"STAGED as {STAGE}/{name}.json + .bin (blob sha256 {meta['blob_sha256'][:16]})")
    print(f"  probe first (non-destructive): benchctl run sctflash who=<tx|rx> probe=1")
    print(f"  then:                         benchctl run sctflash who=<tx|rx> image={name} yes_erase=1")
    return 0


if __name__ == "__main__":
    sys.exit(main())
