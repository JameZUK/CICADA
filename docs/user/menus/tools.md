# Menu 7: Tools

This page describes the Tools page: four full-screen views you open to check the radio and its link.

![The Tools menu](../../../assets/screens/menu_tools.png)

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Radio Check transmits. Read the
> [disclaimer](../../../DISCLAIMER.md) and [legal and safety](../../legal-and-safety.md) first.

| Row | What it opens | Transmits? |
|---|---|---|
| Radio Check | Who is here, and a range test: hold PTT and talk, and each paired radio plays you back. **#** runs a silent check. | Only when you talk, Replay or press **#**. Opening it transmits nothing. |
| Signal | The live received signal and its peak, in dB above this radio's own calibration. | No |
| Hop View | Every channel of the hop set: how much it has been heard, and how well it decoded. | No |
| FM Radio | The FM broadcast receiver, 76-108 MHz. | No |

The live views stay open while you watch them; the menu's 15-second timeout does not close them.

## Radio Check

<img src="../../../assets/screens/radio_check_ready.png" width="320" alt="Radio Check, ready">

Radio Check has its own page: [Radio Check](../radio-check.md). In short: **PTT** talks, **GREEN** replays, **#** runs
the silent check, **UP**/**DOWN** move the highlight, **RED** goes back, or stops a test that is running.

## Signal

<img src="../../../assets/screens/signal.png" width="320" alt="The signal meter">

The received signal, in **dB above this radio's own calibration point**, not in dBm: the number compares this radio with
itself, not with another radio. The bar runs from 0 to 80 dB, the line marks the peak, and the bottom row shows the
frequency, mode and whether a call is being received. Any key leaves.

## Hop View

<img src="../../../assets/screens/hop_view.png" width="320" alt="Hop View">

One bar per channel of the hop set, left to right; its height is how much that channel has been heard. An **amber** bar is
a poor channel (under 70 % of what arrived on it decoded); a channel with fewer than 10 deliveries counts as new. **UP**/
**DOWN** move the cursor, and the bottom panel describes the channel under it. Any other key leaves. See
[the main screen](../main-screen.md#hop-view).

## FM Radio

<img src="../../../assets/screens/fm_radio.png" width="320" alt="The FM broadcast receiver"> <img src="../../../assets/screens/fm_radio_nak.png" width="320" alt="The FM receiver when its tuner does not answer">

The radio's separate broadcast receiver, 76-108 MHz. **UP**/**DOWN** tune in 50 kHz steps; **GREEN** scans for the next
station, and again stops the scan. Any other key turns the receiver off and leaves. If
the tuner chip does not answer, the screen says `NO TUNER - NAK` rather than pretending to be tuned.

A side key can open FM Radio directly ([Keys & PTT](keys-and-ptt.md)).
