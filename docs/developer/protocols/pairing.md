# Pairing (SPAKE2 + ML-KEM-1024)

This page specifies how two radios agree a 32-byte root over the air from a six-digit code, and how a net's master
brings a further radio into an existing net with the same exchange: the exchange, the frame format, the key transfer,
the rules that make a short code safe, the member registry, the timing, the failure handling and the tests. This is
pairing protocol version 4 (firmware v1.2.0): a hybrid of SPAKE2 and ML-KEM-1024, so that a recording of a pairing
reveals nothing even to an attacker who can break elliptic curves. The operator's view is
[../../user/pairing.md](../../user/pairing.md).

> Pairing transmits. See [DISCLAIMER.md](../../../DISCLAIMER.md) and [legal-and-safety.md](../../legal-and-safety.md).

## What it is for

Every key, hop sequence and control-message key in CICADA is derived from the root
([../crypto-core.md](../crypto-core.md#the-key-schedule)). Pairing makes that root without it ever crossing the air,
and without anything to type but a code read from one screen. Everything after pairing is symmetric (AES-256,
HKDF-SHA256, AES-CMAC), which a quantum computer does not break; the pairing is the one place public-key cryptography
is used, so it is the one place that has to resist one.

## The exchange

```
 Initiator (shows the code)                                Joiner (types the code)
   │  draw an ML-KEM-1024 key pair (ek, dk)                   │
   │  ── OFFER   {element A} + ek               ──────────►   │  encapsulate to ek: ct, ss; derive root
   │  ◄──────   REPLY   {element B, proof B} + ct ─────────   │
   │  decapsulate ct: ss; derive root; check proof B          │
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
3. **OFFER.** When the window opens the initiator draws an ML-KEM-1024 key pair. It airs its SPAKE2 element, then its
   1,568-byte encapsulation key `ek` in the same over ([the key transfer](#the-key-transfer)), and listens; it repeats
   `{offer, listen}` until the joiner answers, sizing each listening window from the airtime it has just measured.
4. **REPLY.** The joiner waits until it holds the whole `ek` (pieces from several airings add up), encapsulates to it
   (giving a ciphertext `ct` and a shared secret `ss`), completes SPAKE2, derives the root, and replies with its own
   element and a key-confirmation proof, followed by `ct` in the same over.
5. **CONFIRM.** The initiator waits until it holds the whole `ct`, decapsulates it, derives the root and checks the
   joiner's proof. A wrong code fails here and costs one attempt. If it passes, the initiator sends its own proof. Its
   decapsulation key is wiped once used.
6. **The plan.** The initiator becomes the net's plan master and time authority, and hands over its hop plan for the
   channel in use, authenticated under the new key, under confirmed-data ARQ: a copy damaged in reassembly is refused
   and resent. Each message's tries ride the pairing power ladder; once the joiner ACKs a try, the next message starts
   at that try's rung instead of back at the bottom of the ladder. A joiner that re-replies meanwhile has had none of
   the handover's tries (any one of them would have been its proof), so the initiator stops the handover, airs the
   CONFIRM again and starts the handover afresh once that airing is done (`pair` wire: `ho-restart=`), with no new
   term. The joiner then syncs its clock to the initiator.
7. **Roles.** The two radios take opposite halves of the voice IV space
   ([voice-encryption.md](voice-encryption.md#the-iv)), so they can never draw the same IV.
8. **Saved.** Both radios store the root (sealed) and say **PAIRED**. Otherwise they say **NOT PAIRED** with the
   reason, and keep the key, plan and role they had before.

<img src="../../../assets/screens/pair_code.png" width="320" alt="The initiator showing its code"> <img src="../../../assets/screens/pair_connecting.png" width="320" alt="The radios checking the code">

## The cryptography

- **SPAKE2** over edwards25519, with RFC 9382's M and N constants: side A (the initiator) blinds with M, side B with N.
  Each side checks the peer's element, multiplies by the cofactor and aborts on the identity point, so a peer cannot
  learn anything about the password from a small-order element. Its key is
  `K = HKDF-SHA256(salt = element A ‖ element B, ikm = the shared point, info "AESFH/spake2/v1")`.
- **ML-KEM-1024** (FIPS 203, the CNSA 2.0 level): the pqm4 implementation for the Cortex-M4, stack-optimised
  (`m4fstack`, about 3.4 KB of stack), checked against NIST's ACVP vectors and against OpenSSL in both directions. The
  key pair is drawn per pairing from the hardware random generator (health-tested) and wiped when the pairing ends; it
  runs on the console thread, never inside a radio loop. An `ek` that fails FIPS 203's modulus check is refused and
  counts as one attempt.
- **The root** combines both secrets and the whole transcript:
  `root = HKDF-SHA256(salt = element A ‖ element B ‖ H(ek) ‖ H(ct), ikm = K ‖ ss, info "AESFH/pair/v4")`, with H =
  SHA3-256 (FIPS 203's H). Either secret alone leaves the root unpredictable to whoever lacks the other (the
  concatenation combiner TLS hybrids use), and the transcript in the salt gives each side a different root if `ek` or
  `ct` is substituted on the air, which key confirmation then refuses.
- **The proofs** are `HMAC-SHA256(root, "AESFH/pair/kc/v3" ‖ who ‖ session ‖ flags ‖ ext ‖ initiator DMR ID ‖ joiner
  DMR ID)` truncated to 16 bytes, with `who` = B for the joiner and A for the initiator and the DMR IDs 24 bits
  big-endian. The label is unchanged from version 3: the root they are keyed with is version 4's. Each side proves it
  derived the same root; the flags (such as "a plan follows" or "join") and both radios' DMR IDs are bound into the
  proof, so a source ID rewritten on the air fails it rather than naming a member.
- **What it buys.** A recorded pairing gives up the root only to someone who breaks both SPAKE2 (discrete logarithms on
  edwards25519) and ML-KEM-1024. SPAKE2 is still what authenticates the radios to each other, so an attacker who could
  break elliptic curves *during* the pairing, and was active on the air at that moment, could still impersonate a radio
  ([../security-model.md](../security-model.md#limits)).
- The SPAKE2 implementation is verified by round-trip and negative tests; it is not interoperable with RFC 9382's test
  vectors ([../security-model.md](../security-model.md#limits)).

## The frame

Pairing frames ride the same DMR data-burst transport as control messages
([control-messages.md](control-messages.md#the-transport-dmr-packet-data)) but are **not** control messages: they
cannot be authenticated under a root that does not exist yet. The elements are public; that is correct use of a PAKE.

```
'P' 'A' | version (1) = 4 | kind (1) | session (4, LE) | flags (1) | element (32) | proof (16) | ext (2) | checksum (4)   = 63 B
```

| Field | Meaning |
|---|---|
| kind | 1 OFFER, 2 REPLY, 3 CONFIRM |
| session | the first byte of `SHA-256("aesfh-pair-session" ‖ code)`, which both radios compute from the code; binds the exchange, so a radio pairing on a different code is refused (two pairings nearby collide 1 time in 256, and key confirmation catches it) |
| flags | OFFER and REPLY: bit 1 = JOIN (an invitation into an existing net). CONFIRM: bit 0 = a hop plan follows, bit 1 = JOIN (element, ext and proof carry the join wrap), bit 2 = REFUSED (ext byte 0 says why) |
| proof | zeros in OFFER; the key-confirmation proof in REPLY and CONFIRM; a join's CONFIRM carries the wrap's 16-byte SIV here |
| ext | zeros, except in a CONFIRM: the last two bytes of a join's wrapped root and index, or a refusal's reason |
| checksum | the first 4 bytes of SHA-256 over the frame |

The layout is version 3's; only the version byte and what follows the frame in its over changed.

A frame travels as a transport-v2 message ([control-messages.md](control-messages.md#the-transport-dmr-packet-data)):
eight rows of 8 bytes, each with its own CRC-16, and 3 parity rows, so an airing is 12 blocks and any 3 of them may be
lost or damaged. Each frame kind (OFFER, REPLY, CONFIRM) keeps **one identity for the whole pairing session**: every
re-air of a frame carries the next fresh rows of the same codeword, so the far radio adds each airing's rows to those it
already holds and completes the frame from airings that each arrived short. A joiner waiting for its CONFIRM names it
in advance (the master, the frame kind, its length), so the CONFIRM's rows are placed by their CRC even from an airing
whose data header was lost; and a part-built frame waits on the receiver's shelf while the master's other messages
arrive, instead of being dropped. While it waits — for the CONFIRM, then for the plan handover — the joiner also
expects the master's **control messages** to it: a row matching nothing held is tried against the master's control
identities, so a handover airing whose header was lost still lands
([control-messages.md](control-messages.md#a-lost-header)).

The checksum is not security — anyone can compute it. It lets a frame damaged on the air be **discarded before it
counts as a guess**, so interference cannot burn the attempt budget and lock the operator out. A received burst is
tried as a pairing frame first (exact length, magic, version, kind, checksum) and otherwise handed to the
authenticated control path; neither can masquerade as the other.

## The key transfer

`ek` and `ct` are 1,568 bytes each, far more than a frame carries, so each airs as a **blob** after its frame, in the
same over: `ek ‖ H(ek)[0..15]` after an OFFER, `ct ‖ H(ct)[0..15]` after a REPLY (1,584 bytes; H = SHA3-256).

- **Pieces that check themselves.** The blob goes as 198 units of 8 bytes, each in one confirmed rate-½ data block
  with a CRC-16/CCITT over the session byte, the segment, the unit's index and its 8 bytes. The session byte is the
  pairing's, mixed with the blob's kind (`^ 0xE0` for `ek`, `^ 0xC7` for `ct`), so a unit of the other blob or of
  another pairing never fits. 32 repair units follow the 198 (below), checked the same way. Units go in 4 segments of
  63, 63, 63 and 41, each a DMR data message with its own header: 234 blocks, about 15 s of bursts. Measured on the bench, the baseband gives no per-block verdict and about 1 % of received
  blocks arrive wrong, so the receiver places a block wherever its CRC checks and ignores the block numbers and headers
  a damaged block would make it trust.
- **Any 198 of the 230.** The repair units are Reed–Solomon parity over GF(2⁸), one codeword per byte column of the
  198 data units, so **any 198 units that arrive rebuild the blob**: one airing survives up to 32 lost or damaged units.
  Without them a single unit lost on every airing stalled a join through four airings (197 of 198, 489 duplicates).
  The sender computes them once per blob, so every airing carries the same units and they accumulate like the data
  units. The rebuilt blob is judged by its trailer exactly as one that arrived whole; `pair` counts each rebuild
  (`rebuilt=N/+u`). A radio without repair units treats them as damaged blocks and still completes from the data units.
- **Kept across airings.** The receiver keeps every unit it has, and the exchange already repeats itself (the OFFER
  as a beacon, the REPLY on every repeated OFFER), so a weak link fills in the gaps on the next airing. The wizard shows
  the share received ("Receiving key 45%").
- **A frame waits for its blob.** An OFFER or a REPLY is acted on only when its blob is whole, as aired or rebuilt.
  A blob whose trailer does not match (a CRC-16 that passed a wrong unit) is cleared and collected again: interference
  never costs an attempt. Measured: no wrong unit kept in 24 airings, at the pairing power and at Very Low, both directions.
- **Memory.** The pairing's state (the key pair, the blob being received, the one being sent, the SPAKE2 context) lives
  in a 5,848-byte buffer the radio otherwise uses only for a bench capture; the pairing claims it for its session and
  wipes it when it ends, and the capture refuses while a pairing holds it.

## The rules that make a six-digit code safe

SPAKE2 gives an attacker at most one password guess per active exchange. Offline attack on a recorded exchange is not
possible while discrete logarithms on edwards25519 stay hard; an attacker who can compute them (a large quantum
computer) recovers the code from a recording, but not the root, which also needs ML-KEM-1024 broken; see the
[security model's limits](../security-model.md#limits). A short code is safe only while the radio stops answering, so
pairing is:

| Rule | Value |
|---|---|
| closed by default | only an operator opens it |
| time-boxed | the window closes 300 s after it opens |
| attempt-limited | 5 failed attempts (wrong code or malformed element) |
| locked out on abuse | then 5 minutes during which every pairing frame is refused, and the window cannot be reopened |
| one exchange at a time | a frame from another session, or arriving after the exchange completed, is refused |

Every inbound frame is checked against these rules before any cryptography runs.

**What the session byte costs.** The session byte is public and derived from the code, so a listener can rule out
all but about 1 in 256 codes — roughly 3,900 of the million remain. An active attacker's five guesses per window then
succeed with a probability of about 1 in 780. Only 8 bits go on the air for exactly this reason: a wider tag would let a
listener recover the code from one offer by trying every code. Pair where no one else is listening, and do not leave a
window open.

## Joining an existing net

A net grows one radio at a time, and only its **plan master** brings a radio in (Pair Radios > *Invite to my net*, or
`pair invite`). The exchange is the one above, flagged JOIN; what differs is what the CONFIRM carries and what each
side changes.

```
 Master (shows the code)                                   Joiner (types the code)
   │  ── OFFER   {element A, JOIN} + ek            ──────►   │  encapsulate: ss; derive K; load nothing
   │  ◄──────   REPLY   {element B, proof B} + ct  ───────   │
   │  decapsulate: ss; derive K; check proof B (both IDs)     │
   │  admit the joiner to the registry: index i, STORED       │
   │  ── CONFIRM {wrap(root ‖ i), JOIN, a plan follows} ──►   │  open the wrap: the net's root, index i
   │  ── hop plan (under the net's key, confirmed delivery) ──►
   │                                                          │  adopt it; sync time to the master
   DONE: nothing of its own changed                           JOINED (identity, then key, stored)
```

- **The key is handed over, not made.** `K` is the SPAKE2 key and `ss` the ML-KEM secret; neither becomes a root. The
  master's CONFIRM carries the net's existing root and the joiner's member index wrapped under both:
  `KEK = HKDF-SHA256(ikm = K ‖ ss, info = "AESFH/join/v2" ‖ session)`, then the deterministic SIV construction
  ([../crypto-core.md](../crypto-core.md)) over `root ‖ index` with associated data
  `"AESFH/join/v2" ‖ 'A' ‖ session ‖ flags ‖ joiner DMR ID`. A recorded join gives up the net's root only to someone
  who breaks both SPAKE2 and ML-KEM-1024, as a recorded pairing does. The 34 bytes of ciphertext fill the element and the two
  ext bytes and the 16-byte SIV fills the proof field: the index travels encrypted and authenticated in the one frame
  that carries the root, so there is no separate grant to lose, and a changed index, changed flags or a wrap made for
  another joiner's DMR ID does not open. The SIV is a MAC under `K`, so it is the master's proof as well.
- **The master changes nothing of its own.** No new root, no role, no seizure of mastership, no counter restart, no
  undo state. Its hop plan goes to the joiner, under confirmed-data ARQ, once its CONFIRM has aired (the joiner opens
  the plan's messages with the root the CONFIRM carries). A joiner that re-replies has not had the CONFIRM, so it can
  open none of the plan's messages: the master stops the handover, airs the CONFIRM again and starts the handover
  afresh once that airing is done (`pair` wire: `ho-restart=`), all inside the finish's 150 s. The plan goes at the
  plan's current version: the joiner adopts its pairing
  peer's plan whatever its own version, with the master's term and identity. The plan is the master's channel's, and the
  advert names that channel by its frequency and **its own** colour code (during the exchange the radio's colour code is
  the pairing channel's): the joiner files it on its channel of that frequency and colour code — the channel in use when
  it is one, else the lowest-numbered — and only when it has none, on the channel in use. A channel it is not on keeps
  the plan until it is selected; the channel in use keeps hopping its own (`plan` sync: `filed-other=`).
- **The joiner** puts the net's root in use only from an authentic wrap, takes role 1, the granted index and its own DMR
  ID frozen, then the plan. The granted index is its sender index from the moment the root is in use, before anything
  is stored: the plan and the clock come over under it, and the role's index, 1, is another member's. It stores its
  granted identity **before** the key, bound to the key's check value: a power cut between the two leaves the key it
  had before with that key's identity, never the net's key with the role's index.
- **Only the CONFIRM proves the inviter to a joiner.** In a pairing, any authentic message under the new root proves
  the peer has it (and ends the joiner's reply airings). A joiner holds no root of the inviter's net until the CONFIRM's
  wrap opens, so before it an authentic message is under the joiner's previous key, from another net, and proves
  nothing.
- **Refusals** are the registry's (below): the master's CONFIRM says REFUSED with the reason, under its proof, and the
  joiner fails saying why. The code was right, so a refusal spends no attempt.
- After the joiner's linger the master sends the net its registry with the new member: twice to the group, and to the
  joiner itself individually, acknowledged and resent until it is: the new member is the one radio that must have it,
  so its delivery is confirmed rather than assumed. `plan net` counts the pages sent to a joiner (`to-joiner=`).
  (Corrected 2026-12-08: this page said a joiner misses the group copies because it is keying its own first messages.
  That was never observed. The joiner that missed them was hopping — a join arms the net's plan — while the bench
  master's hopping had been turned off for the test; kept on the master's channel, joiners received the registry in
  3 joins of 3.)
- A join changes nothing on the master's side but its registry: it loads no root, so its key, its indexes, its roster
  of the other members' names and the hours they were last heard all stay. The joiner starts a new roster and learns
  each member's name from its time sync and the members' announcements.

## The member registry

The net's **registry** maps each member index to the DMR ID that holds it, with `next`, the index the next joiner gets
(`plan net` prints it). Its rules (crypto-core `registry.c`):

- **A DMR ID is never admitted twice under one key** — not even one whose join did not complete. The voice key of every
  superframe is derived from the sender's DMR ID, so two radios on one ID under one key would share keystream. A
  member that was wiped joins again under a new DMR ID.
- **No two members share the low 16 bits** of their DMR IDs (mastership names a radio by them), and the low-16 values
  0 and 0xFFFF are reserved.
- **Grow-only.** A member is never removed and `next` only rises, so an index is never handed to a second radio.
- **Write-ahead.** The master stores the registry with the new member before the CONFIRM that grants the index can
  air. A power cut after that leaves the index used: a retry gets the next one.

Every member holds the registry, because any member can become master. The master sends it to the net (control type
`CFG_REG`, pages of up to 11 members, each mergeable on its own) after every join and in front of every mastership
grant; a member merges what it hears. Two registries that disagree — one index with two DMR IDs, one DMR ID at two
indices, a low-16 clash, as two masters of a split net can produce — are **reported** (on the screen and in
`plan net`) and nothing of them is merged: which radio keeps an identity is the operator's decision. A forced takeover
cannot ask the old master what it granted since this radio last heard, so it skips the next 16 indices; a registry that
existed for the key on this radio and was lost is rebuilt with the same skip.

A pair made before the registry existed has it built on first use: each radio itself at its role's index, the other
at the other index with its DMR ID from the roster, `next` = 2. Until the roster knows the other radio's DMR ID the
master refuses to invite, because it could not check a joiner against that member. A radio with a granted index (a
join, or `cfg idx` on the bench) builds it with itself at that index.

Before it grants an index the master also takes in its roster: every radio heard under the key, with the DMR ID it
announced, becomes a member at its index, and `next` rises past every index the roster has heard. A net whose members
were given indices by hand (`cfg idx`) has members no registry recorded; their indices are not granted again and their
DMR IDs are refused to a joiner.

The control channel's turns (Radio Check answers, time-sync replies) go by member index, and the last turn is one past
the highest index this radio knows of — its roster's and its registry's members', so a member that has not been heard
yet still has its turn. Not `next`: indices skipped, or granted to a join that did not complete, are held by no radio.

The keystream rule has a second, independent half: the v3 IV lease, one monotonic over counter for the life of the
radio's flash, survives `cfg wipe` (the build checks that the wipe never reaches it), so even a wiped radio that came
back under its old DMR ID would not draw an IV it had drawn before.

## The net identity

A radio that holds a net key also holds its identity in that net: its **member index** and its **frozen DMR ID**. The
voice key of every superframe names its sender's DMR ID ([voice-encryption.md](voice-encryption.md#the-sender)), and
the net knows a member by it, so while the key is held the DMR ID cannot change: the menu's Radio ID and the console's
`dmrid` both refuse another value ("ID FROZEN: IN A NET"), and an encrypted over whose LC would carry another ID is
refused before the transmitter keys. `cfg wipe` (or Wipe Keys) clears the key and lifts the freeze.

- In a net of two the member index is the role: initiator 0, joiner 1. A radio that joined holds the index the master
  granted (`cfg show`: `idx=N (granted)`), whatever role is stored with the key; `cfg idx` grants one by hand on the
  bench. The control plane uses the member index as the sender's index.
- The identity is set when a key is stored (a pairing's confirm, `cfg save`) and follows it: a new key takes the DMR ID
  in use at that moment; the same key with a new role keeps its frozen ID.
- It is its own record in the NAND settings store, beside (never inside) the record that holds the sealed root, and it
  carries the root's check value, so a record left by another key is not taken for this one's.
- A radio paired before this record existed gets it on its first boot of this firmware: index = the role stored with
  its key, frozen ID = the DMR ID it uses. Nothing is re-paired.
- Going back to an earlier firmware keeps the key: that firmware reads the key's record as before and ignores the
  identity (it is dropped when that firmware's store next reorganises). Coming forward again the identity is set again
  for the key found. An earlier firmware's voice key cannot open this firmware's calls, so every radio of a net is
  updated together.

`cfg show` prints the identity on its NET line.

## Timing and power

- The window is 300 s: long enough for a person to read the code out, walk to the other radio and type it, and for
  the key transfer to need more than one airing.
- Each OFFER or REPLY now carries its blob: an airing takes about 15.5 s instead of about 4.5 s (measured: 13.6 s for an
  OFFER before the repair units; their 32 bursts add about 2 s, estimated from the measured burst rate). The initiator's offer-and-listen cycle is capped at 50 s, and the joiner's re-reply period and the initiator's
  quiet period run from the **end** of each airing, so a long airing never eats the gap after it.
- Each radio runs SPAKE2 as soon as the other's frame is in, while the blob behind it is still arriving: SPAKE2 is the
  slow half (measured 2.79–2.81 s on the radio's processor, n = 10), ML-KEM takes 0.39–0.42 s and what is left once the
  blob is whole about 10 ms. Done after the blob, the same work put 3.2 s between the joiner's REPLY and the initiator's
  answer.
- The joiner airs its REPLY up to twice, 3 s apart. An initiator that has the REPLY and its blob answers inside that gap
  (its CONFIRM went on the air 40 ms to 1.2 s after its last computation, measured), and a CONFIRM the joiner receives
  stops the second airing; when the first REPLY's frame or some of its units are lost, or the CONFIRM is, the second
  airing carries the exchange.
- No radio's background traffic keys over a data over that is still arriving: a keyer waits until 300 ms after the last
  data burst heard (a key blob's included), so a REPLY never lands on the end of an OFFER.
- Pairing transmits at a very low level (a ladder of fractions of the radio's own Very Low power), because two radios
  side by side overload each other's receivers at normal levels. Keep the radios **2–3 m apart**.

## Failure handling

| Failure | What happens |
|---|---|
| wrong code | the initiator's check of the joiner's proof fails: NOT PAIRED, one attempt used, nothing changed |
| no answer | the initiator keeps offering until the window closes, then NOT PAIRED ("no radio") |
| blocks of a frame lost or damaged | up to 3 in an airing: the frame is rebuilt from the rest; more: the good rows are kept and the next re-air completes it |
| a frame that still fails its checksum | discarded; no attempt used |
| a damaged plan block | rebuilt from the message's parity rows; if too many are lost, the message is not ACKed and its resend's fresh rows complete it |
| the CONFIRM lost (a join), or none of the plan's tries heard (a pairing) | the joiner re-replies; the master airs the CONFIRM again and starts the plan handover afresh |
| cancelled, or the radio left DMR | both radios keep their previous key, plan and role; the radio's settings are restored |
| a power cut before the finish | the previous key, plan and role are what is stored, so the radio boots as it was |
| a damaged piece of a key blob | not placed; the next airing fills it in; no attempt used |
| a whole key blob whose check fails | cleared and collected again; no attempt used |
| an `ek` that is not a valid ML-KEM-1024 key | refused: counts as one attempt, as a wrong code does |
| different firmware versions | a radio on v1.2.0 or earlier airs its frames on the earlier data transport, which this firmware counts (`oldver=` on `ctl`) and never decodes, and it cannot decode this firmware's frames: a pairing or join that hears one ends as "The other radio runs an older version: update." (`PWZF_OLDVER`, as for a radio of the previous pairing version), and the radio also shows OLD RADIO: NEEDS UPDATE. Radios that run firmware with different voice keys cannot open each other's calls either: update every radio of a net together |
| a key stored by firmware older than v1.2.0 | removed at the first boot of v1.2.0 (it may have come from a SPAKE2-only pairing): the radio says OLD KEY REMOVED - PAIR and keeps its name, DMR ID, channels and plans; the net pairs again |
| invite from a radio that is not the master, or not ready | refused before anything is armed: not the plan master; no stored key in use; a member whose DMR ID is not known yet; a plan with no version; no clock for the plan's encrypted handover |
| the joiner's DMR ID cannot join | already a member (including after a failed join), its low 16 bits are a member's, or reserved: the master's CONFIRM says REFUSED, the joiner fails "DMR ID can't join: change it", nothing changes on either |
| a power cut during a join | the master's registry was stored before the grant (a retry gets a new index); the joiner has either the previous key with its identity, or the net's key with its granted index |

## Measured

Protocol version 4 (v1.2.0), on the bench through `pairota` (the console path), 2026-12-06, on the release build and the
build before it (they differ only by the join fix below): 15 pairings of two radios completed 15 times out of 15. In
each, both keys were equal, the plan converged, and the key, plan and roles survived a reboot. One started from a radio
holding a key stored by v1.1.0: v1.2.0 had removed that key at its first boot, and the radio paired from no key. In a
series of ten (six started from one radio, four from the other), from the joiner entering the code to its PAIRED (key
and plan saved) took 57–81 s, median 63 s (version 3: about 46 s). On
each radio, the slow half of SPAKE2 measured 2.79–2.81 s and ML-KEM 0.39–0.42 s (n = 20). The REPLY's second airing was
skipped in 3 of 8 pairings; in the rest the first airing's frame or units, or the first CONFIRM, were lost at the pairing
power. An independent receiver (a HackRF with dsd-fme, n = 1) decoded the initiator's overs as DMR data from its DMR ID,
the offer's ~13.4 s airings included; the joiner's airings at the pairing power were below that receiver's noise floor.
The control, three encrypted calls, decoded 3 of 3 before the series and, on the last pairing's key, 3 of 3 after it.

On earlier builds of this release, before its timing changes: 16 of 16 pairings (8 started from each radio), 2 of 2 at
Very Low, a wrong code refused by key confirmation 2 of 2, and a cancel mid-exchange leaving both radios unchanged 2 of 2.

Joins with protocol version 4 (`joinota`, three and four radios, 2026-12-05/06). Over a good path, 5 of 5 radios joined:
the granted index, the net's key and plan held, the master unchanged; encrypted voice from a joined radio to both others
afterwards was 99.40 % and 99.27 % (n = 1 each). Over the bench's weakest path none of 8 joins completed. On the release
build both radios failed and undid each time (2 of 2): the plan's messages reached the joiner damaged, and it did not
acknowledge them. On the build before it, a join right after another join on the same master could end on the master
alone, with the member stored and the plan never sent (2 of 2 when provoked; fixed in the release, see the CHANGELOG). A
power cut while the joiner was receiving the master's key blob (the joiner reset at 130 of 198 pieces) left the joiner
as it was and the master unchanged, with no member stored (n = 1). On an earlier build of this release, a wrong code
and a DMR ID already a member were refused with both radios unchanged (n = 1 each).

Protocol version 3 (v1.1.0 and earlier), on the bench (two radios, the front-panel path): the wizard finished on both radios 3 of 3 times at a link-level
placement and 8 of 8 times side by side at the pairing power (4 started from each radio). The full check — keys
equal, plan converged, key, plan and roles surviving a reboot — passed in all 3, and in the 6 of the 8 the harness
completed. A wrong code was refused by key confirmation and a cancel mid-handover left both radios unchanged (n = 1
each, at each placement). Started from FM on both radios it completed 3 of 3, restoring each radio's mode and channel.
From the join to both radios saying PAIRED took about 46 s. Encrypted calls on the new key then qualified 3 of 3.
Results depend on placement: on one bench pair at close range, the joiner received the initiator's frames damaged and
pairing completed about one time in three.

Joins on the bench with protocol version 3 (three radios, 2026-12-02, `joinota`): a third radio joined a net of two over the air and kept its
membership across a reboot; encrypted voice with it decoded on every leg. The three refusals (wrong code, a DMR ID
already a member, a low-16 clash) each left both radios unchanged (n = 1 each). A radio reset part-way through a join
(the stand-in for a power cut — a reset loses RAM and keeps the NAND, a cut inside a NAND write is `nvstorehost`'s):
the joiner reset while holding the net's key unsaved came back on its previous key with no identity, and the master
kept the member it had stored before its CONFIRM (n = 2); the master reset before its plan handover finished left the
joiner to give up and undo — back on its previous key — while the master read its registry back from the NAND,
unchanged otherwise (n = 1). Each retry took a new DMR ID, as the registry never re-admits one.

## How it is tested

| Where | Test |
|---|---|
| crypto-core | `demo_spake2` (same code → same key; wrong code or eavesdropper → nothing), `test_interop` (SPAKE2 without the cofactor and identity checks is injected and must fail), `test_wipe` (no secret left on the stack after a refused element) |
| crypto-core | `test_siv` (the join wrap: another joiner's DMR ID, session, flags or a changed index does not open; the AD unbound must fail; version 2 without the ML-KEM secret must fail), `test_registry` (admission, grow-only, merge conflicts reported) |
| crypto-core | `test_pqpair` (the version-4 root: a pinned vector from an independent implementation; the ML-KEM secret left out of the combiner, or `ek`/`ct` left out of the transcript, must fail), `test_wipe` (the root's working copies wiped) |
| firmware (host, the firmware's own objects under qemu-arm) | `mlkemkat` (ML-KEM-1024: NIST ACVP keyGen and encapDecap vectors, implicit rejection of a tampered ciphertext, OpenSSL as the other party in both directions, SHA3-256 = FIPS 203's H) |
| host | `ctlbursthost` / `ctlbursttxhost` (the key transfer: units placed where their CRC checks, lost, reordered and duplicated blocks, another blob's or pairing's units refused, a route waited out before the buffer is reused), `radiocfghost` (a key stored by older firmware removed at boot and its seal key erased; the build's flash-map check proves the removal never reaches the IV lease) |
| host | `pairhost` (the policy: window, attempts, lockout, confirm-or-undo; a second exchange must not overwrite the saved previous key; the v3 frame and a v2 frame recognised), `pairwirehost` (the frame codec, the proofs, the flags and both DMR IDs bound into them, the handover; version 4: a frame that waits for its blob, a blob one piece short not used, a failed trailer collected again with no attempt spent, the root's dependence on the ML-KEM secret, the session's memory wiped, timers from the end of each airing, the wizard's share received; the invite's refusals; the master changing nothing of its own and handing over its own root and the granted index; a tampered index, flags or joiner refused; registry refusals; an older radio said), `nreghost` (the registry and a join's commit on the NAND chip model: migration, admission, the write-ahead grant across a power cut, takeover and lost-registry skips, master-only invite, the identity-before-key commit across a cut), `bpwrxhost` (the registry's pages merged or a conflict reported, the grant carrying the registry, a join's plan handover seizing nothing), `nidhost` (the net identity: migration, the frozen DMR ID, a new key or role, and a downgrade to the previous release keeping the key) — each with its injected faults |
| bench | `pairota` (the full over-the-air pairing, both seeds equal, plan converged, survives a reboot; also a wrong code and a cancel), `joinota` (a radio joins the net: the master unchanged, the joiner on the net's key at the next index, then voice both ways; `refuse=` the three refusals; `cut=joiner|master` a reset mid-join, nothing half-joined), `e2e_aesfh` (pair, then an encrypted hopping call), `paircap` (an independent receiver decodes each pairing over) — see [../../bench/recipes.md](../../bench/recipes.md) |
