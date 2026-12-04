# Voice encryption

This page specifies how CICADA encrypts a DMR voice call: where in the voice path the cipher sits, the keys, the
in-band IV that lets a receiver join at any point, the timing, what a receiver does when frames are lost, and how
all of it is tested.

> Encryption is prohibited on amateur bands in most countries. See [DISCLAIMER.md](../../../DISCLAIMER.md) and
> [legal-and-safety.md](../../legal-and-safety.md). All figures here were measured on a bench, into dummy loads, with the radios inside a shielded box.

## What it is for

To make a call unreadable to anyone without the pair's root, with a key that changes with time and per over, while
the emission stays an ordinary DMR voice call — the same width, modulation and slot timing — so encryption costs no
bandwidth and no range.

## Where the cipher sits

```
mic ─► codec ─► baseband: AMBE+2 encode ─► MCU: encrypt + stamp IV nibble ─► baseband: FEC, framing, 4FSK ─► air
air ─► baseband: 4FSK, FEC ─► MCU: decrypt ─► baseband: AMBE+2 decode ─► codec ─► speaker
```

The baseband's MCU-relay mode hands the MCU every compressed 20 ms voice frame and takes one back (see
[../architecture.md](../architecture.md#the-transmit-path)). The cipher runs on the compressed bits, so it runs over
the fewest bits that still carry the speech, and the vocoder stays in silicon.

The stock D878 uses the same relay for its own AES feature: AES in OFB mode with a static key from the codeplug. CICADA
uses AES-256 in CTR mode with keys derived from time; the two do not interoperate (a stock radio receives CICADA's
bursts and decodes noise).

## Frame geometry

| Unit | Length | Contents |
|---|---|---|
| sub-frame | 20 ms | one AMBE+2 frame: 49 voice bits (the relay carries it as 9 bytes) |
| burst | 60 ms per time slot (27.5 ms on air) | 3 sub-frames |
| superframe | 360 ms | 6 bursts = 18 sub-frames |

Of a sub-frame's 49 bits, the baseband takes four (information bits 45–48) from a side nibble of the relayed frame.
On an encrypted call that nibble carries the in-band IV channel. So each 20 ms carries 45 bits of encrypted speech
and 4 bits of IV: 200 bit/s of the 2450 bit/s stream. (On a clear call the nibble carries the vocoder's own four
bits.)

## Keys

| Input | Where it comes from |
|---|---|
| root | pairing ([pairing.md](pairing.md)) |
| channel key | `HKDF-SHA256(salt "AESFH/chan/v1", ikm = root, info = net)`, net = (channel kHz << 4) \| colour code |
| time slot | the start second of the current 8 s hop dwell, divided by 30; computed whether or not the channel hops |
| IV | 32 bits: `role << 31 | over << 12 | superframe` |
| sender | the transmitting radio's 24-bit DMR ID: the SRC of the call's own LC |

For each superframe:

```
K_enc ‖ K_mac = HKDF-SHA256(ikm = channel key, salt = time slot (8 B, big-endian) ‖ IV (4 B),
                            info "AESFH/keys/v2" ‖ sender DMR ID (3 B, big-endian))
keystream     = AES-256-CTR(K_enc, counter block = IV (4 B) ‖ sub-frame index 0–17 (4 B) ‖ 0 (8 B))
voice bits    = voice bits XOR keystream
```

### The sender

The transmitter keys every superframe for its own DMR ID, read from the LC it puts on the air, so the key's sender
and the talker every receiver sees are one value. The receiver takes the talker from the call's LC: the voice LC
header at call start, the embedded LC that every superframe repeats, or the terminator. Its phase lock needs only the
in-band IV, so it can lock before it knows the talker, but it decrypts nothing until the LC names one. A frame whose
place in the stream is known waits for the talker in the output queue (the same 18 sub-frames as the call-start hold)
and is decrypted when the talker arrives; one that waits longer is released muted. Voice frames carry no
authentication tag, so the receiver never guesses a talker.

A talker that changes in the middle of a received call (a new over whose start was missed) is a new key: frames the
previous talker's key decrypted that have not been played yet are muted, and nothing after the change is decrypted
under the previous key. Each call's receive starts with no talker; nothing carries over from the previous call.

Why: each radio draws its IVs from its own space, so in a net of more than two radios two members can send on the same
IV. The sender in the derivation keeps their keystreams unrelated without spending IV bits on a member number.
Radios running the earlier `"AESFH/keys/v1"` derivation (no sender) cannot open these calls, and the other way round:
every radio of a net is updated together.

`K_mac` is derived but not used: there is no room for a tag in a voice frame (see
[../security-model.md](../security-model.md#limits)).

### The IV

- **`role`** (bit 31) is 0 or 1, assigned to the two radios at pairing. Each radio's IVs come from its own half of
  the space, so the two can never collide; and the sender in the key keeps two radios apart even when their IVs do.
- **`over`** (bits 30–12) is a per-radio counter. It is persisted before use in a power-loss-safe log in internal
  flash (two pages, append-only, each record written with its complement), so after any reboot or power cut the next
  over starts above every value that might have been used.
- **`superframe`** (bits 11–0) starts at 0 at key-up and advances by one every 360 ms. 4096 superframes is 1474.6 s;
  an over that reaches the end stops sending keystream rather than carry into the next over's IVs. The 300 s PA
  interlock ends every over long before that.

A radio with no role, or one that cannot record its counter, refuses to key encrypted ("NO KEY: PAIR FIRST"); so
does one whose clock was never set ("NO KEY: CLOCK NOT SET"), and one whose DMR ID is not the one frozen with its net
key ("DMR ID NOT THE NET'S"; see [pairing.md](pairing.md#the-net-identity)).

## The in-band IV channel

Every superframe carries its whole IV, so a receiver can lock from any point in a call.

- The 36-bit word is the 32-bit IV followed by a CRC-4 (x⁴ + x + 1).
- It is split into three 12-bit groups, each Golay(24,12)-coded, and the three 24-bit codewords are interleaved into
  18 nibbles: one nibble per sub-frame of the superframe.
- The receiver decodes the newest 18 nibbles at every sub-frame. A window that decodes and passes the CRC is a
  *candidate*; the CRC rejects most of the Golay decoder's mis-corrections.

## Call start: the PI header

At the start of an encrypted call the transmitter sends a DMR privacy-indicator (PI) header. Its fields carry the
algorithm (AES-256), a key ID equal to the **low byte of the time slot**, and the message indicator equal to the
over's **first IV**.

The receiver rebuilds the sender's full time slot from that byte and its own clock (within ±127 slots, about an hour
either way), so for the key alone the two clocks need only agree to well inside an hour. (Hopping needs far closer
agreement; see [time-sync.md](time-sync.md).) With a clock three hours wrong, no frame decodes.

## Receiving

1. **PI anchor.** With the PI header received, the receiver knows the exact nibble sequence the first superframes
   must carry. It searches the received nibbles for a unique position where the newest six match, and locks there —
   on the bench, within about 9–13 sub-frames.
2. **Hold, then decrypt.** Until it locks, the receiver holds the call's first frames instead of muting them. At the
   lock it decrypts them in order and plays them, so a call plays about a quarter of a second late and nothing is
   thrown away. The hold is capped at 18 sub-frames (0.36 s); past that the oldest held frame is released muted.
3. **Blind lock.** Without the PI header (a late join, a lost header), the receiver locks when two consecutive
   candidates are one superframe apart: the second must equal the first advanced by one. A random window passes that
   test about once in 2³²; candidates are kept in a ring of 16, so a lost window in between does not reset the search.
4. **Free-wheel.** Once locked, the receiver advances its IV every superframe whether or not the window decoded, and
   re-keys from it. Noise cannot knock a locked receiver out of step. A decodable window that disagrees is adopted
   only on a second agreeing one; sustained disagreement drops the lock and starts a blind re-acquire.
5. **Late joins across a slot boundary.** When a blind lock adopts an IV, the receiver works out which time slot that
   IV was keyed in, so frames held from before the lock decrypt under the right key.
6. **The nibble guard** (Hopping > Advanced > Garble Mute, default on). Each sub-frame's nibble is known once locked,
   so the receiver checks the air frame by frame without the key. Four disagreeing nibbles in a row mean the air has
   left this IV stream — typically a new over after a missed end of call — and the output is muted until three agree
   again or a new lock is made. On burst-hopping calls the guard learns which burst positions the hops damage and
   judges by the others.
7. **Call end.** The terminator ends the call and its crypto session together.

## Measured

On the bench (two radios into attenuators, at a realistic link level, the front-panel receive path):

- encrypted overs arrive whole, and about 98 % of voice sub-frames decrypt bit-exact against a known pattern
  (97.3–98.6 %, n = 12 overs); the same receiver takes a clear over at about 99 %, so encryption costs about one
  point;
- over 290 s streaming tests, encrypted and clear fixed-channel figures were within noise of each other (n = 1 over
  per arm and direction);
- with a wrong key, 0.0 % of sub-frames decode (the control run before and after).

## How it is tested

| Where | Test |
|---|---|
| crypto-core | `test_kdf_v2` (the sender in the derivation: pinned vectors, two senders on one IV), `test_voice_talker` (through the session: pinned keystream, two senders on one IV, nothing decrypted without a talker, a late talker releases what waited, a talker change mid-call; six injected faults), `test_iv_reuse` (no IV is used twice, across both roles; injected faults: a short IV span, no role bit), `test_iv_advance`, `test_iv_lease` (a power cut at any write), `test_sfc_wrap` (the end of an over's IV space), `test_voice_v3_e2e` (encrypt to decrypt under loss), `test_v3_pianchor` and `test_v3_multicand` (on real captured overs), `test_v3_reacq`, `test_voice_slot` (the slot from the PI key ID), `test_interop` (another channel's key gets nothing) |
| firmware gates | every key-down draws a fresh IV through one chokepoint, keys for the SRC of its own LC, and the receiver keys for the LC's talker (`check_nonce_freshness`); `nidhost` (the frozen DMR ID, its migration and a downgrade to the previous release); `callhost` (the talker from captured LC bursts); the IV lease page stays put across firmware updates (`check_flash_map`); the 300 s limit stays far below the IV space (`check_keydown_caps`) |
| bench | `qualify` (three calls before any measurement), `vbert` (a streaming bit-error test with a known pattern, encrypted and clear, fixed and hopping, both directions, controls first and last), `ivlease` (no IV re-issued across a reboot), `uirx` (the front-panel receive path decrypts) — see [../../bench/recipes.md](../../bench/recipes.md) |
