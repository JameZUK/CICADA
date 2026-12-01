# CLAUDE.md

A short orientation for AI coding assistants (and new contributors) working in this repository.

## What this is

CICADA is educational, open-source firmware for AnyTone AT-D878UV DMR handhelds (Apache-2.0). Two radios share a secret
root seed; from the seed and the time each derives the AES-256 key for every transmission and a frequency-hopping
schedule. The stock D878 firmware has AES with a static codeplug key and no hopping. Encryption and hopping are
prohibited or restricted on amateur bands; every development transmission went into a dummy load, with the radios inside a shielded box (`DISCLAIMER.md`).

Hardware: GD32F303VGT6 MCU (Cortex-M4F), SiComm SCT3258 baseband (on-chip AMBE+2 vocoder and 4FSK modem), AT1846S RF
transceiver, TLV320AIC3204 audio codec, ST7735S 160×128 display. The application starts at `0x08004000`; the
bootloader occupies `0x08000000`–`0x08003FFF`.

## Read first

- **`CONTRIBUTING.md`**: the safety rules, the pre-PR checks and the method. **Cite rule IDs** (`R-B1`, `R-P2`, …) in
  comments, commits and pull requests; classify each change (D, T, F, H or M) and supply its class's evidence.
- `docs/index.md`, then `docs/developer/`: architecture, repo layout, building, testing and gates, the protocols.

## Layout

| Path | What |
|---|---|
| `firmware/monitor/` | the firmware: `Makefile`, `main.c`, units in `src/<subsystem>/`, host tests in `tests/`, console clients in `tools/` |
| `firmware/blink/` | proof-of-life image, and the shared startup, clock and linker files |
| `firmware/tools/` | flashing and packaging (`flash_serial.py`, `make_spi.py`, `dfu_send.py`, `read_codeplug.py`) |
| `crypto-core/` | the cryptography, pure C, host-tested, compiled into the firmware unchanged |
| `tools/` | build gates and host tools; `tools/capture_legend.json` is the one table of device semantics |
| `bench/` | the bench harness `benchctl.py`, its recipes and `benchlib`, configured by a git-ignored site file |
| `assets/` | the logo, the fonts and `screens/`, rendered from the firmware's own drawing code |

## Commands

```sh
make -C crypto-core                  # build the cryptography and run its known-answer tests
make -k -C firmware/monitor          # every gate in one pass, continuing past failures
make -C firmware/monitor             # the normal build: all gates, then monitor.bin
make -C firmware/monitor screens     # re-render assets/screens/ after a UI change
make -C firmware/monitor frames      # host check of the baseband command frames (no hardware)
python3 firmware/tools/flash_serial.py firmware/monitor/monitor.bin /dev/ttyACM0 --model D878UV --hw V100
python3 firmware/tools/monitor_console.py /dev/ttyACM0 -c 'id'   # one console command
```

## Safety (nothing overrides these)

- Never erase or write below `0x08004000`: the bootloader is the recovery path.
- Never flash a radio, key a transmitter or run a bench recipe unless the person you are working with asked for it in
  this session (`R-B3`). Every bench action goes through `bench/benchctl.py` (`R-B1`); `benchctl safe` proves the PA
  off. Watch a run through its log file only (`R-B4`).
- The key-down limit is the constant `MP_PA_INTERLOCK_S` (`R-B2`); quote the constant, never a number.
- Drive the PTT, PA, antenna switch, audio amplifier and USB soft-connect pins only through the HAL helpers in
  `src/platform/mon.h`.
- Never propose playing audio into, or recording audio from, a radio on the USB cable: the cable shares the mic and
  speaker connector. Use the firmware's own instruments instead.
- Never write keys, seeds, capture dumps, vendor code or the names or serials of real radios into the repository. In
  examples, radios are `R-1A2B`, `R-3C4D` and `R-5E6F`.

## How the firmware is built

- **One translation unit.** `firmware/monitor/main.c` `#include`s every `*.inc.c` unit from `src/<subsystem>/` in a
  fixed order that matters; the units share `static` state and the freestanding libc shims in `main.c`. Edit a
  subsystem in its own unit, keep the include order, and do not add a second translation unit.
- **Commit, then build** (`R-D1`): the image carries the git hash (the console's `id` prints it). A `*` means an
  uncommitted tree; never flash one.
- **The console is the development surface; the front panel is the product.** Both call one implementation (`R-U1`).
  Radio loops do radio work only (`R-U3`).
- Every command gets a `cmd_help()` line and every tool a first-line docstring (`R-D3`). Monitor arguments are hex
  unless prefixed `d` (`R-M5`).

## The reference for hardware values

The stock D878 firmware's behaviour is the specification for every register value, command order and timing
(`R-R1`, `R-R3`). Do not guess, compute or tune a hardware value; find what stock does and use it. A deliberate
deviation needs the four bars of `R-R2`. Device command sequences are decoded tables, never replayed captures (`R-S2`),
and every device response is checked (`R-C1`, `R-C2`). When something fails, the fault is in our code (`R-P5`); the
three deliberate differences from stock are the time-rotating key, the hop schedule, and counter-mode encryption.
Work cheapest instrument first (source, gates, host tests, then hardware); after two refuted hypotheses change the kind
of instrument, and after three stop and report what is known.
