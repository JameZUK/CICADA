# Architecture

This page explains how the firmware is put together and how a call moves through it: the hardware blocks, the
threads, the hardware engine, the single-translation-unit build, and the transmit and receive paths. It is written
for someone about to change the code.

> Encryption and frequency hopping are prohibited or restricted on amateur bands; every development transmission
> went into a dummy load, with the radios inside a shielded box. See [DISCLAIMER.md](../../DISCLAIMER.md) and [legal-and-safety.md](../legal-and-safety.md).

## The hardware blocks

```
          mic / speaker
               │
        ┌──────┴──────┐  I²S + I²C   ┌─────────────────────────┐
        │  AIC3204    │◄────────────►│  SCT3258 baseband        │
        │  audio codec│              │  AMBE+2 vocoder, 4FSK    │
        └──────┬──────┘              │  modem, DMR framing/FEC  │
               │ page-1 registers    └────────────┬────────────┘
               │ (bit-banged I²C)                 │ parallel host port (HPI, GPIOD)
        ┌──────┴──────────────────────────────────┴────────────┐
        │  GD32F303 MCU (Cortex-M4F, 1 MB flash, 96 KB SRAM)    │
        │  CICADA: kernel, crypto, hopping, control plane, UI   │
        └──┬──────────┬──────────┬──────────┬──────────┬───────┘
           │ 3-wire   │ SPI      │ 8080 bus │ UART     │ GPIO / DAC
     ┌─────┴────┐ ┌───┴────┐ ┌───┴────┐ ┌───┴──────┐ ┌─┴───────────────┐
     │ AT1846S  │ │SPI-NAND│ │ ST7735 │ │ GPS, BT  │ │ PA enable, APC  │
     │ RF chip  │ │codeplug│ │ LCD +  │ │          │ │ drive, T/R      │
     │          │ │cal,    │ │ keypad │ │          │ │ switch, PTT,    │
     │          │ │settings│ │        │ │          │ │ LEDs, USB       │
     └────┬─────┘ └────────┘ └────────┘ └──────────┘ └─────────────────┘
          │
      PA ── antenna (a dummy load on the bench)
```

- **The baseband does the hard signal processing.** It holds the licensed AMBE+2 vocoder, the 4FSK modem and DMR's
  framing and forward error correction. The MCU never touches PCM speech.
- **The MCU sits in the voice path.** In the baseband's *MCU-relay* mode it hands the MCU every compressed voice frame
  and takes one back to send. That relay is where encryption happens (see [The transmit path](#the-transmit-path)).
  The stock firmware uses the same relay for its own AES privacy feature.
- **The RF chip is tuned directly by the MCU** over a 3-wire bus. A retune is a few register writes, which is what
  makes hopping possible: on the bench a mid-call retune measured 123 µs.
- **The codec is shared.** In DMR the baseband owns the codec's page-0 registers (clocks, the I²S path, the ADC's
  automatic gain); the MCU writes only page-1 (routing and gains).
- **The NAND holds the codeplug, the factory calibration and CICADA's settings store.** See
  [flash-and-nand.md](flash-and-nand.md).

Pins and variants are in [hardware.md](hardware.md).

## Boot

1. The bootloader at `0x08000000` (never written by CICADA) jumps to the app at `0x08004000`.
2. The app brings up clocks, the pin HAL and **USB first**: nothing that can wait on a device runs before the
   console enumerates, so the console stays the recovery path even when a device is wedged. A build gate enforces
   the order.
3. The console offers a 2-second window: pressing **ESC** keeps the firmware single-threaded (a recovery mode with no
   kernel and no watchdog). Holding **MENU** at power-on shows the boot log on screen.
4. Otherwise the kernel starts, and the radio arms itself from the saved settings in the background: the baseband is
   reset and loaded, the RF chip is initialised from the radio's own calibration, and the saved channel and mode are
   entered.

## Threads

The kernel is small and preemptive, with mutexes and a tick-fed watchdog. Four threads run:

| Thread | Does | Must not |
|---|---|---|
| `t_console` | the console REPL; front-panel and console overs; the control-message exchanges' idle tick | — |
| `t_service` | background radio work under the bus lock: the boot arm, the PLL-unlock watchdog, squelch and volume polls, deferred settings, the battery gauge; then the **receive service**, which runs the DMR receiver (one tick per pass, taking the bus lock per tick) | hold the bus lock across a whole call |
| `t_ui` | the keypad scan, the menu, and painting the screen from published state | touch any device bus |
| `t_idle` | keeps USB serviced during long console commands; sleeps when nothing else can run | — |

Two rules hold the design together:

- **Commands go GUI → radio; status goes radio → GUI.** The radio layer reads no keys and owns no screen; it
  publishes what it is doing. The UI reads that and requests changes through the settings queue. PTT is a *caller*
  that asks for an over, not part of the transmit path.
- **Radio loops do radio work only.** No painting, menu work, console output or storage write happens inside a loop
  that drives the baseband, the RF chip or the PA. The screen paints on its own thread. Gates check both rules.

Every bus transaction (baseband, RF chip, codec) is taken under one mutex, `g_bus`, so transactions never interleave.
The independent watchdog is fed from the kernel tick, so a lockup that stops the tick resets the radio. The fault
log and the boot log survive that reset (`log`, About > Boot Errors).

## One translation unit

`firmware/monitor/main.c` `#include`s every `*.inc.c` unit in a fixed order, so the whole firmware compiles as one C
translation unit. This gives:

- **static everywhere** — units share `static` functions and data with no exported symbol table, and the compiler can
  inline across what would otherwise be file boundaries;
- **an orphan detector** — `-Werror=unused-function` fails the build on any function nothing calls, so a finished
  subsystem that was never wired in cannot hide;
- **one compile** — every rebuild is a full rebuild, so the build stamp's date is always the real link time.

The cost is that order matters. A unit that depends on another declares it with a check such as
`#ifndef MON_UNIT_ENGINE` / `#error "... must be included AFTER engine.inc.c"`, so a wrong order is a clear compile
error. Edit a subsystem in its own file; see [repo-layout.md](repo-layout.md) for which file.

## The hardware engine

The stock firmware drives the baseband and the codec as a **field-driven engine**: it keeps a shadow of every
configuration field, sends only the fields that changed, and enters a mode by resetting the baseband and converging
the fields. Replaying a fixed snapshot of register writes fights that model, so CICADA works the same way.

- `hw_set(field, value)` updates the shadow and marks the field dirty. Code never writes a field straight to the chip,
  because a later converge would overwrite a write the shadow does not know about.
- `hw_converge` sends only the dirty fields, under `g_bus`, and checks each reply.
- `hw_apply(target)` is the single owner of the RF side: frequency, direction, bandwidth and PA drive.
- **Every write is checked at the chokepoint.** The baseband acknowledges each command; a failed or unexpected
  acknowledgement is recorded as a fault (`fault` on the console, a code on the screen), never ignored. A measurement
  taken while faults are rising is suspect.
- **The warm path is the normal path.** After an over, the radio re-arms only the per-call receive state and keeps the
  channel setup the baseband already holds: 32–44 ms instead of a 2.1 s full entry. A DMR ↔ FM switch on a baseband
  that still holds its setup sends only what the mode changes (about 100 ms to FM, about 40 ms back). The full cold
  entry (reset, loader, every field) runs only when the baseband has genuinely lost its state: at boot, after a reset,
  or on a mode it has never held.
- **Values come from the stock D878 and the radio's own calibration**, never from guesses. Register tables, field
  orders and timings follow the stock firmware; gates compare the tables against a stock image on every build.

## The transmit path

An encrypted DMR over, from the button to the air:

1. **PTT.** The front-panel reader sees the press. If a call is being received, the press waits until it ends (the
   busy hold); otherwise it asks the radio for an over (`radio_over()`, the one key-down every caller uses — the
   button, the console and the range test's echo).
2. **Key-up.** The radio picks the key: the channel key (derived from the pairing root and the channel's frequency and
   colour code), the 30-second time slot the over starts in, and a fresh IV from the persistent over counter. It
   refuses to key encrypted without a role, a clock or a key, and says why on screen.
3. **Arm.** The engine puts the baseband in MCU-relay mode with the vocoder encoding from the microphone, sets the
   call's colour code, slot and addresses, and keys the RF chip and the PA at the channel's calibrated power. On a
   fixed channel the TDMA slot gate keeps the carrier to the radio's own time slot, as stock does; on a hopping
   channel the carrier is held on between bursts by default (Hopping > Advanced > TX Lead-in), which stops the far
   receiver losing the first frame of each burst.
4. **Header.** A privacy-indicator (PI) header goes out at the start of the call carrying the over's first IV and the
   key slot's low byte, so a receiver can start decrypting at once.
5. **Relay.** Every 60 ms the baseband asks for the next burst's three 20 ms voice frames. For each frame the MCU
   encrypts the voice bits with AES-256-CTR and stamps one nibble of the in-band IV, then hands the frame back. The
   baseband adds DMR's FEC and framing and modulates. The MCU answers each request as it arrives, as stock does,
   rather than on its own schedule.
6. **Hopping.** On a hopping channel the hop tick retunes the RF chip at each dwell edge (slow hopping) or every
   N bursts (burst hopping), inside the gap between the radio's own bursts. See
   [protocols/slow-fh.md](protocols/slow-fh.md) and [protocols/burst-fh.md](protocols/burst-fh.md).
7. **Un-key.** On release the radio keeps transmitting for 150 ms, so the last word reaches the air, sends the
   end-of-call terminator, and stays keyed until the baseband reports the transmission complete. Then the PA is
   switched off (PA enable low, drive at zero, T/R switch to receive) and the receiver re-arms on the warm path.

The PA is bounded by a runaway interlock independent of all of this: if the PA has been on for 300 s it is switched
off, whatever the code above is doing. See [../bench/safety.md](../bench/safety.md).

## The receive path

1. **Listening.** The receive service keeps the baseband hunting for DMR sync on the channel (and, when hopping,
   follows the same schedule the transmitter uses).
2. **Call start.** The baseband reports a carrier and a call, and delivers the call's headers. A PI header gives the
   over's first IV and key slot; the receiver rebuilds the full slot from its own clock.
3. **Relay.** The baseband delivers each received voice frame to the MCU. The MCU decrypts it and hands it back to the
   vocoder, which decodes it to the codec and the speaker. The frame goes back as soon as the baseband asks for it.
4. **Lock.** With a PI header the receiver finds the IV's phase in the received nibbles within about a dozen frames,
   then plays the held head of the call in order, about a quarter of a second late, so nothing is thrown away. Without
   one (a late join) it locks blind from two consecutive superframes. Once locked it advances the IV every
   superframe on its own, so noise cannot knock it out of step. A guard mutes the output if the air leaves the
   expected IV stream. See [protocols/voice-encryption.md](protocols/voice-encryption.md).
5. **Call end.** The terminator burst ends the call at once; a silence timeout backs it up in case the terminator is
   missed. A gap in the middle of a call (a fade) does not end it: the call is live until the baseband reports it lost.

A clear call can be relayed the same way, or (Hopping > Advanced > Clear RX = Stock) left to the baseband to play by
itself, as a stock clear channel does.

## FM

An FM channel is the stock analog path: the baseband runs its analog mode, the RF chip its FM maps, and the codec
routes the microphone and speaker. CTCSS/DCS, squelch tails, wide/narrow and a repeater split follow the stock D878
register for register. FM has no encryption and no hopping.

## The control plane

Above the voice path runs an authenticated control channel carried in DMR data bursts: presence and names, time
sync, pairing, Radio Check and the range test, hop-plan sharing and private calls. Every exchange goes through one
keyer (`ctl_xch.inc.c`), which waits for a quiet channel, keys each message with the bus held and stands aside for
PTT or a received call. The protocols are described in [protocols/](protocols/control-messages.md).

## Where the detail lives

| Topic | Page |
|---|---|
| The source tree | [repo-layout.md](repo-layout.md) |
| Encryption, keys and IVs | [protocols/voice-encryption.md](protocols/voice-encryption.md) |
| The threat model | [security-model.md](security-model.md) |
| Flash, NAND and the settings store | [flash-and-nand.md](flash-and-nand.md) |
| Pins and models | [hardware.md](hardware.md) |
| The console | [monitor-console.md](monitor-console.md) |
