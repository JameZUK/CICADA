# Bench results

This page holds the full measured results behind the summary in the [README](../../README.md): every figure, with
the conditions it was taken under and how many runs it rests on.

> Read [DISCLAIMER.md](../../DISCLAIMER.md) and [legal-and-safety.md](../legal-and-safety.md) first. Encryption and
> frequency hopping are prohibited or restricted on amateur bands.

## Conditions

- Two radios (four, for nets) a short distance apart **inside an RF-shielded box**, each transmitting into a dummy
  load or an attenuator.
- The figures say nothing about range or about behaviour on air.
- *n* is the number of runs, overs or exchanges behind a figure.

## Results

| Capability | Bench result |
|---|---|
| **Encrypted voice** | At a realistic signal level, about 98 % of voice sub-frames decrypt bit-exact against a known test pattern (97.3–98.6 %, n = 12 overs in 3 runs). The same receiver takes a clear call at about 99 % (n = 6). A wrong key decodes 0.0 %, and with one radio's clock 3 hours wrong, 0 of 1,140 test frames decoded. |
| **A conversation from the PTT button** | 18 of 18 overs decoded, the radios taking turns in both directions (87.5–95.6 % of sub-frames). |
| **Slow hopping** (a new channel every 8 s) | The retune takes 123 µs mid-call. From the button on a six-channel plan every frame decoded (368 of 368 and 676 of 676, one over each way). 60 s overs crossing about seven channel changes: 98.5–98.7 %. |
| **Burst hopping** (a new channel every 60 ms) | Sustained 240 s overs at a realistic signal level, hopping on every burst: VHF 98.7–99.3 % and UHF 95.4–99.3 % (n = 2 per direction), against 99.6–99.8 % for an encrypted fixed channel run first and last. Hop sets have spanned the whole of 400–480 MHz (2,000 channels). A call that fades part-way (1.3.1), with a test build whose transmitter vanishes 8 s into a 20 s over: a 0.3 s fade cost 0.06–0.5 s of the call and a 1.5 s fade 1.5–1.6 s (n = 6 overs each), against 3.4–8.9 s and 3.1–8.9 s with 1.3.0's receiver (n = 3 and 6, run first and last). A press 10–40 ms before a channel change keyed on the new channel 18 of 18 times, and the end of the over was heard 18 of 18 (1.3.0: 16 of 36 and 25 of 36, run first and last). |
| **Cross-band hopping** (VHF and UHF in one call) | Slow hopping: 95.8–98.5 % delivered in 60 s overs with 2–4 band changes each (n = 4). Burst hopping: 88.0–95.1 % in 240 s overs (n = 5, both directions), against 87.9–91.3 % for one-band controls. |
| **Pairing over the air** (hybrid post-quantum, protocol version 4) | On the release build and the one before it, 15 of 15 pairings completed: keys equal, plan converged, key, plan and roles kept across a reboot. In a series of ten (6 started from one radio, 4 from the other), from entering the code to PAIRED took 57–81 s, median 63 s (version 3: about 46 s). One started from a radio whose key, stored by v1.1.0, the first boot of v1.2.0 had removed. On earlier builds of the release: 16 of 16, 2 of 2 at Very Low; a wrong code refused by key confirmation and a cancel leaving both radios unchanged, 2 of 2 each. The control (three encrypted calls) decoded 3 of 3 first and last. Protocol details and timings: [pairing](../developer/protocols/pairing.md#measured). |
| **Nets of more than two radios** | Two radios joined a running net, each invited by its master. With four radios on one key, every radio sent to every other (12 directions, 3 overs of 15 s each): on a fixed channel encrypted voice delivered a median 96.8 % (81.5–98.1 %, n = 36 overs, no over lost), against 97.0 % for clear calls run first and last; the encryption added nothing measurable in any direction. The low figures are the same in clear and encrypted calls: into the radio furthest away, and out of one radio with a weaker transmitter. Hopping on every burst over the two-band plan, encrypted voice delivered a median 97.5 % (96.2–97.7 %, n = 35 overs in all 12 directions, no over lost; one more over voided because its sender failed to key). An earlier run of the same test was set aside as disturbed: one radio's reception failed for about an hour, in clear calls as well, and the same run repeated did not show it. Every key-down of the four radios drew its own IV, across 12 key-downs and 12 restarts (18 IVs, n = 3 per radio). Given one time slot and one IV, the four radios derived four different keys, and the same four as one sender derived one key (n = 3 slots). A plan sent from the master reached every member (3 of 3), some through a member that already had it. **Joining over a weak path** (one radio into the furthest one, 2026-12-09): 12 of 12 joins completed on 1.3.0, against 7 of 9 on 1.2.0 run before, between and after; 1.3.0 lost no control message to damage in 12 joins (0–4 damaged rows per join, all repaired), where 1.2.0 lost 19 in 9 joins and 7 of the 9 lost at least one. Both 1.2.0 failures fell in one hour of poor conditions that 1.3.0 was not run in, so the join-completion difference is not proven; the message losses are, since 1.2.0 lost them before and after 1.3.0 ran. From the invitation to the join complete took a median 74.5 s (61–120 s) on 1.3.0 and 126 s (73–289 s) on 1.2.0. Afterwards all four radios were updated to 1.3.0, rejoined into one net, and encrypted voice delivered 98.6–99.5 % in all 12 directions (60 s each, no frame lost). |
| **Range test** (Radio Check) | On a two-band burst-hopping channel, 10 of 10 exchanges completed (request, report, echo of your voice). Asked without anyone talking, the other radio keyed no echo, 4 of 4. |
| **Time sync** | A correction lands within 7–31 ms of its target (n = 3). A synced pair stays within about ±10–20 ms (4 of 4 corrections). A radio re-syncs to its net on its own after a reboot (4 of 4). |
| **Authenticated control messages** | A message to one radio is resent until acknowledged, as DMR confirmed data is: 9 of 9 acknowledged at the first attempt. The silent Radio Check ping answered 20 of 20 at the first attempt. **With error correction (data transport v2, 1.3.0):** at Very Low power on the hop plan, every exchange was answered in two runs of 16 each way and none of 584 messages was refused, where the old transport refused 2 in 3 such runs; the repair fired as designed (51 damaged rows, 28 messages rebuilt), and at the normal level none of 78 messages needed it. The post-quantum key in a pairing offer arrived whole in its first airing 6 of 6 times with its 32 repair units, against 0 of 12 without them (the same build otherwise, tested before and after). Details: [control messages](../developer/protocols/control-messages.md#measured). |
| **DMR data against an outside reference** | Against a signal generator written from the ETSI standard, one radio decoded byte-exact 50 of 50 at every test level. Each radio's own transmissions were decoded bit-exact 10 of 10 by an independent receiver. |
| **FM** | A DMR to FM channel change takes 100–112 ms (12 readings). CTCSS and DCS squelch open on the right tone or code (3 of 3 each) and stay shut on a wrong one. |

## Limits worth knowing

- **Burst hopping is a weak-signal mode.** At close range the RF chip's receiver restarts at every hop and loses about
  a third of the sub-frames, so slow hopping is the default.
- **Two radios very close together overload each other's receivers.** That costs data (pairing, reports) before it
  costs voice. Keep them two or three metres apart.
- Everything in the table was measured on radios. Some newer features are tested on the host only, and the user guide
  says so where it matters.
