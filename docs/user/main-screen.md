# The main screen

This page explains everything the main screen shows: the status bar and its icons, the channel and frequency, the call
lines, the hop ribbon, and the Hop View that shows how each hop channel is doing.

Every picture here is drawn by the firmware's own drawing code, so it is what the radio shows.

## The layout

<img src="../../assets/screens/main.png" width="320" alt="The main screen on a fixed, encrypted DMR channel">

From top to bottom:

| Part | What it shows |
|---|---|
| Status bar | Signal, encryption, hopping and time on the left; Tx power, battery and activity icons and the clock (UTC) on the right. |
| Channel row | The channel's number in a badge, its name, and its mode (`DMR`, or `FM` in blue). |
| The frequency | The live frequency, MHz in white and kHz in mint. On a hopping channel it follows the hops. |
| Hop ribbon | Only on a hopping channel: where the radio sits in its hop set. |
| Line 1 | DMR: who an over goes to (`CC 1  TS 1  TG 9`) and `AES-256` (teal) or `Clear` (amber, pulsing). FM: the width and the tones. |
| Line 2 | Hopping: the hop set and the channel on the air. FM: a transmit split. |
| Activity line | Who is talking, or between calls who was heard last, a message, or a fault code. |
| Soft keys | **Menu** over the GREEN key; **UP**/**DOWN** change channel. |

The screen goes dark after the backlight time (**Display > Backlight**) and wakes on a key, PTT, the knobs, or a
received call, and stays lit for the length of the call. The LED on top is off when idle, green while receiving and red
while transmitting.

## The status bar

<img src="../../assets/screens/icons.png" width="320" alt="Every status and menu-group icon">

The colours always mean the same thing: **green** is good, **amber** needs attention, **blue** is data activity, **teal**
is security, **red** is transmitting. A pulsing icon alternates colour; it never disappears. An icon that would only say
"nothing is happening" is left out.

**Left side**, always shown:

| Icon | Meaning |
|---|---|
| Signal bars | How strongly this radio is receiving, in 5 dB steps above its own calibration. Shown only while receiving, so the idle noise floor shows no bars. **Display > S-Meter** sets how long a peak holds. |
| Padlock, closed (teal) | Encryption is on for this channel. |
| Padlock, open (amber, pulsing) | Encryption is off: voice goes out in the clear. |
| Hop (teal / dim) | Frequency hopping is on for this channel (dim when off). |
| Crown | This radio is the net master, the authority for the hop plan and the time. |
| Clock (bright) | This radio's time is synced to the net. |
| Clock (amber, pulsing) | Time Sync is on but this radio is not synced. |
| Clock (dim) | Time Sync is off. |

**Right side**, nearest the clock first:

| Icon | Meaning |
|---|---|
| Tx power badge | The level's letter: **V** Very Low, **L** Low, **M** Middle, **H** High, **T** Turbo. Green for Very Low and Low, bright green Middle, white High, amber Turbo. Under **Tx Power = Auto** the letter is teal and shows the level Auto has chosen. |
| Battery | Green at the top two levels, amber at the next, red at the lowest. Below 6.01 V it pulses red and white, the radio warns on screen and sounds an alarm once a minute, and it refuses to transmit. |
| Antenna (red) | Transmitting. |
| Arrow up (blue) | A data burst is going out (time sync, Radio Check, a plan, pairing). |
| Arrow down (blue) | A data burst is coming in. |
| Hourglass (blue) | This radio asked a paired radio something and is waiting for the reply. |
| Warning triangle (amber) | A fault has been recorded since start-up. See [troubleshooting](troubleshooting.md). |
| Location pin | GPS: bright with a fix, amber and pulsing while searching, absent when the GPS is off. |

The bottom row of the icon picture is the menu groups, as they appear on the menu's first page.

## Calls

<img src="../../assets/screens/main_rx_id.png" width="320" alt="Receiving a call from a radio not yet named"> <img src="../../assets/screens/main_tx.png" width="320" alt="Transmitting on a hopping channel">

- **Receiving:** a green panel names the caller, with the call's length and the audio level. Until a radio's name has
  arrived (every time sync carries it, encrypted), the panel shows its DMR ID. Names, once learned, survive a restart.
- **Transmitting:** a red panel with the over's length and the microphone level.
- **Decode below 90 %:** during a DMR call, the share of frames decoded appears in amber when it falls below 90 %.
- **Between calls:** the activity line says who was heard last and how long ago, for example
  `Listening  R-3C4D · 2 min`.

<img src="../../assets/screens/main_heard_id.png" width="320" alt="The idle line: the last radio heard, by DMR ID">

## Clear, FM and messages

<img src="../../assets/screens/main_clear.png" width="320" alt="An unencrypted DMR channel: Clear, amber"> <img src="../../assets/screens/main_fm.png" width="320" alt="An FM channel with tones and a transmit split">

- **Clear:** on a DMR channel with encryption off, `Clear` replaces `AES-256`, in amber and pulsing, and the padlock opens.
- **FM:** the mode chip turns blue. Line 1 shows the width and the tones (`T 67.0` sent, `R D023N` listened for). Line 2
  shows a transmit split in amber (`Tx 446.506  Split`), because the radio will not transmit where the big number says.

<img src="../../assets/screens/main_toast.png" width="320" alt="A message on the activity line"> <img src="../../assets/screens/main_fault.png" width="320" alt="A pending fault: its code in an amber chip">

- **Messages** take the activity line for a moment ("DMR AES armed", "NO KEY: PAIR FIRST", "Channel busy").
- **A fault** shows its code in an amber chip on the activity line (`E-0302 x3`: that fault, three times) while one is
  pending, and the warning triangle appears in the status bar. [Troubleshooting](troubleshooting.md) lists every code.

## Hopping channels and the hop ribbon

On a hopping channel the big frequency follows the hops, a thin **hop ribbon** appears under it, and line 2 describes the
hopping.

| Channel's Hopping | Line 2 | The ribbon |
|---|---|---|
| **Slow** | `Hopping · UHF` and the channel on the air as a number of the set (`1314/2000`). | Spans the whole hop set; the marker is the channel on the air. |
| **Burst 1/2/3/6**, between calls | `Burst E1 · UHF` (the interval and the bands it hops) and `Ready`. | One marker: the channel the radio is listening on, which moves every 8 s. |
| **Burst**, in a call | The measured hop rate, counted from the hops actually made in the last second (`17 hops/s`). | The last 16 hops across the hop set, newest brightest. |
| **Burst**, cannot run | Dim, `Burst · UHF` ... `Off`: encryption is off, the channel has no hop plan, or a pairing is under way. | |

<img src="../../assets/screens/main_burst.png" width="320" alt="A burst-hopping channel between calls"> <img src="../../assets/screens/main_burst_live.png" width="320" alt="A burst-hopping call in progress">

In a burst-hopping call the frequency changes every 60-360 ms, faster than anyone can read it, so the number on the screen
takes a new value at most four times a second.

A hop set can cover VHF and UHF together. The ribbon is laid out by channel number rather than by frequency, so the two
bands sit side by side with a break in the rail between them, and line 2 says `U+V`:

<img src="../../assets/screens/main_burst_both.png" width="320" alt="A two-band burst-hopping call">

Everything the ribbon shows is a hop that actually happened; nothing on it predicts. **System > Status > Hopping** says
`ARMED` while a hop set is configured but nothing has hopped yet, and `RUN n` once n hops have happened.

## Hop View

**Tools > Hop View** shows every channel of the hop set and how it is doing.

<img src="../../assets/screens/hop_view.png" width="320" alt="Hop View: per-channel bars, and the channel under the cursor">

- Each bar is one channel of the set, left to right. Its height is how much it has been heard.
- An **amber** bar is a **poor** channel: under 70 % of the frames delivered on it decoded. A channel with fewer than 10
  deliveries counts as **new** (not enough to judge), never as clean.
- The lines under the graph give the live channel, the hop count, and how many channels are clean, poor and new.
- **UP**/**DOWN** move the cursor; the panel at the bottom describes the channel under it (frequency, frames, decode
  share). **RED** leaves.

## Where next

- [Using the menu](menus/index.md)
- [Hopping](hopping.md) and [Encryption](encryption.md)
- [Radio Check](radio-check.md), which also shows signal for each paired radio
