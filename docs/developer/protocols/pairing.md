# Pairing (SPAKE2)

This page specifies how two radios agree a 32-byte root over the air from a six-digit code: the exchange, the frame
format, the rules that make a short code safe, the timing, the failure handling and the tests. The operator's view is
[../../user/pairing.md](../../user/pairing.md).

> Pairing transmits. See [DISCLAIMER.md](../../../DISCLAIMER.md) and [legal-and-safety.md](../../legal-and-safety.md).

## What it is for

Every key, hop sequence and control-message key in CICADA is derived from the root
([../crypto-core.md](../crypto-core.md#the-key-schedule)). Pairing makes that root without it ever crossing the air,
and without anything to type but a code read from one screen.

## The exchange

```
 Initiator (shows the code)                                Joiner (types the code)
   │  ── OFFER   {element A}                       ──────►   │  derive root; check nothing yet
   │  ◄──────   REPLY   {element B, proof B}       ───────   │
   │  derive root; check proof B                              │
   │  ── CONFIRM {proof A, "a plan follows"}       ──────►   │  check proof A
   │  ── hop plan (CFG_ADVERT + CFG_CHUNK, under the new key, confirmed delivery) ──►
   │                                                          │  adopt the plan; sync time to the initiator
   PAIRED (saved, sealed)                                     PAIRED (saved, sealed)
```

1. **Set-up.** On both radios, Security > Pair Radios (or `pair auto` / `pair join <code>`). For the exchange the
   wizard takes the radio over: DMR, colour code 1, time slot 1, hopping paused, on the **pairing channel**
   (default 440.000 MHz, shown and editable, the same on both). Every way out — done, failed, cancelled, timed out —
   gives back the mode, channel, colour code, slot and hopping.
2. **The code.** The initiator draws a uniform six-digit code from the hardware random generator (rejection
   sampling, so no code is likelier than another) and shows it. It is the SPAKE2 password.
3. **OFFER.** The initiator airs its SPAKE2 element and listens; it repeats `{offer, listen}` until the joiner
   answers, sizing each listening window from the airtime it has just measured.
4. **REPLY.** The joiner completes SPAKE2, derives the root and replies with its own element and a key-confirmation
   proof.
5. **CONFIRM.** The initiator derives the root and checks the joiner's proof. A wrong code fails here and costs one
   attempt. If it passes, the initiator sends its own proof.
6. **The plan.** The initiator becomes the net's plan master and time authority, and hands over its hop plan for the
   channel in use, authenticated under the new key, under confirmed-data ARQ: a copy damaged in reassembly is refused
   and resent. The joiner then syncs its clock to the initiator.
7. **Roles.** The two radios take opposite halves of the voice IV space
   ([voice-encryption.md](voice-encryption.md#the-iv)), so they can never draw the same IV.
8. **Saved.** Both radios store the root (sealed) and say **PAIRED**. Otherwise they say **NOT PAIRED** with the
   reason, and keep the key, plan and role they had before.

<img src="../../../assets/screens/pair_code.png" width="320" alt="The initiator showing its code"> <img src="../../../assets/screens/pair_connecting.png" width="320" alt="The radios checking the code">

## The cryptography

- **SPAKE2** over edwards25519, with RFC 9382's M and N constants: side A (the initiator) blinds with M, side B with N.
  Each side checks the peer's element, multiplies by the cofactor and aborts on the identity point, so a peer cannot
  learn anything about the password from a small-order element.
- **The root** is `HKDF-SHA256(salt = element A ‖ element B, ikm = the shared point, info "AESFH/spake2/v1")`.
- **The proofs** are `HMAC-SHA256(root, "AESFH/pair/kc/v2" ‖ who ‖ session ‖ flags)` truncated to 16 bytes, with
  `who` = B for the joiner and A for the initiator. Each side proves it derived the same root, and the flags (such as
  "a plan follows") are bound into the proof.
- The SPAKE2 implementation is verified by round-trip and negative tests; it is not interoperable with RFC 9382's test
  vectors ([../security-model.md](../security-model.md#limits)).

## The frame

Pairing frames ride the same DMR data-burst transport as control messages
([control-messages.md](control-messages.md#the-transport-dmr-packet-data)) but are **not** control messages: they
cannot be authenticated under a root that does not exist yet. The elements are public; that is correct use of a PAKE.

```
'P' 'A' | version (1) = 2 | kind (1) | session (4, LE) | role (1) | element (32) | proof (16) | checksum (4)   = 61 B
```

| Field | Meaning |
|---|---|
| kind | 1 OFFER, 2 REPLY, 3 CONFIRM |
| session | the first byte of `SHA-256("aesfh-pair-session" ‖ code)`, which both radios compute from the code; binds the exchange, so a radio pairing on a different code is refused (two pairings nearby collide 1 time in 256, and key confirmation catches it) |
| role | the sender's SPAKE2 side; in CONFIRM, bit 0 = a hop plan follows |
| proof | zeros in OFFER; the key-confirmation proof in REPLY and CONFIRM |
| checksum | the first 4 bytes of SHA-256 over the frame |

The checksum is not security — anyone can compute it. It lets a frame damaged on the air be **discarded before it
counts as a guess**, so interference cannot burn the attempt budget and lock the operator out. A received burst is
tried as a pairing frame first (exact length, magic, version, kind, checksum) and otherwise handed to the
authenticated control path; neither can masquerade as the other.

## The rules that make a six-digit code safe

SPAKE2 gives an attacker at most one password guess per active exchange; offline attack on a recorded exchange is not
possible. A short code is safe only while the radio stops answering, so pairing is:

| Rule | Value |
|---|---|
| closed by default | only an operator opens it |
| time-boxed | the window closes 180 s after it opens |
| attempt-limited | 5 failed attempts (wrong code or malformed element) |
| locked out on abuse | then 5 minutes during which every pairing frame is refused, and the window cannot be reopened |
| one exchange at a time | a frame from another session, or arriving after the exchange completed, is refused |

Every inbound frame is checked against these rules before any cryptography runs.

**What the session byte costs.** The session byte is public and derived from the code, so a listener can rule out
all but about 1 in 256 codes — roughly 3,900 of the million remain. An active attacker's five guesses per window then
succeed with a probability of about 1 in 780. Only 8 bits go on the air for exactly this reason: a wider tag would let a
listener recover the code from one offer by trying every code. Pair where no one else is listening, and do not leave a
window open.

## Timing and power

- The window is 180 s: long enough for a person to read the code out, walk to the other radio and type it.
- Pairing transmits at a very low level (a ladder of fractions of the radio's own Very Low power), because two radios
  side by side overload each other's receivers at normal levels. Keep the radios **2–3 m apart**.

## Failure handling

| Failure | What happens |
|---|---|
| wrong code | the initiator's check of the joiner's proof fails: NOT PAIRED, one attempt used, nothing changed |
| no answer | the initiator keeps offering until the window closes, then NOT PAIRED ("no radio") |
| a damaged frame | discarded by the checksum; no attempt used |
| a damaged plan block | the plan message is refused and resent under ARQ |
| cancelled, or the radio left DMR | both radios keep their previous key, plan and role; the radio's settings are restored |
| a power cut before the finish | the previous key, plan and role are what is stored, so the radio boots as it was |
| different firmware versions | a version-1 radio and a version-2 radio refuse each other's frames; the wizard reports "no radio answered" |

## Measured

On the bench (two radios, the front-panel path): the wizard finished on both radios 3 of 3 times at a link-level
placement and 8 of 8 times side by side at the pairing power (4 started from each radio). The full check — keys
equal, plan converged, key, plan and roles surviving a reboot — passed in all 3, and in the 6 of the 8 the harness
completed. A wrong code was refused by key confirmation and a cancel mid-handover left both radios unchanged (n = 1
each, at each placement). Started from FM on both radios it completed 3 of 3, restoring each radio's mode and channel.
From the join to both radios saying PAIRED took about 46 s. Encrypted calls on the new key then qualified 3 of 3.
Results depend on placement: on one bench pair at close range, the joiner received the initiator's frames damaged and
pairing completed about one time in three.

## How it is tested

| Where | Test |
|---|---|
| crypto-core | `demo_spake2` (same code → same key; wrong code or eavesdropper → nothing), `test_interop` (SPAKE2 without the cofactor and identity checks is injected and must fail), `test_wipe` (no secret left on the stack after a refused element) |
| host | `pairhost` (the policy: window, attempts, lockout, confirm-or-undo; a second exchange must not overwrite the saved previous key), `pairwirehost` (the frame codec, the proofs, the flags bound into them, the handover) |
| bench | `pairota` (the full over-the-air pairing, both seeds equal, plan converged, survives a reboot; also a wrong code and a cancel), `e2e_aesfh` (pair, then an encrypted hopping call), `paircap` (an independent receiver decodes each pairing over) — see [../../bench/recipes.md](../../bench/recipes.md) |
