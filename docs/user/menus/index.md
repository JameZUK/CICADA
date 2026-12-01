# Using the menu

This page explains how to move around CICADA's menu, edit a value, type a name and run an action, and lists the nine
groups, each with its own page.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Read the [disclaimer](../../../DISCLAIMER.md) and
> [legal and safety](../../legal-and-safety.md) first.

## Opening and leaving

- On the main screen, press **GREEN** (the **Menu** soft key).
- **RED** goes back one level, and at the top closes the menu.
- **Hold RED** for a second to go straight back to the main screen from anywhere. An edit in progress is cancelled.
- After **15 seconds** without a key the menu closes by itself, and an unfinished edit is cancelled. The live views
  (Radio Check, Hop View, Signal, FM Radio) stay open while you watch them.

## The nine groups

<img src="../../../assets/screens/menu.png" width="320" alt="The top of the menu: nine groups laid out like the keypad">

The groups are laid out like keys 1-9, and **pressing a digit opens that group**. **UP**/**DOWN** or the channel knob
move the highlight, and **GREEN** opens it.

| Key | Group | What it holds |
|---|---|---|
| 1 | [Quick](quick.md) | Shortcuts to the four channel settings you change most. |
| 2 | [Channel](channels.md) | Everything about the channel in use: name, mode, frequency, power, encryption, hopping and its hop plan, DMR and FM details. |
| 3 | [Security](security.md) | Pairing, and wiping the keys. |
| 4 | [Hopping](hopping.md) | Hopping settings for all channels: plan mastership, adverts, and advanced behaviour. |
| 5 | [Audio](audio.md) | Microphone levels, squelch, beeps and tones, sound profiles. |
| 6 | [Display](display.md) | Backlight, screen motion, signal meter. |
| 7 | [Tools](tools.md) | Radio Check, Signal, Hop View, FM Radio. |
| 8 | [Keys & PTT](keys-and-ptt.md) | Transmit rules, range-test replies, and the programmable side keys. |
| 9 | [System](system.md) | Radio name and DMR ID, time and GPS, status, about, and reset. |

The status bar stays live above the menu.

## Moving around a page

- **UP**/**DOWN** or the channel knob move the highlight. (Inside the menu, the knob moves the highlight instead of
  changing channel.)
- **1**-**9** jump to that row. Rows are numbered from 1 as they appear on the screen; the title shows where you are
  (`5/14`).
- The title shows the path (`System>Status`). Pages about the channel in use carry the channel's number badge instead.
- Rows that belong to the other mode are **hidden**: an FM channel shows no DMR-only rows, and the other way round.
- On a page of settings, the highlight skips read-only rows; on a page of read-outs it visits every row.
- The soft keys say what GREEN does on the highlighted row: **OPEN** (a page), **EDIT** (a value), **RUN** (an action),
  **ARM** (an action that asks for confirmation). **#?** in the middle means the row has help.

## Help

Press **#** for the highlighted row's help, in full. Any key takes it away.

<img src="../../../assets/screens/menu_help.png" width="320" alt="The help card for the Encryption row">

## Editing a value

<img src="../../../assets/screens/menu_edit.png" width="320" alt="Editing: the new value in amber brackets">

1. Highlight the row and press **GREEN**. The value appears in amber brackets.
2. Change it with **UP**/**DOWN** or the knob. Lists wrap round; numbers stop at their limits.
3. For a number you can also type it: the first digit replaces the old value, and a number past the row's limit starts
   again from the last digit. (Tone rows can only be stepped.)
4. **GREEN** saves it, **RED** cancels.

**Every change is saved as you make it.** There is no Save step. The title shows **Saved** for a moment; a change made
during a call is saved when the call ends.

<img src="../../../assets/screens/menu_saved.png" width="320" alt="Saved, shown in the title">

If the channel in use changes while you are editing one of its rows (a side key, for example), the edit is cancelled, so
the old channel's value is never written into the new one.

## Typing a name

The **Name** of a channel and the **Radio Name** are typed on the keypad, one letter at a time, as on an old phone:

| Key | Gives, pressing again to step |
|---|---|
| 2 ... 9 | The letters printed on it, then its digit (2 = A B C 2, ..., 7 = P Q R S 7, 9 = W X Y Z 9) |
| 1 | `-` `_` `1` |
| 0 | `_` `0` |
| \* | Deletes the last character. |
| GREEN / RED | Save / cancel. |

Pressing the same key again within 0.8 s changes the letter you just typed; after that, or with another key, you start a
new one. Names are upper case only.

## Actions that ask first

An action that transmits, erases something, or changes something shared with the other radio asks before it runs: the
first **GREEN** shows a red card, and a second **GREEN** runs it. Any other key cancels.

<img src="../../../assets/screens/menu_confirm.png" width="320" alt="A confirmation card: press OK again to run">

These rows ask first: **Delete Channel**, **Delete Range**, **Send to Net**, **Take Master**, **Wipe Keys**, **Sync Now**
and **Reset Settings**.

## Without the font tables

If the radio's font tables have not been loaded, the menu draws the same pages in its built-in 5x7 font
([installing](../installing.md), step 7).

<img src="../../../assets/screens/menu_fallback.png" width="320" alt="The menu in the built-in 5x7 font">
