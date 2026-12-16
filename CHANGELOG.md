# Changelog

This file lists what each release of CICADA contains, newest first. Versions follow
[semantic versioning](https://semver.org/). Bench figures for the main features are in the [README](README.md); every
one of them was measured into dummy loads or attenuators, with the radios inside a shielded box, and says nothing about on-air behaviour (see the
[disclaimer](DISCLAIMER.md)).

## 1.3.1 — 2026-12-16 — hopping calls that fade

Fixes for hopping calls and for Send to Net. A burst-hopping call that fades for a moment is now followed and picked up
again, instead of being lost until the next meeting-channel visit or the next press; a press right at a channel change
keys on the new channel; Busy Hold no longer holds a press made just after the radio's own channel change; and Send to
Net reaches radios that lost part of it. **Hopping > Carrier Park is removed.** Nothing has to be paired again, and the
over-the-air formats are 1.3.0's apart from one addition a 1.3.0 radio skips, so radios can be updated one at a time.

- **A press right at a hopping channel change keys on the new channel.** While hopping, a radio changes channel every
  8 seconds. A press in the moment around that change could key on the channel the radio was just leaving, and when
  the change crossed between VHF and UHF it stayed on the old band for the whole of the over's first 1.9 s. The
  receiving radio, already on the new channel, then missed the end of the over (the call hung on for 2 s) or heard none
  of it. The press now moves the radio to the new channel first, then keys there. Bench, presses timed 10 to 40 ms
  before the change: keyed on the right channel 18 times in 18 (before, 16 in 36), the end of the over heard 18 in 18
  (before, 25 in 36), the over heard 18 in 18 (before, 32 in 36). Presses away from the change are unaffected.
- **A press just after the radio's own channel change keys at once.** While hopping, a radio changes channel every
  8 seconds, and for about 0.3 s afterwards the change itself looked like another radio's signal arriving. With
  **Busy Hold** on, a press in that moment was taken as a press into someone else's call: `Channel busy`, the busy tone,
  and the radio keyed up to 1.4 s late or, on a short press, not at all. Busy Hold now counts a call only once the radio
  has confirmed it, as stock's Busy Lock does, so these presses key at once. Bench, presses timed 30 to 170 ms after the
  radio's own channel change: held 0 times in 9 (before, 17 in 18). A press into another radio's call is still held:
  11 times in 11 that the radio was receiving that call (before, 24 in 24). **Known cost:** a press in the first ~0.12 s
  of another radio's call, before the radio has confirmed it, is not held. Stock behaves the same.
- **A burst-hopping call that fades part-way is followed, not dropped.** When the signal faded for a moment mid-call (a
  handheld at the edge of range), the receiving radio let the call go at once and waited for the transmitting radio's
  next visit to the meeting channel, which comes for 1.44 s in every 5.76 s, so even a short fade cost several seconds
  of the call. The receiver now keeps following the call's hops for 2 seconds after it last heard it and picks the call
  up again the moment the signal returns. A call that has really ended still ends at once when its end is heard, or
  after the 2 seconds when the end was lost too. **Hopping > Carrier Park is removed**: it chose the old behaviour, and
  a radio that had it saved now follows the call too. Bench, with a test build whose transmitter vanishes for a set
  time 8 s into each 20 s over: a 0.3 s fade cost 0.06 to 0.5 s of the call (before, 3.4 to 8.9 s), a 1.5 s fade cost
  1.5 s (before, 3.1 to 8.9 s). A fade longer than 2 s is picked up at the call's next meeting-channel visit, and the
  receiver now remembers where the faded call had got to, so it needs one superframe of the visit to lock back on
  instead of two. Bench, the transmitter vanishing for 2.9 to 3.6 s: a call that came back 1.08 s into a 1.44 s visit
  was picked up in that visit 3 times in 4 (before, 0 in 10: it waited about 4.5 s for the next one), and one that came
  back 0.72 s in had its sound back about 0.4 s sooner (muted 2 to 9 frames, before 25 to 38). The fourth came back in
  a visit with the 8-second channel change inside it: the receiver stayed on the old meeting channel while the
  transmitter moved on. A call picked up again now moves with the transmitter. Bench, with that channel change placed
  inside the visit on purpose: the call was picked up in the visit 6 times in 6 (before, 0 in 12) and kept to the
  visit's end 5 times in 6. With no fade, and for a new over after a lost end, nothing changed.
  **Known cost:** when the end of an over is lost and a radio keys again within those 2 seconds, the receiver is still
  following the old call when the new one starts on the meeting channel, so it misses the new over's start, or all of
  a short one. Bench, the end lost 0.5 or 0.8 s before the release and the same radio keying again 0.6 or 1.5 s later:
  the second over was heard whole 2 times in 12 (partly 7, not at all 3), against 18 in 18 before. The two whole ones
  started after the 2 seconds had run out.
- **A paired master's plan edit waits for Send to Net.** Before, an edit on the master took effect at once: the master
  started hopping the new plan while the other radios still hopped the old one, so its Send to Net went out on
  channels nobody was listening on and the net split. Now the edit is held as a draft, the master keeps hopping the
  plan the net has, and the Hop Plan page's Send to Net row reads `Not sent`. Send to Net transmits the draft on the
  net's current channels and only then switches the master to it and saves it. Leaving the page, changing channel or
  receiving another plan drops the draft and says so. A radio that is not paired works as before. Bench: with the
  edit held, Send to Net reached the other radio in 6 of 6 tests (before, 1 of 6).
- **A receiver that misses the end of one transmission catches the next one.** When a radio lost the end of an over
  while the next over was already starting, its receiver sat idle for up to about half a second, long enough to lose
  the start of that over: the second message of a Send to Net, or the first words of a quick reply. It now re-arms its
  receiver after every lost call, as the stock firmware does. Bench: the next over's start was caught in 7 of 8 cases
  (before, 0 of 11), and radios took a hop plan from 12 of 18 Send to Net transmissions (before, 13 of 46).
- **A message whose header is lost is still received.** Every data transmission opens with five short preambles that
  name its sender and who it is for, then a header that names the message. Until now only a radio joining a net could
  place the blocks of a message whose header it missed; every other radio threw them away, so a lost header cost a
  whole Send to Net transmission. Every radio now names such a message from the preambles it did hear and keeps the
  blocks whose check matches that sender. Bench: one radio named 4 messages from their preambles in 4 tests, and the
  three receiving radios held a new plan after the first Send to Net 11 times in 12 (before, 11 in 18) — a gain not yet
  large enough to be certain of.
- **A radio that misses a Send to Net's announcement still takes the plan.** Send to Net sends a short announcement
  naming the new plan, then the plan itself. A radio that heard the plan but missed the announcement threw the plan
  away, because nothing in it said which plan it was, and kept the old one until the next Send to Net. The plan's first
  part now names its own plan, so a radio takes it whether or not the announcement arrived. Bench, with a test build
  that leaves the announcement out on purpose: radios that heard only the plan took it in 17 of 17 cases (before, 0 of
  20).
- **Send to Net sends the plan twice.** Send to Net is not acknowledged, so a radio that lost part of the plan kept the
  old one until someone pressed Send to Net again. The plan is now sent twice, back to back, and the second copy
  carries new repair blocks rather than a repeat, so a radio that lost blocks of the first copy completes the plan from
  the two together. A radio that already took the plan from the first copy does not take it again. Each part of the
  plan adds about 1.5 seconds of transmitting; the bench's plan is one part. Bench, with a test build that damages the
  first copy on purpose: radios took the plan from the first Send to Net in 18 of 18 cases (before, 0 of 18).
- **Fixed: a hopping master could tune to 0 kHz just after Send to Net.** The hop schedule read the number of channels
  from the old plan and the channel itself from the new one at the instant the new plan was installed, found no
  channel, and asked the receiver to tune to nothing (fault E-0303, "retune did not lock"). Every change to the hop
  plan now waits for the radio's own hop step, so the step always reads one whole plan; and if the step ever finds no
  channel it stays where it is for that moment and records the new fault E-0A01 instead of retuning. Bench, with a
  test build that holds the hop step open while Send to Net installs the plan, so the two collide every time: the
  master tuned to 0 kHz in 0 of 4 tests (before, 4 of 4), and every radio took the plan in all 8.

## 1.3.0 — 2026-12-09 — error-corrected data transport

Every data transmission (control messages, pairing and join frames, and the post-quantum key) now carries a check on
each block and Reed–Solomon error correction, so a few damaged or lost blocks no longer lose a message. **Update every
radio of a net at the same time**: radios on 1.3.0 and on 1.2.0 or earlier cannot read each other's data. Keys made
by 1.2.0 are kept, so the net does not need pairing again.

- **Every block checks itself, and a message survives lost blocks (data transport v2).** A message airs as rows of 8
  bytes, each with a CRC-16 over its data, its position and the message it belongs to, followed by 3 Reed–Solomon
  repair rows: any k good rows of a k-row message rebuild it, so any 3 rows lost or damaged in an airing cost
  nothing. A resend carries fresh repair rows instead of a copy, and the receiver keeps every good row of a message
  across airings for 40 s. Before, the radio had no check on a single block: one damaged or lost block lost the whole
  message, and a part-built message could take in blocks of a later one. A message is now 4 blocks longer than its
  data (a 30-byte message airs as 8 blocks instead of 4, about 0.24 s more).
  On the bench, joining a net over a weak path: 12 of 12 joins completed, against 7 of 9 on 1.2.0, and no control
  message was lost to damage in 12 joins, against 19 lost in 9 joins on 1.2.0 (7 of the 9 lost at least one). Both
  1.2.0 failures fell in one hour of poor conditions that the new transport was not run in. At Very Low power, every
  exchange was answered in two runs of 16 each way and none of 584 messages was refused; the old transport refused 2
  in 3 such runs.
- **The post-quantum key carries 32 repair units.** The 1.5 KB of key in a pairing offer or reply is 198 self-checking
  units; 32 Reed–Solomon units now follow them, and any 198 of the 230 rebuild the key, so a unit lost on every airing
  no longer stalls a pairing or a join. An airing is 32 bursts (about 2 s) longer. On the bench the key arrived whole
  in its first airing 6 of 6 times, against 0 of 12 without the repair units (the same build otherwise, tested before
  and after).
- **Pairing frames build up across airings.** A pairing frame keeps one identity across its re-airs, so the rows of
  every airing add up, and a part-built frame that another message interrupts waits on a shelf instead of being
  dropped. Before, a joining radio that lost the header of most of the master's confirmation airings never put one
  together from the rows it did hear.
- **A radio still on an older version is named.** A radio on 1.3.0 that hears data from one on 1.2.0 or earlier says
  so on the console and in the banner OLD RADIO: NEEDS UPDATE (at most once in ten minutes while more arrives), and a
  pairing or join with such a radio ends with "The other radio runs an older version: update." On the bench, the three
  updated radios each said it once when the fourth was put back on 1.2.0, and never with all four updated.
- **A join no longer fails when its confirmation is lost once.** The joining radio opens the net's plan with the key the
  master's confirmation carries. If that confirmation was lost, the master's plan handover used up its tries on messages
  the joiner could not open, and the join failed before the joiner's repeated reply could bring the confirmation round
  again. Since 1.2.0's reply carries the post-quantum ciphertext (about 14 s on the air), one lost confirmation was
  enough over a weaker path. Now a repeated reply stops the handover, the confirmation goes out again, and the handover
  starts afresh once it has. Pairing two radios into a new net was not affected.
- **Fixed: a joining radio gave up just before its confirmation arrived.** When its deadline passed during its last
  reply, the joining radio gave up as it stopped transmitting, and the master's confirmation answering that reply
  arrived about 0.3 s later. It now waits for the answer to its last reply.
- **Fixed: a new member could miss the net's member list.** After a join the master sends the list of members to the
  net twice, unacknowledged, at moments when the new member is itself transmitting its own announcements, and it could
  miss both. The master now also sends it to the new member as an acknowledged message, resent until it is
  acknowledged. On the bench, 3 of 3 joins left the new member with the full list.
- **Fixed: the baseband could restart just after start-up.** In about 1 in 25 starts after a firmware install (23 of
  570, on five radios) the baseband restarted about 2 s after the radio entered DMR, and could stay stuck until the
  battery was removed: start-up sent the DMR receive set-up onto the FM receiver it had just started. The radio now
  stops a running FM receiver before entering DMR, as switching from FM to DMR already did. On the bench, 0 of 32
  starts after an install restarted; that is not yet enough starts to prove the rate.
- **Console:** `ctl` shows the transport's work (`rows:`, `msgs:`, `shelf:`; [control messages](docs/developer/protocols/control-messages.md));
  `ctl rxlog` lists every transmission the radio heard and its own, `pair log` each pairing frame taken or sent, and
  `sct tape rxbad` keeps the baseband traffic around the first damaged block received.
- **Build:** `crypto-core/fec.c` is the Reed–Solomon coder (GF(2⁸)); its tests check it byte for byte against
  vectors made with the independent `reedsolo` library (which the build does not need).

## 1.2.0 — 2026-12-06 — post-quantum pairing

Pairing becomes post-quantum: a recording of a pairing or a join gives nothing away, even to someone who can later
break elliptic curves. **Update every radio of a net at the same time, then pair the net again**: the first start of
this release removes keys made by the older pairing, and radios of different pairing versions refuse each other.

- **Hybrid pairing (pairing protocol version 4).** The six-digit code still runs SPAKE2 over the air, and the same
  exchange now carries an ML-KEM-1024 key exchange (FIPS 203): the initiator's encapsulation key rides its offer, the
  joiner's ciphertext its reply. The root comes from both secrets and the whole transcript, so recovering it needs
  SPAKE2 and ML-KEM-1024 both broken. Joining a net uses the same exchange, and the net's root is wrapped under a key
  from both secrets. What is not defended is an attacker who breaks the curve *during* a pairing and transmits on its
  channel then (SECURITY.md, the security model).
- **Old keys are removed on the first start.** A key stored by 1.1.0 or earlier may have come from the SPAKE2-only
  pairing, so the radio removes it (its seal key too), says **OLD KEY REMOVED - PAIR**, and keeps its name, DMR ID,
  channels and plans. The IV counter is kept. Until the net pairs again, an encrypted press of PTT says **NO KEY: PAIR
  FIRST**.
- **Pairing takes longer.** Each offer and reply now carries about 1.5 KB of key, sent as self-checking pieces that a
  weak link fills in over two or three airings: an airing takes about 14 s instead of about 4.5 s, and the window is
  five minutes instead of three. On the bench, from entering the code to PAIRED took 57–81 s (median 63 s, 10
  pairings) instead of about 46 s. The Pair Radios wizard shows the key arriving ("Receiving key 45%").
- **Fixed: a second join could finish on the master without handing anything over.** A net's master kept the result of
  its last plan handover until its next one started, and a join reads that result while its CONFIRM is still on the air.
  The join after a successful one then ended at once on the master: the new member saved, its plan never sent, and the
  joining radio left without the key, giving up. Each pairing and join now starts with no handover result. The same code
  was in 1.1.0.
- **Background messages wait for a data transmission to end.** A radio's own background traffic (time sync, plan
  adverts, presence) no longer starts while another radio's data is still arriving: it waits until 300 ms after the
  last burst heard (at most 20 s). Before, one could start over the end of a long transmission and both were lost.
- **Console:** `pair pw`, `pair fin` (the hand-driven SPAKE2-only pairing) and `pair confirm`, `pair reject` are gone;
  `pair auto`, `pair join`, `pair invite` and `pair cancel` remain.
- **Build:** `crypto-core/mlkem/` holds pqm4's Cortex-M4 ML-KEM-1024, unmodified (THIRD-PARTY.md); `mlkemkat` checks
  the firmware's own ML-KEM objects under user-mode `qemu-arm` against NIST's ACVP vectors and against OpenSSL in both
  directions. **New build requirements: `qemu-user` and OpenSSL 3.5 or newer** (docs/developer/building.md). The image
  grows by about 22 KB.
- **Documentation:** the pages that said a recorded pairing reveals nothing usable said so without a condition that
  held for 1.1.0 and earlier (a recording falls to whoever can compute discrete logarithms on the curve); they now
  describe this release's hybrid.

## 1.1.0 — 2026-12-04 — nets of more than two radios

A net is no longer limited to two radios: the master invites further radios with the same six-digit code exchange,
every encrypted call is keyed for its sender, and the control channel, Radio Check and time sync take turns across
the net. **Update every radio of a net to 1.1.0 at the same time**: 1.0.0 and 1.1.0 radios cannot open each other's
encrypted calls.

- **Voice key names its sender — every radio in a net must be updated together.** Each superframe's key now includes
  the transmitting radio's DMR ID (`"AESFH/keys/v2"`), taken from the source ID of the call's own LC, so two radios
  of one net that send on the same IV never share keystream. A receiver takes the talker from the call's LC and
  decrypts nothing until it has it (the start of a late-joined call waits, at most 0.36 s, for the embedded LC that
  repeats every superframe). Radios running v1.0.0 and radios running this cannot open each other's encrypted calls,
  so update every radio of a net at the same time. Existing pairs keep their key: nothing is re-paired.
- **The DMR ID is frozen while a radio holds a net key.** The menu's Radio ID and `dmrid` refuse another value ("ID
  FROZEN: IN A NET"), and an encrypted over whose ID is not the frozen one is refused before keying ("DMR ID NOT THE
  NET'S"). `cfg wipe` (or Wipe Keys) lifts it. The identity (member index + frozen DMR ID) is its own record in the
  NAND store, set on the first boot from the role stored with the key and the ID in use; `cfg show` prints it on its
  NET line. Going back to v1.0.0 keeps the stored key (that firmware ignores the new record).

- **Control channel for nets of more than two radios.** Each radio is a sender by its **net index** (in a net of two,
  its pairing role, so nothing on the air changes; a joining radio is granted one; `cfg idx` sets one by hand for the
  bench). Encrypted control is sent only under the radio's own index.
  - Replay protection keeps one window per sender (24 senders): a confirmed message's resend whose first ACK was lost
    is acknowledged again and not processed twice (`ctl dup=`), and a late first copy of an earlier message is no
    longer refused; a 25th sender is refused, never let in by dropping another.
  - A sender's pseudonym is checked for the index its header names (3 HMACs per message, whatever the net's size,
    instead of a search over every index); any index up to 65,533 is accepted (it was 31).
  - Radio Check: answers take turns by net index (indices 0 and 4 answered at once before), the asker waits for the
    last turn its roster knows, and up to 32 radios are credited and shown (it stopped after 4); `ctl ping show` maps
    who answered.
  - Time sync: replies take turns (the master first), a radio drops its reply when it hears a better one to the same
    ask, an unsynced radio does not answer in a net of more than two, and the asker waits for the last turn.
  - Range test: the one-byte target is kept — one radio is addressed by index 0–254; a radio with a higher index answers
    only a request to every radio (it answered a request for the low byte of its index before).
- **Busy Hold waits a random moment before it keys a held press** (up to 0.9 s), so two radios that were both waiting
  for one call to end no longer key at the same instant. A press on a clear channel keys at once, as before.
- **A radio can join an existing net.** The net's plan master invites (Pair Radios > *Invite to my net*, or `pair
  invite`) and the new radio types the code as for pairing. It receives the net's existing root, wrapped under the key
  that exchange agrees, with the next **member index**, its DMR ID frozen and the master's hop plan; the master and
  every other member change nothing. The net's **member registry** (index -> DMR ID, `plan net`) is stored on the
  master before an index is granted, travels with mastership (sent to the net after every join and in front of every
  grant; a forced takeover skips 16 indices) and refuses a DMR ID already in the net, one whose low 16 bits are a
  member's, and the reserved ones. Registries that disagree are reported, never merged. Pairing frames are version 3
  (two more bytes, the same airtime; both radios' DMR IDs bound in the proofs); a radio of the previous version is
  refused with "OLD VERSION". Existing pairs keep their key: the registry is built from each radio's role and the
  peer's DMR ID from the roster.
- **Handing over mastership cannot leave two masters.** A radio that hears a master with a higher term now stores
  itself as a slave at once; before, the step-down was stored only when the new master's plan arrived, so a reboot in
  between brought the old master back. Adopting another master's plan at a higher term demotes too. A radio with no hop
  plan on its channel refuses a grant (`FH GRANT REFUSED (no plan)`; it could never announce itself, and an empty plan
  must not be sent to the net), and a radio whose grant is not taken shows `FH GRANT NOT TAKEN` when it takes
  mastership back.

- **Supported radios corrected:** CICADA has also run on an AT-D868UVE (bench-tested against a D878UV during
  development, and in use as a hand radio). The v1.0.0 README said, wrongly, that the 868 had never run it. An 868 needs
  the GD32F303VG board revision; early boards have too little RAM.
- **Correction to the documentation:** the bench radios sat inside an RF-shielded box, as well as transmitting into
  dummy loads or attenuators. The v1.0.0 pages mentioned only the loads; the disclaimer, the legal and safety page, the
  bench pages and every page banner now say so.
- Build: the console text is stored compressed. About 112 KB of `puts_()` literals become a dictionary-coded copy
  (about 58 KB) and a 10 KB table, decoded as they print; the image is about 49 KB smaller and the console output is
  unchanged, byte for byte (`ztextcheck` checks every call on each build). The source keeps its plain literals.
  `tools/ztext.py has` / `dump` look for text in an image now that it is not stored as plain bytes.
- Console: the manual X25519 public-key pairing commands (`pair pub`, `pair x`) are retired, for flash room. Pair over
  the air (`pair auto` / `pair join`, or Pair Radios on the front panel), or by hand with `pair pw` / `pair fin`.
- Build: the bench `vbert` recipe's selftest counts only live processes, so it passes in a CI job container whose PID 1
  never reaps zombies; a failing recipe selftest now prints its output in the build log.
- Build: **`diffutils` is now a requirement** (`cmp`, `diff`), and CI installs it. A bare Arch Linux image has no `cmp`,
  so in CI some build checks' guards ran without comparing anything, and one check failed on two identical images. The
  build now refuses to start, naming the package, when a command its checks call is missing (`hostcmdcheck`).
- Console: `plan push` sends the plan the way the Hop Plan page's **Send to Net** does — the advert, then the chunks,
  keyed by the plan service. It sent the chunks alone, and a radio takes chunks only for a version an advert announced,
  so a push on its own reached members whole and was applied by none. The console's `plan advert` is unchanged.
- Console: `voice kcv <slot> [iv0] [sender]` prints a three-byte check value of the key an over would use (a fixed
  label encrypted under it), derived by the transmit path's own function. It keys nothing and leaves the radio's
  transmit state alone, so radios of a net can be compared without an over on the air.
- Bench: `ivlease who=all` checks every member of a net at once — every (sender, IV) it draws over key-downs and
  reboots is distinct, and each radio keys as its own DMR ID — and `ksprobe` checks that members given the same time
  slot and IV derive different keys, with a control arm (every member deriving as one sender) that must read equal.

### Known limitations

- Sending the plan to the net (Send to Net, `plan push`) is one group transmission with no acknowledgement. A member
  that missed it gets the plan from the master's next send; on the console, a member that already has it can send it on.
- A member leaves a net only by wiping its key; removing a member means pairing the rest again.
- Every radio of a net must be on the same channel settings for hopping, Burst FH included: a member set to slow
  hopping cannot follow members set to burst hopping on the same plan, and loses the call at its first hop.

## 1.0.0 — 2026-12-01 — first public release

The first public release of the firmware, its cryptography library, the build checks and the bench harness, for the
AnyTone AT-D878UV and AT-D878UVII Plus.

### Voice encryption

- AES-256 in counter mode over the compressed AMBE+2 voice frames, applied between the baseband's vocoder and its
  modulator: the signal on air is an ordinary DMR burst, with no added bandwidth.
- A key that moves with time: each transmission is keyed from the root seed and the 30-second time slot it starts in.
  The receiver rebuilds the slot from its own clock, so the two clocks need only roughly agree.
- A fresh IV for every transmission, never reused: pairing gives each radio its own half of the IV space. A radio with
  no key, no IV half or no plausible clock refuses to transmit encrypted and says why, rather than air voice that
  cannot be decoded.
- A separate key for every channel, derived from the pairing key and the channel's frequency and colour code, with no
  extra pairing.
- Late entry: a receiver that missed a call's header locks onto the key stream mid-call. The start of each call is
  held and played once it has been decrypted, so short overs lose nothing.
- **Garble Mute** (on by default) mutes a call whose key stream stops matching instead of playing noise.
- **Clear RX** chooses how a radio with encryption off plays a clear call: relayed through the radio's processor (the
  default) or by the baseband alone, as stock does.

### Frequency hopping

- **Slow hopping**: a new channel every 8 s, from the seed, the time and the channel. The retune takes about 123 µs and
  is hidden inside the DMR guard interval. A channel change that falls at the start of a call waits until the call has
  started, so the start stays whole.
- **Burst hopping**: on an encrypted call, a new channel every TDMA burst (Burst 1), or every 2nd, 3rd or 6th burst.
  The call returns to its slow-hopping rendezvous channel for 4 of every 16 superframes, so a receiver that joined late
  or dropped out can find it again.
- **Cross-band hopping**: one plan can span VHF and UHF, and a call follows it across bands mid-over (**Band Change**:
  Live, or Per Over to keep each over in one band). Plans have covered all of 400–480 MHz and 136–174 MHz together.
- **Each channel is its own net**: its own hop plan, its own Hopping setting (Off, Slow, Burst 1/2/3/6) and its own
  key. Radios on different channels, or different colour codes, do not hear each other.
- **Plan sharing**: one radio is the plan master; **Send to Net** carries its plan to the paired radios,
  **Plan Advert** repeats it every 2 minutes, **Take Master** takes over from a master that has gone, and the **Plan ID**
  fingerprint shows at a glance whether two radios hold the same plan.
- **TX Lead-in** (Full by default, hopping channels only) keeps the carrier on between bursts, so the receiver no longer
  loses the first voice frame of each burst.
- **Hop Conceal** (off by default) replaces a frame damaged by a hop with the one before it.
- **Carrier Park** lets a burst-hopping call go when its carrier drops.
- A keyed hop adds no measurable click to the transmitted audio: the retune writes the frequency first and switches
  the transmitter enable in a few microseconds.

### Pairing

- **Pair Radios**: a wizard on both radios, one screen per step. One radio shows a six-digit code and the other types
  it in; the radios run a SPAKE2 exchange over the air, prove to each other that they derived the same key, hand over
  the hop plan, and both say **PAIRED**, or **NOT PAIRED** with the reason and nothing changed.
- The wizard sets the radio up for the exchange itself (DMR, colour code 1, time slot 1, the pairing channel, hopping
  paused) and gives every setting back however it ends.
- **Wipe Keys** erases the pairing key.

### Control messages and Radio Check

- Authenticated, replay-protected control messages carried in DMR data bursts. A message to one radio is resent until
  it is acknowledged, as DMR confirmed data is; data bursts start at Low power and step up one level per retry.
- **Radio Check range test**: hold PTT and talk; every paired radio that heard you reports how much of the over it
  holds, then plays the first 5 s back, and the screen scores each radio both ways. **Replay** runs it again. Each
  report is sent twice; a radio whose report was lost but whose echo arrived reads "no report".
- **Range Replies** (Keys & PTT) turns this radio's answers off.
- **The silent check**: an authenticated ping that only paired radios can answer, with each radio's round trip and the
  signal both ways.
- A roster of who is here. Radios learn each other's names over the air and keep them across a restart.

### Time

- Over-the-air time sync. The plan master is the net's time authority, and the other radios follow it in the
  background: at boot, after pairing and every **Auto Sync** period, never during a call.
- Sub-second clock reading and correction; small offsets are corrected at every sync.
- A radio whose clock reads earlier than its own firmware was built takes the master's time in one step, and refuses
  to transmit encrypted until it has a plausible clock.
- A radio whose master has gone asks less and less often (2 minutes, doubling to 32).
- The GPS receiver is powered and its data parsed, as on stock (**Time & GPS › GPS**).

### Transmit power

- **Very Low, Low, Middle, High and Turbo**, each from the radio's own factory calibration, as stock reads it.
- **Auto Power** keeps the voice level as low as the link allows, steered by authenticated probes and the strength the
  other radio reports, and holds rather than climbing when the two radios' clocks disagree.
- As on stock, the radio refuses to transmit with its battery below 6.01 V.

### Channels and FM

- 64 named memory channels, each with its own frequency, mode, power, colour code, time slot, talk group, call type,
  encryption and FM settings. **New Channel**, **Name** and **Delete**. Channels are numbered 1–64 on the screen and in
  the console alike.
- Analog FM: Wide or Narrow, CTCSS (51 tones) and DCS (512 codes) sent and decoded, CTC/DCS squelch, the squelch-tail
  tone, and a repeater split (**Tx Freq**).
- Changing a channel between DMR and FM takes a tenth of a second or less, as on stock.
- The FM broadcast radio (**Tools › FM Radio**) and the 1750 Hz tone burst (**TBST Send**) on a side key.

### Audio

- Stock's two mic levels (**Mic Level DMR**, **Mic Level FM**), **Squelch Level**, **Key Tone**, **Roger Beep** and
  **Squelch Tail**.
- **Sound**: stock's four "Enhance Sound" equaliser profiles (Normal, Mic Enhance, Indoor, Outdoor); Mic Enhance by
  default.
- **Mic Gate**: the codec's noise gate on digital transmit (on by default), so the microphone gain does not climb in a
  pause.
- **Vocoder**: the vocoder's noise suppression and level control (Stock, No NS, AGC, or both).
- A clear call carries all 49 of the vocoder's voice bits.
- **Busy Hold**: a press while a call is being received waits, and keys once the call has ended. **Talk Permit** plays
  a short tone before the key (after a held press, or on every key).
- **TX Timer** (off by default).

### Display, menus and keys

- A main screen built around the live frequency: the channel's number and name, the mode, who an over goes to,
  `AES-256` or `Clear`, who is talking or was last heard, and on a hopping channel a ribbon showing where the channel
  on the air sits in the hop set.
- A status bar with stock's S-meter, encryption, hopping, time sync, data, GPS, a battery gauge with a low-battery
  warning, and the clock.
- A menu of nine groups laid out like the keypad (Quick, Channel, Security, Hopping, Audio, Display, Tools, Keys,
  System). Every setting has one home and is saved as it is changed; `#` shows a row's help; an action that transmits
  or erases asks first; inside the menu the knob moves the cursor; holding RED goes straight home.
- **Hop View** (how well each hop channel is heard), **Signal** (the received level), **System › Status** and
  **About** (including the baseband version as read from the chip), a fault log and a boot log.
- Stock's programmable keys: PF1, PF2, Top, P1 and P2, each with a short and a long function.
- The screen wakes for a received call; the top LED is green while receiving and red while transmitting.
- Smoothed type from the Chakra Petch font, with a 5×7 fallback.

### Storage

- Identity, settings, channels and hop plans in a power-cut-safe store in four NAND blocks that the stock firmware
  gives to its voice recorder. The factory calibration and the identity blocks are never written.
- The root seed is stored sealed: encrypted and authenticated under a key bound to the MCU, so the NAND alone reveals
  nothing; Wipe Keys forgets that key and so erases every copy.
- The store writes nothing until a verified backup of that radio's whole NAND has armed it.

### For developers

- `crypto-core/`: SHA-256, SHA-512, AES-256, HMAC, HKDF, AES-CMAC, X25519, Ed25519 and SPAKE2 in freestanding C, tested
  against published vectors on the host and compiled into the firmware unchanged.
- The monitor console: the serial command line the firmware is developed through, with every command in its help.
- Well over a hundred build gates, each proven by reintroducing the fault it catches; host tests of the parsers, state
  machines and protocols; a screen renderer that draws the firmware's own screens on the host.
- The bench harness (`bench/benchctl.py`) and its recipes.

### Known limitations

- Burst hopping is a weak-signal mode: at close range the RF chip's receiver restart at every hop costs about a third
  of the sub-frames. Slow hopping is the default.
- Two radios very close together overload each other's receivers, which costs data (pairing, reports) first.
- A range-test request is sent once, without a retry: if the screen says "No reply", ask again.
- A GPS fix has not yet been seen on hardware.
- See [SECURITY.md](SECURITY.md) for the known limits of the security design.
