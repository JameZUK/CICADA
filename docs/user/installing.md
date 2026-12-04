# Installing

This page takes one radio from stock firmware to a checked CICADA install, and back again. Repeat it for each radio.

> **Before you transmit:** encryption is prohibited and frequency hopping restricted on amateur bands in most countries,
> and every CICADA development transmission went into a dummy load, with the radios inside a shielded box. Read the [disclaimer](../../DISCLAIMER.md) and
> [legal and safety](../legal-and-safety.md) first.

Flashing CICADA writes only the radio's application area of internal flash (`0x08004000` and up). It does not touch the
codeplug or the factory calibration on the NAND chip, and it never writes the bootloader, so you can always flash again,
stock or CICADA, over USB. Back up anyway: the calibration is unique to each radio.

The commands below assume the radio appears as `/dev/ttyACM0`; use whatever port your system gives it.

## 1. Back up the radio while it runs stock firmware

The backup tools speak the stock firmware's own programming protocol, so do this **before** you install CICADA.

1. **Save the codeplug.** Read the radio with AnyTone's CPS software and save the file.
2. **Save the factory calibration.** With the radio switched on normally and connected by USB:
   ```
   python3 firmware/tools/read_codeplug.py cal_backup_<radio>.bin /dev/ttyACM0
   ```
   It only reads (the radio shows "PC Mode" while it runs). By default it reads the factory calibration area; `--full`
   reads the whole chip, which takes hours this way.
3. **Keep the stock firmware file** for your exact model (AT-D878UV and AT-D878UVII Plus have different images).

Keep these files somewhere other than the computer you flash from.

## 2. Get the firmware image

**Download it** from the [latest release](https://github.com/JameZUK/CICADA/releases/latest): `monitor.bin` and
`SHA256SUMS`. Check the download before you use it:
```
sha256sum -c SHA256SUMS --ignore-missing
```

**Or build it** from source, as [building](../developer/building.md) describes:
```
make -C firmware/monitor          # -> firmware/monitor/monitor.bin
```

Either way the image carries a build stamp: the 8-character git hash of the commit it was built from (for a build of
your own, `git rev-parse --short=8 HEAD`, with a `*` after it if the tree had uncommitted changes). You will check it
against the radio in step 5.

## 3. Put the radio in update mode

1. Switch the radio off.
2. Hold **PTT** and the **top key** (the key beside the antenna), and switch the radio on.
3. Keep holding until the LED flashes red, then let go. The radio is now in its bootloader.
4. Connect the USB programming cable.

Read the model and hardware version the bootloader reports:
```
python3 firmware/tools/flash_serial.py --probe /dev/ttyACM0
```
It prints `model=... hwvers=...`. Some bootloader versions do not report them; the tool says so, and that is normal.

## 4. Flash

First, a dry run with no hardware, which builds and checks the block stream:
```
python3 firmware/tools/flash_serial.py firmware/monitor/monitor.bin --dry-run
```
Then the real thing, with the model and hardware version from step 3:
```
python3 firmware/tools/flash_serial.py firmware/monitor/monitor.bin /dev/ttyACM0 --model D878UV --hw V100
```
It reminds you what it will and will not touch and asks you to confirm (`-y` skips the question). It refuses to flash if
the radio reports a different model or hardware version than you gave it. When it prints `TRANSFER DONE`, the radio
installs the image and restarts by itself. You do not need to press anything.

If the transfer stops part-way, the tool reconnects and starts again. If it gives up, put the radio back in update mode
(step 3) and run it again. The bootloader is untouched, so a failed transfer never leaves the radio unrecoverable.

## 5. Check the install

The radio comes up on the CICADA splash, then the main screen.

<img src="../../assets/screens/splash.png" width="320" alt="The CICADA boot splash">

**Always check that the flash took.** Open the console and ask for the build:
```
python3 firmware/tools/monitor_console.py /dev/ttyACM0 -c id
```
The first line reads `build <hash> (<date>)`. The hash must be the one your build printed. On the radio, **System >
About** shows the same as **Build** and **Built**, and **Baseband** shows the baseband firmware version read from the
chip (`V2.01.07BA` on every radio CICADA was tested with).

<img src="../../assets/screens/menu_about.png" width="320" alt="System, About: build, date, baseband version, radio name and DMR ID">

If a boot step failed, **System > About > Boot Errors** keeps the record; holding **GREEN** while you switch the radio on
shows every boot step as it happens. See [troubleshooting](troubleshooting.md).

## 6. Back up the NAND and arm the settings store

CICADA keeps its settings (channels, menu settings, the pairing key, hop plans) on the radio's NAND chip, as stock does.
**It refuses to write there until a verified backup of that radio's whole NAND exists.** Until then the radio runs, but
nothing it changes survives a restart, and a save shows fault **E-0403**.

The NAND tool makes the backup and arms the radio in one run (tool: `firmware/tools/nandtool.py`):
```
python3 firmware/tools/nandtool.py backup --arm /dev/ttyACM0
```
Add `--fonts` to the same command to load the smoothed fonts at the same time (step 7). The backup reads the whole chip
over the console and checks what it read, which takes several minutes: about 5 for a 1 Gbit chip (AT-D878UV) and 11 for
a 2 Gbit chip (AT-D878UVII Plus). It writes nothing to the NAND and keys nothing.

**Keep the image it produces**: it is a byte-for-byte record of the chip, calibration included. CICADA does not include a
tool to write it back.

The arm is tied to this radio's processor and this NAND chip. It survives firmware updates.

If the radio tried to save anything before it was armed (on its first start it saves its default channel list), the tool
then restarts it once, so those settings are saved now, and checks that nothing is refused after the restart. A radio
that was armed before anything tried to save is not restarted.

## 7. Optional: load the font tables

The main screen and menus are drawn in a smooth typeface whose tables are loaded separately into the radio's flash. Without
them the radio draws the same layout in its built-in 5x7 font, and works the same:

<img src="../../assets/screens/main_fallback.png" width="320" alt="The main screen in the built-in 5x7 font"> <img src="../../assets/screens/menu_fallback.png" width="320" alt="The menu in the built-in 5x7 font">

To load them, run step 6's command with `--fonts` (tool: `firmware/tools/nandtool.py`):
```
python3 firmware/tools/nandtool.py backup --arm --fonts /dev/ttyACM0
```
It writes the font tables (`assets/fonts/cicada_a.fnt`) into the top of the radio's internal flash. An update through
CICADA's own updater (`dfu_send.py`) leaves them alone; flashing over the bootloader or going back to stock may erase
them, and the radio then draws the 5x7 font until you load them again.

## Updating CICADA later

- **Over the running console** (no buttons): `firmware/tools/dfu_send.py` sends the image to CICADA's own updater, checks
  it, and installs it:
  ```
  python3 firmware/tools/dfu_send.py /dev/ttyACM0 firmware/monitor/monitor.bin --install
  ```
- **Over the bootloader**: steps 3 to 5 again. This always works, whatever the radio is running.

An update keeps the channels, menu settings, pairing key, hop plans and the NAND arm. Check `id` after every update.
**Update every radio in a net to the same build**: a change to the over-the-air formats means radios on different builds
may not talk to each other.

## Going back to stock firmware

1. Put the radio in update mode (step 3).
2. Flash AnyTone's firmware file for your model, with AnyTone's own update tool or with `flash_serial.py`, which reads
   the stock `.spi` package directly:
   ```
   python3 firmware/tools/flash_serial.py <stock>.spi /dev/ttyACM0
   ```
3. The radio restarts on stock firmware with its codeplug and calibration as they were. If you changed the codeplug, write
   your saved copy back with CPS.

CICADA's own records stay in the four NAND blocks it used (blocks the stock firmware gives to its voice recorder).
Before you hand the radio on, run **Security > Wipe Keys** while it still runs CICADA, so the pairing key cannot be
recovered from them.

The stock image is larger than CICADA's and overwrites the internal flash where CICADA keeps its NAND arm and the key
that seals the pairing key. If you install CICADA again later, arm the radio again (step 6) and pair it again.

## Where next

- [Pairing](pairing.md)
- [Troubleshooting](troubleshooting.md)
