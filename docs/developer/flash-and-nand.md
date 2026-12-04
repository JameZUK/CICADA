# Flash and NAND

This page maps where everything lives in the radio's two kinds of storage — the MCU's internal flash and the
SPI-NAND — what CICADA writes, what it never writes, and how its settings store survives a power cut.

> **Never erase or write below `0x08004000`.** That is the bootloader, and it is what lets you recover a radio over
> USB. Back up the codeplug and calibration before your first flash. See [DISCLAIMER.md](../../DISCLAIMER.md).

## Internal flash (1 MB)

| Address | Size | What | Written by CICADA? |
|---|---|---|---|
| `0x08000000`–`0x08003FFF` | 16 KB | the vendor bootloader: USB update mode, the model check | **never** |
| `0x08004000`–`0x0807AFFF` | 476 KB | the app: CICADA (or stock firmware) | by a flash or self-flash |
| `0x0807B000`, `0x0807B800` | 2 × 2 KB | the voice IV lease, pages A and B | yes — it must never roll back |
| `0x0807E800` | 2 KB | the NAND arm record and the seal key | yes |
| (rest of `0x0807B000`–`0x0807EFFF`) | | reserved, retired settings pages (erased once, never written) | — |
| `0x08080000` | up to 476 KB | self-flash staging | during a self-flash |
| `0x080F8000`–`0x080FFFFF` | 32 KB | the main screen's font tables | when fonts are loaded |

The linker script (`firmware/blink/gd32f303_app.ld`) defines the app region and asserts that nothing overlaps; a
build gate (`check_flash_map`) proves every persistent page is page-aligned, inside the reserved window, clear of
staging, and that the linked image ends below the first one. The internal flash erases in 2 KB pages, so a
misaligned page would erase its neighbour; the gate exists to make that impossible.

Because the lease and the arm record sit **above** the app region, a firmware update does not touch them: the IV
counter keeps counting and the seal key keeps opening the stored root.

## Flashing and self-flash

- **The USB bootloader** writes the app region in 32-byte blocks with a 16-bit sum each, after a model-string check.
  There is no signature: it accepts unsigned images, which is why CICADA can run at all.
  `firmware/tools/flash_serial.py` speaks its protocol; see [building.md](building.md#4-package-and-flash).
- **Self-flash** (`dfu`), with CICADA running: `dfu_send.py` sends `dfu recv <size> <crc32>`, streams the image in
  2 KB pages that the radio acknowledges one by one into the staging area, and the radio checks the CRC.
  `dfu go CONFIRM` then copies staging over the app, from code running in RAM, and resets. Staging never overlaps the
  running code; if the copy is interrupted, the bootloader is still there to recover with.
- **Either way, only the app region is written.** The bootloader, the NAND codeplug and the factory calibration are
  untouched. A stock image flashed the same way restores stock operation.
- **Check the flash took**: `id` prints the running build's hash and date.

## The SPI-NAND

| Model | Chip | Size |
|---|---|---|
| AT-D878UV | 1 Gbit SPI-NAND (2 KB pages, 64 pages a block) | 128 MB, 1024 blocks |
| AT-D878UVII Plus | 2 Gbit SPI-NAND | 256 MB, 2048 blocks |

The firmware reads the chip's JEDEC ID at boot and picks the right layout; one image serves both.

What lives there:

| Area | What | CICADA |
|---|---|---|
| the codeplug area | the stock codeplug (channels, contacts, settings) | does not use it; **never writes** |
| the factory calibration (two banks) | per-radio TX power, squelch, reference trim, modulator and codec values — **irreplaceable** | **reads only** |
| the factory record | region variant, Turbo permission, the RF chip type | **reads only** |
| four blocks stock uses for its voice recorder (D878UV 1020–1023, UVII Plus 1788–1791) | CICADA's settings store | the **only** blocks it writes |

### Calibration

Every value the firmware takes from the calibration — TX power per level and frequency, squelch thresholds, the
reference oscillator trim, the DMR modulator offset, the codec gains — is read through one header (`calfmt.h`), and a
build gate checks that header against a transcription of the stock D878's arithmetic on several real calibrations and
hundreds of synthetic ones. The factory region record is read and shown but not obeyed: the limit on where the radio
may transmit is its own calibration, which is wider than many licences. Know your band plan.

### Back up before you start

| Tool | When | What |
|---|---|---|
| `firmware/tools/read_codeplug.py` | the radio is on **stock** firmware | a read-only dump over the stock programming protocol; by default the factory and calibration area. Slow — a whole chip takes hours |
| `flash backup` (console), or the bench's `nandbackup` recipe | the radio is on **CICADA** | a read-only image of every page of the chip, calibration included; each chunk is read twice and checked at both ends. A whole chip takes 5–11 minutes |

Keep the image. It is the only way to put back a calibration that something damaged.

## The settings store

Every setting CICADA keeps is an object in one append-only, power-cut-safe store in the four NAND blocks above.

**Nothing is written until the store is armed**, and it is armed only by a verified backup: the backup tool reads
the whole chip, verifies the image, and then sends `nv arm <crc>`. A radio whose NAND has never been backed up
refuses every store write (and says so in `fault`), and counts them (`nv`: `unarmed=`, since boot). Nothing retries a
refused write — a first boot's channel list is made only at boot, when the store holds no channel — so after a
successful arm the tools (`nandtool`, the bench's `nandbackup arm=1`; nandlib `finish_setup`) restart a radio whose
count is not 0 and then require `unarmed=0 putfail=0`.

### Format

- The four blocks are **banks**. Page 0 of a bank is its header (magic, generation, the chip's ID, a CRC), written
  **last** when a bank is filled by compaction. Pages 1–63 are entries: object ID, version, length (up to 264 bytes),
  CRC, payload. The last valid entry of an object wins; a zero-length entry deletes it.
- **Each 2 KB page is programmed once, ever.** A page with a bad CRC, an uncorrectable ECC error or unexpected
  content is treated as used and never programmed again.
- **Compaction** copies the live objects into another bank whose erase succeeds, then writes that bank's header. Bad
  blocks (from the chip's own bad-block marks) are skipped, never erased.
- **An unchanged save writes nothing**, so a reboot programs no pages.
- **Reads are exact**: an object is returned only with this build's version and length, and each object also checks
  its own magic and CRC. Old or foreign data is treated as absent, never trusted.

### Objects

| Object | Holds |
|---|---|
| RID | the radio's name and DMR ID |
| RC | the radio record and the root — **stored only sealed** |
| PREFS | the menu settings |
| BPS | the radio's plan record: mastership and the base hop plan |
| CH | which channel is in use (saved 2 s after the last change, never during a call) |
| CHAN0–7 | the 64 memory channels, eight to an object |
| PLAN0–21 | per-channel hop plans, three channels to an object, created only once a channel has a plan of its own |
| PB | the roster's learned DMR IDs and names |
| NID | the net identity: this radio's member index and frozen DMR ID, bound to the stored root's check value |
| REG | the net's member registry (member index -> DMR ID, the next index), bound to the stored root's check value ([protocols/pairing.md](protocols/pairing.md#the-member-registry)) |

### The sealed root

The root is stored as `nonce (16 B) | AES-256-CTR(payload) | CMAC tag (16 B)`. The keys come from
`HKDF(salt = the MCU's 96-bit unique ID, ikm = a 32-byte seal key, info "aesfh-nvseal-v1")`. The seal key lives in
the internal arm record, never on the NAND; the tag covers the object's ID, version, length and nonce, and is checked
in constant time before anything is decrypted. So:

- the NAND on its own opens nothing, and a sealed blob copied to another radio or another object does not open;
- `cfg wipe` erases the seal key first, which makes every sealed copy in every bank unreadable at once (a
  crypto-erase), then deletes the settings. This is proven on the host; it has not been run on a bench radio.

This protects the root from someone who has only the NAND. It does not protect it from someone who has the radio:
see [security-model.md](security-model.md#limits).

### How it is proven

The host test `nvstorehost` runs the store against a model of the NAND chip and cuts the power at every chip
operation of a randomised workload, during compaction, on worn, bad and foreign blocks, on a corpus of real NAND
blocks and on fuzzed input; each of its injected faults must make it fail. `settingsstorehost` runs the real
settings units on the same model. On the bench radios, a whole-chip image taken after the store was in use matched
the backup everywhere outside the four blocks.

## Going back to stock

Flash the stock image for your model through the USB bootloader, as you flashed CICADA. The bootloader, codeplug and
calibration are as they were. Use the stock image that matches the radio: the D878UV and the UVII Plus images differ
only in the NAND size, and the wrong one fails at boot. See [../user/installing.md](../user/installing.md).
