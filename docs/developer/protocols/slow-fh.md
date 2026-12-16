# Slow frequency hopping

This page specifies slow hopping: a channel that changes frequency every 8 seconds on a schedule only paired radios
can compute — the schedule, the hop plan it draws from, how plans are shared, the timing, the failure handling and
the tests.

> Frequency hopping is restricted on amateur bands. See [DISCLAIMER.md](../../../DISCLAIMER.md) and
> [legal-and-safety.md](../../legal-and-safety.md). All figures here were measured on a bench, into dummy loads, with the radios inside a shielded box.

## What it is for

To give an interceptor no channel to park on and a jammer no single frequency to hit, without signalling anything:
the schedule is a keyed function of the clock. It works with encryption on or off. The user's view is in
[../../user/hopping.md](../../user/hopping.md).

## The schedule

```
t        = the radio clock, in seconds
dwell    = floor(t / 8)                       the dwell counter: every 8 s, the same on every radio
slot     = (dwell × 8) / 30                   the time slot of the dwell's start (also the voice key's slot)
index    = HMAC-SHA256(channel key, "AESFH/hop/v1" ‖ slot (8 B) ‖ dwell (4 B) ‖ net (4 B))[0..7] mod N
freq     = the index-th channel of the channel's hop plan
```

- `channel key` and `net` (the channel's frequency in kHz shifted left 4, OR its colour code) are defined in
  [voice-encryption.md](voice-encryption.md#keys). Radios on different channels therefore hop independent
  sequences, even over the same plan.
- The clock need not be Unix time. The schedule needs only that the radios **agree**; the net's plan master is the
  time authority ([time-sync.md](time-sync.md)).
- Every derivation goes through one function in the firmware; a gate fails the build on any other call, and on a
  slot taken from the moment the code happened to look at the clock instead of the dwell's scheduled start.
- With hopping off, the channel uses its own frequency and the voice key still rotates with the same slot.

## Two radios hop together when

1. they share the root (they are paired);
2. their channels have the same frequency **and** colour code (channel numbers and names do not matter);
3. they hold the same hop plan for that channel (same version and digest);
4. their clocks agree.

Miss any one and they meet only by chance, about 1 dwell in N. That looks exactly like two radios out of range,
which is why both radios show the plan's **Plan ID**: compare it first.

## The hop plan

<img src="../../../assets/screens/menu_plan.png" width="320" alt="The Hop Plan page: one range of a channel's plan">

Each channel has its own plan: up to **eight frequency ranges**, each `{base frequency in kHz, step in Hz, count}`.
N is the total number of channels across the enabled ranges. Every range must lie inside the radio's calibrated
windows (136–174 MHz, 400–480 MHz). A plan may cover both bands; its **Band Change** setting says whether an over may
change band mid-call (Live) or keeps the band it started on (Per Over).

A plan has a version (the editing master's term and a sequence number) and an 8-byte digest that binds the version,
the channel net and the ranges under the channel key. A channel with no plan of its own hops the radio's base plan.

### Sharing plans

- **One master radio** may edit plans. Mastership can be handed over (Take Master, a grant) and every edit is issued
  under the master's term, so the master's latest edit outranks every older one.
- **A grant** (`plan grant <DMR ID>`) sends the net's member registry, then `CFG_GRANT {to, term+1}`. The successor
  takes the new term and asserts it with an advert, which demotes the old master; a granter that hears no assert takes
  mastership back at term+2 and shows `FH GRANT NOT TAKEN`. A radio with no plan on its channel refuses a grant to it
  (`FH GRANT REFUSED (no plan)`, counted as `noplan=` in `plan`): it could never assert, and an empty plan must never
  be advertised.
- **A step-down is saved when it happens**: a master that hears a higher term (or loses the same-term tiebreak, where
  the lower ID wins) stores itself as a slave at once, before the new master's plan arrives, so a reboot cannot bring
  back a second master. Adopting a plan from another master at a higher term demotes too, in case the advert that
  should have demoted the radio was missed.
- A radio **advertises** `{channel net, version, digest, mastership term}` in a short authenticated `CFG_ADVERT`
  control message. A radio that hears an advert *older* than its own plan sends its plan as `CFG_CHUNK` messages
  (fragments of up to 48 bytes, the blob authenticated whole by the digest). The exchange is symmetric: there is no
  request to lose, and it converges from either side.
- A receiver accepts a plan only if its version is newer and its digest verifies; an older or tampered plan is
  refused. An advert or plan for another channel net is ignored.
- **Same version, different digest** should be impossible and is never resolved automatically: the radio shows
  `FH PLAN MISMATCH` and leaves it to the operator.
- Automatic advertising is off by default, because an advert is a transmission, and with it off a master does not
  answer a peer's older advert either. The master's **Send to Net** (Hopping page), or `plan push` on the console,
  sends the plan on demand: the advert, then the chunks. A peer takes chunks only for a plan an advert announced. A
  Send to Net is not acknowledged and nothing re-sends a lost advert, so its first chunk also carries what the advert
  announced (digest, master, channel net, term; 16 bytes out of that chunk's 48), and a peer that missed the advert's
  over runs the advert's own handling from the chunk: on the bench, half the members that missed a first send had lost
  only the advert and held the chunk whole. An individual push (an answer to an older advert, the pairing handover) is
  acknowledged and sends the advert first until it is taken, so its chunks carry plan data only, and its chunks on their
  own are dropped. `plan` counts the chunks that stood in for a missed advert (`named=`). Pairing hands the initiator's
  plan for the channel in use to the joiner.
- A group send is not acknowledged, so a Send to Net airs each chunk twice: the second airing carries fresh parity
  rows of the same message, and a member that lost part of the first completes the chunk from both
  ([control messages](control-messages.md)). A member that missed both gets the plan from the master's next send, or from the
  master's answer to its own advert when automatic advertising is on. On the console, a member that already holds the
  plan can send it too (`plan push`), so a radio with a poor link to the master can take it from a neighbour.
- A plan reaches a peer only where the two can hear each other: on a fixed channel, or on a plan both still hop.
  So a paired master's edit is a **draft** (`plan_edit.inc.c`): the master keeps hopping the plan its net has, Send to
  Net airs the draft there under the version its save will carry, and only after that airing does the master install,
  re-land on and save it. Installed first, the master left the net's channels and aired its push where no member was
  listening. The draft is RAM; a channel change, `plan load` or any change to the plan it was taken from drops it.
  A radio with no net (no key) edits its live plan at once. On the console, `plan local` makes a held draft live on
  that radio only, unsaved and unsent, for a bench that sets the same test plan on every radio by hand.

## Timing

| Event | Time |
|---|---|
| a retune within a band, mid-call (measured) | 123 µs, inside the gap between the radio's own bursts |
| a band change while transmitting (band switch, filter, modulator map and the other band's PA calibration, drive held at zero until the synthesiser locks) | about 2 ms |
| a band change while receiving | about 4.5 ms |
| audio lost to a band change | about 0.2–0.4 s; a same-band hop costs nothing measurable |

At a band change the transmitter also re-sends the other band's modulator calibration, as stock does at every
channel change; the two bands need very different modulator gains.

## Failure handling

- **A dwell edge at the start of a call.** If an edge falls in a call's first moments, both radios hold it and take
  it at the same clock instant, so the call's start arrives whole.
- **A dwell edge just after a call.** A receiver waits for a channel change only while a call is still up; once the
  call has ended it moves at once, as the sender does.
- **Clock skew.** Agreement falls as `1 − skew / 8 s`: at 8 s of skew the radios never meet. Without time sync the
  bench radios drifted about 45–50 ppm (2.76 s in 16 h), and encrypted hopping fell to about 62 % of frames against
  99.7 / 95.7 % with the clocks agreed (n = 1 over per direction). Keep Time Sync on.
- **A cold receiver** follows a hopping transmitter from the schedule alone; it needs no header from the sender to
  find the channel.
- **Pairing parks hopping.** The schedule comes from the root that pairing creates, so a pairing radio stops hopping
  for the exchange; the park is a deadline, not a flag, so it always ends.

## Measured

On the bench, two radios into attenuators:

| Case | Result |
|---|---|
| hopping from the front panel, six UHF channels, encrypted, both receivers | every frame decoded: 368 / 368 and 676 / 676 |
| two-band plan (440.000 / 145.500 MHz), 60 s encrypted overs, 2–4 band changes each | 95.8–98.5 % delivered, against about 100 % for a same-band control first and last (n = 4) |
| presses timed 150–600 ms before a dwell edge | 139.1 of 144 sub-frames on average, none muted, against 140.3 mid-dwell (n = 24) |
| 60 s overs crossing about seven edges | 98.5–98.7 % |
| hopping over 2000 channels, 290 s streaming test, encrypted | 93.9 % / 99.0 % of frames by direction (n = 1 per direction) |

## How it is tested

| Where | Test |
|---|---|
| crypto-core | `test_interop` (same channel identical, another channel or colour code independent; a hop index that ignores the channel is injected and must fail), `test_hop_skew` |
| host | `hopschedhost` (the dwell schedule over a full day, and across the clock's wrap), `bandplanhost`, `bandplanwirehost`, `bpwrxhost` (adverts and chunks through the real receiver, including another net, and a Send to Net whose advert was lost), `planmenuhost`, `settingsstorehost` (per-channel plans) |
| gates | `check_hop_slot` (one derivation, the slot from the dwell), `check_bandplan` (plan limits are the calibration's; no blind band crossing), `check_bandplan_wire` |
| bench | `fhrejoin` (a cold receiver follows), `fhreboot` (it rejoins across a reboot), `retuneband`, `vbert` with hopping on — see [../../bench/recipes.md](../../bench/recipes.md) |
