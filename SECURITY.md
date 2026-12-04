# Security policy

This page says how to report a security problem in CICADA privately, what counts as one, and the limits of the design
that are already known.

CICADA is an educational and research project. **Its cryptography has not been independently audited**, and it should
not be relied on to protect anything that matters (see the [disclaimer](DISCLAIMER.md)). Reports are still very
welcome: finding what is wrong with it is part of the point.

## Reporting a vulnerability

**Please do not open a public issue for a vulnerability.** Report it privately instead:

1. Go to the repository on GitHub, [github.com/JameZUK/CICADA](https://github.com/JameZUK/CICADA), open the
   **Security** tab and choose **Report a vulnerability**. This opens a private security advisory that only you and
   the maintainers can see.
2. Say which version you looked at (a release number, or the commit hash; on a radio, the console's `id` command
   prints the build's hash), which part is affected, what an attacker can do, and how to reproduce it. A host test or
   a short program against `crypto-core/` is the most useful proof, because anyone can run it.
3. Do not include real keys, seeds, pairing codes or recordings from radios that are not yours.

CICADA is maintained by volunteers, so reports are handled on a best-effort basis. You will get an acknowledgement, we
will work with you in the advisory on a fix and a disclosure date, and you will be credited in the advisory and the
[changelog](CHANGELOG.md) if you wish. Please give us a reasonable time to fix a problem before you describe it
publicly.

If you test on hardware, test only on radios you own, transmitting into a dummy load or an attenuator: encrypted and
frequency-hopping transmissions are prohibited or restricted on amateur bands.

## Supported versions

| Version | Security fixes |
|---|---|
| 1.0.0 | yes |
| development builds before 1.0.0 | no |

## In scope

- **`crypto-core/`**: the primitives (AES-256, SHA-256, SHA-512, HMAC and HKDF, AES-CMAC, X25519, Ed25519, SPAKE2), and
  any way they are used wrongly.
- **The key schedule**: from the root seed to each channel's key, and from there to each transmission's keystream and
  its IV. A keystream that can repeat, or a key that can be predicted without the seed, is in scope.
- **Pairing**: the SPAKE2 exchange over the air, its key confirmation, and the hop-plan handover that follows it.
- **Control-message authentication**: the messages behind Radio Check, time sync, plan sharing and the range test are
  authenticated with a truncated AES-CMAC tag and protected against replay by a counter checked per sender and message
  type. A forgery, a
  replay that is accepted, or a way to make a radio act on an unauthenticated message is in scope.
- **The hop schedule**: a way to predict the channel sequence without the seed.
- **The firmware's handling of received data**: anything a transmitter in range can send (DMR voice and data bursts,
  control messages, pairing frames) that crashes, hangs or corrupts a receiving radio, or changes its state.
- **Keys at rest**: the sealed record that holds the root seed on the radio's NAND, and Wipe Keys.

## Out of scope

- The stock AnyTone firmware, the radio's bootloader and the SCT3258 baseband's own firmware: report those to their
  manufacturers.
- Anything in the known limits below, unless you find a way to go further than the limit describes.
- Jamming in general: a jammer with enough power across the whole hop set can jam any radio.
- Questions about the law on encryption or hopping where you are.

## Known limits of the design

These are known, documented and deliberate trade-offs. The [security model](docs/developer/security-model.md) explains
each one.

- **Voice is encrypted, not authenticated.** Voice frames are encrypted with AES-256 in counter mode, with no per-frame
  authentication tag: a DMR voice frame has no room for one. Flipping a bit of the ciphertext flips the same bit of the
  plaintext, which garbles the audio but cannot produce chosen speech without the key, and a burst recorded and replayed
  within the same over decrypts again. Control messages, unlike voice, are authenticated.
- **The DMR framing is in the clear**, as on any DMR call: the source and destination IDs, the colour code and the
  encryption header can be read by anyone who receives the burst. Only the voice is encrypted.
- **Hopping hides the channel, not the transmission.** A wideband receiver can capture the whole hop set at once and
  see that transmissions are happening, and when.
- **The pairing channel is public.** Pairing runs on a known channel (440.000 MHz unless both operators choose
  another), and SPAKE2 is designed to be safe on a channel the attacker can hear, as long as discrete logarithms on its
  curve stay hard (see **Not post-quantum** below). An active attacker gets one guess at the six-digit code per pairing
  attempt, and a wrong code is refused by key confirmation.
- **A radio in someone else's hands is compromised.** There is no secure element. The root seed is stored on the NAND
  encrypted and authenticated under a key kept in the MCU's internal flash, so the NAND alone reveals nothing, but
  anyone who can read the MCU's flash can recover it. The USB console is a development interface with no
  authentication and can read and write memory. Wipe Keys erases the seed.
- **No side-channel hardening.** The AES implementation uses lookup tables and is not constant-time, and power or
  electromagnetic analysis of a radio in an attacker's hands has not been considered.
- **Not post-quantum, and pairing is where it matters.** Voice, hopping and control messages use only symmetric
  cryptography (AES-256, HKDF-SHA256, AES-CMAC), which a quantum computer weakens (to about 128-bit strength) but does
  not break. Pairing and joining are different: the root seed comes from a SPAKE2 exchange on edwards25519 that is
  sent over the air, and a joining radio receives the root wrapped under the key of such an exchange. Anyone who
  records a pairing or a join, and can later compute discrete logarithms on that curve (a large quantum computer, or
  a future classical advance), can recover the six-digit code and the root seed from the recording. The root opens
  every call of that net, before and after, gives its hop schedule, and lets them forge control messages. Pair and
  join where the exchange cannot be received, and pair the net again if an earlier pairing could have been recorded.
  A hybrid pairing that adds a post-quantum key exchange (ML-KEM) is being planned.
