#!/usr/bin/env python3
"""armrun.py <port> <scenario> — run a receive-arm sequence and report whether it actually armed.

ONE SOURCE OF TRUTH for the arm sequences. golden_wire calls this and reads the verdict; it does not
carry its own copy of the steps. Adding a mode is a table row here, nowhere else — the same
data-not-duplicated-code principle being applied to the firmware's three hand-written RX arms.

WHY IT IS NOT mon_client.py's CLI: that CLI takes (port, command, read_secs) and cannot set idle_gap, so it returns as
soon as the console goes quiet. An SCT boot is silent for a long stretch mid-load (idle_gap >= 45 for SCT boots), so an
arm that does a FORCED personality reload is cut off right after "booting SCT mode 3 ..." and reported as "the arm
never happened"; a faster arm survives only by luck.

Prints the full transcript, then ARM_OK or ARM_FAIL as the last line.
"""
import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "firmware", "tools"))   # mon_client.py: a checkout keeps it in firmware/tools/, the bench host beside this file
from mon_client import Mon

# (command, read_secs, idle_gap).  idle_gap must exceed the longest SILENT stretch of the command,
# not its total duration — an SCT boot is quiet for tens of seconds while the blob loads.
ARMS = {
    # `dmr2 rx d<secs>` is the live listen. TWO deliberate differences from the older `rxc2 <cc>` arm, stated rather
    # than assumed:
    #   * it takes a DURATION and reads CC from the radio's configured colour code (g_dmr_cc, default 1);
    #   * `sct boot 0` is an EXPLICIT step: dmr2's entry only boots when the SCT is not already loaded, so on a warm
    #     chip the "17 01" this scenario greps for would never appear and a HEALTHY arm would report ARM_FAIL.
    #     `analog_rx` below does it the same way.
    "rx": dict(expect="17 01", steps=[
        ("rf full", 30, 8), ("rf freq 439000", 20, 5), ("audio rx", 25, 6),
        ("sct boot 0", 90, 45), ("sct tape", 20, 5), ("dmr2 rx d30", 70, 20)]),
    # No `dpmr_rx` or `rxhunt` arm: the firmware commands they drove (`voice dpmr rx`, `voice dmr rxhunt`) are gone,
    # not renamed, with no dmr2 equivalent — an arm that can only report ARM_FAIL is worse than none, and repointing it
    # would invent a replacement and call it the old measurement.
    # The finding they carried is kept because it is NOT about dPMR: a forced personality reload
    # (g_sct_force_reload) re-streams tens of KB through a 3000-BYTE ring and EVICTS the arm, so such
    # a sequence needs `sct tape wrap` — which keeps the MOST RECENT bytes — not plain `sct tape`.
    # That is a property of the RING and applies to any forced reload.
    "analog_rx": dict(expect="", steps=[
        ("rf full", 30, 8), ("rf freq 439000", 20, 5), ("sct boot 0", 90, 45),
        ("sct tape", 20, 5), ("audio rx", 90, 30)]),
}

port, scen = sys.argv[1], sys.argv[2]
arm = ARMS[scen]
m = Mon(port)
out = ""
for cmd, secs, gap in arm["steps"]:
    out += m.cmd(cmd, read_secs=secs, idle_gap=gap)
m.close()

# REPORT TAPE COMPLETENESS. The tape is a fixed 3000-RECORD ring at one record per BYTE and it tracks its own overflow
# in g_tape_lost. A truncated capture is NOT a short capture — it is a DIFFERENT WINDOW of the same wire, so comparing
# two of them manufactures "structural divergence" out of nothing (measured: one arm overflowed by 16306 bytes while the
# next two fit in 782/826 records with lost=0, the firmware's own frame count 139 in BOTH complete runs — which reads,
# wrongly, as "the arms are non-deterministic").
st = Mon(port)
stat = st.cmd("sct tape stat", read_secs=20, idle_gap=6)
st.close()
lost = 0
mm = re.search(r"lost=(\d+)", stat)
if mm:
    lost = int(mm.group(1))
wrap = "(wrap)" in stat
print(" ".join(stat.split())[:140])
print(f"TAPE_LOST={lost} TAPE_WRAP={1 if wrap else 0}")

print(out)
ok = (arm["expect"] in out) if arm["expect"] else bool(out.strip())
print("ARM_OK" if ok else "ARM_FAIL")
