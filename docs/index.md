# CICADA documentation

This page lists every page of the CICADA documentation, one line each, grouped by who it is for.

> Encryption and frequency hopping are prohibited or restricted on amateur bands, and every development transmission
> went into a dummy load, with the radios inside a shielded box. Read the [disclaimer](../DISCLAIMER.md) and [legal and safety](legal-and-safety.md) first.

## Start here

- [README](../README.md) — what CICADA is, what works today with its bench figures, and the quick start.
- [Legal and safety](legal-and-safety.md) — the law on encryption and hopping, dummy loads, and what installing does to
  your radio.
- [Disclaimer](../DISCLAIMER.md) — the fixed terms CICADA is published under: educational, bench-tested, as is.

## Using the radios

- [Getting started](user/getting-started.md) — what you need, and backing up the codeplug and calibration first.
- [Installing](user/installing.md) — putting CICADA on a radio over the USB cable, checking it took, and going back to
  stock.
- [Pairing](user/pairing.md) — pairing two radios with the Pair Radios wizard (a post-quantum key exchange), and what
  pairing shares.
- [The main screen](user/main-screen.md) — every part of the main screen and the status bar.
- [Radio Check](user/radio-check.md) — the range test (talk and hear yourself played back) and the silent check.
- [Hopping](user/hopping.md) — slow and burst hopping, hop plans, two-band plans, and what a hop costs.
- [Encryption](user/encryption.md) — how the time-rotating key works, why it is post-quantum, and what it does and does
  not protect.
- [Time sync](user/time-sync.md) — why the radios must agree on the time, the net's master, and a wiped clock.
- [Troubleshooting](user/troubleshooting.md) — symptoms, fault codes and recovery.
- [FAQ](user/faq.md) — short answers to common questions.

### Menu reference

[Using the menu](user/menus/index.md) explains how to move around the menu, edit a value and run an action. The menu has
nine groups, laid out like keys 1-9; each has its own page.

1. [Quick](user/menus/quick.md) — Menu › Quick: the four channel settings you change most, on one page.
2. [Channel](user/menus/channels.md) — Menu › Channel: the channel in use and its settings, the memory channels, its
   hop plan.
3. [Security](user/menus/security.md) — Menu › Security: Pair Radios and Wipe Keys.
4. [Hopping](user/menus/hopping.md) — Menu › Hopping: plan master, plan adverts and the advanced hopping settings.
5. [Audio](user/menus/audio.md) — Menu › Audio: mic levels, squelch, beeps and tones, and the sound profiles.
6. [Display](user/menus/display.md) — Menu › Display: backlight, screen motion and the signal meter.
7. [Tools](user/menus/tools.md) — Menu › Tools: Radio Check, Signal, Hop View and the FM broadcast radio.
8. [Keys & PTT](user/menus/keys-and-ptt.md) — Menu › Keys & PTT: the transmit timer, busy hold, range replies, talk
   permit and the programmable side keys.
9. [System](user/menus/system.md) — Menu › System: name and DMR ID, time and GPS, status, About and resets.

## Developing

- [Building](developer/building.md) — the toolchain, the make targets, and flashing a build you made.
- [Repository layout](developer/repo-layout.md) — where everything lives in this repository.
- [Architecture](developer/architecture.md) — the MCU, the baseband, the RF chip and the codec, and how the firmware
  drives them.
- [Security model](developer/security-model.md) — what the design protects against, how, and its limits.
- [Monitor console](developer/monitor-console.md) — the serial console, and the command reference.
- [crypto-core](developer/crypto-core.md) — the cryptographic primitives, their test vectors and the key schedule.
- [Flash and NAND](developer/flash-and-nand.md) — the flash map, the bootloader, and the settings store on the NAND.
- [Testing and gates](developer/testing-and-gates.md) — the build gates, their fault injections, and the host tests.
- [Hardware](developer/hardware.md) — pins, peripherals and the radio variants.

### Protocols

- [Voice encryption](developer/protocols/voice-encryption.md) — the encrypted voice format and its IVs.
- [Burst hopping](developer/protocols/burst-fh.md) — a new channel every burst, and the rendezvous channel.
- [Slow hopping](developer/protocols/slow-fh.md) — the dwell schedule, and how the radios change channel together.
- [Control messages](developer/protocols/control-messages.md) — authenticated messages carried in DMR data bursts.
- [Pairing](developer/protocols/pairing.md) — the hybrid SPAKE2 + ML-KEM-1024 exchange over the air, and the plan handover.
- [Time sync](developer/protocols/time-sync.md) — the request and reply, the offset estimate, and the master.
- [Range test](developer/protocols/range-test.md) — the request, the report and the echo.

## Testing on a bench

- [Bench harness](bench/harness.md) — `benchctl`, the site file, and why every bench action goes through it.
- [Recipes](bench/recipes.md) — what each bench recipe measures.
- [Bench safety](bench/safety.md) — dummy loads, proving the PA is off, and the transmit interlock.
- [Bench results](bench/results.md) — every measured figure behind the README's summary, with its conditions and `n`.

## Project

- [How CICADA was made](about.md) — the hours, the sources it was built from, and how the radios were treated.
- [Contributing](../CONTRIBUTING.md) — how the project works, the safety rules, the rule IDs and the checks to run
  before a pull request.
- [Security policy](../SECURITY.md) — reporting a vulnerability privately, and what is in scope.
- [Changelog](../CHANGELOG.md) — what each release contains.
- [Licence](../LICENSE) · [Notice](../NOTICE) · [Third-party material](../THIRD-PARTY.md) — Apache-2.0, and the
  material under other terms.
- [Guide for AI coding assistants](../CLAUDE.md) — a short orientation for automated tools working in this repository.
