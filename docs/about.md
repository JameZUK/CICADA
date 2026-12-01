# How CICADA was made

This page says how the firmware came to exist: the time it took, what it was built from, and how the radios were
treated along the way. For what the firmware does, start at the [README](../README.md).

## The work

CICADA is the result of a long stretch of testing, troubleshooting and design. Between June and December 2026 the
project took **roughly 2,000 hours of hands-on work** across 142 days, recorded in more than 6,100 commits.

> How the figure was counted: the commit history was split into working sessions wherever two commits were more than two
> hours apart, and each session was counted from an hour before its first commit to its last. Splitting at one hour
> instead gives about 1,600 hours; at three hours, about 2,200. Time spent reading, thinking and testing away from a
> commit is not in any of these numbers, so they are a floor rather than a total.

## What it was built from

There is no public programming manual for these radios or their chips. The firmware was built from:

- **Limited public datasheets** for the main chips: the GD32F303 microcontroller, the AT1846S RF transceiver, the
  TLV320AIC3204 audio codec and the SCT3258 baseband (which does the DMR modem work and the AMBE+2 voice coding). The
  baseband's datasheets describe the chip but not the full set of commands the radio sends it; that had to be worked out.
- **A considerable amount of reverse engineering** of how the stock firmware drives that hardware: which registers it
  writes, in what order and with what timing. The stock firmware's behaviour is the reference for every hardware value
  CICADA uses; where CICADA deliberately does something different, the reason is written down beside the code.
- **Instrumented stock firmware.** To see exactly what the stock firmware does, rather than infer it, the stock
  firmware itself was patched: small trampolines branch out of chosen stock routines into recording code placed in
  unused flash, then return to the stock code as if nothing had happened. The recordings capture the baseband's command
  and data traffic (including the voice frames it hands the microcontroller), GPIO and other peripheral register
  activity, and their timing, into a ring buffer in RAM, which is read back over USB through the stock firmware's own
  programming interface. Whole transmissions were recorded this way, from key-down to un-key, and CICADA's own
  sequences were compared against those recordings line by line. The patched images and the tools that build them
  contain the manufacturer's code, so they are not part of this repository; they were used only on the project's own
  radios, and each radio went back to its normal firmware afterwards.
- **Informed guesswork, tested on the bench.** Where neither a datasheet nor the stock firmware answered a question, an
  idea was turned into a measurement and kept only if the measurement agreed. Many were not.

## Software only

Everything was done in software:

- **No hardware modifications.** No radio was opened, re-wired or fitted with anything. CICADA installs through the
  radio's own USB bootloader, the same route a stock firmware update takes, and the radio can always be returned to
  stock the same way.
- **No probes inside a radio.** There were no oscilloscope or logic-analyser connections to a radio's circuit board.
  The radios were observed from the outside: over their USB serial console, through the firmware's own counters and
  logs, and over the air with a software-defined radio, with every transmission going into a dummy load or attenuator and the radios inside a shielded box.
- **One casualty.** Early in development, one radio's transmitter power amplifier was damaged when its drive level was
  accidentally left at full scale, roughly twice its rated power, during a test. Since then every path in the firmware
  that sets the amplifier's drive goes through a single function that clamps it to that radio's own calibrated maximum
  (see [Bench safety](bench/safety.md)). No other radio was harmed.

## Read next

- [Disclaimer](../DISCLAIMER.md) and [Legal and safety](legal-and-safety.md) — before you install or transmit.
- [Architecture](developer/architecture.md) — how the pieces fit together.
- [Contributing](../CONTRIBUTING.md) — how the project works, if you want to take part.
