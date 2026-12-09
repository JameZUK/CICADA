# Bench safety

This page sets out how the bench is kept safe: the termination every transmission goes into, how the PA is proven
off rather than assumed off, the interlock that bounds every transmission, and the habits that protect the radios
and the console.

> Read [DISCLAIMER.md](../../DISCLAIMER.md) and [legal-and-safety.md](../legal-and-safety.md) first. Encryption and
> frequency hopping are prohibited or restricted on amateur bands.

## Every transmission goes into a load

- **Terminate every antenna port**: a dummy load, or attenuators into a receiver. Encrypted and hopping emissions are
  never radiated. Every figure in these docs was measured that way, with the radios a short distance apart inside an
  RF-shielded box, which keeps even the leakage between terminated radios off the air.

> **Correction, 1 December 2026.** The bench radios sat inside an RF-shielded box, to keep even the low-level
> leakage from terminated transmitters off the air. The first published version of this page (v1.0.0) mentioned only
> the dummy loads and attenuators.

- **Mind the levels.** Two radios side by side overload each other's receivers, data first. Use enough attenuation,
  and measure at a realistic link level (the site file records the transmit level that gives one on your bench, and the
  frequencies it was measured on — see [harness.md](harness.md#the-site-file)).
- **Mind the frequencies.** The firmware limits transmission to the radio's own calibrated range, not to any licence:
  it will transmit outside the bands you are licensed for.
- **An SDR used as a signal source** (a DMR generator replayed into a radio) is a transmitter too, and gets the same
  termination.

## The PA is proven off, not assumed off

At the end of every run — normally, on an error, on a signal — the harness's teardown, on each radio:

1. stops the DMR driver (`dmr2 stop`) and checks it confirmed;
2. runs `pa safe`, which forces the primary interlocks: the external PA enable (PE5) low, the PA drive (DAC0) to zero,
   the RF chip's transmit off and its receive bias restored, the T/R switch (PE6) to receive;
3. reads `pa` back and **logs PE5 and DAC0 every time**, so the claim can be audited later;
4. reads the RF chip's mode register and checks the transmit bit is clear (a secondary check).

If it cannot prove the PA off on every radio, the run exits with code `4`. A radio on another host that cannot be
reached is refused before a run starts, because the link is the only proof its PA is off.

`benchctl safe` is the panic button: it ends any run and forces every radio's PA off the same way.

## The interlock

**One duration limit: the PA runaway interlock, `MP_PA_INTERLOCK_S` = 300 s** (in
`firmware/monitor/src/console/monparse.h`). Quote the constant, not a number.

- A 1 ms tick counts how long the external PA enable has been on. At the limit it drives the PA to zero, drops the
  enable and latches; the code holding the key sees the latch and runs the full un-key. It works whatever the code
  above it is doing.
- Nothing else is a hard limit: the console's key-down commands default to the interlock, the menu's TX Timer ships
  Off, and receive has no limit at all.
- Commands that pause the tick (a self-flash, a baseband flash) refuse to start while the PA is live, because pausing
  the tick pauses the interlock.
- The number you pass to a hold command is the hold loop, not the time the PA was on; `hw txlast` reports the real
  PA-on time of the last over.
- The limit is also a **cryptographic** bound: an over's IV space runs out at 1474.6 s, and an over must never reach
  it ([../developer/protocols/voice-encryption.md](../developer/protocols/voice-encryption.md#the-iv)). A gate holds
  the interlock far below that.
- The interlock has been fired on purpose on hardware (`painterlock`, or `paproof` on the console) and switched the PA
  off.

## The PA drive has one owner

Every route to the PA drive passes one function, which clamps it to the radio's calibrated Turbo level. A drive far
above that level runs the PA beyond its rating and can destroy it. The firmware also refuses to key with the battery
below 6.01 V, as stock does, and a PTT that ends an over without being released locks out further keys until it is
released.

## Pins that can hurt

The named pin HAL (`firmware/monitor/src/platform/mon.h`) is the only way the firmware drives these. The console's
probe commands (`gpio`, `s`, `c`, `ledscan`, the key-mapping scans) refuse to reconfigure or drive them, with two
deliberate exceptions — `s` and `c` may still drive PE2 and PE5 — and `mw` writes any address. Use those knowingly:

| Pin | Danger if driven wrong |
|---|---|
| PE5, PA4 (DAC0), PE6 | key the PA, or switch the antenna with the PA live |
| PE2 | drops the USB console |
| PC3 | switches the radio off |
| the baseband bus and reset, the RF chip bus, the NAND bus | wedge a device until reboot |

See [../developer/hardware.md](../developer/hardware.md#the-pins-that-matter-for-safety).

## Protect the radio and the console

- **Never erase or write below `0x08004000`.** The bootloader is the recovery path. Back up the codeplug and the
  calibration before the first flash (see [../developer/flash-and-nand.md](../developer/flash-and-nand.md)).
- **A "dead" radio is usually just undrained.** Run `benchctl run rescue` before any power cycle: the firmware keeps a
  fault and boot log in memory that survives a reset but not a power cycle.
- **Boot never waits on a device before USB.** The console stays available even when a device is wedged; a build gate
  enforces it.
- **Watch runs through `run.log` only**, with one bounded waiter (see [harness.md](harness.md#watching-a-run)).
  Opening a radio's serial port mid-run can corrupt what the run is doing.

## No audio into or out of a cabled radio

The bench USB cable shares the radio's accessory connector with the microphone and speaker. While a radio is on the
cable, nothing can be played into it and nothing it plays can be recorded. Audio questions on the bench are answered
with internal instruments — the vocoder's own frames, the bus capture, codec register reads, an SDR and DMR decoder on
the air, and the receiver's delivered and muted frame counts. A listening test is done by ear, with the USB cable
unplugged.

## When something goes wrong

| Situation | Do |
|---|---|
| a run is still going and should not be | `benchctl stop`, or `benchctl safe` |
| a radio may still be keyed | `benchctl safe`; read `status`; if a radio does not answer, remove its power |
| a radio enumerates but does not answer | `benchctl run rescue` before power-cycling |
| a radio dropped off USB | `benchctl run rescue who=<radio>` (or `who=all`): it waits for the radio to come back, then switches its port back on, resets its hub, then the port above; a radio on another host gets that host rebooted |
| a radio does not boot the app | the USB bootloader: flash a known image (see [../user/installing.md](../user/installing.md)) |
| `fault` counts rising during a measurement | treat the measurement as suspect and say so |
