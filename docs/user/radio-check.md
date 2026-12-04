# Radio Check

This page explains Radio Check, the screen that shows which paired radios are here and runs a range test: you talk, and
each paired radio that heard you plays your words back.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Radio Check transmits, and so does every radio that
> answers it. Read the [disclaimer](../../DISCLAIMER.md) and [legal and safety](../legal-and-safety.md) first.

Open it from **Menu > Tools > Radio Check**, or from a side key set to **Radio Check** ([Keys & PTT](menus/keys-and-ptt.md)).
Opening the screen transmits nothing. Radio Check works on DMR channels only.

## The screen

<img src="../../assets/screens/radio_check_ready.png" width="320" alt="Radio Check, ready: the roster of paired radios">

- **The title chip** says what is happening: `READY`, `TALK`, `ASKING`, `ECHO 2/3`, `2 OF 3`, `SILENT`, `FAILED`.
- **The card** explains it in words.
- **The roster** lists the paired radios, three at a time, each with its signal bars and either its presence (`here`,
  `gone`) or its last result.
- **The soft keys:** **Replay** (GREEN, dim until a test has run), **# Silent**, **Back** (RED). While a test runs, RED is
  **Stop**, and no other key does anything.

| Key | What it does |
|---|---|
| **PTT** | Talk. It is an ordinary call on this channel, with its power, encryption and hopping. |
| **UP** / **DOWN** | Move the highlight through the roster. |
| **GREEN** (Replay) | Ask the highlighted radio, or every radio in turn if none is highlighted, to play back again what it kept of your last over. |
| **#** (Silent) | The silent check: no voice, see below. |
| **RED** | Back to the menu, or Stop while a test runs. |

## The range test: talk and hear yourself

1. **Hold PTT and talk.** The card turns red and counts the seconds. Each answering radio keeps the **first 5 seconds**
   of what it heard, so talk for at least that long.

   <img src="../../assets/screens/radio_check_talk.png" width="320" alt="Talking: the first 5 s come back">

2. **Let go.** Your radio sends a short, authenticated request asking every paired radio that heard you to play it back.
   The card says `Asking 2 radios / they answer one at a time`.
3. **Each radio answers in turn.** It first sends a short **report** (how much of your over it holds, and how strongly it
   heard you), twice, 0.6 s apart, so that one damaged copy does not lose it. Then it transmits its recording of you. The
   card names it and fills as the echo arrives.

   <img src="../../assets/screens/radio_check_echo.png" width="320" alt="An echo arriving: one radio playing you back">

4. **The result.** When every radio has had its turn the chip reads `2 OF 3`, and each row carries two figures:

   <img src="../../assets/screens/radio_check.png" width="320" alt="The result: two of three answered">

   - **↑ 97**: that radio held 97 % of your over (how much of you it heard).
   - **↓ 98**: you heard 98 % of its echo (how much of it you heard).

Each answering radio's turn takes about 11 seconds, so a range test takes longer the more radios answer. An answering
radio plays back through its own front-panel transmit path: its own power, its own encryption and hopping, and it waits
for a clear channel before it keys (it gives up after 20 seconds of a busy channel).

## Every row state

| The row says | What it means |
|---|---|
| `here` | The radio is present (heard recently), and no test has run. |
| `gone` (dim) | A paired radio that has not been heard recently. |
| `waiting` (dim) | Asked, and not answered yet. |
| `next` | Its report has arrived; its echo comes after the radio ahead of it. |
| `playing` | Its echo is on the air now. |
| **↑ nn ↓ nn** | A complete answer: report and echo, scored. |
| `no reply` | It was present when you asked, but neither its report nor its echo arrived. Ask again; if the radios are close together, move them apart. |
| `no report` | Its echo arrived, but neither copy of its report did. It heard you and played you back, but there is no report to score the echo against. |
| `no voice` | Its report arrived: it got your request, but it holds no recording of your over. Your voice did not reach it, or you asked more than 15 seconds after the over ended. |
| `off` | Its **Range Replies** is switched off (**Keys & PTT > Range Replies**). It keys nothing. |
| `busy` | Its operator was transmitting, or you asked again within 2 seconds of its last echo. Try again in a moment. |
| `none kept` | You pressed Replay, but it has nothing stored to replay. Talk first, then Replay. |
| `VLO`, `LOW`, `MID`, `HI`, `TRB` | After a silent check: the lowest power that reached it (Very Low, Low, Middle, High, Turbo). |

When a test ends with a problem, the card explains the first radio that did not answer normally, for example
`R-3C4D: no report / played you back, unscored`:

<img src="../../assets/screens/radio_check_norpt.png" width="320" alt="A radio that played you back with no report">

| The card says | What it means |
|---|---|
| `No reply / no paired radio answered` | Nobody's report or echo arrived. |
| `<radio>: no voice / it got the request, not you` | See `no voice` above. |
| `<radio>: replies off / its Range Replies is off` | See `off` above. |
| `<radio>: busy / try again in a moment` | See `busy` above. |
| `<radio>: no report / played you back, unscored` | See `no report` above. |
| `<radio>: none kept / talk first, then Replay` | See `none kept` above. |
| `Not sent / not paired, or the key was refused` | Your radio could not send the request: it is not paired, or it refused to transmit (for example, the clock is not set on an encrypted channel). |

## Replay

After a test, **GREEN** asks for the echo again without you talking: the highlighted radio, or each radio in turn when
nothing is highlighted. Each radio plays what it kept from your last over. A radio forgets its recording when it restarts.

## The silent check

**#** runs a check with no voice: an authenticated ping that only paired radios can answer. It starts at a low power and
steps up a level at a time until every radio it expects has answered, or the highest level has been tried. It expects
every radio of the net it has heard in the last 24 hours, even one it has not heard since it was switched on (it keeps
the time it last heard each radio, by its clock); a radio not heard for over a day is no longer waited for, so a radio that has left
the net does not push every check up to full power. A radio that answers without being expected is still listed. Each row
then shows the **lowest power that reached it**, which tells you how much margin you have, not only whether you are in
range. With more than two radios they answer one after another, about 2 seconds apart, so a check of a larger net takes
a little longer at each level.

On the bench, at a realistic link level, the silent check was answered at the first attempt 20 times out of 20.

## Answering other radios

A radio answers a range test only if its **Keys & PTT > Range Replies** is **On**, which is the default. Turning it off
makes the radio answer `off` and key nothing.

A radio can record your over only when its processor carries the voice: any encrypted call, and a clear call when
**Hopping > Advanced > Clear RX** is **Always relay** (the default). With **Clear RX = Stock**, an answering radio holds
no recording of a clear over and answers `no voice`.

## How well it works

Measured on the bench, two radios into dummy loads a short distance apart inside a shielded box, on the radios' own stored two-band,
burst-hopping, encrypted channel at their own power:

- 10 of 10 range-test exchanges completed (6 asked from one radio, 4 from the other).
- All 20 report copies were sent; 16 of 20 arrived. In 4 exchanges one copy was lost and the other carried the report;
  in none were both lost.
- Each echo was heard for 237-246 of its 252 voice frames.
- Asked without talking first, the other radio answered `no voice` and keyed nothing, 4 times out of 4.

The request itself is sent once, without a retry. If a radio shows `no reply` when you know it is there, ask again.

## Where next

- [Keys & PTT](menus/keys-and-ptt.md): Range Replies and the side keys.
- [Troubleshooting](troubleshooting.md)
