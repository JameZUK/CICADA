# The monitor console

This page explains what the USB console is for, how to connect to it, and how its commands are grouped. The full,
generated command reference is `firmware/monitor/COMMANDS.md`; the radio prints the same list with `help`.

> Commands marked **KEYS THE PA** in `help` transmit. Run them only into a dummy load or attenuator, and read
> [DISCLAIMER.md](../../DISCLAIMER.md) and [legal-and-safety.md](../legal-and-safety.md) first.

## What it is for

CICADA's firmware is also its development instrument. Every image carries an interactive console on the radio's USB
port. With it you can read and write memory and registers, drive the baseband, the RF chip and the codec directly,
watch counters while a call is running, and run every feature the menu runs.

Features are built as console commands first, measured, and then given a place in the menu. The console and the menu
call **the same function** for the same action; the console may expose more, but it never does a thing differently.
A capability counts as finished when the front panel runs it.

The console is not authenticated. Anyone with the radio and a cable has full access to it (see
[security-model.md](security-model.md#limits)).

## Connecting

The radio enumerates as a USB CDC serial port (`/dev/ttyACM0` on Linux). Its stable name under
`/dev/serial/by-id/` ends in the radio's own unique ID, so two radios on one host never swap names. Any serial
terminal works; the baud rate setting is ignored.

```sh
python3 firmware/tools/monitor_console.py /dev/ttyACM0              # interactive
python3 firmware/tools/monitor_console.py /dev/ttyACM0 -c 'id'      # one command
python3 firmware/tools/mon_client.py /dev/ttyACM0 id                # synchronised client
```

`mon_client.py` sends `ping` and waits for `pong` before each command, so a reply is never mixed with a previous
one; use it from scripts. It is also an importable Python API (`Mon`).

The first thing to run after a flash is `id`: it prints the chip, the flash size, the unique ID, the radio's name,
and the **build hash and date** — compare them with what you built.

At power-on the console offers a 2-second window: press **ESC** to stay single-threaded, with no kernel and no
watchdog. That recovery mode is the way back if the threaded firmware ever misbehaves.

## Conventions

- **Numbers are hexadecimal by default** (`0x` optional). Prefix `d` for decimal: `d150`. Commands that take the
  numbers people read off the screen — channel numbers, the pairing channel in kHz, the colour code — take decimal and
  say so in `help`. When in doubt, pick a test value whose hex and decimal readings differ.
- **A line is at most 95 characters.** A longer line is refused, not run cut short.
- **Counters are since boot.** To measure something, read the counters before and after and report the difference.
- **`knobs`** lists every piece of operator state changed since boot. Run it before an experiment, so a forgotten
  setting from an earlier test does not change the result.
- **Input sent during an over waits for the prompt.** An over started from the prompt (the PTT button, `ptt sim`,
  an echo answer) reads nothing from the console except a stop key (ESC, `q`, `Q`, Ctrl-C or Ctrl-D), which ends it.
  Everything else is kept and runs when the over ends. A `q` anywhere in what is waiting counts as a stop key, so do
  not send a command containing one while such an over runs. Inside a running command, that command's own loop reads
  the console as before. `usb` counts the overs that found input waiting (`console-held`) and any byte read outside
  the prompt and its command (`console-stray`, which stays 0).
- **`proto on`** switches to framed replies for machine clients.
- A bad memory access is caught and reported (`<recovered from fault>`) instead of hanging the radio.

## The command groups

`help` lists 86 top-level commands. They fall into these groups; `COMMANDS.md` also lists them by the source unit
that handles them.

| Group | Commands | For |
|---|---|---|
| System | `ping`, `id`, `name`, `dmrid`, `uptime`, `status`, `reboot`, `reset`, `kernel`, `log`, `fault`, `wdt`, `usb`, `knobs`, `proto` | identity, liveness, the fault and boot logs, threads and stacks, the watchdog |
| Memory and pins | `md`, `mw`, `rb`/`rh`/`rw`, `wb`/`wh`/`ww`, `gpio`, `s`, `c`, `p`, `ledscan`, `gpiosnap`, `rcu`, `adc`, `adcsweep`, `i2cscan`, `i2crd`, `i2cw`, `diag` | bring-up and inspection of the MCU and its buses |
| Baseband | `hpi`, `sct` (`reset`, `boot`, raw frames, `tone`, `ring`, `verify`, `validate`) | the SCT3258's host port and its replies |
| RF and power | `rf` (`id`, register read/write, `freq`, `tune`, `cal`, `pwr`, `sql`, `apccap`), `pa`, `paproof`, `txpwr`, `ptt` | the AT1846S, calibration, the PA's state, power control, PTT and simulated presses |
| Audio | `audio`, `volume`, `micgain`, `mic`, `ampcfg`, `tone`, `dtmf`, `fmradio`, `sq` | codec routing, levels, tones, the FM broadcast tuner, squelch sampling |
| DMR and voice | `dmr2` (receive, transmit, status, teardown, slot, colour code, the last press stage by stage), `voice`, `hw`, `call`, `evt` | the DMR driver, the voice session, the hardware engine, private calls, an event trace |
| Hopping and time | `hop`, `plan`, `rtc` | hop ranges and the schedule, the hop plan and mastership, the clock and time sync |
| Network | `pair` (`auto`, `join`, `invite`), `ctl` (`send`, `ping`, `echo`), `pb`, `plan net` | pairing and joining a net, control messages, Radio Check and the range test, the roster, the net's member registry |
| Channels and storage | `chan`, `cfg`, `nv`, `flash`, `font`, `dfu` | memory channels, saved settings, the NAND store and backup, the font tables, self-flash |
| Front panel | `keys`, `keymon`, `btns`, `dash`/`display`, `bl`, `splash` | the keypad, the screen, the backlight |
| Peripherals | `gps`, `bt`, `battery` | GPS, Bluetooth, the battery gauge |

A few commands worth knowing early:

| Command | Does |
|---|---|
| `status` | one-shot radio state: carrier, mode, counters |
| `fault` | every fault this session, with its E-code; a rising count makes a measurement suspect |
| `log` | the log that survives a reset — read it after a lockup |
| `pa` / `pa safe` | the PA's interlock state / force the PA off |
| `cfg show` | the saved settings, and whether a root is stored, with a one-way check value (`seedkcv=`) so two radios can be compared without printing the key; its NET line is the net identity (member index — the role's, or granted — and the frozen DMR ID) |
| `cfg idx [<n>]` | this radio's net index; with a DECIMAL `<n>`, grant it that index for the stored key (bench provisioning of a net of more than two: every radio's index must be its own; refused mid-call and for an index the roster has heard from another radio) |
| `chan get <n>` / `chan set k=v …` | one channel as a line of `key=value`; `set` goes through the menu's own setter, so the console cannot set anything the front panel would refuse |
| `dmr2 stat` | the DMR receiver's counters and state; its `voice-key:` line names the sender this radio keys its voice for and the talker the receiver last keyed for |
| `ctl ping` | Radio Check from the console (KEYS THE PA) |

## Knobs

Some globals are **knobs**: operator state that a console command can change, such as a bench override that is RAM
only and resets on reboot. `COMMANDS.md` lists each with the comment on its declaration, and `knobs` shows which have
changed. A bench override never changes a saved setting.

## Adding a command

Every command has one line in `cmd_help()` (`firmware/monitor/src/console/cmd_sys.inc.c`) saying what it is for, and
a command that transmits says **KEYS THE PA**. `make cmdmanifest` regenerates `COMMANDS.md`; the build refuses a
command that `help` does not list, or a stale manifest. Give the menu and the console one shared implementation.
