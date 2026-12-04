# Getting started

This page lists what you need to run CICADA on a pair of radios and the order to do things in, from a stock radio to an
encrypted, frequency-hopping call.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Read the [disclaimer](../../DISCLAIMER.md) and
> [legal and safety](../legal-and-safety.md) first.

## What CICADA does

Two radios that have been paired share a secret. From that secret and the time of day, each radio works out, on its own
and without sending anything, the AES-256 key for each transmission and, on a hopping channel, the frequency to be on.
A receiver without the secret gets neither the key nor the channel. Everything else is an ordinary DMR and FM handheld:
memory channels, colour codes, talk groups, CTCSS and DCS, side-key functions.

## What you need

| Item | Notes |
|---|---|
| Two radios | Runs on the **AnyTone AT-D878UV**, **AT-D878UVII Plus** and **AT-D868UVE**. The D878 models are the main bench radios. An 868 needs the board revision with the GD32F303VG chip; early 868 boards have too little RAM. |
| A USB programming cable for each radio | AnyTone's programming cable, which plugs into the speaker-microphone socket. While it is plugged in, the radio's microphone and speaker socket is in use, so nothing can be played into or recorded from a radio on the cable. |
| A computer | Linux or macOS, with Python 3. The flashing and console tools need no extra packages; `dfu_send.py` (updating a radio that already runs CICADA) needs `pyserial`. |
| A dummy load for each radio | Rated above the radio's highest power. See [legal and safety](../legal-and-safety.md). |
| AnyTone's CPS software and the stock firmware file | For your exact model, to back up the codeplug before you start and to go back to stock later. |
| The CICADA firmware image | `monitor.bin`, built from source ([building](../developer/building.md)). |
| The bench harness (`bench/`) | Needed once per radio, to back up the radio's whole NAND chip and allow CICADA to save settings. See [Installing](installing.md), step 6. |

## The steps, in order

1. **Read** [legal and safety](../legal-and-safety.md).
2. **Back up each radio while it still runs stock firmware**: the codeplug with CPS, the factory calibration with
   `read_codeplug.py`. ([Installing](installing.md), step 1.)
3. **Install CICADA** over the USB bootloader with `flash_serial.py`, then **check the install** with the console's `id`
   command. ([Installing](installing.md), steps 2-5.)
4. **Back up the whole NAND and arm the settings store.** Until you do, the radio cannot save anything.
   ([Installing](installing.md), step 6.)
5. **Give each radio a name and a DMR ID**: **System > Radio Name** and **System > Radio ID**. A new radio names itself
   `R-` and four hexadecimal digits (for example `R-1A2B`) and takes a DMR ID from its chip's serial number, so this step is
   optional, but readable names help. Set the DMR ID before pairing: a paired radio's DMR ID is frozen (its encrypted
   calls are keyed for it). See [System](menus/system.md).
6. **Set the clock on the radio that will start the pairing.** While the clock reads earlier than the firmware's build
   date, the radio refuses to transmit encrypted, and a pairing cannot hand over a hop plan. See [Time sync](time-sync.md).
7. **Make that radio the plan master**: **Hopping > Take Master** (it transmits nothing). The master is the net's time
   authority and the only radio that edits hop plans. **If you will hop**, make a hop plan there too:
   **Channel > Hop Plan**. See [Hopping](hopping.md).
8. **Pair the two radios**: **Security > Pair Radios** on both, starting on the master. It hands its hop plan to the
   other radio, which then follows it. See [Pairing](pairing.md).
9. **Check they hear each other**: **Tools > Radio Check**, hold PTT and talk; the other radio plays you back. See
   [Radio Check](radio-check.md).
10. **Set encryption and hopping per channel**, the same on both radios: **Channel > Encryption** and
    **Channel > Hopping**. See [Encryption](encryption.md) and [Hopping](hopping.md).

## How to move around

- On the main screen, **UP** and **DOWN** (or the channel knob) change channel, and **GREEN** opens the menu.
- In the menu, **UP**/**DOWN** or the channel knob move, **GREEN** opens or edits, **RED** goes back, and holding **RED**
  for a second goes straight back to the main screen. The keys **1**-**9** jump to a row; at the top of the menu they open
  that group.
- **#** shows the help for the selected row.
- Every change is saved as you make it. There is no Save step.

[Using the menu](menus/index.md) has the details, and [The main screen](main-screen.md) explains what you are looking at.

## What to expect

These figures were all measured on the bench, between two radios a short distance apart inside a shielded box, with every transmitter into a
dummy load or attenuator. They say nothing about range or about behaviour on air.

- **Encrypted voice:** about 98 % of voice frames decrypted exactly (97.3-98.6 % over 12 overs in 3 runs), against about
  99 % for unencrypted voice through the same receiver.
- **Range test (Radio Check):** on a stored two-band, burst-hopping, encrypted channel, 10 of 10 exchanges completed
  (6 asked from one radio, 4 from the other).
- **Pairing:** the wizard finished on both radios 8 of 8 times with the radios side by side at their own power; on
  another bench pair it often failed part-way. A failed pairing changes nothing, so you can simply try again, with the
  radios further apart.
- **Hopping at close range:** burst hopping loses roughly a third of its voice frames when the two radios are very close
  together; at a realistic signal level it decodes as well as a fixed channel. See [Hopping](hopping.md).

## Where next

- [Installing](installing.md)
- [Pairing](pairing.md)
- [Troubleshooting](troubleshooting.md) and the [FAQ](faq.md)
