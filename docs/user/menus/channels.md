# Menu 2: Channel

This page describes the Channel page, which holds everything about the **channel in use**: its name, mode, frequency,
power, encryption, hopping and hop plan, its DMR and FM details, and the memory-channel list.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Read the [disclaimer](../../../DISCLAIMER.md) and
> [legal and safety](../../legal-and-safety.md) first.

## Memory channels

The radio holds up to **64 memory channels**. Each one keeps its own frequency, mode, power, encryption, hopping and hop
plan, colour code, time slot, talk group and call type, FM width, tones and transmit split, and name. Selecting a channel
applies all of them; changing one of them on this page changes, and saves, the channel in use. Everything else (audio,
display, keys, time) belongs to the whole radio.

Select a channel with **UP**/**DOWN** or the channel knob on the main screen, or with the **Channel** row below.

On its first start CICADA makes 11 starter channels from the radio's settings at that moment, named by their frequency:
VHF 145.500, 145.000, 144.000, 136.000 and 174.000 MHz, and UHF 433.000, 430.000, 440.000, 446.000, 400.000 and 470.000
MHz. They are only starting points: change them to frequencies you are allowed to use.

## The rows

<img src="../../../assets/screens/menu_chanset.png" width="320" alt="The Channel page on a DMR channel"> <img src="../../../assets/screens/menu_chanset_fm.png" width="320" alt="The Channel page on an FM channel">

The page title is the channel's number and name. Rows marked DMR or FM are shown only on a channel of that mode.

| Row | Mode | Values | Default | What it does |
|---|---|---|---|---|
| Channel | all | the channel list | | The channel in use. **GREEN** lists them all, to pick another (below). |
| Name | all | up to 12 characters | the starter channel's frequency | This channel's name, typed on the keypad ([typing a name](index.md#typing-a-name)). |
| Mode | all | DMR, FM | DMR | Changes at once, and is saved. |
| Frequency | all | 136.000-480.000 MHz, in 25 kHz steps | | Type it in kHz (`440000` is 440.000 MHz) or step it. A frequency this radio may not transmit on is refused (`FREQ NOT ALLOWED`). |
| Tx Power | all | Very Low, Low, Middle, High, Turbo, Auto | Low | The transmit power. **Auto**: see below. |
| Encryption | DMR | Off, On | Off | AES-256 voice. Both radios must be paired. See [encryption](../encryption.md). |
| Hopping | DMR | Off, Slow, Burst 1, Burst 2, Burst 3, Burst 6 | Slow | **Off** stays put; **Slow** hops the plan every 8 s; **Burst N**: encrypted calls hop every N bursts. Both radios must use the same. Nothing hops until the channel has a hop plan, and Burst needs Encryption on. See [hopping](../hopping.md). |
| Hop Plan | DMR | a page | | This channel's hop plan. The row shows how many ranges and channels it has. See [Hop Plan](#hop-plan). |
| Colour Code | DMR | 0-15 | 1 | Both radios must use the same one. It also feeds the hop sequence and the key. |
| Time Slot | DMR | Slot 1, Slot 2 | Slot 1 | The DMR slot this radio transmits in. Radios that talk to each other use the same slot; a receiver follows whichever slot a call arrives on. |
| Call Type | DMR | Private Call, Group Call | Group Call | Whether an over is addressed to a talk group or to one radio. |
| Talk Group | DMR | 1-16776415 | 9 | The talk group, or for a private call the radio's DMR ID, that an over is addressed to. |
| Tx Freq | FM | 136.000-480.000 MHz, in 25 kHz steps | = Frequency | The FM transmit frequency, for a repeater split. Equal to Frequency means simplex. It moves when Frequency does. |
| Bandwidth | FM | Wide, Narrow | Wide | Wide is 25 kHz, Narrow 12.5 kHz. Both radios must match. |
| Tx Tone | FM | Off, a CTCSS tone, a DCS code | Off | The tone this channel sends: one of the 51 standard CTCSS tones, or a DCS code, normal (`N`) or inverted (`I`). Stepped with UP/DOWN; it cannot be typed. |
| Rx Tone | FM | as Tx Tone | Off | The tone this channel listens for. It only keeps the squelch shut when **Squelch Type** is CTC/DCS. |
| Squelch Type | FM | Carrier, CTC/DCS | Carrier | **Carrier** opens on any signal; **CTC/DCS** opens only for the Rx Tone. |
| New Channel | all | action | | Makes a copy of this channel in the next free slot and selects it. |
| Delete Channel | all | action, asks first | | Deletes this channel and selects the next one. The last channel cannot be deleted. |

### Tx Power = Auto

**Auto** keeps the voice power as low as the link allows. Every 2 minutes, once the channel has been quiet for 5 seconds,
the radio sends one short, authenticated check to the paired radio at its current level; the other radio reports how
strongly it heard it, and the level steps up, holds or steps down. It starts at Very Low. PTT and incoming calls always
come first, and choosing a fixed level ends Auto. The status bar's power badge turns teal and shows the level Auto chose.
Auto transmits on its own, so keep the radio on a dummy load.

If the two radios' clocks disagree, the checks go unanswered at any power; Auto then holds its level and says
`AUTO PWR HELD: CLOCKS DIFFER` rather than climbing to Turbo.

## The channel list

<img src="../../../assets/screens/channels.png" width="320" alt="The memory-channel list">

**Channel** (here or on the Quick page) opens the list: each channel's number, `*` on the one in use, its name, its
frequency, and `D` (DMR) or `F` (FM). **UP**/**DOWN** move the cursor, **GREEN** (USE) selects the channel under it,
**RED** goes back.

## Hop Plan

**Hop Plan** opens this channel's own hop plan: up to 8 ranges of frequencies to hop. It shows one range at a time.

<img src="../../../assets/screens/menu_plan.png" width="320" alt="The Hop Plan page">

Only the **plan master** may edit it; on any other radio the editable rows read `MASTER ONLY`. Edits save themselves two
seconds after the last one, never during a call. An edit that breaks a rule is refused, and the radio says why.

| Row | Values | What it does |
|---|---|---|
| Range | 1-8 (shown `2 of 3`) | Which range the rows below show. |
| Start | 136.000-480.000 MHz, in 25 kHz steps | The range's first channel. Type it in kHz (`433000` is 433.000 MHz). |
| Step | 6.25, 12.5, 20, 25, 30, 40, 50, 100 kHz, Other | The spacing. **Other** means a step set from the console; choosing it changes nothing. |
| Channels | 1-2000 | How many channels in the range. A range stays inside one band. |
| In Use | Off, On | Off keeps the range but does not hop it. |
| Band Change | Live, Per Over | For a plan with VHF and UHF ranges: **Live** follows the hop across bands mid-over; **Per Over** keeps an over in one band. Belongs to the plan, so Send to Net shares it. Reads `ONE BAND` on a one-band plan. |
| Add Range | action | A new range: one channel, on the channel you are on. Then edit it. |
| Delete Range | action, asks first | Deletes the range shown. |
| Send to Net | action, asks first, **transmits** | Sends this channel's plan to the net. On a paired master, edits wait for it (the row reads `Not sent`): the radio hops the old plan until they have been sent, then switches. |
| Plan | read-only | How many ranges are in use and how many channels they hold. |
| Plan ID | read-only | A fingerprint of the hop set. **It must match on both radios**, or they hop different channels and never hear each other. |

Every range must lie inside VHF 136-174 MHz or UHF 400-480 MHz. See [hopping](../hopping.md) for making, sharing and
checking a plan.
