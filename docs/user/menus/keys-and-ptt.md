# Menu 8: Keys & PTT

This page describes the Keys & PTT page: the rules for what happens when you press PTT, whether this radio answers
other radios' range tests, and what the programmable keys do. These settings apply to **all channels**.

![The Keys & PTT menu](../../../assets/screens/menu_keys.png)

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Read the [disclaimer](../../../DISCLAIMER.md) and
> [legal and safety](../../legal-and-safety.md) first.

| Row | Mode | Values | Default | What it does |
|---|---|---|---|---|
| TX Timer | all | Off, 30S, 60S, 90S, 120S, 150S, 180S, 210S, 240S | Off | Ends a transmission after this long. Whatever it says, the transmitter's 5-minute runaway interlock always applies ([legal and safety](../../legal-and-safety.md#the-transmitters-runaway-interlock)). |
| Busy Hold | all | Off, On | On | A PTT press while a DMR call is coming in **waits**: the screen says `Channel busy`, a short low beep sounds, and the radio keys once the call has ended, if you are still holding PTT — after a short random wait of up to 0.9 s, so two radios that were both waiting do not key at the same moment (the one that keys first is heard by the other, which keeps waiting). A call counts once the radio has confirmed it, about 0.12 s after it starts, so the radio's own channel change while hopping never holds a press. Off: the press keys at once, over the other radio. (Stock refuses such a press instead.) |
| Range Replies | all | On, Off | On | On: when a paired radio runs a range test, this radio reports and then plays the other radio's last over back to it ([Radio Check](../radio-check.md)). Off: it answers "off" and transmits no echo. |
| Talk Permit | DMR | Off, After Hold, Every Key | After Hold | A short rising tone just before the radio keys. **After Hold**: only when a press held by Busy Hold finally keys. **Every Key**: on every DMR key. |
| Side Keys | | a page | | The programmable keys, below. |

## Side Keys

<img src="../../../assets/screens/menu_keyfunc.png" width="320" alt="Keys & PTT, Side Keys">

Five keys can be programmed: the two side keys **PF1** and **PF2**, the **Top** key beside the antenna, and the front
keys **P1** and **P2**. Each has two functions:

- **Short**: a tap. It acts when you let go.
- **Long**: hold for 2 seconds. It acts once, while you are still holding; letting go then does nothing.

A press that wakes a dark screen only wakes it.

| Row | Default |
|---|---|
| PF1 Short | Volt |
| PF1 Long | Off |
| PF2 Short | Monitor |
| PF2 Long | Off |
| Top Short | Off |
| Top Long | Off |
| P1 Short | Off |
| P1 Long | Off |
| P2 Short | Off |
| P2 Long | Off |

### The functions

| Function | What it does | Offered on |
|---|---|---|
| Off | Nothing. | every row |
| Volt | Shows the battery voltage. | every row |
| Tx Power | Steps the channel's Tx Power to the next option. | every row |
| FM/DMR | Switches the channel between DMR and FM. | every row |
| Digi Encrypt | Turns the channel's encryption on or off. | every row |
| Monitor | While held, opens the FM squelch so you hear the channel. FM only. | Short rows only (it acts while held) |
| FM Radio | Opens the FM broadcast receiver ([Tools](tools.md#fm-radio)). | every row |
| TBST Send | Hold the key during an FM transmission to send the 1750 Hz tone burst some repeaters need. | PF1 Short and PF2 Short only |
| Freq Hop | Turns the channel's hopping off, or back on with its previous Slow or Burst setting. | every row |
| Radio Check | Opens the Radio Check screen ([Radio Check](../radio-check.md)). | every row |
| Sq Level | Steps the squelch level to the next value. | every row |

A key's action uses the same setting as the menu row it changes, so the two always agree.
