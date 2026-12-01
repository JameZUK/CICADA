# Time sync

This page explains why CICADA's radios need to agree on the time, how they keep agreeing on their own, and what to do
when a clock is wrong.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Time sync transmits short data bursts. Read the
> [disclaimer](../../DISCLAIMER.md) and [legal and safety](../legal-and-safety.md) first.

## Why time matters

Both the encryption key and the hop channel are worked out from the shared seed **and the time**. Two radios whose
clocks disagree work out different answers:

- **Encryption** tolerates a few seconds; a clock hours out cannot decrypt anything ([encryption](encryption.md)).
- **Hopping** moves every 8 seconds, so the clocks must agree to well under a second ([hopping](hopping.md)). With Time Sync
  off for about 16 hours, two bench radios drifted 2.76 s apart, and encrypted slow hopping fell to about 62 % of frames
  (one over each way).

What matters is that the radios **agree**, not that they are right. The net follows one clock, whatever it says.

All times on the radio are **UTC**. There is no time zone setting.

## Who keeps the time

- **The plan master is the net's time authority** ([hopping](hopping.md#mastership)): the radio where you used
  **Hopping > Take Master**, or the radio that started a pairing with a hop plan to hand over. The master takes time
  from nobody.
- **The other radio follows it.** It asks the master for the time in the background: at start-up, straight after
  pairing, and then every **Auto Sync** period (10 minutes by default). Each request waits for the channel to be quiet, so
  your PTT and incoming calls always come first.
- A small difference is corrected from a single exchange; a larger one needs three exchanges that agree. **A correction
  is never applied during a call**, because moving the clock would move the hop channel under a live link.
- If the master stops answering, the follower waits longer between attempts each time it gets no reply (2, 4, 8, 16, then
  32 minutes), and goes back to the normal period as soon as it hears an answer.

On the bench, with Time Sync on, the two radios held within about 10-20 ms of each other (4 of 4 requests corrected the
clock; with Time Sync paused, 2 of 2 corrected nothing).

## The Time & GPS page

**Menu > System > Time & GPS** ([System menu page](menus/system.md#time--gps)):

![The Time & GPS page](../../assets/screens/menu_timegps.png)

| Row | What it is |
|---|---|
| Clock | The time of day, UTC, or `NOT SET` when the clock is stopped. |
| Source | `MASTER`, `MASTER GPS`, `SYNC R2 R-3C4` (following that radio, two steps from the master), `SYNCING` or `NOT SYNCED`. |
| Time Sync | **On** (default): follow the net's time. Off: keep this radio's own clock. Leave it on for hopping. |
| Auto Sync | How often to re-check: Off, 5, **10** (default), 30 or 60 minutes. Off still checks at start-up, after pairing and on Sync Now. |
| Sync Now | Ask the master for the time now. It transmits, so it asks you to press OK again. |
| GPS | **On** (default) powers the GPS receiver. Off stops it. |

The status bar's clock icon shows the same: a crown when this radio is the master, a bright clock when synced, an amber
pulsing clock when not synced, a dim one when Time Sync is off.

## Setting the clock the first time

A radio's clock keeps running across firmware changes, so it may already be close. Look at **Time & GPS > Clock**. It
needs to be right on **the radio that will be the master** (the one that starts the pairing); the other radio takes the
master's time when it pairs. Two things refuse to work while a radio's clock reads earlier than the date its firmware was
built: encrypted transmission (`NO KEY: CLOCK NOT SET`), and handing over a hop plan when pairing ("The clock is not set,
so the hop plan can't go").

To set it, either:

- **GPS:** with **GPS** on and a view of the sky, a fix sets the clock of an unpaired radio or of the master. A follower
  takes GPS time only when the master's own time comes from GPS.
- **The console:** connect the radio by USB and set the time in seconds since 1970 (UTC), **written in hexadecimal**:
  ```
  python3 firmware/tools/monitor_console.py /dev/ttyACM0 -c "rtc set $(printf '%x' "$(date -u +%s)")"
  ```
  The console refuses a decimal number.

GPS time has been tested on the host only: the test bench has no view of the sky, so a GPS fix has not been seen on a
radio.

## When a clock is badly wrong

A follower whose clock is wildly wrong (for example, years out after another firmware has run on the radio) cannot use
ordinary small corrections. When it has not synced since start-up, it takes the master's time in one step instead, the
next time it hears it. Until then it refuses to transmit encrypted rather than send voice the other radio cannot decrypt.
**Sync Now** on the follower makes that happen straight away.

## Where next

- [Hopping](hopping.md)
- [Encryption](encryption.md)
- [Troubleshooting](troubleshooting.md)
