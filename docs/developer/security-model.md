# Security model

This page says what CICADA is designed to resist, how, and — just as important — what it does not protect. Read it
before relying on any of it, and read the last line first: **the cryptography has not been independently audited.**

> CICADA is an educational project. Its encryption and frequency hopping are prohibited or restricted on amateur
> bands; see [DISCLAIMER.md](../../DISCLAIMER.md) and [legal-and-safety.md](../legal-and-safety.md). Every figure on
> this page was measured on a bench, into dummy loads and attenuators, with the radios inside a shielded box.

## The idea in one paragraph

Two radios share a secret 32-byte **root** from pairing. From the root, the channel and the time, each radio derives,
without exchanging anything, both the **AES-256 key** for an over and the **frequency** it is on. The hop schedule is
never signalled, negotiated or beaconed. A receiver without the root gets neither the key nor the channel it would
need to attack the key. Stock D878 firmware already has AES, but with a static key typed into the codeplug and a fixed
channel, so one captured key opens every call; CICADA's key moves with time and its channel moves with the key.

## Who it is designed against

| Adversary | Can | Design response |
|---|---|---|
| A passive listener with a DMR scanner or an SDR | receive and record any channel | voice encrypted; channel hops on a schedule only the paired radios can compute |
| A follower jammer or tracker | listen, then retune to follow | the next channel is a keyed function of time; predicting it is recovering the key |
| A barrage jammer | transmit across many channels | must cover the whole hop set; its power per channel falls with the number of channels |
| An active attacker with a radio | transmit, replay, inject control messages, attempt to pair | control messages authenticated and replay-checked; pairing is a password-authenticated exchange with a guess limit |
| Someone holding one of the radios | everything | **not defended** — see [Limits](#limits) |
| A recorder who can later compute discrete logarithms on edwards25519 (a large quantum computer) | record a pairing or a join now, try to recover its key later | the pairing is a hybrid of SPAKE2 and ML-KEM-1024: the recording gives up the code, but the root also needs ML-KEM-1024 broken |
| An attacker who can compute discrete logarithms on edwards25519 *during* a pairing, and transmits on its channel | impersonate a radio in that pairing | **not defended** — see [Limits](#limits); pair where the exchange cannot be received |

## Hard to find

- **No channel to park on.** The hop index is `HMAC-SHA256(channel key, "AESFH/hop/v1" ‖ time slot ‖ dwell counter
  ‖ channel)` mod N, a function of absolute time. Nothing about it is transmitted: there is no control channel to
  monitor, no sync burst to lock onto, no beacon to follow. See [protocols/slow-fh.md](protocols/slow-fh.md).
- **No gap to chase.** A retune inside a call measured 123 µs on hardware, well inside DMR's guard time. Each channel
  carries an ordinary, standards-shaped DMR burst, so nothing stands out to a scanner.
- **Wide hop sets.** A plan holds up to eight frequency ranges, and can span both bands. On the bench, one plan
  covered all of 400–480 MHz (2000 × 40 kHz) and 136–174 MHz (1520 × 25 kHz).
- **Burst hopping.** On an encrypted call the channel can change on every 60 ms TDMA burst instead of every 8 s dwell.
  See [protocols/burst-fh.md](protocols/burst-fh.md).
- **Each channel is its own net.** The schedule is keyed by the channel's frequency and colour code, so radios on
  different channels hop independent sequences even over the same plan.

## Hard to jam

- A **follower jammer** must know where the signal goes before it gets there. That is equivalent to knowing the key.
- A **barrage jammer** must cover every channel in the set at once; spreading one transmitter over N channels divides
  the power it puts on any one of them by N. The hop set is a setting, so N is the operator's choice.
- **Nothing to spoof.** A scheme that signals its hop pattern or follows a beacon gives an attacker a target: corrupt
  the sync and the link drops without out-powering it. CICADA's schedule depends only on the shared clock and key.

## Hard to decrypt

- **AES-256 in CTR mode** over the compressed voice bits, between the vocoder and the modulator, so the emission is
  the same width and shape as a clear DMR call.
- **A key per over, per superframe, per sender and per channel.** The over's key material is
  `HKDF-SHA256(channel key, salt = time slot ‖ IV, info = the sender's DMR ID)`, re-derived every 360 ms superframe
  from that superframe's IV. The sender is the transmitting radio's DMR ID, the source its call's LC carries; a
  receiver decrypts nothing until the LC names the talker, and never guesses one.
  The channel key is `HKDF-SHA256(root, channel identity)`, so a radio on another channel can neither follow nor
  decrypt a net it shares the root with.
- **The key moves with time.** The time slot is 30 s; an over keys from the slot it starts in.
- **No keystream reuse.** Each over's first IV comes from a per-radio counter that is stored before use and survives
  reboots and power loss, so an IV is never issued twice. The IV space is split in two by a role bit that pairing
  assigns, so the two paired radios can never draw the same IV; and because the key names its sender, two radios that
  did draw the same IV would still not share keystream. In a net of more than two, every radio that joined takes
  role 1, so two members can draw the same IV: there the sender in the key is what keeps their keystreams apart (on
  the bench, four radios deriving for one time slot and one IV gave four different keys). A radio that has no role,
  or cannot record its counter, refuses to transmit encrypted, and so does one whose DMR ID is not the one frozen
  with its net key.
- **Key material never crosses the air in the clear.** Pairing is a hybrid: SPAKE2 with a six-digit code, and
  ML-KEM-1024 (FIPS 203) in the same exchange, with the root derived from both secrets and the whole transcript. A
  passive observer cannot recover the key unless they break both — discrete logarithms on edwards25519 *and*
  ML-KEM-1024 — so a recording is safe against a quantum computer too. An active attacker gets one guess per attempt,
  five attempts per window, then a five-minute lockout. A radio joining an existing net receives the net's root wrapped
  (SIV) under a key derived from both secrets of that exchange, bound to the joiner's DMR ID: it opens for that joiner
  of that exchange only.
- **A sender's identity is never reused under one key.** The net's member registry admits a DMR ID once (not again
  even after a join that did not complete), never two IDs sharing their low 16 bits, and hands each member index out
  once; the master stores a grant before it airs. Independently, the IV counter survives `cfg wipe`, so a wiped radio
  that came back under its old DMR ID would still not repeat an IV.

The details are in [protocols/voice-encryption.md](protocols/voice-encryption.md) and
[protocols/pairing.md](protocols/pairing.md).

## The control channel

Presence, names, time sync, Radio Check, the range test, hop-plan sharing and calls ride an authenticated control
channel (see [protocols/control-messages.md](protocols/control-messages.md)):

- every message carries an 8-byte truncated AES-256-CMAC under a per-type key derived from the channel key;
- every message carries a counter tied to the clock; a receiver keeps a window per sender and processes each counter
  once (a resend of a message it already processed is acknowledged, not processed again), refuses anything older than
  the window, and anything minted more than 2 h from its own clock, so a replay is refused even after a reboot
  (time requests are the one exception, answered at a limited rate, so a radio with a wrong clock can get its time
  back);
- radios identify themselves by a pseudonym that changes every epoch, not a fixed ID;
- names and call set-up are encrypted, and so are time-sync messages whenever the sender can (a radio that has lost
  its clock asks in the clear, still authenticated); presence, Radio Check and the range test are authenticated but
  not encrypted (they carry counts and signal levels).

## Limits

These are not oversights to be discovered; they are what the design does not do.

- **No authentication on voice.** There is no room for a tag in a DMR voice frame. CTR is malleable: flipping a
  ciphertext bit flips the same plaintext bit. An attacker on the right channel at the right moment can damage
  audio, and a burst replayed within the same over decrypts again. A recording replayed later usually lands on the
  wrong channel, but only by chance — that is not a cryptographic guarantee.
- **Metadata is visible.** The DMR headers carry source and destination IDs, the colour code and the fact that the
  call is encrypted, as standard DMR does. Timing, signal strength and direction can be observed. A wideband receiver
  can capture a whole hop set at once.
- **Burst hopping returns to its rendezvous.** A quarter of a burst-hopping call's airtime sits on the slow-hopping
  channel so a receiver can rejoin; an observer sees that share on one channel per dwell.
- **A net shares one root.** A net grows by joins (only its master invites), and every member holds the whole root:
  there are no private calls inside a net, and removing a member means re-keying the net (not provided). The control
  channel tells its senders apart by member index, so every member's index must be its own: the master grants each
  once, takes in the indices its roster has heard before it grants, and a joiner uses its granted index from the moment
  it holds the net's root.
- **A split net can duplicate an identity.** Two radios that are each master (a forced takeover while the net was
  split) can each admit a joiner; the registries then disagree. That is detected and reported when the registries meet,
  not prevented.
- **No forward secrecy.** Anyone who later obtains the root can decrypt recorded calls whose times they know.
- **Pairing resists a recording, not a live quantum attacker.** Everything after pairing is symmetric: AES-256 voice,
  HKDF-SHA256 key and hop derivation, AES-CMAC control messages. A quantum computer halves their strength (Grover) and
  leaves about 128 bits, which is still sound. Since v1.2.0 pairing and joining are a hybrid: the root (and a joiner's
  wrapping key) comes from both a SPAKE2 secret and an ML-KEM-1024 secret, and the ML-KEM messages are part of the
  transcript both radios confirm. An attacker who records a pairing and can later compute discrete logarithms on
  edwards25519 still recovers the six-digit code offline (SPAKE2's blinding points M and N are public constants), but
  not the root: that also needs ML-KEM-1024 broken. What stays undefended is an attacker who can break the curve
  **during** the pairing and transmits on its channel at that moment: SPAKE2 is what authenticates the radios to each
  other, so such an attacker could sit in the middle with keys of their own. Pair and join where the exchange cannot be
  received. Keys made by the SPAKE2-only pairing of v1.1.0 and earlier are removed when a radio first starts v1.2.0, so
  every net pairs again after the update.
- **A captured radio is a lost key.** There is no secure element. The root is stored on the NAND only sealed (AES-256
  + CMAC) under a key held in the MCU's internal flash and bound to its unique ID, so the NAND alone opens nothing.
  But the USB console is not authenticated and can read any memory, and the firmware is unsigned: anyone holding the
  radio and a cable can read its keys or flash other firmware. Treat a lost radio as a compromised root and pair the
  others again.
- **Time is a dependency.** Hopping and the rotating key need the radios' clocks to agree. Time-sync messages are
  authenticated, so an attacker cannot set a clock, but jamming them for long enough lets the clocks drift apart
  (on the bench, about 45–50 ppm: 2.8 s in 16 h without sync, which cost a third of every dwell). A radio whose
  clock was never set refuses to key encrypted.
- **A six-digit code is a small secret.** Each pairing frame carries an 8-bit session byte derived from the code, so
  a listener narrows the code to about 3,900 candidates, and an active attacker's five guesses per window succeed
  about 1 time in 780 ([protocols/pairing.md](protocols/pairing.md#the-rules-that-make-a-six-digit-code-safe)). Pair
  out of anyone else's range, and close the window when done.
- **Implementation limits.** The AES implementation is table-based and not constant-time (the Cortex-M4 here has no
  data cache). SPAKE2 is a SPAKE2-style construction on edwards25519 using RFC 9382's constants, verified by
  round-trip and negative tests; it is not interoperable with RFC 9382 test vectors. ML-KEM-1024 is pqm4's Cortex-M4
  implementation, checked against NIST's ACVP vectors and OpenSSL; no claim is made about its resistance to side
  channels (timing, power) on this hardware. The pairing channel is public and
  fixed by the operators; it gives the radios a place to meet, not secrecy.
- **It does not interoperate with stock encryption.** A stock radio demodulates CICADA's bursts and recovers noise.
- **It has not been reviewed.** The primitives pass published test vectors and the protocols have host tests with
  fault injection, but **no one outside the project has audited any of it.** Do not rely on it to protect anything
  that matters.

## Reporting a weakness

See [SECURITY.md](../../SECURITY.md).
