# Legal and safety

This page explains the rules and precautions that apply before you install CICADA or transmit with it. Read it, and the
[disclaimer](../DISCLAIMER.md), before anything else.

## The disclaimer, in short

The [disclaimer](../DISCLAIMER.md) is the governing text; this is a summary, not a replacement.

- CICADA is an **educational and research project**, published so others can learn from it. It is not a product.
- Every transmission made while developing it went **into a dummy load or an attenuator on a bench, with the radios inside a shielded box**. No figure in
  this documentation says anything about behaviour on air or at range.

> **Correction, 1 December 2026.** The bench radios sat inside an RF-shielded box, to keep even the low-level
> leakage from terminated transmitters off the air. The first published version of this page (v1.0.0) mentioned only
> the dummy loads and attenuators.

- **Encryption is prohibited on amateur bands in most countries, and frequency hopping is restricted.** Any use on air is
  your responsibility under your own licence and your country's law.
- Installing it **replaces a commercial radio's firmware**, voids the warranty and can damage the radio.
- It comes **as is**, with no warranty and no liability. It is not for safety-of-life, emergency or other critical
  communication.
- **The cryptography has not been independently audited.**
- CICADA is not affiliated with or endorsed by AnyTone (Qixiang Electron) or SiComm.

## Amateur bands: encryption and hopping

CICADA's two headline features are exactly the two things amateur licences restrict.

| Feature | The rule on amateur bands | What it means for you |
|---|---|---|
| Encryption (AES-256 voice) | Prohibited in most countries. In the United States, FCC Part 97 §97.113(a)(4) forbids messages encoded to obscure their meaning; the UK's Ofcom amateur licence and most other national licences say the same. | Do not switch **Encryption** on for any channel you will use on an amateur band. |
| Frequency hopping | Restricted, and in many countries allowed only under specific conditions. | Do not set a channel's **Hopping** to Slow or Burst on an amateur band unless your licence clearly allows it. |
| Clear (unencrypted) DMR and FM | Normal amateur operation, subject to your licence. | CICADA can be used as an ordinary clear radio. |

The firmware does not know which band plan applies where you are. It will let a radio transmit wherever that radio's own
factory calibration covers, which on the test radios is wider than any single amateur allocation. Staying inside your
licence is up to you. If you are not sure something is legal where you are, assume it is not.

## Test into a dummy load

Do all of your experimenting with the transmitter terminated, not radiating.

- **Use a dummy load on every radio that transmits.** Choose one rated comfortably above the radio's highest power level
  (Turbo), with a connector that fits the radio's antenna socket, or a proper adaptor.
- **To make two radios hear each other on a bench**, the leakage from two terminated radios a short distance apart is
  usually enough, or you can join them with a coaxial path through fixed attenuators. Never connect two transmitters
  directly to each other.
- **This project's bench went one step further:** the radios also sat inside an RF-shielded box, to keep even that
  leakage off the air.
- **Keep the radios apart, and the power low.** Two radios side by side overload each other's receivers, and data
  (pairing, Radio Check, time sync) suffers first. The pairing wizard asks for the radios to be 2-3 m apart. Use **Very
  Low** or **Low** power for bench work.
- **Never transmit with nothing connected** to the antenna socket. That can damage the power amplifier on any radio.
- A radio can transmit without you pressing PTT. **Range Replies** (on by default) makes a radio play back another radio's
  range test, and **Tx Power = Auto**, **Plan Advert**, time sync and pairing send short data bursts on their own. Keep
  every radio you are testing on a dummy load, not only the one you are holding.

## The transmitter's runaway interlock

CICADA has one hard limit on how long the transmitter may stay on: **5 minutes (300 seconds) of continuous
transmission**. When it is reached the firmware forces the power amplifier off, whatever is holding the key, and records
fault **E-0501** ("PA ran past the ceiling — FORCED off"). This guards against a stuck key or a software fault, not against
misuse; it is not a duty-cycle rating for the radio.

A shorter, ordinary transmit timer is available as **Keys & PTT > TX Timer** (30 to 240 seconds). It ships **Off**. See
[Keys & PTT](user/menus/keys-and-ptt.md).

The firmware also refuses to transmit when:

- the frequency is outside this radio's own calibrated transmit range (fault E-0306);
- the battery is below 6.01 V, as the stock firmware does (fault E-0307);
- the power and volume knob has been turned to OFF and the radio is shutting down (fault E-0308).

## RF exposure

A handheld puts its antenna close to your head and body. Ordinary radio common sense applies, and CICADA changes none of it.

- Use the lowest power that does the job. Very Low and Low are enough for bench work.
- Keep the antenna away from your eyes and face while transmitting, and never transmit into an antenna you are touching.
- Prefer a dummy load to an antenna whenever you are testing.
- Follow your national RF exposure rules (in the United States, the FCC's exposure limits for amateur stations; elsewhere,
  your regulator's equivalent, often based on ICNIRP guidance).

## Your radio, its warranty and its backups

- **The warranty ends when you install CICADA.** The manufacturer will not support a radio running modified firmware, and
  a radio running modified firmware is not certified for anything. Treat it as test equipment.
- **Back up before you start.** While the radio still runs stock firmware, read and save its codeplug with AnyTone's CPS
  software, and save its factory calibration area with `firmware/tools/read_codeplug.py`. The calibration is unique to
  each radio and cannot be recreated. [Installing](user/installing.md) has the steps.
- **Keep the stock firmware file** for your exact model, so you can go back.
- **What a CICADA install touches.** It writes only the radio's application area of internal flash, at `0x08004000` and
  above. It does not write the codeplug or the factory calibration, and it never writes the bootloader
  (`0x08000000`-`0x08003FFF`). The bootloader is your recovery path: as long as it is intact, any firmware, CICADA or
  stock, can be flashed again over USB.
- **Never erase the bootloader.** Do not run a "mass erase" or full-chip erase with an SWD programmer, and do not use any
  tool that writes below `0x08004000`. A radio without its bootloader can only be recovered with a hardware programmer.
- **CICADA's own settings** (channels, menu settings, the pairing key, hop plans) live in four blocks of the radio's NAND
  chip that the stock firmware gives to its voice recorder. CICADA writes there only after you have made and verified a
  whole-chip NAND backup, which [Installing](user/installing.md) walks you through.
- **The pairing key is stored sealed**, encrypted under a key held in the radio's internal flash. **Security > Wipe
  Keys** erases it. Wipe a radio before you give it away.

## Where next

- [Getting started](user/getting-started.md): what you need, and the order of the steps.
- [Installing](user/installing.md): backing up, flashing and checking the install.
