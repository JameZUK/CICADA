# Menu 6: Display

This page describes the Display page: how long the screen stays lit, how much it moves, and how the signal bars behave.
These settings apply to **all channels**.

![The Display menu](../../../assets/screens/menu_display.png)

| Row | Values | Default | What it does |
|---|---|---|---|
| Backlight | Always, 10S, 30S, 60S | 20 s (shown as 30S) | How long the screen stays lit after a key or a call. Out of the box the screen stays lit 20 seconds, which the row shows as the nearest option, 30S; choosing any option sets exactly that. **Always** never goes dark. |
| Screen Fx | Off, Live, Full | Live | Screen motion. **Live** moves only what carries information: the hop marker as the radio hops, and a blink on `Clear` or a fault. **Off**: nothing moves (Clear and faults are still shown, just not blinking). **Full** adds a blinking cursor. |
| S-Meter | Stock, Slow, Raw | Stock | How long the status bar's signal bars hold a peak: **Stock** about 0.2 s, as stock does; **Slow** about 1 s, steadier; **Raw** no hold. |

The signal bars show only while the radio is receiving, in 5 dB steps above this radio's own calibration, so the idle
noise floor shows none. See [the main screen](../main-screen.md).

The screen wakes on a key, PTT, the knobs, or a received call, and stays lit for the length of a call.
