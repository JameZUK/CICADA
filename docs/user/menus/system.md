# Menu 9: System

This page describes the System page: the radio's name and DMR ID, its clock and GPS, its live status, the About page,
and resetting the menu settings.

![The System menu](../../../assets/screens/menu_system.png)

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Sync Now transmits. Read the
> [disclaimer](../../../DISCLAIMER.md) and [legal and safety](../../legal-and-safety.md) first.

| Row | Values | Default | What it does |
|---|---|---|---|
| Radio Name | up to 23 characters | `R-` and four hex digits from the chip (for example `R-1A2B`) | This radio's name, typed on the keypad ([typing a name](index.md#typing-a-name)). The other radio learns it (the first 16 characters) and shows it when you call. Give each radio a different one. |
| Radio ID | 1-16776415 | derived from the chip's serial number | This radio's 24-bit DMR ID. It is sent in the clear with every DMR call, as on any DMR radio, and each encrypted call is keyed for it. While the radio is paired it is frozen: another value is refused ("ID FROZEN: IN A NET") until Security > Wipe Keys. Refused during a call. |
| Time & GPS | a page | | The clock, time sync and GPS, [below](#time--gps). |
| Status | a page | | Live read-outs, [below](#status). |
| About | a page | | The build, the hardware and the fault records, [below](#about). |
| Reset Settings | action, asks first | | Puts every menu setting back to its default and restarts. It **keeps** the pairing key, the channels (with their frequency, mode, power, encryption and colour code), the Radio Name and the Radio ID. Refused during a call. |

To erase the pairing key and the channels as well, use **Security > Wipe Keys** ([Security](security.md)).

## Time & GPS

See [time sync](../time-sync.md) for how the radios keep time.

![The Time & GPS page](../../../assets/screens/menu_timegps.png)

| Row | Values | Default | What it does |
|---|---|---|---|
| Clock | read-only | | The time of day in UTC, or `NOT SET` when the clock is stopped. |
| Source | read-only | | `MASTER`: this radio is the net's time authority (`MASTER GPS` when its time comes from GPS). `SYNC R2 R-3C4`: following that radio, two steps from the master. `SYNCING`, or `NOT SYNCED`. |
| Time Sync | Off, On | On | Follow the net's time. The plan master is the authority. Leave it on for hopping. |
| Auto Sync | Off, 5 Min, 10 Min, 30 Min, 60 Min | 10 Min | How often to re-check the master's time. Off still checks at start-up, after pairing and on Sync Now. |
| Sync Now | action, asks first, **transmits** | | Asks the master for the time now. **Clock** shows the result. |
| GPS | Off, On | On | Powers the GPS receiver. A fix sets the clock of the master, or of a radio not yet paired. |

## Status

<img src="../../../assets/screens/menu_devinfo.png" width="320" alt="System, Status">

| Row | What it shows |
|---|---|
| Hopping | `OFF`, `ARMED` (a hop set is configured, nothing has hopped yet), `RUN n` (n hops have actually happened), or `BAND SPLIT` (hops across the VHF/UHF divide are being refused). |
| Last Hop | The frequency the last hop landed on, or `-`. |
| Last Heard | The radio heard most recently, by name. |
| Paired | The radios in the roster, and how many are here right now (`3 - 2 HERE`). |

## About

<img src="../../../assets/screens/menu_about.png" width="320" alt="System, About">

| Row | What it shows |
|---|---|
| Build | The firmware's build stamp, the same as the console's `id`. A test build that carries deliberate faults says `FAULT` after it. |
| Built | The build date. |
| Baseband | The baseband chip's firmware version, as read from the chip (`NOT READ` before it has been asked). |
| Radio | This radio's name. |
| DMR ID | This radio's DMR ID. |
| Uptime | Time since the radio was switched on. |
| Clock | Which oscillator the clock runs from, and whether its fine (sub-second) reading works, or `STOPPED`. |
| Faults | `NONE`, or the latest fault code and how many there have been (`E-0302 X3`). |
| Fault Log | Opens the list of faults, newest first, with their time since start-up. |
| RFIC | The RF chip's identity check: `1846 OK`, or `BAD` and what it read. |
| GPS / BT | Whether the GPS and Bluetooth modules have ever signalled: `+` yes, `-` never (which is also what an absent module looks like). |
| Free Stack | Free space on the main stack, in bytes. |
| Boot Errors | Opens the record of the last start-up, kept across restarts. |
| Cipher | `AES-256`, the only cipher. |
| Logo | Shows the CICADA badge full screen. |

<img src="../../../assets/screens/about_faultlog.png" width="320" alt="The fault log"> <img src="../../../assets/screens/about_bootlog.png" width="320" alt="The boot errors record">

[Troubleshooting](../troubleshooting.md) explains every fault code.
