#!/usr/bin/env bash
# deploy.sh — push the bench harness to the bench host and verify every file landed. The recipes are version-controlled
# in the repository; they used to be written ad hoc over ssh, which is how a quoting bug shipped a broken script.
#
# WHERE TO comes from the bench's SITE FILE, never from this script (R-S3): its lab.host is the ssh name of the bench
# host and its lab.dir the directory the harness runs from there. `benchlib.py --site` finds the file the same way every
# tool does ($BENCH_SITE, else bench/site.json, else the maintainers' private copy), validates it, and refuses one that
# still holds the example's placeholder seed. The site file itself ships as <lab.dir>/site.json, beside benchlib.py,
# where the bench host's harness reads it — so the code is the same on the bench host as in the repository.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/.." && pwd)
IFS="$(printf '\t')" read -r site host dir <<EOF_SITE
$(python3 "$repo/tools/benchlib.py" --site)
EOF_SITE
[ -n "$site" ] && [ -n "$host" ] && [ -n "$dir" ] || { echo "DEPLOY FAILED — no usable bench site file (above)"; exit 1; }
echo "site: $site -> $host:$dir"
ssh "$host" "mkdir -p $dir/recipes"
scp -q "$here/benchctl.py" "$host:$dir/benchctl.py"
scp -q "$here"/recipes/*.py "$host:$dir/recipes/"
# The settings snapshots are bench INPUTS (`provision chans=snapshots/<file>.json`) and belong to the bench, so they sit
# beside its site file (snapshots/), and are shipped only when that bench has some.
snaps="$(dirname "$site")/snapshots"
if ls "$snaps"/*.json >/dev/null 2>&1; then
  ssh "$host" "mkdir -p $dir/snapshots"
  scp -q "$snaps"/*.json "$host:$dir/snapshots/"
fi

# mon_client.py IS THE CONSOLE: every recipe imports it to talk to a radio. It once was not on this list, so the bench
# host's copy sat frozen for weeks while the repository moved on — a fix to the console layer could be committed,
# believed, and have no effect whatever on the bench (a timeout fix read as WORKING because the radios had recovered by
# themselves, while the change was still on the development machine).
ssh "$host" "mkdir -p $dir/monitor"
scp -q "$repo/firmware/tools/mon_client.py" "$host:$dir/monitor/mon_client.py"
# The TOOLS ship too, and are verified like everything else: a copy made by hand diverges silently, and benchlib carries
# the port/CPS discipline every recipe depends on. One command, one truth. A tool that a recipe runs but this list does
# not name is the failure from the other direction: the bench host keeps running a stale copy (the HackRF chain once ran
# four days on copies that predated a fix, applying gains measured on another radio).
# private_ref.py is the one place the private directory is named: check_rf_init.py (and benchlib, for the maintainers'
# site file) import it, so it lands beside them.
tools="
tools/benchlib.py
tools/private_ref.py
tools/usb_portpower.py
bench/oracle_prefill.py
tools/iocap_stream.py
tools/iqpower.py
tools/fmtone.py
tools/dmrgen.py
tools/refber.py
tools/ambe_resynth.py
tools/iocap_decode.py
tools/iocap_names.py
tools/tapefields.py
tools/capture_legend.json
tools/evt_decode.py
tools/test_evt_tooling.py
tools/test_cps_discipline.py
tools/tinysa.py
tools/sct_flashdrv.py
tools/tsacarrier.py
tools/iodiff.py
tools/check_rf_init.py
firmware/monitor/src/radio/rf.inc.c
tools/rftape_fetch.py
firmware/tools/mon_client.py
firmware/tools/nandlib.py
firmware/tools/nandtool.py
firmware/tools/dfu_send.py
firmware/tools/flash_serial.py
firmware/tools/read_codeplug.py
tools/bench.py
tools/gr_demod.py
tools/burst_timing.py
tools/replay_rx.py
tools/iq2wav_eye.py
"
# The maintainers' PRIVATE inputs: paths inside the private directory (tools/private_ref.py resolves them), which a
# public checkout does not have. Each is shipped and verified when present and reported as absent otherwise — never a
# failure, since nothing a public bench runs needs them.
private="
re/build_sctcap_d878_iocap.py
"
# `set -e` plus a stale entry would be a SILENTLY TRUNCATED DEPLOY: a missing file stopped scp part-way and skipped every
# entry after it, the console client included, and the verify loop below never ran. So a missing source is named, the
# rest still deploys, and the run still FAILS at the end.
missing=0
srcs=""
for t in $tools; do
  if [ ! -f "$repo/$t" ]; then
    echo "DEPLOY LIST DRIFT: $t is listed here but is not in the repo (archived or renamed?)"
    missing=1
    continue
  fi
  srcs="$srcs $repo/$t"
done
for r in $private; do
  p=$(python3 "$repo/tools/private_ref.py" --path "$r")
  if [ -f "$p" ]; then
    srcs="$srcs $p"
  else
    echo "absent (a private input, not in this checkout — not deployed): $r"
  fi
done
for s in $srcs; do
  scp -q "$s" "$host:$dir/"
done

# VERIFY, do not assume. A deploy that silently did not land is how a stale tool gets measured.
bad=0
verify() {   # verify <local file> <path on the bench host>
  want=$(md5sum "$1" | cut -d" " -f1)
  got=$(ssh "$host" "md5sum $2 2>/dev/null | cut -d' ' -f1")
  [ "$want" = "$got" ] || { echo "DRIFT after deploy: $2 repo=${want:0:8} bench=${got:0:8}"; bad=1; }
}
for s in $srcs; do
  verify "$s" "$dir/$(basename "$s")"
done
# The site file, beside benchlib.py: what the bench host's harness reads for every identity and calibration.
scp -q "$site" "$host:$dir/site.json"
verify "$site" "$dir/site.json"
# The flash recipe runs dfu_send.py, which reads DFU_MAXIMG from the firmware's own dfu.inc.c, so the host-side image cap
# is the firmware's number rather than a copy of it.
ssh "$host" "mkdir -p $dir/monitor"
scp -q "$repo/firmware/monitor/src/platform/dfu.inc.c" "$host:$dir/monitor/dfu.inc.c"
verify "$repo/firmware/monitor/src/platform/dfu.inc.c" "$dir/monitor/dfu.inc.c"
# The font tables are a bench INPUT: `provision font=1` streams <lab.dir>/assets/cicada_a.fnt into each radio's flash
# window, so a radio is loaded with the committed blob.
ssh "$host" "mkdir -p $dir/assets"
scp -q "$repo/assets/fonts/cicada_a.fnt" "$host:$dir/assets/cicada_a.fnt"
verify "$repo/assets/fonts/cicada_a.fnt" "$dir/assets/cicada_a.fnt"
# nandlib.py (in the list above) is the NAND backup / arm / verify and font-load protocol the nandbackup and provision
# recipes import (shared with the user tool nandtool.py): it lands beside benchctl.py, on the recipes' import path.
# A REMOTE RADIO'S HOST RUNS mon_client.py TOO — its `--bridge` is the far half of every `ssh:` endpoint. The hosts come
# from the bench host's radios.json ("remote"), so a host added there is deployed and verified here with no edit to this
# file. Pushed FROM the bench host (its ssh configuration holds the key) — the same hop benchctl uses, so a deploy that
# cannot reach it says so before a run does.
for h in $(ssh "$host" "python3 -c 'import json,os;print(\" \".join(sorted({v[\"host\"] for v in (json.load(open(os.path.expanduser(\"$dir/radios.json\"))).get(\"remote\") or {}).values()})))' 2>/dev/null"); do
  ssh "$host" "scp -q -o BatchMode=yes -o ConnectTimeout=15 $dir/monitor/mon_client.py $h:mon_client.py" \
    || { echo "REMOTE DEPLOY FAILED: $h unreachable"; bad=1; continue; }
  want=$(md5sum "$repo/firmware/tools/mon_client.py" | cut -d" " -f1)
  got=$(ssh "$host" "ssh -o BatchMode=yes $h 'md5sum mon_client.py' 2>/dev/null | cut -d' ' -f1")
  [ "$want" = "$got" ] && echo "remote $h: mon_client.py verified" \
    || { echo "DRIFT after deploy: remote $h mon_client.py repo=${want:0:8} got=${got:0:8}"; bad=1; }
done
# RECORD WHAT WAS DEPLOYED. benchctl prints it on every RUN line ("bench code: ..."): a firing case was once read off a
# bench-host benchctl a day older than the fix, and nothing in the run log said so. The site file counts: a dirty one
# marks the revision dirty, like the code.
case "$site" in "$repo"/*) sitepath="$site" ;; *) sitepath="" ;; esac
rev="$(git -C "$repo" rev-parse --short=8 HEAD)$(git -C "$repo" diff --quiet -- bench tools $sitepath || echo '*') deployed $(date -u +%Y-%m-%dT%H:%MZ)"
ssh "$host" "printf '%s\n' '$rev' > $dir/BENCH_REV" || bad=1
[ "$bad" = 0 ] || { echo "DEPLOY FAILED"; exit 1; }
[ "$missing" = 0 ] || { echo "DEPLOY FAILED — the tools list names files that are not in the repo (above)"; exit 1; }
echo "deployed + verified: benchctl.py + $(ls "$here"/recipes/*.py | wc -l) recipes + $(echo $srcs | wc -w) tools + site.json — BENCH_REV $rev"
