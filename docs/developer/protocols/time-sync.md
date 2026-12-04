# Time sync

This page specifies how paired radios keep their clocks in step over the air: why it matters, who is the authority,
the two messages, how an offset is estimated and when it is applied, the background schedule, and the tests. The
operator's view is [../../user/time-sync.md](../../user/time-sync.md).

> Time sync messages are transmissions. See [DISCLAIMER.md](../../../DISCLAIMER.md) and
> [legal-and-safety.md](../../legal-and-safety.md).

## What it is for

The hop channel and the voice key are both functions of the clock. For hopping, agreement falls linearly with skew:

```
agreement = 1 − skew / 8 s          (8 s = the hop dwell; at 8 s of skew the radios never meet)
```

The bench radios' crystals drifted about 45–50 ppm apart — 2.8 s in 16 hours — enough to cost a third of every dwell.
Time sync keeps the pair within about ±10–20 ms. The voice key alone is much more tolerant (see
[voice-encryption.md](voice-encryption.md#call-start-the-pi-header)).

## Who is right

**The plan master is the time authority**, even when its clock is wrong: the schedule and the key need the radios to
agree, not to be correct. Other radios follow it, and relay it one rank further per hop.

| Rank | Source |
|---|---|
| 0 | the master, disciplined by GPS |
| 1 | the master |
| n + 1 | a radio synced to a rank-n radio within the last 30 min |
| none | unsynced: never used as a source |

A radio takes time only from a strictly better source. GPS counts only when the master is on GPS. The master never
asks anyone.

## The messages

Both are control messages ([control-messages.md](control-messages.md)), authenticated and replay-checked.

```
TIMEREQ   pseudonym (8) | nonce (4) | level (1)                                                    [+ identity]
TIMERESP  pseudonym (8) | echoed nonce (4) | seconds (4) | milliseconds (2) | rank (1) | flags (1)
          | hold_ms (2) | air_ms (2)                                                                [+ identity]
```

| Field | Meaning |
|---|---|
| nonce / echoed nonce | binds a reply to its request: proves liveness and that the reply answers *this* ask |
| level | the power level the request was keyed at; the reply goes back at the same level |
| seconds, milliseconds | the responder's clock at the moment it stamped the reply |
| flags | bit 0 = the responder is the master; bit 1 = its chain is rooted in GPS |
| hold_ms | how long the responder held the request before stamping the reply |
| air_ms | how long the responder's last reply took on the air |
| identity | optional: the sender's DMR ID (3 B) and name (up to 16 B). A message with it is **encrypted**; a radio that cannot mint an encryption counter (it has lost its clock) sends the plain form without it |

Time requests and replies are accepted even when the clocks are more than 2 h apart (every other control message is
refused then), and an out-of-window request is answered at most once every 30 s, so a radio with a wrong clock can
always get its time back.

### Replies in a net of more than two

Every radio that hears a request could answer it at the same moment. Instead each answers in its **turn**, 2 s apart
(one reply takes about 1.4 s):

- the master first, at once — the one radio every asker follows;
- every other radio after it, in net-index order (the asker and, when the master asked, the master take no turn);
- a radio waiting for its turn that hears another reply to the same request, from a rank as good as its own or
  better, drops its own (`rtc sync` counts `quieted=`): in a net that hears its master, the master's is the only reply;
- a radio with no rank (unsynced) does not answer at all (`noauth=`): the asker would refuse it, and the first reply
  ends the asker's wait;
- the asker waits for the last turn it can expect: 4 s, plus 2 s for every other radio its roster knows (up to 32
  turns).

In a net of two the one responder answers at once, and an unsynced radio still answers its master, as before.

## Estimating the offset

The asker stamps `t0` when it sends and `t1` when the reply **reached the radio** (taken from the baseband's delivery,
not from when the software got round to it). The offset is NTP's:

```
offset = server time + (rtt − hold) / 2 − t1          rtt = t1 − t0
```

`hold` removes the responder's wait for a quiet channel and a key-up, which the request never had. On half-duplex DMR
data a round trip is two airings of about a second each, so the round trip is judged against the two airings' known
lengths (`air_ms`), not against a fixed bound.

The RTC counts whole seconds, but its prescaler holds the fraction of a second at about 30 µs resolution, and the
firmware reads and writes that too: a correction lands within 7–31 ms of its target (n = 3), and a reboot moves the
clock by at most a few milliseconds. On the bench the two radios' estimates of each other cancelled to −18 … +20 ms
(n = 6 pairs).

## When a correction is applied

| Case | Rule |
|---|---|
| offset under 50 ms | applied at once, from one estimate |
| larger | needs three consecutive estimates agreeing within 1 s |
| any step | at most one per minute; **never during a call**, because stepping the clock moves the hop channel under a live link |
| more than 24 h | refused, as a bad parse or a confused peer — unless this radio's clock reads earlier than its own firmware build (a wiped clock), when the master's time is taken in one step |
| a worse or unsynced source | ignored |

Until its clock is plausible, a radio refuses to key encrypted ("NO KEY: CLOCK NOT SET") rather than air speech no
one can decode.

## The background schedule

Followers sync themselves, with nobody asking: at boot, right after pairing, and then every **Auto Sync** period.

| State | Next ask |
|---|---|
| still confirming a step | in 15 s |
| in step | after the Auto Sync period: Off, 5, 10 (default), 30 or 60 min |
| refused | in 2 min |
| no reply | 2 min, doubling on each consecutive miss — 4, 8, 16, then 32 min — and back to 2 min on any reply or a new pairing |

Every scheduled ask is a background job: it waits for 5 s of quiet, a key-down or a received call restarts that wait,
and PTT always wins. An unanswered ask climbs from Very Low towards Turbo, one level per try. **Sync Now** (or
`rtc sync req`) feeds the same pacing, so it runs on to convergence. Time Sync Off stops it all.

## Failure handling

| Failure | What happens |
|---|---|
| no reply | backs off, doubling, so a radio whose master is gone stops shouting for it |
| an estimate with an unusually long round trip | discarded |
| disagreeing estimates | the confirmation series restarts |
| a reply under a call | the step waits for the call to end |
| a replayed or forged reply | refused by the control channel (echoed nonce, counter, CMAC) |
| the master's clock is far off | everyone follows it; the net still works, because only agreement matters |

## Measured

On the bench pair: a radio 5 s off corrected itself after three agreeing replies; with the master moved 90 s ahead a
follower stepped on its own at its next scheduled check (5 of 5) and re-synced unasked after a reboot (4 of 4, about
25 s after a clean boot). Small offsets: 4 of 4 asks corrected (+2, −14, −3, +20 ms); with Time Sync paused, 2 of 2
corrected nothing. A clock wiped to years earlier took the master's time in one step and then keyed and decoded
encrypted (n = 1).

## How it is tested

| Where | Test |
|---|---|
| crypto-core | `test_timesync` (both messages; the identity tail must be encrypted, and a plain tail or an ignored tail is injected and must fail), `test_hop_skew` (the skew law) |
| host | `tshost` (the decision policy), `rtcfinehost` (the sub-second clock arithmetic), `pingtshost` (the wire through the real units) |
| gates | `check_rtc_wiring`, `check_uptime_clock` |
| bench | `rtcskew` (the clock difference between two radios, non-keying), `ctlqual` (time sync radio to radio) — see [../../bench/recipes.md](../../bench/recipes.md) |
