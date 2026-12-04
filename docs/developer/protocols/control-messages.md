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
| 0x12 | CFG_CHUNK | one fragment of a hop plan | no |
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
MCU supplies the header and the blocks. The sequence on the air follows the stock D878's own data call:

```
5 × preamble CSBK  →  data header  →  N × rate-½ confirmed data block  →  (end)
```

- The **preambles** give a receiver hunting for sync something decodable before the header arrives.
- **Confirmed data**: each 12-byte block carries 10 payload bytes plus a sequence number and a CRC-9, and the
  message ends with a CRC-32 over the whole message. A message is at most 8 blocks: 76 bytes.
- The receiving baseband does not drop a damaged block; it delivers it flagged. The CRC-32 and the CMAC are what
  refuse a damaged message. The console's `ctl` counters say whether a refused message was damaged on the air (`air=`)
  or failed authentication (`auth=`).

### Delivery

- **To one radio**: confirmed-data ARQ, as stock does it. The receiver answers at the end of the call with a response
  ACK — and only once the message has **authenticated**, so a copy damaged in reassembly is refused, not acknowledged,
  and is sent again. The sender repeats the identical message every 7.5 s, up to 5 attempts, until it hears the ACK.
- **To the net** (group): unacknowledged, as stock does.
- **Power**: control messages start at Low and step up one level per retry; pairing is always low. `ctl pwr` fixes the
  level for a session.

## The keyer

Every control exchange — pairing, time sync, Radio Check, the range test, plan sharing — goes through one keyer
(`firmware/monitor/src/network/ctl_xch.inc.c`):

- it keys each message with the bus held, on the same front-panel transmit path as voice;
- it stands aside for PTT and for a call being received; **background** jobs (time sync, adverts) also wait for 5 s
  of quiet after any call, and never key while the front-panel PTT is held;
- an exchange that expects an answer repeats its request and listens in between, sizing the listening window from the
  airtime it has just measured, so a reply cannot fall into a gap shorter than itself.

From the warm receive state, a data message starts airing about 150 ms after it is queued.

## Failure handling

| Failure | What happens |
|---|---|
| a block damaged on the air | the message fails its CRC-32 or CMAC and is refused; a confirmed message is not ACKed, so it is sent again |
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

## How it is tested

| Where | Test |
|---|---|
| crypto-core | `test_control` (build, open, tamper, replay), `test_ctrl_bounds` (the length field), `test_replay`, `test_replay_window` (the per-sender window; no window, evicting a current sender and re-processing a duplicate are injected and must fail), `test_ping` (also: a sender at index 40,000 resolves in 3 HMACs; a pseudonym that is not its header's index is refused), `test_timesync`, `test_echo` |
| host | `ctlbursthost`, `ctlbursttxhost`, `ctlburstrxhost` (framing, the preamble, reassembly, flagged blocks), `ctlmsghost` (the trust boundary; 24 senders, an ARQ resend 37.5 s late), `ctlseqhost`, `xchhost` (the keyer), `pingtshost` (Radio Check, time sync and the range test through the real units, with six responders; and the two-radio wire digest) |
| gates | `check_data_burst` (the burst format against the stock D878's), `check_ct_types` (no message type defined twice), `check_burst_route`, `check_ctl_keyers` (every exchange goes through the one keyer) |
| bench | `ctlqual` (the control plane radio to radio), `ctlrx` (reception on a listening radio), `ctldump` (the transport's counters) — see [../../bench/recipes.md](../../bench/recipes.md) |
