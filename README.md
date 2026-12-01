> [!CAUTION]
> **CICADA is an educational and research project, not a product.** Every transmission made while developing it went
> into a dummy load or an attenuator on a test bench, with the radios inside a shielded box. Encryption is prohibited, and frequency hopping restricted, on
> amateur bands in most countries: any use on air is your responsibility under your own licence. CICADA is provided
> **as is**, and its cryptography has not been independently audited. Read the **[disclaimer](DISCLAIMER.md)** first.

<p align="center"><img src="assets/cicada-logo-horizontal.svg" alt="CICADA" width="560"></p>

<!-- status-reviewed: 2026-11-30 -->

# CICADA

**Open-source firmware for AnyTone AT-D878UV DMR handhelds: encrypted voice keyed from a shared secret and the clock,
on a channel that hops.**

Two radios that share a secret **root seed** compute, each on its own, the same AES-256 key for every transmission and
the same frequency-hopping schedule, both from the seed and the time. Neither is ever sent over the air: there is no
key exchange per call, no hop pattern to listen for and no sync beacon to follow. A receiver without the seed has
neither the key nor the channel it would need to attack the key. The seed is agreed over the air once, by a
password-authenticated key exchange (SPAKE2) driven by a six-digit code that one radio shows and the other types in.

The stock D878 firmware already offers AES voice privacy, but with a **static key** programmed into the codeplug, so one
recovered key opens every call made with it, and on a **fixed channel**. CICADA keeps the radio's own DMR baseband and
its on-chip AMBE+2 vocoder, encrypts the compressed voice frames between the vocoder and the modulator, **moves the key
with time** and **hops**. On each channel the signal is an ordinary DMR burst, in the same 12.5 kHz channel and 4FSK
modulation as any DMR call. Around that sit authenticated control messages, over-the-air time sync, a range test that
plays your own voice back to you, 64 memory channels and analog FM.

*The name: cicadas chirp, which is the spread-spectrum term, and emerge on prime-numbered cycles so that predators
cannot synchronise to them.*

## What works today

Every figure below was measured on a test bench: two radios a short distance apart inside a shielded box, each transmitting into a dummy
load or an attenuator. The figures say nothing about range or on-air behaviour. *n* is the number of runs, overs or
exchanges behind a figure.

| Capability | Bench result |
|---|---|
| **Encrypted voice** | at a realistic signal level, about 98 % of voice sub-frames decrypt bit-exact against a known test pattern (97.3–98.6 %, n = 12 overs in 3 runs); the same receiver takes a clear call at about 99 % (n = 6). A wrong key decodes 0.0 %, and with one radio's clock 3 hours wrong 0 of 1,140 test frames decoded. |
| **A conversation from the PTT button** | 18 of 18 overs decoded, the radios taking turns in both directions (87.5–95.6 % of sub-frames). |
| **Slow hopping** (a new channel every 8 s) | the retune takes 123 µs mid-call; from the button on a six-channel plan every frame decoded (368 of 368 and 676 of 676, one over each way); 60 s overs crossing about seven channel changes 98.5–98.7 %. |
| **Burst hopping** (a new channel every 60 ms) | sustained 240 s overs at a realistic signal level, hopping on every burst: VHF 98.7–99.3 % and UHF 95.4–99.3 % (n = 2 per direction), against 99.6–99.8 % for an encrypted fixed channel run first and last. Hop sets have spanned the whole of 400–480 MHz (2,000 channels). |
| **Cross-band hopping** (VHF and UHF in one call) | slow hopping: 95.8–98.5 % delivered in 60 s overs with 2–4 band changes each (n = 4); burst hopping: 88.0–95.1 % in 240 s overs (n = 5, both directions), against 87.9–91.3 % for one-band controls. |
| **Pairing over the air** | the Pair Radios wizard finished on both radios 8 of 8 times; a wrong code was refused by key confirmation and a cancel left both radios unchanged (n = 1 each). |
| **Range test** (Radio Check) | on a two-band burst-hopping channel, 10 of 10 exchanges completed (request, report, echo of your voice); asked without anyone talking, the other radio keyed no echo, 4 of 4. |
| **Time sync** | a correction lands within 7–31 ms of its target (n = 3); a synced pair stays within about ±10–20 ms (4 of 4 corrections); a radio re-syncs to its net on its own after a reboot (4 of 4). |
| **Authenticated control messages** | a message to one radio is resent until acknowledged, as DMR confirmed data is: 9 of 9 acknowledged at the first attempt; the silent Radio Check ping answered 20 of 20 at the first attempt. |
| **DMR data against an outside reference** | a signal generator written from the ETSI standard: one radio byte-exact 50 of 50 at every test level; each radio's own transmissions decoded bit-exact 10 of 10 by an independent receiver. |
| **FM** | a DMR to FM channel change takes 100–112 ms (12 readings); CTCSS and DCS squelch open on the right tone or code (3 of 3 each) and stay shut on a wrong one. |

This is research firmware. Everything in the table was measured on radios; some newer features are tested on the host
only, and the user guide says so where it matters. Two limits are worth knowing before you start. **Burst hopping is a
weak-signal mode**: at close range the RF chip's receiver restarts at every hop and loses about a third of the
sub-frames, so slow hopping is the default. And **two radios very close together overload each other's receivers**,
which costs data (pairing, reports) before it costs voice: keep them two or three metres apart.

## Supported radios

| Radio | Status |
|---|---|
| AnyTone **AT-D878UV** | Developed and bench-tested on. |
| AnyTone **AT-D878UVII Plus** | Bench-tested. Its bootloader reports itself as a D878UV, and it installs the same way. |
| AnyTone AT-D868UV / AT-D868UVE | Same hardware family, but the current firmware has not been run on one: **not supported**. |

Radios fitted with the AT1846N variant of the RF chip are handled in the code but have only been tested on the host.
CICADA uses each radio's own factory calibration, exactly as the stock firmware does, and never writes to it.

## On the radio

| | |
|---|---|
| ![Main screen, encrypted, fixed channel](assets/screens/main.png) | ![Transmitting on a hopping channel](assets/screens/main_tx.png) |
| An encrypted fixed channel: the live frequency, the channel, who an over goes to, and `AES-256`. | Transmitting on a hopping channel: the ribbon marks where the channel on the air sits in the hop set. |
| ![The menu](assets/screens/menu.png) | ![Hop View](assets/screens/hop_view.png) |
| The menu: nine groups laid out like the keypad, so a digit opens its group. | Hop View: how well each channel of the hop set is being heard. |

The screenshots are drawn by the firmware's own display code on the host (`make screens`), and the build checks them
against it, so they show what the radio paints.

## Quick start

1. **Read [legal and safety](docs/legal-and-safety.md), then [getting started](docs/user/getting-started.md)**: what you
   need (two supported radios, the USB programming cable, dummy loads), and how to back up each radio's codeplug and
   calibration before you change anything.
2. **[Install CICADA](docs/user/installing.md)** on both radios over the USB cable. The radio's bootloader is never
   written, so you can always put the stock firmware back.
3. **[Pair the radios](docs/user/pairing.md)**: Menu › Security › Pair Radios on both, then type the code one radio
   shows into the other.
4. **Make a call.** [The main screen](docs/user/main-screen.md) explains what you see; a
   [Radio Check](docs/user/radio-check.md) tells you whether the other radio hears you, and how well.

To build the firmware yourself, see [building](docs/developer/building.md). In short:

```sh
make -C crypto-core          # build the cryptography and run its known-answer tests on the host
make -C firmware/monitor     # run every build check, then build firmware/monitor/monitor.bin (needs arm-none-eabi-gcc 16+)
```

## How it was made

CICADA is the result of roughly **2,000 hours** of testing, troubleshooting and design over five months, built from
limited public datasheets, informed guesswork tested on the bench, and a considerable amount of reverse engineering of
how the stock firmware drives the hardware — including patching the stock firmware with trampolines that recorded its
baseband traffic, GPIO activity and timing as it ran. It was **software only**: no radio was opened or modified, and it installs
through the radio's own USB bootloader. One radio's transmitter was damaged along the way, by a drive level accidentally
left at full scale; the firmware has clamped that drive to each radio's calibrated maximum ever since.
[How CICADA was made](docs/about.md) has the details and how the hours were counted.

## Documentation

The whole map is **[docs/index.md](docs/index.md)**. Where to start:

| You want to… | Start at |
|---|---|
| **use the radios** | [Getting started](docs/user/getting-started.md) · [Installing](docs/user/installing.md) · [Pairing](docs/user/pairing.md) · [Main screen](docs/user/main-screen.md) · [Hopping](docs/user/hopping.md) · [Encryption](docs/user/encryption.md) · [Radio Check](docs/user/radio-check.md) · [Time sync](docs/user/time-sync.md) · [Troubleshooting](docs/user/troubleshooting.md) · [FAQ](docs/user/faq.md) |
| **understand or change the code** | [Building](docs/developer/building.md) · [Repository layout](docs/developer/repo-layout.md) · [Architecture](docs/developer/architecture.md) · [Security model](docs/developer/security-model.md) · [crypto-core](docs/developer/crypto-core.md) · [Monitor console](docs/developer/monitor-console.md) · [Testing and gates](docs/developer/testing-and-gates.md) · [Protocols](docs/index.md#protocols) |
| **test it on a bench** | [Bench harness](docs/bench/harness.md) · [Recipes](docs/bench/recipes.md) · [Bench safety](docs/bench/safety.md) |
| **know the rules** | [Disclaimer](DISCLAIMER.md) · [Legal and safety](docs/legal-and-safety.md) · [Security policy](SECURITY.md) |

## Licence

CICADA is published under the [Apache License 2.0](LICENSE) (see also [NOTICE](NOTICE)). Some material in the repository
comes from elsewhere under its own terms: X25519 and Ed25519 adapted from TweetNaCl (public domain), the Chakra Petch
typeface (SIL Open Font License 1.1), and the SCT3258 baseband's 2 KB first-stage boot loader, copied from the
manufacturer's stock firmware and **not** covered by the Apache License. [THIRD-PARTY.md](THIRD-PARTY.md) has the
details, including how to build without that copy.

CICADA is an independent project, not affiliated with or endorsed by Qixiang Electron (AnyTone) or SiComm. Product names
are used only to say which hardware it runs on.

## Contributing

Contributions are welcome. [CONTRIBUTING.md](CONTRIBUTING.md) describes how the project works: the safety rules, the
build checks to run before a pull request, and the rule IDs (`R-B1`, `R-P2`, …) that the source comments cite. Report a
security problem privately, as [SECURITY.md](SECURITY.md) describes. What each release contains is in
[CHANGELOG.md](CHANGELOG.md).
