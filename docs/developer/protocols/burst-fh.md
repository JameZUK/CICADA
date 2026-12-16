# Burst frequency hopping

This page specifies burst hopping: on an encrypted call, the channel changes every 1, 2, 3 or 6 TDMA bursts — as
often as every 60 ms — instead of every 8 s dwell. It covers the clock both radios read off the air, the schedule,
the rendezvous that lets a receiver rejoin, the timing, the failure handling and the tests.

> Frequency hopping is restricted on amateur bands. See [DISCLAIMER.md](../../../DISCLAIMER.md) and
> [legal-and-safety.md](../../legal-and-safety.md). All figures here were measured on a bench, into dummy loads, with the radios inside a shielded box.

## What it is for

A channel that moves every burst gives a follower no time to follow. It is a per-channel setting (Channel >
Hopping: Off / Slow / Burst 1 / 2 / 3 / 6, the number being the bursts per hop). It needs encryption on, because its
clock is the cipher's IV, and both radios' channels must have the same setting and run the same firmware.

During a burst-hopping call the main screen shows the channel on the air, the hop strip, and the measured hop rate:

<img src="../../../assets/screens/main_burst_live.png" width="320" alt="The main screen during a burst-hopping call">

It is a **long-range, weak-signal mode.** At a realistic link level it decodes as well as a fixed channel; at close
range it loses roughly a third of the voice (see [Failure handling](#failure-handling)). Slow hopping
([slow-fh.md](slow-fh.md)) is the default.

## The clock

Both radios need the same burst number without exchanging anything. The v3 voice IV already counts superframes
within an over (its low 12 bits; see [voice-encryption.md](voice-encryption.md#the-iv)), and a superframe is 6 bursts
of 3 sub-frames, so:

```
burst = (IV & 0xFFF) × 6 + sub-frame / 3
```

That is the same number in the transmitter's encrypt state and in a **locked** receiver's decrypt state. No event
counter is involved; two counters that each count events measurably drift apart.

## The schedule

```
rendezvous(burst) = (burst / 6) mod 16 < 4                       first 4 superframes of every 16
channel(burst)    = the slow-hop channel                          if rendezvous
                  = plan[ HMAC-SHA256(channel key, "AESFH/bursthop/v1" ‖ slot (8 B) ‖ (IV & ~0xFFF) (4 B)
                                      ‖ burst / every (4 B) ‖ net (4 B))[0..7] mod N ]   otherwise
```

- The label is separate from slow hopping's, so the two sequences are unrelated.
- `IV & ~0xFFF` (the role and the over counter) makes every over a fresh sequence.
- `every` is the setting (1, 2, 3 or 6): the channel holds for that many bursts.
- **The rendezvous.** 4 superframes of every 16 (1.44 s of each 5.76 s, a quarter of the call) sit on the slow-hop
  channel. The call's head is always a rendezvous. A receiver that missed the header, joined late or lost the call
  parks on the slow-hop channel and can lock in one visit. The price is fewer hops per second: about 12.7 a second on
  average at Burst 1.
- **Two-band plans.** Each burst hops inside the band of the current slow-hop channel; the call changes band when the
  slow schedule does.

## Timing

| Step | When |
|---|---|
| transmit retune | in the radio's own off-slot, for the burst actually going on air next (not the frame just encrypted, which is several bursts ahead) |
| keyed retune order | write the new frequency, then drop and raise the transmit enable back to back (about 4–5 µs off), so the edge does not reach the microphone audio as a click |
| transmit band change | only in the first 20 ms after the radio's own slot ends, taken on the first pass inside that window |
| receive retune | the receive arm leads its burst by two, so it is on the channel before the burst arrives |
| receive re-latch | before a burst that does *not* hop (the rendezvous, most bursts at Burst 3 or 6) the receiver latches the same frequency again |
| TX Lead-in (Hopping > Advanced, default Full) | the transmitter keeps its carrier on between bursts on a hopping channel, so the far receiver is not sitting in noise when a burst begins |

## Failure handling

- **Close-range loss.** Each latch of a new frequency restarts the RF chip's receiver, which resets its automatic gain
  control. With a strong signal the first half of the burst arrives compressed. No documented register stops the
  restart without deafening the receiver. This is a property of the RF chip; it costs nothing at a realistic link
  level.
- **A damaged first frame.** A locked receiver knows the IV nibble every sub-frame must carry, so it checks the first
  sub-frame of each hopped burst for damage. Every miss is counted. With **Hop Conceal** on (Hopping > Advanced,
  default off), a damaged frame is replaced by the one before it; that hides the damage but the repeated frame itself
  makes audible pops, which is why it is off.
- **A lost thread.** A receiver that loses lock waits on the slow-hop channel for the next rendezvous.
- **The end of an over.** The sender lands the end-of-call burst whole on the receiver's channel, and the receiver
  returns to the slow-hop channel on it, so a quick second press is heard.
- **The nibble guard** learns, per call, which burst positions the hops damage and judges by the others, so hop
  damage does not trip it while a wrong key stream still does
  ([voice-encryption.md](voice-encryption.md#receiving)).

## Measured

On the bench, two radios into attenuators, encrypted, sub-frames decrypted bit-exact:

| Case | Result |
|---|---|
| realistic link level, Burst 1 | 97.7 / 96.9 / 97.7 % (n = 3) against 97.1–97.7 % on a fixed channel first and last |
| just above the receiver's weak edge, Burst 1 | 96.3–97.1 % against 97.7 % fixed; on the edge 91.4 / 93.4 % against 94.0 / 96.3 % |
| 240 s overs, one band, Burst 1 | VHF 98.7–99.3 %, UHF 95.4–99.3 % (n = 2 per direction) against 99.58–99.83 % fixed |
| 240 s overs, two bands, Burst 1 | 88.0–95.1 % (n = 5, both directions) against one-band controls of 87.9–91.3 % |
| the whole of 400–480 MHz (2000 × 40 kHz), 20 s overs | 92.7 % (n = 1), 0 failed hops |
| a receiver knocked off mid-call, no header | rejoined 4 of 4 at the first rendezvous, 3.7–5.75 s after the interruption |
| a receiver whose clock is 38 s wrong, 64 channels, 18 s overs | heard none of the later rendezvous visits in 3 of 3 (0 bursts); the shared clock heard all of them, 66 bursts, in 2 of 2 |
| close range (radios side by side) | about 70–86 % |

## How it is tested

| Where | Test |
|---|---|
| crypto-core | `test_burst_fh` — the shared clock, the schedule, the rendezvous, concealment; injected faults (a wrong label, a moved rendezvous, concealment that does not conceal) must fail |
| host | `bfhtxclkhost` (the transmit clock), `bfhrvhost` (the rendezvous and the receiver's re-latch), `fhbandhost`, `hopbandshost` |
| gates | `check_fh_timing` (the fast retune's lock wait is a deadline that fits the guard time); the keyed hop order and the receive re-latch are pinned by gates with their own fault injections |
| bench | `vbert` with burst hopping (the streaming bit-error test, controls first and last), its interruption mode for the rejoin, `txtransport` (each burst's channel as seen by an independent receiver), `fhrejoin` (a cold receiver follows a call; its control, a receiver whose clock is wrong by more than a dwell, must hear none of the call's later rendezvous visits, which only the shared clock can find: `hop burst`'s `rv-later=` counts the later-visit bursts a receiver delivered) — see [../../bench/recipes.md](../../bench/recipes.md) |
