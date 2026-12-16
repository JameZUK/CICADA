# Control messages

This page specifies CICADA's control channel: the authenticated message format, how messages are carried in DMR data
bursts, the delivery and retry rules, the one keyer every exchange goes through, and how it is tested. The protocols
built on it each have their own page: [pairing.md](pairing.md), [time-sync.md](time-sync.md),
[range-test.md](range-test.md), and hop-plan sharing in [slow-fh.md](slow-fh.md#sharing-plans).

> A control message is a transmission. See [DISCLAIMER.md](../../../DISCLAIMER.md) and
> [legal-and-safety.md](../../legal-and-safety.md).

## What it is for

Paired radios need to talk about things other than speech: who is here and what they are called, the time, whether
a link works, which hop plan is current, and calls to one radio. Every such message must be impossible to forge or
replay for anyone without the pair's root.

## The message

```
TYPE (1) | FLAGS (1) | index (2, LE) | counter (4, LE) | LEN (1) | payload (0–64) | TAG (8)
```

| Field | Meaning |
|---|---|
| `TYPE` | the message type (below); it also selects the subkey |
| `FLAGS` | bit 0 = the payload is encrypted |
| `index` | the sender's index in the net |
| `counter` | rises with every message: `max(previous + 1, clock seconds × 2)` |
| `LEN` | payload length |
| `TAG` | the first 8 bytes of AES-256-CMAC over the header and payload (encrypt-then-MAC) |

- **Keys.** Per type: `HKDF(channel key, info "aesfh-ctrl-v1" ‖ TYPE)` gives a 32-byte CMAC key and a 32-byte CTR
  key. The channel key ([voice-encryption.md](voice-encryption.md#keys)) means a message reaches only radios on the
  same channel.
- **Replay.** A receiver keeps one **window per sender** (its index, and the key the window was learned under): the
  highest counter it has accepted and which of the 128 counters below that it has seen. The counter is one per radio
  across every message type, so one window covers everything a sender sends.
  - above the high-water, or inside the window and not seen yet: **new** — processed, and ACKed if it was sent to
    this radio (the late first copy of an earlier message is new);
  - inside the window and seen: a **duplicate** — the ARQ's own resend of a message whose ACK was lost. It is ACKed
    again and never processed again. The window (64 s at two counters a second) is wider than the ARQ's 5 × 7.5 s;
  - below the window: refused, with no ACK (whether it was ever processed here is no longer known).

  Because the counter is tied to the clock, it jumps past every pre-reboot value after a restart, and a receiver
  refuses a counter minted more than 2 h from its own clock, so a capture replayed at a radio that has just rebooted
  (and forgotten its windows) is still refused.
- **Who sent it.** Messages that announce a radio carry an 8-byte **pseudonym**,
  `trunc8(HMAC(channel key, "aesfh-id-v1" ‖ index ‖ epoch))` with a one-hour epoch, so an outsider cannot track a radio
  by a fixed identifier. The sender is the index its authenticated header names; a receiver checks that the pseudonym
  is that index's in the current epoch ± 1 — three HMACs, whatever the size of the net.

## Message types

| Type | Name | Payload | Encrypted |
|---|---|---|---|
| 0x01 | PRESENCE | pseudonym, nonce | no |
| 0x02 | PRESENCE_ACK | pseudonym, the echoed nonce, nonce | no |
| 0x03 | NAME | DMR ID (3 B), name (≤ 16 B) | yes |
| 0x10 | CFG_ADVERT | the hop plan's channel net, version, digest | no |
| 0x11 | CFG_GRANT | mastership handover: the successor and its term | no |
| 0x12 | CFG_CHUNK | one fragment of a hop plan (a Send to Net's first also names the plan, as its advert does) | no |
| 0x13 | CFG_REG | a page of the net's member registry: `next`, then up to 11 members (index, DMR ID) — see [pairing.md](pairing.md#the-member-registry) | yes |
| 0x20 | PWRCTL | a signal report and a requested power change | no |
| 0x30–0x32 | CALL, CALL_ACK, CALL_END | a private call: ring, answer (accept / reject / busy), hang up | yes |
| 0x40 | TIMEREQ | see [time-sync.md](time-sync.md) | when the sender can |
| 0x41 | TIMERESP | see [time-sync.md](time-sync.md) | when the sender can |
| 0x50 | PING | pseudonym, nonce, the power level it was keyed at | no |
| 0x51 | PONG | pseudonym, the echoed nonce, the signal it heard (dB above its own calibration anchor), its level | no |
| 0x52–0x53 | ECHO_REQ, ECHO_RPT | see [range-test.md](range-test.md) | no |

Pairing frames are not control messages: they cannot be authenticated under a root that does not exist yet. They
share the transport and are told apart by their own magic and checksum ([pairing.md](pairing.md)).

**Radio Check** (Tools > Radio Check `#`, or `ctl ping`) is PING → PONG. The PONG must echo the PING's fresh nonce,
so an unpaired radio can neither answer nor forge an answer, and an old PONG cannot answer a new PING. Each PING says
the level it was keyed at and the PONG goes back at that level. Every radio that hears a PING answers in its own
**turn**: its net index × 2 s after the PING (one PONG takes about 1.5 s), so answers never overlap; the asker waits,
at each power step, for the last turn of the radios its roster knows (at least 9 s), and stops stepping up as soon as
every radio it **expects** has answered — each roster member present now (heard within 5 min) or heard within the last
24 hours by the clock (#116: the UTC hour each peer was last heard is stored, object `NVO_PBH`, so a reboot keeps it;
crypto-core `aesfh_pb_expected`). The check still stays open to the end of that step's window, so a member not
expected is credited in its own turn. Expected is a set, not a count: a reply from a radio it did not expect does not
stand in for one that is missing. `ctl ping show` prints `of=` (how many it expects) and a map of who answered, one
character per net index; `pb` prints, per roster row, how long ago the peer was heard and `(expected)`.

## Nets of more than two

Every radio holds a **net index** (0 to 65,533), its identity on the control channel: in a net of two it is the
pairing role (the initiator 0, the joiner 1); a radio that joins a larger net is granted one (`cfg idx` sets one by hand
for the bench). An index is never given to a second radio under one key, so the CTR block of an encrypted payload —
(type, index, counter) — is distinct across the net. An encrypted message is sent only under the radio's own index.

| Limit | Why | Value |
|---|---|---|
| index | a 16-bit header field; 0xFFFE and 0xFFFF are reserved | 65,534 radios |
| senders a radio holds a replay window for | RAM, 28 B each; one more is refused, never let in by forgetting another | 24 |
| radios a Radio Check credits and shows | the roster's size (RAM) | 32 |
| Radio Check turns | the same: indices 32 apart share a turn | 32 |
| range test, one radio addressed | a one-byte field: indices 0–254 (255 = every radio) | a radio with an index of 255 or more answers only a request to every radio |
| range test rows shown | RAM, and 11 s of airtime per answering radio | 4 |

In a net of two nothing on the air changes: the same index, the same counters, the same bytes (a host test hashes a
two-radio exchange and compares it with the digest recorded before).

## The transport: DMR packet data

Control messages ride standard DMR data bursts, which the baseband codes exactly as it does for any data call; the
MCU supplies the header and the blocks. The burst formats (frame type, data length, the preamble, the header's
layout) are the stock D878's; what the blocks carry is ours (transport v2, firmware after v1.2.0):

```
5 × preamble CSBK  →  data header  →  k data rows  →  3 parity rows  →  the CRC-32 block  →  (end)
```

- The **preambles** give a receiver hunting for sync something decodable before the header arrives.
- **Every block checks itself.** A message of `len` bytes is k = ⌈len/8⌉ rows of 8 bytes: at most 10 rows, a
  76-byte message. Each row airs as one rate-½ confirmed block, carrying its 8 bytes and a CRC-16 over them, the
  row's position and the message's identity (sender, sequence number, k). A block is kept only where its CRC checks,
  so a block of another message, another over or another position is never taken in. The baseband's own per-block
  check is not used: the MCU sees it as zero on good and damaged blocks alike (measured). The last block is the one
  the baseband fills with its CRC-32, as stock's data calls end; the receiver counts it (`tail=`) and does not use it.
- **Error correction.** Each byte column across the rows is a Reed–Solomon codeword. An airing carries the k data
  rows and 3 parity rows; any k good rows rebuild the message, so any 3 rows lost or damaged in an airing cost
  nothing.
- **A retry adds, it never repeats.** Each resend of a message carries k + 3 fresh parity rows (the first five
  airings all differ), and the receiver keeps every good row of one message across airings for 40 s, decoding as
  soon as it holds k.
- **Version.** A transport-v2 message's header names SAP 10, a pairing frame SAP 11. Control messages from a radio
  still on v1.2.0 or earlier (SAP 4) are counted as `oldver=` and never decoded, and a v1.2.0 radio cannot decode
  v2 messages: **a net updates together.** When `oldver=` moves, the radio says so — a console line and the banner
  OLD RADIO: NEEDS UPDATE — at most once in ten minutes while more arrive, and again after a quiet spell.

A message of k rows is k + 4 blocks: a 30-byte message is 8 blocks (4 under v1.2.0), a 63-byte pairing frame
12 (7), a full 76-byte message 14 (8).

### Messages that interleave

The receiver builds one message at a time and keeps one more on a **shelf**. A header naming another message moves
a part-built one to the shelf instead of dropping it, and a later header or row of the shelved message brings it
back. A pairing frame outranks a control message on the shelf. `ctl` shows the work on its `rows:` line:

| Counter | Meaning |
|---|---|
| `rows: ok= bad= dup= stray= tail=` | rows kept (their CRC checked); refused (damaged, or another message's); already held; arriving with no message held (its header lost); the CRC-32 blocks |
| `msgs: done= rebuilt= fail= lost=` | messages decoded; of those, rebuilt with a parity row; decodes that failed; part-built messages dropped |
| `hdrs= retry= oldver= held=` | headers; a retry's headers; v1 control headers from a radio not yet updated; the rows held now of the message's k |
| `shelf: rows= back= put= late= nohdr= again= pre=` | rows placed on the shelf; messages brought back from it; messages put on it; rows of a message already delivered (its own airing's); messages opened with no header — by an expected peer's row, by a later airing of the message just delivered, or by the sender its over's preambles named ([a lost header](#a-lost-header)) |

### A lost header

A header is one block; when it is lost, the rows that follow name no message. Three cases are placed anyway, all by
the row's CRC, which binds the sender, N(S), length and position:

- **The peer a joiner waits on.** While a pairing's joiner waits for its CONFIRM and then the plan handover, a row
  matching nothing held is tried against the master's control identities — 8 N(S) values times every length whose
  airings reach that position, about 80 checks. Where one checks, the row opens that message as its header would have:
  addressed to this radio, a response owed. The expectation is renewed while the joiner waits, ages out 40 s after it
  stops, and ends with the pairing. A stray row matches by chance about once in 800; such a message never completes,
  and one that did would still have to pass the CMAC.
- **A retry of the message just delivered.** When the sender missed the ACK it airs the message again, and that
  airing's header may be lost too. A row of the delivered message from a **later airing** than any it was built from
  reopens it, so it is delivered — and acknowledged — again; rows of its own airing arriving after delivery are only
  `late=`.
- **The sender the preambles named.** Each of an over's five preamble CSBKs carries its sender, its addressee, group or
  individual, and how many bursts still follow — so a message whose header was lost is still named, up to five times.
  A row matching nothing else is tried against that sender's control identities: 8 N(S) values times only the lengths
  the bursts-to-follow count allows (preamble *i* says 5 − *i* + k + 4 follow; with every preamble heard that is one
  length, with one heard at most five). Where one checks, the row opens the message as its header would have — the
  preambles' addressee and group bit, so a broadcast owes no ACK and a message to one radio does. The receiver keeps
  the last two overs' preambles and uses the one the row arrived in: begun before the row, its last preamble at most
  1.5 s earlier. Bench, 2026-12-10/11: a receiver lost the header of one of each Send to Net advert + chunk pair while
  the over's preambles and rows arrived, and the plan waited for the next send.

`ctl rxlog` marks such a message `nohdr`, `again` or `pre` after its time, which is then measured from its first row.

### Delivery

- **To one radio**: confirmed-data ARQ, as stock does it. The receiver answers at the end of the call with a response
  ACK — and only once the message has **authenticated**, so a copy damaged in reassembly is refused, not acknowledged,
  and is sent again. The sender airs the message again every 7.5 s, up to 5 attempts, until it hears the ACK; each
  attempt carries fresh parity rows of the same message.
- **To the net** (group): unacknowledged, as stock does. A Send to Net's plan chunks are aired twice, back to back:
  the second airing is the same message under the same N(S) with the next airing's fresh parity rows, never a copy
  of the first. A member that held part of the first airing completes the message from the two together (by the
  second's header, or by the rows' check against the identity it holds when that header is lost too). A member that
  took the first does not act on the second: it counts it a duplicate (`dup=` in `ctl`) when it decodes it. A member
  that applied a new plan from the first seldom decodes the second, because it moves to the new plan and leaves the
  channel before the second airing ends (bench, 2026-12-12: 2 of 17 such members decoded it). The advert is aired
  once.
- **Power**: control messages start at Low and step up one level per retry; pairing is always low. `ctl pwr` fixes the
  level for a session.

## The keyer

Every control exchange — pairing, time sync, Radio Check, the range test, plan sharing — goes through one keyer
(`firmware/monitor/src/network/ctl_xch.inc.c`):

- it keys each message with the bus held, on the same front-panel transmit path as voice;
- it stands aside for PTT and for a call being received; **background** jobs (time sync, adverts) also wait for 5 s
  of quiet after any call, and never key while the front-panel PTT is held;
- it waits out a data over still arriving (until 300 ms after its last burst), and for 1 s after each airing of a
  confirmed message while that message's ACK is still owed — the ACK is keyed as the airing ends, and a message keyed
  over it would lose it (`ack-held=` in `ctl` counts the airings that held a message back);
- an exchange that expects an answer repeats its request and listens in between, sizing the listening window from the
  airtime it has just measured, so a reply cannot fall into a gap shorter than itself.

From the warm receive state, a data message starts airing about 150 ms after it is queued.

## Failure handling

| Failure | What happens |
|---|---|
| up to 3 blocks damaged or lost in an airing | the damaged blocks fail their CRC-16; the message is rebuilt from the good ones (`rebuilt=`) |
| more than 3 blocks damaged or lost | the good rows are kept; a confirmed message is not ACKed, so it is sent again and the resend's fresh rows complete it |
| the data header lost | the rows that follow are counted as `stray=`; the next airing's header names the message and its rows are kept |
| a forged or tampered message | refused by the CMAC; counted as `auth=` |
| a duplicate (the ARQ's resend of a message already processed) | ACKed again, not processed again; counted as `dup=` |
| a replay older than the sender's window, or minted more than 2 h from this radio's clock | refused, no ACK (`replay=`, `stale=`) |
| more than 24 senders under one key | the extra sender is refused, no ACK (`nospace=`); no current sender's window is dropped for it |
| no ACK after 5 attempts | the job fails; the caller reports it (for example "no reply" on Radio Check) |
| clocks more than 2 h apart | every message is refused as stale, except time requests and replies, so the clocks can be put right |
| a message for another channel | it does not authenticate under this channel's key |

## Measured

On the bench (two radios into attenuators, at the link level): confirmed messages to one radio were ACKed on the
first attempt 9 of 9 times, and a lost first attempt recovered by a resend; Radio Check answered 20 of 20 on the
first attempt, with the controls answering nothing. Against an independent reference transmitter (a standards-built
DMR data generator played through an SDR), one receiver delivered 50 of 50 messages byte-exact at every level and
the other 48 of 50 (two damaged at the weakest level); each radio's own data transmissions decoded bit-exact on the
reference receiver (10 of 10). At close range, strong signals overload the far
receiver for data before they do for voice; data figures are therefore measured at a realistic link level.

**Transport v2 (1.3.0)**, against 1.2.0's transport as the control:

| Test | v2 | Control |
|---|---|---|
| Ping/pong at Very Low on the hop plan (the level where the old transport lost about 1 message in 20) | every exchange answered, two runs of 16 each way; 0 of 584 messages refused | 2 refused in 3 runs |
| The repair, firing and not | 51 damaged rows and 28 messages rebuilt at Very Low; 0 of 78 messages needed it at the normal level | — |
| Joins over a weak path (one radio into the furthest), 2026-12-09 | 12 of 12 completed; 0 control messages lost to damage (0–4 damaged rows per join, all repaired) | 1.2.0, run before, between and after: 7 of 9; 19 lost in 9 joins, 7 of the 9 losing at least one |
| The key in a pairing offer, first airing | whole 6 of 6 times (32 repair units) | 0 of 12 without them |

The join-completion difference is not proven on its own: both 1.2.0 failures fell in one hour of poor conditions that
v2 was not run in. The message losses are, since 1.2.0 lost messages in the runs before and after v2's.

## How it is tested

| Where | Test |
|---|---|
| crypto-core | `test_fec` (the Reed–Solomon coder: byte-exact against an independent library for encode and erasure decode, every erasure pattern of small codes, fresh parity rows, a decode refused past the parity count; four mutants must fail), `test_control` (build, open, tamper, replay), `test_ctrl_bounds` (the length field), `test_replay`, `test_replay_window` (the per-sender window; no window, evicting a current sender and re-processing a duplicate are injected and must fail), `test_ping` (also: a sender at index 40,000 resolves in 3 HMACs; a pseudonym that is not its header's index is refused), `test_timesync`, `test_echo` |
| host | `ctlbursthost`, `ctlbursttxhost`, `ctlburstrxhost` (framing, the preamble, reassembly, flagged blocks; transport v2: every length with up to 3 blocks lost per airing, a retry's fresh rows completing a message one airing could not, another sender's or another message's rows refused, a half-built message never absorbing a later one, a retry after delivery, the shelf, the expected CONFIRM, a pairing frame outranking control, the expected peer's header-less messages, a header-less retry, a header-lost message named by its preambles end to end; eighteen planted faults — a retry repeating its rows, a CRC blind to the identity, a new message keeping the old one's rows, no shelf, a pairing frame sharing control's identity, control evicting a pairing frame, no peer search, a header-less message opened as a group one, a peer expectation that never ages, a header-less retry only counted late, its own airing's parity reopening it, no preamble search, a later over's preambles naming an earlier row, a stale over's preambles still naming rows, the bursts-to-follow count ignored, a broadcast opened as individual, each preamble taken for its own over, the router never noting a preamble — must each fail them), `ctlmsghost` (the trust boundary; 24 senders, an ARQ resend 37.5 s late), `ctlseqhost`, `xchhost` (the keyer), `pingtshost` (Radio Check, time sync and the range test through the real units, with six responders; and the two-radio wire digest) |
| gates | `check_data_burst` (the burst format against the stock D878's), `check_ct_types` (no message type defined twice), `check_burst_route`, `check_ctl_keyers` (every exchange goes through the one keyer) |
| bench | `ctlqual` (the control plane radio to radio), `ctlrx` (reception on a listening radio), `ctldump` (the transport's counters) — see [../../bench/recipes.md](../../bench/recipes.md) |
