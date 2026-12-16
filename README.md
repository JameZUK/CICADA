> [!CAUTION]
> **CICADA is an educational and research project, not a product.**
> - Every transmission made while developing it went into a dummy load or an attenuator, with the radios inside a
>   shielded box.
> - Encryption is prohibited, and frequency hopping restricted, on amateur bands in most countries. Any use on air is
>   your responsibility under your own licence.
> - It is provided **as is**, and its cryptography has not been independently audited.
>
> Read the **[disclaimer](DISCLAIMER.md)** first.

<p align="center"><img src="assets/cicada-logo-horizontal.svg" alt="CICADA" width="560"></p>

<!-- status-reviewed: 2026-12-16 -->

# CICADA

**Open-source firmware for AnyTone AT-D878UV and AT-D868UV DMR handhelds: post-quantum encrypted voice, with a new key
for every transmission, on a channel that hops.**

## What it does

- **Post-quantum encryption.** The net's secret is agreed by a hybrid key exchange: SPAKE2, authenticated by a
  six-digit code, together with ML-KEM-1024 (NIST FIPS 203, its highest security level). Everything after that is
  AES-256, with keys derived by HKDF-SHA256, which keeps about 128 bits of strength even against a quantum computer. A
  recording of a pairing or of a call gives nothing away, even to someone who later has one
  ([what is and is not protected](docs/developer/security-model.md)).
- **A new AES-256 key for every transmission.** Every radio of a net works it out from a shared secret, the clock and
  the sender's DMR ID. No key is ever sent over the air.
- **Frequency hopping.** The same secret and clock give every radio of the net the same hop schedule: a new channel
  every 8 seconds, or on every 60 ms burst. There is no hop pattern to listen for and no sync beacon to follow.
- **Pairing with a six-digit code.** One radio shows a code and the other types it in, and the post-quantum exchange
  above agrees the shared secret over the air, once. More radios join the net the same way, invited by its master, with
  no set limit on their number.
- **Ordinary DMR on every channel.** Each burst is a standard 12.5 kHz 4FSK DMR burst, made by the radio's own baseband
  and AMBE+2 vocoder.
- **And more:** authenticated control messages that carry their own error correction, over-the-air time sync, a range test that plays your own voice back to
  you, 64 memory channels and analog FM.

### Compared with the stock firmware

| | Stock D878 firmware | CICADA |
|---|---|---|
| **Voice encryption** | AES with one static key in the codeplug: a recovered key opens every call | A new key for every transmission, from the shared secret and the time |
| **Channel** | Fixed | Hops, slowly (every 8 s) or on every burst (60 ms) |
| **Setting up radios** | Program the same key into every radio | Pair once, over the air, with a six-digit code and a post-quantum key exchange; more radios join the same way |

*Why "CICADA": cicadas chirp, which is the spread-spectrum term, and emerge on prime-numbered cycles so that predators
cannot synchronise to them.*

## On the radio

| | |
|---|---|
| ![Main screen, encrypted, fixed channel](assets/screens/main.png) | ![Transmitting on a hopping channel](assets/screens/main_tx.png) |
| An encrypted fixed channel: the live frequency, the channel, who an over goes to, and `AES-256`. | Transmitting on a hopping channel: the ribbon marks where the channel on the air sits in the hop set. |
| ![The menu](assets/screens/menu.png) | ![Hop View](assets/screens/hop_view.png) |
| The menu: nine groups laid out like the keypad, so a digit opens its group. | Hop View: how well each channel of the hop set is being heard. |

The screenshots are drawn by the firmware's own display code on the host, and the build checks them against it.

## What works

Measured on a bench: two radios (four, for nets) inside a shielded box, each transmitting into a dummy load or an
attenuator. The figures say nothing about range or on-air behaviour, and *n* is the number of runs or overs. Every
figure, with its conditions, is in **[bench results](docs/bench/results.md)**.

| Feature | Bench result |
|---|---|
| Encrypted voice | about 98 % of voice frames decrypt bit-exact (n = 12 overs); a wrong key decodes 0 % |
| Talking from the PTT button | 18 of 18 overs decoded, taking turns in both directions |
| Slow hopping (every 8 s) | every frame decoded in one over each way; 98.5–98.7 % across 60 s overs with about 7 hops |
| Burst hopping (every 60 ms) | VHF 98.7–99.3 %, UHF 95.4–99.3 % in 240 s overs (n = 2 per direction); a 0.3 s fade mid-call costs 0.06–0.5 s of it (n = 6 overs; 1.3.0: 3.4–8.9 s) |
| Cross-band hopping (VHF and UHF) | slow 95.8–98.5 % (n = 4), burst 88.0–95.1 % (n = 5) |
| Pairing over the air (hybrid post-quantum) | 15 of 15 completed on the release builds, 57–81 s from code to PAIRED; 16 of 16 on earlier builds; a wrong code is refused (n = 2) |
| Nets of more than two radios | two radios joined a running net; four radios on one key, encrypted voice in all 12 directions: fixed channel median 96.8 % (n = 36 overs), burst hopping median 97.5 % (n = 35 overs); one time slot and one IV give each radio its own key (n = 3 slots); joining over a weak path 12 of 12 (1.2.0: 7 of 9) |
| Range test (Radio Check) | 10 of 10 exchanges completed |
| Time sync | a correction lands within 7–31 ms (n = 3); a pair stays within about ±10–20 ms |
| Control messages | 9 of 9 acknowledged at the first attempt; with error correction (1.3.0), none of 584 refused at Very Low power, and none lost to damage in 12 joins over a weak path (1.2.0: 19 lost in 9) |
| DMR data, against an outside reference | 50 of 50 byte-exact against a signal generator written from the ETSI standard |
| Analog FM | DMR to FM in 100–112 ms; CTCSS and DCS squelch open only on the right tone or code |

**Good to know**

- **Burst hopping is a weak-signal mode.** At close range the receiver loses about a third of the frames, so slow
  hopping is the default.
- **Keep the radios two or three metres apart.** Radios very close together overload each other's receivers, and data
  (pairing, reports) suffers before voice does.
- **This is research firmware.** Some newer features are tested on the host only; the user guide says so where it
  matters.

## Supported radios

| Radio | Status |
|---|---|
| AnyTone **AT-D878UV** | ✅ The main development and bench radio; the v1.0.0 release image was bench-tested on one |
| AnyTone **AT-D878UVII Plus** | ✅ Bench-tested, including the v1.0.0 release image; its bootloader reports itself as a D878UV |
| AnyTone **AT-D868UVE** | ✅ Runs it: bench-tested against a D878UV during development, and in use as a hand radio |
| AnyTone **AT-D868UV** | Same MCU, baseband and RF chip, and where the project began. Needs the board revision with the GD32F303VG chip (see below) |

- **An 868 needs the GD32F303VG board revision** (1 MB flash, 96 KB RAM). Early 868 boards use the GD32F303VE with
  64 KB of RAM, and the firmware needs about 84 KB. All 878s use the VG.
- CICADA uses each radio's own factory calibration, as the stock firmware does, and never writes to it.
- Radios with the AT1846N variant of the RF chip are handled in the code but tested on the host only.

## Quick start

1. **Read** [legal and safety](docs/legal-and-safety.md) and [getting started](docs/user/getting-started.md): what you
   need, and how to back up each radio before you change anything.
2. **Get the firmware.** Download `monitor.bin` from the
   [latest release](https://github.com/JameZUK/CICADA/releases/latest), or build it yourself (below).
3. **[Install it](docs/user/installing.md)** on both radios over the USB cable. The bootloader is never touched, so you
   can always go back to stock.
4. **[Pair the radios](docs/user/pairing.md).** Menu › Security › Pair Radios on both, then type the code one radio
   shows into the other.
5. **Make a call.** [The main screen](docs/user/main-screen.md) explains what you see, and a
   [Radio Check](docs/user/radio-check.md) tells you how well the other radio hears you.

### Building from source

```sh
make -C crypto-core          # the cryptography, with its known-answer tests (on your computer)
make -C firmware/monitor     # every build check, then firmware/monitor/monitor.bin
```

You need `arm-none-eabi-gcc` 16 or newer. [Building](docs/developer/building.md) has the full list and a container
recipe for distributions with an older compiler.

## How it was made

- About **2,000 hours** of testing, troubleshooting and design over five months.
- Built from limited public datasheets, informed guesswork tested on the bench, and a lot of reverse engineering of
  the stock firmware, including patching it with trampolines that recorded its baseband traffic, GPIO activity and
  timing as it ran.
- **Software only.** No radio was opened or modified. One radio's transmitter was damaged by a drive level accidentally
  left at full scale; since then the firmware clamps the drive to each radio's calibrated maximum.

The details, and how the hours were counted, are in [how CICADA was made](docs/about.md).

## Documentation

Start at the **[documentation index](docs/index.md)**, or go straight to:

| I want to… | Read |
|---|---|
| use the radios | [Getting started](docs/user/getting-started.md) · [Installing](docs/user/installing.md) · [Pairing](docs/user/pairing.md) · [Hopping](docs/user/hopping.md) · [Troubleshooting](docs/user/troubleshooting.md) · [FAQ](docs/user/faq.md) |
| understand the code | [Building](docs/developer/building.md) · [Architecture](docs/developer/architecture.md) · [Security model](docs/developer/security-model.md) · [Protocols](docs/index.md#protocols) |
| test on a bench | [Bench harness](docs/bench/harness.md) · [Bench safety](docs/bench/safety.md) · [Bench results](docs/bench/results.md) |
| know the rules | [Disclaimer](DISCLAIMER.md) · [Legal and safety](docs/legal-and-safety.md) · [Security policy](SECURITY.md) |

## Licence

- CICADA is published under the [Apache License 2.0](LICENSE); see also [NOTICE](NOTICE).
- A few parts come from elsewhere under their own terms: X25519 and Ed25519 adapted from TweetNaCl (public domain), the
  Chakra Petch typeface (SIL Open Font License 1.1), and a 2 KB copy of the SCT3258 baseband's boot loader from the
  stock firmware, which is **not** covered by the Apache License. [THIRD-PARTY.md](THIRD-PARTY.md) has the details,
  including how to build without that copy.
- CICADA is an independent project, not affiliated with or endorsed by Qixiang Electron (AnyTone) or SiComm.

## Contributing

Contributions are welcome: read [CONTRIBUTING.md](CONTRIBUTING.md) first. Report security problems privately, as
[SECURITY.md](SECURITY.md) describes. What each release contains is in [CHANGELOG.md](CHANGELOG.md).
