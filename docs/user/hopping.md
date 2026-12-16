# Hopping

This page explains CICADA's frequency hopping: the two kinds, the hop plan each channel carries, how to set one up and
share it, and what hopping costs.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Read the [disclaimer](../../DISCLAIMER.md) and
> [legal and safety](../legal-and-safety.md) before you turn hopping on.

## How it works

On a hopping channel the frequency is not fixed. Both radios compute, from their shared root seed, the time, the channel's
hop plan and the channel's own frequency and colour code, which frequency to be on, and change together. Nothing about the
schedule is transmitted: there is no beacon and no control channel to follow. A receiver without the seed does not know
where the next transmission will be.

There are two kinds, chosen per channel with **Channel > Hopping**:

| Setting | What it does |
|---|---|
| **Off** | The channel stays on its own frequency. |
| **Slow** | The channel moves to a new frequency of its hop plan every **8 seconds**, in and between calls, encrypted or clear. A hop inside a call is a fast retune that fits in the gap between DMR bursts. |
| **Burst 1 / 2 / 3 / 6** | An **encrypted** call changes frequency every 1, 2, 3 or 6 bursts, that is every 60, 120, 180 or 360 ms. Between calls the radio waits on a meeting channel that itself moves every 8 seconds, as Slow does. **Burst needs Encryption on**, because its timing comes from the cipher. |

Hopping is DMR only; on an FM channel the row is hidden and the channel does not hop.

For radios to hop together, all of these must match on every radio of the net:

- they are in the **same net**: paired, or joined by the master's invitation ([pairing](pairing.md));
- they are on the **same channel**: the same frequency **and** the same colour code, because both feed the hop sequence;
- that channel has the **same hop plan** on all of them, which you check with its **Plan ID**;
- the channel's **Hopping** setting is the same on all of them (a radio hopping slowly cannot follow one that hops on
  every burst);
- their **clocks agree**, which **Time Sync** keeps true ([time sync](time-sync.md)).

Get any of them wrong and the radios simply never meet, or lose the call at its first hop. That looks exactly like
radios out of range.

## Hop plans

Each channel carries its own hop plan: up to **8 ranges**, each a run of equally spaced frequencies.

| Part of a range | Values |
|---|---|
| Start | The first frequency, typed in kHz (`433000` is 433.000 MHz). |
| Step | 6.25, 12.5, 20, 25, 30, 40, 50 or 100 kHz. |
| Channels | 1 to 2000. |
| In Use | Off keeps the range but does not hop it. |

Every range must lie inside one of the two calibrated band windows, VHF **136-174 MHz** or UHF **400-480 MHz**; a range
may not straddle the two bands. An edit that breaks a rule is refused, and the radio says why. A plan may hold ranges in
both bands: see [two-band plans](#two-band-plans).

A channel with no plan cannot hop: its Hopping row can be set, but nothing happens.

### Making a plan

Only one radio, the **plan master**, may edit plans. On any other radio the Hop Plan rows read `MASTER ONLY`.

1. **Become the master**, if this radio is not already: **Hopping > Take Master** (it asks you to press OK again, and
   transmits nothing). **Hopping > Plan Master** shows which this radio is. After a pairing that handed over a plan, the
   radio that started it is the master.
2. **Select the channel** the plan is for, then open **Channel > Hop Plan**.

   <img src="../../assets/screens/menu_plan.png" width="320" alt="The Hop Plan page: one range at a time">

3. **Add Range** makes a one-channel range on the channel you are on. Then edit it: **Start**, **Step**, **Channels**,
   **In Use**. **Range** picks which range the rows show (`2 of 3`). **Delete Range** removes the one shown.
4. **On a radio that is not yet paired**, edits save themselves two seconds after the last one (never during a call),
   and the radio hops the edited plan straight away.
5. **On a paired master, an edit waits for Send to Net.** The radio keeps hopping the plan the other radios have, so it
   can still reach them, and **Send to Net** reads `Not sent` while an edit is waiting. Make every change you want,
   then press **Send to Net**: the radio transmits the new plan on the channels the net is using now, and only then
   switches to it and saves it. Leaving the Hop Plan page, changing channel, or a plan arriving from another radio
   throws the waiting edit away, and the radio says `PLAN NOT SENT: DROPPED`.

The [Channel menu page](menus/channels.md#hop-plan) lists every row of the Hop Plan page.

### Sharing a plan

- **Pairing** hands the starting radio's plan to the joining radio ([pairing](pairing.md)).
- **Send to Net** (on the Hop Plan page) transmits the plan of the channel in use to the radios of the net. It asks you
  to press OK again. On a paired master it sends the waiting edit and then switches this radio to it (see step 5
  above); with no edit waiting it sends the plan in use. Use it for each hopping channel other than the one you paired
  on, too. A radio that was off or out of range when you sent it gets the plan when it next hears this one's Plan
  Advert, or by joining again.
- **Hopping > Plan Advert**, when On, transmits a short announcement of the plan's version every 2 minutes; a radio
  holding an older plan is then sent the master's. It is **Off** by default, and the radio tells you each time it
  transmits one.

### Checking plans match

**Read the Plan ID off both radios** (**Channel > Hop Plan > Plan ID**). It is a fingerprint of the hop set. If the two
differ, the radios hop different channels and will not hear each other. This check takes seconds and saves an afternoon.

### Mastership

**Hopping > Plan Master** shows this radio's role (`MASTER` or `SLAVE`) and the mastership **term**, a number that rises
at every handover; a higher term always wins. If the master is lost or broken, **Take Master** on another radio seizes the
role with a higher term, and a returning old master steps down. A radio steps down as soon as it hears a master with a
higher term, and stays down after a reboot. Take Master is refused while a pairing is in progress.

## Two-band plans

A plan with a VHF range and a UHF range hops across the two bands, even in the middle of an over. The radio re-bands in
the gap between its bursts.

**Band Change**, on the Hop Plan page, decides what an over does:

| Value | Meaning |
|---|---|
| **Live** | An over follows the hop from band to band. |
| **Per Over** | An over stays in the band it started in; the next over may start in the other band. |

Band Change belongs to the plan: set it on the master, and **Send to Net** gives the paired radio the same. On a one-band
plan the row reads `ONE BAND`.

## Watching it hop

- The **main screen** shows the live frequency, a hop ribbon, and on line 2 the hop set and the channel on the air, or for
  Burst the measured hop rate ([main screen](main-screen.md#hopping-channels-and-the-hop-ribbon)).
- **System > Status > Hopping** reads `OFF`, `ARMED` (configured, nothing hopped yet) or `RUN n` (n hops have happened).
- **Tools > Hop View** shows each channel of the set: how much it has been heard, and whether it decodes poorly
  ([main screen](main-screen.md#hop-view)).

## Burst hopping in more detail

Between calls, both radios listen on a **meeting channel** taken from the channel's slow schedule, which moves every
8 seconds. A call starts there, then hops every N bursts. For the first 4 of every 16 superframes (1.44 s of every
5.76 s) the call goes back to the meeting channel, so a radio that joined late or missed the start can find it. Over a
whole call, Burst 1 therefore averages about 13 hops a second.

If a call fades part-way through (a handheld at the edge of range), the receiving radio keeps following the call's hops
for 2 seconds after it last heard it, and picks the call up again as soon as the signal comes back. A call that has
really ended goes back to the meeting channel at once when its end is heard, or after those 2 seconds if the end was
lost too. A fade longer than 2 seconds is picked up again at the call's next visit to the meeting channel. The radio
remembers where the faded call had got to, so it needs one clean superframe (360 ms) of that visit to lock back on
where it used to need two.

One case costs more than before. If the end of a call was lost and someone keys again within those 2 seconds, the
receiving radio is still following the old call when the new one starts, and can miss the start of the new over, or
all of a short one.

Three settings under **Hopping > Advanced** change how hopping calls are sent and received; the
[Hopping menu page](menus/hopping.md) has them all:

- **TX Lead-in** (Full by default): on a hopping channel the transmitter keeps its carrier on between bursts, which stops
  the other radio losing the first voice frame of each burst. It roughly doubles the transmitter's on-time while keyed.
- **Hop Conceal** (Off by default): replaces a frame a hop damaged with the one before it. It makes more clicks than it
  hides, which is why it is off.
- **Garble Mute** (On by default): mutes an encrypted call whose decryption has lost its place, rather than playing noise.

## What hopping costs

Measured on the bench, two radios a short distance apart inside a shielded box, transmitters into dummy loads or attenuators. None of these
figures says anything about range or about behaviour on air.

- **Slow hopping within a band costs nothing measurable.** A hop inside a call took 123 µs, measured on the radio.
- **A band change** in a two-band plan costs about 0.2-0.4 s of audio (60 s encrypted overs, 2-4 band changes each, n=4).
- **Burst hopping at close range** loses roughly **a third** of its voice frames: every retune restarts the receiver's
  gain control, and a strong signal arrives distorted until it settles. At a realistic signal level the loss disappears:
  every burst hopping decoded 97.7 / 96.9 / 97.7 % (n=3) against 97.1-97.7 % for a fixed channel. **So Burst is a
  weak-signal mode, and Slow is the everyday one.**
- **Clocks matter.** With Time Sync off for about 16 hours, two bench radios drifted 2.76 s apart, and encrypted slow
  hopping fell to about 62 % of frames (one over each way), against 99.7 / 95.7 % once the clocks agreed again.
- **Channels are separate nets.** While hopping, radios on another channel or with another colour code received nothing
  (4 of 4 overs each), while the same channel decoded 95-98 %.

**A limit:** a wideband receiver that records the whole hop set at once still captures every transmission.
Hopping makes a transmission hard to find and follow; it is the encryption that protects what is said.

## Where next

- [Channel menu page](menus/channels.md) and [Hopping menu page](menus/hopping.md)
- [Encryption](encryption.md)
- [Time sync](time-sync.md)
