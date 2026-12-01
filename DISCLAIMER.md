# Disclaimer

**CICADA is an educational and research project.** It was built to learn how a DMR handheld works inside, and how
time-rotating keys and frequency hopping can be layered onto a commercial radio. It is published so that others can
learn from it. It is not a product.

## How it was tested

Every transmission made while developing CICADA went **into a dummy load or an attenuator on a test bench, with the radios inside a shielded box**,
not on air.
The figures quoted in this repository (decode rates, range-test results, timings) were measured that way, between radios
a short distance apart in the box. They say nothing about how the firmware behaves on air, at range, or in any other
setting.

> **Correction, 1 December 2026.** The bench radios sat inside an RF-shielded box, to keep even the low-level
> leakage from terminated transmitters off the air. The first published version of this page (v1.0.0) mentioned only
> the dummy loads and attenuators.

## The law is yours to follow

- **Encryption is prohibited on amateur radio bands in most countries.** In the United States, FCC Part 97 forbids
  messages encoded to obscure their meaning (§97.113(a)(4)); the UK's Ofcom amateur licence and most other national
  licences say the same. **Frequency hopping is restricted** on amateur bands as well.
- CICADA's encryption and frequency hopping must not be used on amateur bands. Any use on air, on any band, is
  entirely **your responsibility** under your own licence and your country's law. If you are not sure it is legal where
  you are, it is not.

## Your radio

- CICADA **replaces the firmware of a commercial radio**. Installing it voids the radio's warranty and can leave the radio
  unusable. Back up your radio (its codeplug and calibration) before you start, and keep the stock firmware to go back to.
- A radio running modified firmware has not been certified for anything. Treat it as test equipment.
- CICADA needs **no hardware modification**: it installs through the radio's own USB bootloader. Nothing in its
  development involved opening or re-wiring a radio (see [How CICADA was made](docs/about.md)).

## No warranty, no liability

- CICADA is provided **"as is"**, without warranty of any kind, express or implied, including fitness for any
  particular purpose. To the extent the law allows, the authors accept **no liability** for any damage, loss, injury,
  fine or legal consequence that follows from using it. (This restates, in plain words, sections 7 and 8 of the
  [Apache License 2.0](LICENSE) under which it is published.)
- **Do not use CICADA for safety-of-life, emergency or any other critical communication.**
- **The cryptography has not been independently audited.** It was written and tested carefully, against published test
  vectors, but no one outside the project has reviewed it. Do not rely on it to protect anything that matters.

## Not affiliated

CICADA is an independent project. It is **not affiliated with, endorsed by or supported by** Qixiang Electron (AnyTone),
SiComm, or any other manufacturer whose hardware or software it runs on or works with. Product names are used only to
say which hardware it runs on.
