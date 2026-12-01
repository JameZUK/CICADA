# Bench results

This page holds the full measured results behind the summary in the [README](../../README.md): every figure, with
the conditions it was taken under and how many runs it rests on.

> Read [DISCLAIMER.md](../../DISCLAIMER.md) and [legal-and-safety.md](../legal-and-safety.md) first. Encryption and
> frequency hopping are prohibited or restricted on amateur bands.

## Conditions

- Two radios a short distance apart **inside an RF-shielded box**, each transmitting into a dummy load or an
  attenuator.
- The figures say nothing about range or about behaviour on air.
- *n* is the number of runs, overs or exchanges behind a figure.

## Results

| Capability | Bench result |
|---|---|
| **Encrypted voice** | At a realistic signal level, about 98 % of voice sub-frames decrypt bit-exact against a known test pattern (97.3–98.6 %, n = 12 overs in 3 runs). The same receiver takes a clear call at about 99 % (n = 6). A wrong key decodes 0.0 %, and with one radio's clock 3 hours wrong, 0 of 1,140 test frames decoded. |
| **A conversation from the PTT button** | 18 of 18 overs decoded, the radios taking turns in both directions (87.5–95.6 % of sub-frames). |
| **Slow hopping** (a new channel every 8 s) | The retune takes 123 µs mid-call. From the button on a six-channel plan every frame decoded (368 of 368 and 676 of 676, one over each way). 60 s overs crossing about seven channel changes: 98.5–98.7 %. |
| **Burst hopping** (a new channel every 60 ms) | Sustained 240 s overs at a realistic signal level, hopping on every burst: VHF 98.7–99.3 % and UHF 95.4–99.3 % (n = 2 per direction), against 99.6–99.8 % for an encrypted fixed channel run first and last. Hop sets have spanned the whole of 400–480 MHz (2,000 channels). |
| **Cross-band hopping** (VHF and UHF in one call) | Slow hopping: 95.8–98.5 % delivered in 60 s overs with 2–4 band changes each (n = 4). Burst hopping: 88.0–95.1 % in 240 s overs (n = 5, both directions), against 87.9–91.3 % for one-band controls. |
| **Pairing over the air** | The Pair Radios wizard finished on both radios 8 of 8 times. A wrong code was refused by key confirmation, and a cancel left both radios unchanged (n = 1 each). |
| **Range test** (Radio Check) | On a two-band burst-hopping channel, 10 of 10 exchanges completed (request, report, echo of your voice). Asked without anyone talking, the other radio keyed no echo, 4 of 4. |
| **Time sync** | A correction lands within 7–31 ms of its target (n = 3). A synced pair stays within about ±10–20 ms (4 of 4 corrections). A radio re-syncs to its net on its own after a reboot (4 of 4). |
| **Authenticated control messages** | A message to one radio is resent until acknowledged, as DMR confirmed data is: 9 of 9 acknowledged at the first attempt. The silent Radio Check ping answered 20 of 20 at the first attempt. |
| **DMR data against an outside reference** | Against a signal generator written from the ETSI standard, one radio decoded byte-exact 50 of 50 at every test level. Each radio's own transmissions were decoded bit-exact 10 of 10 by an independent receiver. |
| **FM** | A DMR to FM channel change takes 100–112 ms (12 readings). CTCSS and DCS squelch open on the right tone or code (3 of 3 each) and stay shut on a wrong one. |

## Limits worth knowing

- **Burst hopping is a weak-signal mode.** At close range the RF chip's receiver restarts at every hop and loses about
  a third of the sub-frames, so slow hopping is the default.
- **Two radios very close together overload each other's receivers.** That costs data (pairing, reports) before it
  costs voice. Keep them two or three metres apart.
- Everything in the table was measured on radios. Some newer features are tested on the host only, and the user guide
  says so where it matters.
