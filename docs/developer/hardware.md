# Hardware

This page describes the radios CICADA runs on, the chips inside them, and the pins and buses a developer needs to
know. The firmware's named pin HAL (`firmware/monitor/src/platform/mon.h`) is the one source of truth for every
pin below; use its helpers rather than raw register pokes.

> Several of these pins key the transmitter or cut the console if driven wrong. Read
> [../bench/safety.md](../bench/safety.md) before driving any of them by hand, and
> [DISCLAIMER.md](../../DISCLAIMER.md) before transmitting.

## Supported radios

| Model | Status |
|---|---|
| **AnyTone AT-D878UV** | supported; the main development and bench target |
| **AnyTone AT-D878UVII Plus** | supported; the same image (it differs only in a larger NAND, which the firmware detects) |
| **AnyTone AT-D868UVE** | runs it: bench-tested against a D878UV during development (November 2026) and in use as a hand radio. The release image itself was bench-tested on the D878 models |
| AnyTone AT-D868UV | the same MCU, baseband and RF chip, and where the project began |

**An 868 needs the GD32F303VG board revision** (1 MB flash, 96 KB RAM), which all 878s use. Early 868 boards carry the
GD32F303VE with 64 KB of RAM, and the firmware needs about 84 KB of RAM (`data` + `bss`), so it cannot run on them.

The USB bootloader cannot tell a D878UV from a UVII Plus (both report the same model string), so the firmware reads
the NAND chip's ID at boot instead.

## The chips

| Part | Role |
|---|---|
| GigaDevice **GD32F303VGT6** | the MCU: Cortex-M4F at 120 MHz, 1 MB flash, 96 KB SRAM. Runs CICADA. |
| SiComm **SCT3258** | the DMR baseband: on-die AMBE+2 vocoder, 4FSK modem, DMR framing and FEC, analog FM audio processing. It runs its own firmware; CICADA expects version **V2.01.07BA** and shows the version it reads on the About page |
| **AT1846S** | the RF transceiver: synthesiser, modulator, receiver, the PA drive path. Some units carry the AT1846N variant; the factory record says which, and the firmware writes the N-only registers only on those |
| TI **TLV320AIC3204** | the audio codec: microphone ADC, speaker DAC. Page-0 registers belong to the baseband in DMR; the MCU writes page-1 |
| Sitronix **ST7735S** | the 160 × 128 colour LCD |
| SPI-NAND, 1 or 2 Gbit | the codeplug, the factory calibration, the factory record and CICADA's settings store (see [flash-and-nand.md](flash-and-nand.md)) |
| RDA5802N | the FM broadcast receiver (Tools > FM Radio) |
| GPS receiver | NMEA on a UART, powered through one of the RF chip's GPIO outputs |
| Bluetooth module | AT commands on a UART |

## Buses

| Bus | Pins | To |
|---|---|---|
| HPI, 8-bit parallel, bit-banged | data PD8–PD15; nCS PD2, nWR PD3, nRD PD4, ready PD5 (in), reset PD6 | the baseband |
| 3-wire serial | clock PB3, data PB4 (bidirectional), enable PB5 | the RF chip |
| I²C, bit-banged | SCL PB7, SDA PB6 | the codec and the FM tuner |
| 8080 parallel | data PE7–PE14 (shared with the keypad columns), RS PB10, nCS PB12, nWR PB13, reset PB11; backlight PWM PB0 | the LCD |
| SPI | nCS PB8, clock PB14, MOSI PB15, MISO PA15 | the NAND |
| USB full speed | native USB; D+ pull-up on PE2 | the console |
| UART | — | GPS, Bluetooth |

The LCD data bus doubles as the keypad's column drive, which is why the keypad scan and the painter run on the same
thread.

## The pins that matter for safety

| Pin | Function | Rule |
|---|---|---|
| PE5 | external PA enable (high = transmit) | high only while keyed |
| PA4 (DAC0) | PA drive (APC); higher is more power | zero on every un-key; every route to it passes one clamp at the radio's calibrated Turbo level |
| PE6 | T/R antenna switch (high = transmit) | break before make: drop the PA before switching back |
| PC4 | receive front end (low = receive) | |
| PA10 | front-panel PTT, active low with a pull-up | read only through the one PTT reader |
| PE2 | USB D+ pull-up | driving it low drops the console |
| PC3 | power hold | must stay high, or the radio switches off when the power button is released |
| PA7 | audio output master gate | low silences every audio output |
| PA6 | reference oscillator trim (PWM), from the calibration | |
| PA8, PC6 | RF and baseband power enables | |

`pa` on the console reports the PA interlock pins; `pa safe` forces the PA off (PE5 low, drive zero, transmit off,
switch to receive).

## Other inputs

| Input | Pins |
|---|---|
| Channel knob (quadrature) | PC8, PC9 |
| Keypad rows | PC5, PB1, PB2 (columns on the LCD bus) |
| Side keys | PE1, PA14, PA13 (the last two are the SWD pins, used as keys once the firmware runs) |
| Battery voltage | PC1 (ADC channel 11) |
| Volume knob | PC2 (ADC channel 12) |

## What is per radio, and what is shared

- **One image runs on every supported radio.** Nothing radio-specific is compiled in.
- **Per radio, from the NAND, read-only:** the factory calibration (TX power per level and frequency, squelch,
  reference trim, modulator, codec gains), the factory record (region variant, Turbo permission, RF chip type).
- **Per radio, from the MCU:** a 96-bit unique ID. It names the USB device, binds the sealed root to this MCU, and
  identifies the radio to the bench.
- **Per radio, set by the operator:** the name and the DMR ID.
- **Shared between paired radios:** the root (from pairing), and per channel the hop plan and its version.

## Frequencies and power

- The firmware decodes the factory region variant as stock does but does not obey it: every radio runs as region 0,
  and the limit on where it may transmit is its own calibration (Low, Mid and High calibrated at that frequency; Turbo
  wherever its calibration exists). Channel and hop frequencies must lie inside 136–174 MHz or 400–480 MHz. **A radio
  may therefore transmit outside the bands its owner is licensed for**; that is the operator's responsibility.
- Power levels are Very Low, Low, Middle, High and Turbo, each from the radio's own calibration (Very Low is measured
  per radio below stock's Low), plus Auto.
- As stock does, the radio refuses to key with the battery below 6.01 V.
