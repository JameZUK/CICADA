# The range test

This page specifies Radio Check's range test: you talk, and every paired radio that heard you reports how much it
got and then plays you back. It covers the exchange, the two messages, the turns and timing, every reason an echo is
not sent, how the result is scored, and the tests. The operator's view is
[../../user/radio-check.md](../../user/radio-check.md).

> The range test makes other radios transmit. See [DISCLAIMER.md](../../../DISCLAIMER.md) and
> [legal-and-safety.md](../../legal-and-safety.md).

## What it is for

To answer "can they hear me, and how well?" with the voice path itself, end to end, both ways: how much of your over
the other radio received (↑), and how much of its echo came back to you (↓).

<img src="../../../assets/screens/radio_check_talk.png" width="320" alt="Radio Check while talking"> <img src="../../../assets/screens/radio_check_echo.png" width="320" alt="Radio Check while an echo arrives">

## The exchange

```
 Asker A                                   Answerer B (and C, D … in turn)
   │  talks: an ordinary call  ─────────►  │  keeps the first 5 s of the call it received
   │  releases PTT
   │  ── ECHO_REQ {nonce, "my last over"} ─►│  decides: OK / NOVOICE / OFF / NOSTORE / BUSY
   │                                        │  waits for its turn
   │  ◄─ ECHO_RPT {status, frames, signal} ─│  report, copy 1
   │  ◄─ ECHO_RPT (same, new counter) ──────│  report, copy 2, 0.6 s later
   │  ◄══ the echo: one over of the recording ══│  only if status = OK
   │  scores B's row
```

1. **Talk.** On the Radio Check screen, hold PTT and talk. It is an ordinary call; every radio that receives it keeps
   the start of it.
2. **Ask.** On release the asker sends `ECHO_REQ` — "play back my last over", or "replay what you kept from my last
   range test" (Replay, GREEN on the screen) — to every paired radio or to one.
3. **Decide.** Each radio that authenticates the request decides what it will do (below).
4. **Report, twice.** In its turn it sends `ECHO_RPT`: the status, how many 20 ms sub-frames of the asker's over it
   holds, and how strongly it heard the asker. It sends the report **twice**, 0.6 s apart, because a report is not
   resent: its parity rows repair up to 3 damaged blocks, but a lost data header still loses that copy. Each copy is
   built at send time with its own counter, so the asker's replay check passes both and its row check drops the
   duplicate. Refusals are sent twice as well.
5. **Echo.** If the status was OK, 0.6 s after its last report the radio keys one over whose speech is the recording.
   It keys through the **front-panel key path** — the same busy hold, PA interlock, power, encryption and hopping as
   the operator's own PTT — never a second transmit path.
6. **Score.** The asker matches each echo to the radio that talked (the call's source ID, through the roster) and
   scores it by how much of the echo arrived.

The silent check — Radio Check's `#`, or `ctl ping` — is a separate PING/PONG exchange with no voice
([control-messages.md](control-messages.md#message-types)).

## The messages

Both are control messages: CMAC-authenticated under the channel key, replay-checked, not encrypted (they carry a count
and a signal level).

```
ECHO_REQ  pseudonym (8) | nonce (4) | flags (1) | target (1)
ECHO_RPT  pseudonym (8) | echoed nonce (4) | status (1) | frames (1) | signal (1, signed dB)
```

| Field | Values |
|---|---|
| flags | exactly one of: 0x01 play back my last over, 0x02 replay what you stored from my last range test |
| target | a radio's net index (0–254), or 0xFF for every paired radio in turn. One byte, deliberately kept: a radio with an index of 255 or more is reached only by a request to every radio |
| status | 0 OK (the echo follows), 1 NOVOICE (I hold no recording of you), 2 OFF (Range Replies is off here), 3 NOSTORE (nothing stored to replay), 4 BUSY (my operator is keying, or you asked again too soon) |
| frames | sub-frames of the asker's over recorded, up to 255 |
| signal | the asker's signal at the answerer, in dB above the answerer's own calibration anchor |

Because a request can make another radio transmit, it is checked as strictly as a PING: a flags byte with unknown or
contradictory bits, or a target outside the net, is refused, never guessed at, and the report must echo the request's
fresh nonce.

## Recording

- Every radio keeps the first **5.1 s** (256 sub-frames) of the last call it received. Decoded voice after 2 s of
  none starts a new recording.
- "My last over" is answered only if the recording's last sub-frame arrived no more than 15 s before the request.
- Recording needs the MCU to carry the voice: any encrypted call, and clear calls with Clear RX = Always relay (the
  default).
- The recording is not kept across a restart.

## Turns and timing

| Constant | Value | Why |
|---|---|---|
| turn length | 11 s per answering radio | two report copies (about 1.5 s each), the gap, the lead, a 5 s echo and margin |
| turn order | rank among the present roster radios other than the asker, by net index | radios whose rosters agree get distinct turns |
| the asker's wait | one turn per present radio, plus 4 s | every turn is waited for; the screen keeps the first 4 reports |
| gap between report copies | 0.6 s | the asker is back in receive about 0.3 s after a transmission ends |
| report to echo | 0.6 s | the same |
| channel busy | the echo waits; given up after 20 s | an echo never keys over traffic, even with Busy Hold off |
| asked again within 2 s of an echo | BUSY | stops a looping asker |

Where rosters disagree and two radios pick the same turn, the forced busy hold is what keeps one echo from keying over
another.

## Scoring

Each radio gets a row on the asker's screen:

| Row | Meaning |
|---|---|
| ↑ n % / ↓ m % | its report said it held n % of your over; m % of its echo reached you |
| replies off, no voice, nothing stored, busy | its report's status |
| **no report** | it played you back, but neither copy of its report arrived: heard, unscored |
| no reply | nothing arrived from it |

<img src="../../../assets/screens/radio_check_norpt.png" width="320" alt="A radio that played back without a report">

## Failure handling

- A lost report copy is covered by the other copy. If both are lost but the echo is heard, the row reads "no report",
  not "no reply".
- A request is a single burst with no retry; if it is lost the screen says "No reply" — ask again.
- An echo whose radio is still receiving, or whose channel is busy, waits rather than collides.
- With two radios very close together, data blocks are the first thing receiver overload costs; move them apart.

## Measured

On the bench (two radios into attenuators, the front-panel path, a known test pattern as the "speech"):

| Case | Result |
|---|---|
| fixed channel, encrypted | 3 of 3 requests reported and echoed: the answerer held 216 / 248 / 249 of about 250 sub-frames, and the asker decoded 216 / 245 / 246 of them from the echo |
| replies switched off | 3 of 3 answered OFF, no echo keyed |
| the radios' own stored two-band burst-hopping channel, at their own power, both directions | 10 of 10 exchanges whole; 20 of 20 report copies aired and 16 of 20 accepted — in 4 rounds one copy was lost and the other carried the report, never both; echoes heard 237–246 of 252 sub-frames |
| asked without talking (the non-firing case), first and last in each direction | NOVOICE sent twice and no echo keyed, 4 of 4 |
| faults | 0 in every round |

Open: a request lost on the air is not retried (3 of 15 on a fixed channel), and 1 echo in 8 began with about a third
of a second of undecrypted noise at the asker.

## How it is tested

| Where | Test |
|---|---|
| crypto-core | `test_echo` (both messages; unchecked flags, an unchecked target and an unchecked nonce are injected and each must fail) |
| host | `pingtshost` runs the asker and answerer units together: two report copies of one report, no press after the first copy, refusals sent twice and never followed by a key, a duplicate is not a second row, an echo with no report becomes a "no report" row, and a third radio's echo is scored against its own report; each rule has a fault injection that must fail it |
| screens | `radio_check*.png`, rendered from the firmware and gated for freshness |
| bench | the range test both ways on a fixed and a hopping channel, with the ask-without-talking refusal first and last — see [../../bench/recipes.md](../../bench/recipes.md) |
