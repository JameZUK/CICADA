# Building CICADA

This page takes you from a fresh checkout to a firmware image you can flash: the toolchain, the two builds, the
gates that run with them, the packages for the radio's bootloader, and the parity build that proves a comment-only
change leaves the image byte-identical.

> Building is safe. **Flashing a radio and transmitting are not**: read [DISCLAIMER.md](../../DISCLAIMER.md) and
> [legal-and-safety.md](../legal-and-safety.md) first. Encryption and frequency hopping are prohibited or restricted
> on amateur bands, and every development transmission went into a dummy load, with the radios inside a shielded box.

## What you need

| Tool | Why | Notes |
|---|---|---|
| `make`, `git` | every build | the build stamp is read from git |
| host `gcc` 12 or newer (C11), with AddressSanitizer / UBSan and the C library headers | crypto-core and the host tests | GCC 12+ for `__FILE_NAME__`, which some host tests compile |
| **`arm-none-eabi-gcc` 16 or newer**, with newlib's headers | the firmware | **required:** the release was built and bench-tested with GCC 16.2, and the build refuses an older compiler. (Ubuntu 26.04's GCC 14.2 links the image too, with about 51 KB free, but its code is about 2.2 KB larger and has not been tested on a radio.) The firmware includes `<stdint.h>`-style headers but links no C library |
| `python3` with `numpy` and `Pillow` | the gates and host tools | numpy for one signal-level test, Pillow for the font renderer; a few optional checks also need `scipy`, say so and are skipped when it is absent |
| `zstd` | one host test reads a compressed test corpus | |
| `cmp` and `diff` (`diffutils`) | the gates | not in a bare Arch Linux image; the build refuses to start without them (`hostcmdcheck`) |
| `qemu-arm` (`qemu-user`) and OpenSSL 3.5 or newer | `mlkemkat`, the ML-KEM-1024 check | the ML-KEM code is Cortex-M4 assembly, so the build runs it under user-mode `qemu-arm` against NIST's test vectors and against OpenSSL's ML-KEM; the build refuses to start without either command (`hostcmdcheck`) |
| `openocd` + an ST-Link | only for SWD flashing | optional — the USB bootloader needs nothing but a cable |

Nothing else is required. crypto-core has no dependencies at all. On Arch Linux the whole list is one command — the
same one CI runs (`.github/workflows/build.yml`):

```sh
sudo pacman -S --needed make gcc git arm-none-eabi-gcc arm-none-eabi-binutils arm-none-eabi-newlib \
    python python-numpy python-pillow zstd diffutils qemu-user openssl
```

Where the distribution's `arm-none-eabi-gcc` is older than 16 (Debian and Ubuntu ship 14), build in a container
instead; from the top of the checkout:

```sh
docker run --rm -v "$PWD":/src -w /src archlinux:latest sh -c \
  'pacman -Syu --noconfirm --needed make gcc git arm-none-eabi-gcc arm-none-eabi-binutils arm-none-eabi-newlib \
     python python-numpy python-pillow zstd diffutils qemu-user openssl && git config --global --add safe.directory /src && \
   make -C crypto-core && make -C firmware/monitor'
```

## 1. Build and test the crypto core

```sh
make -C crypto-core
```

This compiles every primitive with the host compiler and runs every known-answer test, demo and fault injection.
It takes a few seconds and needs no radio. The same `.c` files compile into the firmware unchanged, so a primitive is
proven on the host before it reaches a radio. See [crypto-core.md](crypto-core.md).

## 2. Build the firmware

```sh
make -C firmware/monitor            # -> firmware/monitor/monitor.bin
```

The build runs every check in front of the image on every core of the machine (the Makefile sets `-j` to the core
count; on an 8-core host a full build takes about 13 minutes). `make -C firmware/monitor -j1` runs them one at a time,
which keeps one check's output in order while you debug it.

One build produces one image, `monitor.bin`, linked at the app base `0x08004000`. It runs on the AT-D878UV and the
AT-D878UVII Plus; the image tells them apart at run time (see [hardware.md](hardware.md)).

Before the linker runs, `make` builds every order-only prerequisite of `monitor.elf`: static gates, host test
programs and self-checks — roughly 160 of them. After the link, five more check the finished image (no
floating-point instructions where none are allowed, the declared TX/RX path census, RAM-resident functions, the
real-time code placement, the compressed console text). If any of them fails, there is no image. What the gates are and how each is proven is in
[testing-and-gates.md](testing-and-gates.md).

A few stock-conformance gates compare the firmware's tables with a stock D878 firmware image, which is not part of
this repository. Each gate's docstring (listed in `tools/MANIFEST.md`) names the image it reads.

The last lines of a successful build print the image size and the flash headroom:

```
flash: <size> / 487424 B = <n>%   free <bytes> B
```

The app region is 476 KB (`0x08004000`–`0x0807B000`). Watch the headroom line after any change that adds code or
strings.

### The console text is stored compressed

About 112 KB of the source's string literals are console text printed through `puts_()`. The image does not hold them
as written: `main.c` is first preprocessed (`gcc -E -DMON_ZTEXT`, into `firmware/monitor/.ztext/main.i`), then
`tools/ztext.py` rewrites every `puts_("...")` whose argument is a string literal, or a `?:` choosing between
literals, into `puts_z(<offset>)`, and prepends a dictionary-coded copy of the text (about 58 KB) and its symbol table
(10 KB); the image is compiled from that file, `.ztext/main.z.i`. `src/platform/ztext.h` is the decoder: it prints
the same bytes, one character at a time, as the literal it replaced. The source keeps plain literals, so grepping for
a message finds it, and every gate that reads literals from the source is unaffected. In all the image is about 49 KB
smaller.

`ztextcheck` runs after every link and proves the output is unchanged: every rewritten call is decoded on the host
by the firmware's own decoder and compared with its literal as the host compiler reads it, every string is decoded
out of the image's tables by a second, independent decoder, and `main.c` compiled through its unmodified preprocessed
text must give the same image, byte for byte, as `main.c` compiled directly. Its self-test plants a decoder fault, a
wrong code, a wrong expected literal and a changed image byte, and each must fail. Tools that look for a message in
the binary use `python3 tools/ztext.py has <elf> <bin> '<text>'` (or `dump <elf>` to list every string), because
the message is no longer there as plain bytes. Building the table takes about 12 seconds; a rebuild whose strings did
not change reuses it from `.ztext/main.zt.json` (the build stamp prints through a pointer, so it is not part of the
table and a new commit does not invalidate it).

### Seeing every failure at once

A full `make` stops at the first failing gate. To see them all in one pass, run the gates with `-k` first and the
full build after:

```sh
make -k -C firmware/monitor         # every gate runs; every failure is listed
make -C firmware/monitor            # then the real build
```

### The build stamp

The Makefile bakes the git short hash (with `*` appended when the tree has uncommitted changes) and a UTC timestamp
into the image. The console's `id` command and the About page print them.

**Commit, then build.** A `*` stamp means the source of that image was never captured and cannot be reproduced. The
stamp is a real build input (`.buildver`), so committing and running `make` relinks with the new hash even when no
source file changed. A build made with a fault-injection define (`-D<UNIT>_FAULT_<WHAT>`) names it in the stamp, and
the About page and boot screen show `FAULT`, so a mutant image cannot pass as a release.

### The baseband boot-loader blob

The baseband (SCT3258) is loaded at boot with a 2 KB first-stage loader. It is embedded in the image as
`firmware/monitor/src/radio/sct_blob.h`, which is committed, and an ordinary build uses that header: with no stock image
present, the rule `make src/radio/sct_blob.h` keeps it as it is. To regenerate it from the stock AT-D868UV V2.40
application image you obtained yourself (the blob is read from the address it occupies in that image):

```sh
rm firmware/monitor/src/radio/sct_blob.h
make -C firmware/monitor src/radio/sct_blob.h STOCK=/path/to/your/868_app_v240.bin
```

The generator is `firmware/monitor/tools/gen_sct_blob.py`. Where the blob comes from and the terms it is under are in
[THIRD-PARTY.md](../../THIRD-PARTY.md).

## 3. Host tests and checks you can run on their own

Every host test is also a build prerequisite, but each has its own target, which is quicker while you work on one
unit:

| Target | What it runs |
|---|---|
| `make -C firmware/monitor menuhost` | one host test (any `*host` target works the same way) |
| `make -C firmware/monitor frames` | the baseband keying frames, byte for byte |
| `make -C firmware/monitor screens` | re-renders `assets/screens/*.png` from the firmware's own drawing code |
| `make -C firmware/monitor gateselftests` | every gate's own fault-injection proof |
| `make -C firmware/monitor cmdmanifest` | regenerates `COMMANDS.md` from `cmd_help()` and the knob comments |
| `make -C firmware/monitor toolmanifest` | regenerates `tools/MANIFEST.md` from the tools' docstrings |
| `make -C firmware/monitor knobs` | regenerates the knob table after you add a static |

Some outputs are committed and checked for freshness on every build (the screenshots, the two manifests, the knob
table, the recorded wire golden). When one of them changes on purpose, regenerate it with its target, read the diff,
and commit it with the change.

## 4. Package and flash

Back up the radio's codeplug and calibration before the first flash (see
[flash-and-nand.md](flash-and-nand.md) and [../user/installing.md](../user/installing.md)). Flashing writes only the
MCU app region; it never touches the bootloader below `0x08004000`, the codeplug or the factory calibration.

The targets that reach past the checkout (`flash`, `flash-serial`, `wirecheck`, `wirerecord` and `bootcheck`, and
`flash` and `probe` in `firmware/blink`) run only when you ask for them on purpose, with `BENCH=1` on the command line
or in the environment. Without it they refuse before anything is built and say why, so a script that runs every
target never reaches a radio, a programmer, the bench lab or a container. A `flash-serial` dry run needs no opt-in.

| Way | Command | Needs |
|---|---|---|
| USB bootloader | `make -C firmware/monitor flash-serial PORT=/dev/ttyACM0 MODEL=D878UV HW=V100 BENCH=1` | the programming cable; the radio in its update mode |
| Dry run | `make -C firmware/monitor flash-serial PORT=--dry-run` | nothing — builds and checks the block stream only |
| `.spi` package | `make -C firmware/monitor spi MODEL=D878UV HW=V100` | produces `aesfh_monitor.spi` / `.CDI` / `.CDD` for a bootloader flasher |
| Self-flash over the console | `python3 firmware/tools/dfu_send.py /dev/ttyACM0 firmware/monitor/monitor.bin --install` | CICADA already running |
| SWD | `make -C firmware/monitor flash BENCH=1` | an ST-Link |

`MODEL` and `HW` must match what your radio's bootloader reports; the bootloader checks only that string, a 16-bit
sum per block and nothing else. `python3 firmware/tools/flash_serial.py --probe /dev/ttyACM0` reads what yours
reports without writing anything. The AT-D878UVII Plus we develop on reports the same `D878UV` / `V100` as an
AT-D878UV, so `MODEL=D878UV` flashes both. The tools are `firmware/tools/flash_serial.py`, `make_spi.py` and
`dfu_send.py`.

**Always confirm the flash took**: run `id` on the console (see [monitor-console.md](monitor-console.md)) and compare
the hash *and* the date with your build.

### The release image

```sh
git status --short                  # must print nothing: a release is refused on a dirty tree
make -C firmware/monitor release    # -> firmware/monitor/release/
```

`make release` builds the image that is published, with its bootloader packages, into `firmware/monitor/release/`
(git-ignored):

| File | What it is |
|---|---|
| `monitor.bin` | the release image, linked at `0x08004000` |
| `CICADA_D878UV.spi` / `.CDI` / `.CDD` | the bootloader package for the AT-D878UV (model `D878UV`, `V100`) |
| `CICADA_D878UVII_Plus.spi` / `.CDI` / `.CDD` | the package for the AT-D878UVII Plus (model `D878UV2`, `V100`, as in the vendor's own package) |
| `SHA256SUMS` | the SHA-256 of each of those files: check a download with `sha256sum -c SHA256SUMS` |

The release image is the ordinary build plus one flag, `-DCICADA_RELEASE`, which compiles out every console print of
seed or key material. Today that is one line: the session seed in the header of `dmr2 rxcap dump`. The capture, the
key slot and the IV are still dumped; whoever replays a capture offline supplies the seed themselves. The packages are
written by `firmware/tools/make_spi.py`, whose headers match the vendor's V4.00 packages of both models byte for byte.

What `make release` checks:

- it builds `monitor.bin` first, so every gate, host test and post-link check runs as for any build, and then runs the
  four post-link checks on the release image as well;
- the release image must not contain the seed print and the ordinary image must, so a flag that did not take fails;
- the two images must define the same symbols, all of the same size except the one function that held the print
  (`RELEASE_CHANGES` in the Makefile; a second release-only difference has to be added there on purpose);
- it refuses a dirty tree, a hand-set build stamp, a fault-injection build and `EXTRA` flags, so the image traces to
  one commit;
- everything is made in `release.tmp/` and becomes `release/` only when every check has passed.

The release ELF and map (`monitor-release.elf` / `.map`) stay beside `monitor.elf`: the ELF carries debug information
with the build machine's paths and is not a release file. `make clean` removes all of it.

## 5. The parity build — proving a change moves no code

Some changes should not change the image at all: rewriting comments, renaming a file, moving units into folders.
The parity build proves it.

Two things normally make an image depend on more than its code:

- **the stamp** (`BUILD_VER`, `BUILD_DATE`, `BUILD_EPOCH`, `BUILD_FAULTS`), which differs on every commit;
- **caller tags**: a handful of diagnostic call sites (the baseband send, the RF tune, the codec writer, the engine
  sequence, the mutex trace and two service descriptors) record the source line of their caller. A comment that adds
  a line moves every line below it.

The caller tags go through one macro, `MON_LINE`, which is `__LINE__` in every normal build and `0` when the image is
built with `-DMON_PARITY`. The file a tag records is the bare file name (`MON_FILE`), so moving a unit into another
folder cannot change it either.

To compare two revisions, build each one with a fixed stamp and the parity flag, and compare the images:

```sh
make -C firmware/monitor monitor.bin \
     BUILD_VER=parity BUILD_DATE=parity BUILD_EPOCH=0 EXTRA=-DMON_PARITY
sha256sum firmware/monitor/monitor.bin
```

Do that at both revisions (for example in two `git worktree` checkouts). Equal hashes mean the change is inert in the
image. A normal build (no `-DMON_PARITY`) of the same tree differs from the parity build, which is how you know the
flag took. Never flash a parity image: its diagnostic line numbers are all zero.

## Where to go next

- [repo-layout.md](repo-layout.md) — where each subsystem lives.
- [architecture.md](architecture.md) — how the pieces fit at run time.
- [testing-and-gates.md](testing-and-gates.md) — what the gates check and how each one is proven.
