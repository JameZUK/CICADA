# Menu 4: Hopping

This page describes the Hopping page, which holds the hopping settings that apply to **all channels**: plan mastership,
plan adverts, and the advanced receive and transmit behaviour. A channel's own hopping mode and hop plan are on its
[Channel](channels.md) page.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Read the [disclaimer](../../../DISCLAIMER.md) and
> [legal and safety](../../legal-and-safety.md) first.

<img src="../../../assets/screens/menu_hop.png" width="320" alt="The Hopping page">

| Row | Values | Default | What it does |
|---|---|---|---|
| Plan Master | read-only | | `MASTER` or `SLAVE`, and the mastership term (`T3`). Only the master may edit hop plans. The term rises at every handover; the higher term always wins. |
| Take Master | action, asks first | | Takes over as plan master, for when the master is gone. It transmits nothing. Refused while a pairing is in progress. On a radio that has never been paired, this is how you become master to make the first plan. |
| Plan Advert | Off, On | Off | When On, **transmits** a short announcement of the plan every 2 minutes, to keep the radios' plans in step: a radio holding an older plan is sent the master's. The radio tells you each time it transmits one. |
| Advanced | a page | | The rows below. |

See [hopping](../hopping.md) for how plans and mastership work.

## Advanced

These change how burst-hopping and encrypted calls are received and sent. All of them are DMR only.

![Hopping > Advanced](../../../assets/screens/menu_hop_adv.png)

| Row | Values | Default | What it does |
|---|---|---|---|
| Carrier Park | Off, On | On | Burst hopping: let a call go as soon as its carrier is lost. Off: the receiver carries on following the call for 1 second. |
| Hop Conceal | Off, On | Off | Burst hopping, encrypted calls: a voice frame damaged by a hop is replaced by the one before it. Repeating a frame tends to click, which is why it is off. Receive side only: the other radio need not match. |
| Garble Mute | Off, On | On | Mutes an encrypted call whose decryption has lost its place, instead of playing it as noise. |
| Clear RX | Always relay, Stock | Always relay | How a clear call is received on a channel whose encryption is **off**. **Always relay** passes it through CICADA's own path, which is also what lets this radio record it for a range test. **Stock** lets the baseband play it directly, as a stock radio does. With encryption on, both values relay. |
| TX Lead-in | Off, Full | Full | On a hopping channel (Slow or Burst), keeps the carrier on between bursts while you transmit, which stops the other radio losing the first voice frame of each burst. It is the **sending** radio's setting that cleans the **receiving** radio's audio, and it roughly doubles the transmitter's on-time while keyed. A fixed channel always switches its carrier per burst, as stock does. |
