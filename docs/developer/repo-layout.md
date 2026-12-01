# Repository layout

This page is the map of the source tree: what each top-level directory holds, and which folder of the firmware each
subsystem lives in.

## The top level

| Path | What it holds |
|---|---|
| `README.md` | the front door: what CICADA is, what works, with measured figures |
| `DISCLAIMER.md`, `LICENSE`, `NOTICE`, `THIRD-PARTY.md` | the terms: read [DISCLAIMER.md](../../DISCLAIMER.md) first |
| `CONTRIBUTING.md`, `SECURITY.md`, `CHANGELOG.md`, `CLAUDE.md` | how to contribute, report a vulnerability, what changed, and notes for AI assistants |
| `docs/` | this documentation: `user/`, `developer/` (and `developer/protocols/`), `bench/` — start at [docs/index.md](../index.md) |
| `firmware/monitor/` | the firmware — the product and the development console in one image |
| `firmware/blink/` | a proof-of-life image, and the startup, clock and linker files the monitor shares |
| `firmware/tools/` | host tools that talk to a radio: flashing, packaging, the console client, codeplug backup |
| `crypto-core/` | the cryptography library, host-tested, compiled into the firmware unchanged |
| `tools/` | the build gates and host analysis tools, listed in `tools/MANIFEST.md` |
| `bench/` | `benchctl`, its recipes and library — the only way to drive the bench (see [../bench/harness.md](../bench/harness.md)) |
| `assets/` | `screens/` (screenshots rendered from the firmware's own drawing code), the logo, `fonts/` |

## The firmware: `firmware/monitor/`

```
firmware/monitor/
  Makefile          the build and every gate
  main.c            the single translation unit: #includes every unit below, in a fixed order
  COMMANDS.md       the console reference, generated from cmd_help() and the knob comments
  src/
    platform/       the MCU: kernel and threads, USB console, flash and NAND, the pin HAL
    radio/          the radio hardware: baseband, RF chip, codec, the engine, DMR and FM modes, voice
    hopping/        frequency hopping, the hop plan, the clock, the IV lease
    network/        the control channel and everything on it: pairing, time sync, Radio Check, calls
    ui/             the screen, menu, settings, channels and keys
    sound/          beeps, tones and DTMF
    peripherals/    GPS and Bluetooth
    console/        the console commands, argument parsing, diagnostics and test generators
  tests/            host tests (*host.c, *_test.c), the screen renderer uirender.c, testdata/
  tools/            the baseband boot-loader generator and the console clients
```

`main.c` is the only file the compiler is given for the firmware (with `usb_cdc.c`, `st7735.c`, the shared startup
files and crypto-core). Every `*.inc.c` unit is `#include`d into it, so all units share one translation unit, their
`static` functions and globals, and the libc shims in `main.c`. The include order is load-bearing: a unit that needs
another one checks it was included first and fails the compile with a clear message if not. Why it is built this way
is in [architecture.md](architecture.md#one-translation-unit).

### What each folder holds

| Folder | Main units | Notes |
|---|---|---|
| `src/platform/` | `mon.h` (register access, GPIO, the named pin HAL), `kernel.inc.c` (the preemptive kernel), `rtos.inc.c` (the threads), `io.inc.c`, `usb_cdc.c`, `flash.inc.c` (SPI-NAND and the settings store binding), `nvstore.h` / `nvobj.h` / `nvseal.h` / `nvregion.h` (the store, its objects, the seal, the region table), `mcuflash.inc.c` and `dfu.inc.c` (internal flash and self-flash), `radio_id.inc.c`, `variant.h` (the factory variant), `adc.inc.c`, `st7735.c` (the LCD bus), `uart_ring.inc.c` | `mon.h` is the one source of truth for the safety-critical pins |
| `src/radio/` | `sct.inc.c` (the baseband bus), `rf.inc.c` (the AT1846S), `audio.inc.c` (the codec), `engine.inc.c` (the hardware engine), `arm_table.inc.c`, `mode_dmr.inc.c`, `mode_fm.inc.c`, `voice.inc.c`, `voice_paths.inc.c`, `tx_sched.inc.c`, `calfmt.h` (the calibration format), `txpower.h`, `sct_blob.h` (the embedded baseband loader) | everything that drives a device |
| `src/hopping/` | `rtc_hop.inc.c` (the hop schedule and key slot), `rtc_fine.inc.c` (sub-second clock arithmetic), `bandplan*.inc.c` (the hop plan, its store and its wire format), `mastership.inc.c`, `bfh*.h` (burst hopping), `v3lease_store.inc.c` and `v3slot.h` (the voice IV counter and key slot) | |
| `src/network/` | `ctl_burst*.inc.c` (control messages over DMR data bursts), `ctl_xch.inc.c` (the one keyer for exchanges), `ctl_msg.inc.c` (the trust boundary), `ctl_seq.inc.c`, `pair_policy.inc.c` / `pair_wire.inc.c`, `timesync_policy.inc.c` / `timesync_wire.inc.c`, `ping_wire.inc.c`, `echo_wire.inc.c`, `phonebook.inc.c`, `call_*.inc.c`, `control.inc.c` | the protocols in [protocols/](protocols/) |
| `src/ui/` | `ui.inc.c` (the display owner), `menu.inc.c` (the menu tree — the text of record for every row and help card), `menu_render.inc.c`, `settings*.inc.c`, `channels.inc.c`, `panel.inc.c` (keys, PTT, knob), `keyfunc_run.inc.c`, `about.inc.c`, `splash.inc.c`, `font.inc.c`, `plan_menu.inc.c`, `ui_tick.inc.c` | the UI reads published radio state and never touches a bus |
| `src/sound/` | `beep.inc.c`, `beep_synth.inc.c`, `tones.inc.c`, `dtmf.inc.c` | |
| `src/peripherals/` | `gps_nmea.inc.c`, `bt.inc.c` | |
| `src/console/` | `cmd_sys.inc.c` (`cmd_help()`), `monparse.h` (argument parsing and the key-down limit), `misc_cmds.inc.c`, `crypto_cmds.inc.c`, `voice_cmds.inc.c`, `devcheck.inc.c` (fault capture), `knobs.inc.c`, `vbert.inc.c` (the voice bit-error test generator), `tgate.inc.c` | |

Pure headers that a host test also compiles (for example `monparse.h`, `lc_pi.h`, `ambe_layout.h`, `calfmt.h`,
`nvstore.h`) are shared rather than copied: the test exercises the same code the firmware runs.

### Tests and tools

- `tests/` holds the host programs. Each `<name>host.c` compiles one or more firmware units with the hardware stubbed
  and runs as a `make` target of the same name. `uirender.c` drives the real display and menu code against a frame
  buffer and writes the screenshots in `assets/screens/`. `testdata/` holds calibration samples and a NAND corpus.
- `tools/` (under `firmware/monitor/`) holds `gen_sct_blob.py`, which generates the embedded baseband loader header,
  and `tape_decode.py`, a decoder for the baseband wire tape. The console clients are host tools, in `firmware/tools/`.

## The proof-of-life image: `firmware/blink/`

`blink` flashes an LED and nothing else. It is the smallest image that proves the toolchain, the linker script and
the flashing path. It also owns `startup_gd32f303.c`, `system_gd32f303.c` and the linker scripts the monitor uses,
so there is one copy of the startup code, the clock tree and the memory map.

## Host tools: `firmware/tools/`

| Tool | What it does |
|---|---|
| `flash_serial.py` | writes an image through the radio's USB bootloader (see [building.md](building.md#4-package-and-flash)) |
| `make_spi.py` | packages an image as the `.spi` / `.CDI` / `.CDD` trio a bootloader flasher expects |
| `dfu_send.py` | sends an image to a running CICADA radio, which stages and installs it itself |
| `monitor_console.py` | the console client: interactive, or one command with `-c` |
| `mon_client.py` | a console client that synchronises (ping/pong) before every command, for scripted sequences |
| `nandtool.py` | backs up a radio's NAND and arms CICADA's settings store on it (`backup --arm`), optionally with the smoothed fonts (`--fonts`) |
| `read_codeplug.py` | a read-only dump of the codeplug and calibration area over the stock programming protocol |

## Gates and bench

- `tools/` holds the gates (`check_*.py`) and their audit, the manifest generators and analysis tools. Each tool's
  first docstring line says what it is for, and `tools/MANIFEST.md` is generated from those lines. See
  [testing-and-gates.md](testing-and-gates.md).
- `bench/` holds `benchctl.py`, `recipes/` and the shared bench library. A git-ignored site file describes the local
  bench; `bench/site.example.json` shows its shape. See [../bench/harness.md](../bench/harness.md).
