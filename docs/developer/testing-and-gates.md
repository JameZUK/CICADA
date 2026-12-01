# Testing and gates

This page explains how CICADA checks itself: the gates that run on every build, how each gate is proven by
reintroducing the fault it exists to catch, the host tests, the parity build, and where hardware testing takes over.

> Hardware tests transmit. Run them only into a dummy load or attenuator: see [DISCLAIMER.md](../../DISCLAIMER.md),
> [legal-and-safety.md](../legal-and-safety.md) and [../bench/safety.md](../bench/safety.md).

## The rule behind it

**Nothing is true until a machine says so.** For every change, name the mechanical check that would catch it being
wrong, and run it. If no such check exists, add one, or say plainly that the change is unverified. And a check that
has never been seen to fail is an assumption: **a gate is proven by putting its fault back and watching it fire.**

## What runs on every build

`make -C firmware/monitor` will not link an image until all of these have passed:

| Kind | What it does | Examples |
|---|---|---|
| **Static gates** (`tools/check_*.py`, about ninety) | read the source as text and enforce one invariant each | one duration limit for the PA (`check_keydown_caps`); every key-down draws a fresh voice IV (`check_nonce_freshness`); nothing that waits on a device runs before USB (`check_boot_order`); the panel does no radio work and the radio loops no panel work (`check_panel_thread`); persistent flash pages never overlap code (`check_flash_map`); no radio serial or name in executable code (`check_radio_ids`); every console argument unambiguous between hex and decimal (`check_arg_notation`); no orphaned unit (`check_unit_wiring`) |
| **Stock-conformance gates** | compare a firmware table with the stock D878's values | the RF chip's init table (`check_rf_init`), the band tables, the data-burst format, the equaliser profiles |
| **Freshness gates** | regenerate a committed output and compare | the screenshots (`check_screens_fresh`), `COMMANDS.md`, `tools/MANIFEST.md`, the knob table |
| **Host tests** (`firmware/monitor/tests/`, about fifty) | compile real firmware units on the PC with the hardware stubbed, and run them | the menu, settings and channel store; the control-message transport, pairing, time sync, Radio Check and the range test; the hop plan and its wire format; burst-hopping clocks; the NAND store under power cuts |
| **crypto-core tests** | the voice and time-sync tests and their fault injections, again | see [crypto-core.md](crypto-core.md) |
| **Gate self-tests** (`gateselftests`) | every gate's own proof, below | |

After the link, four checks read the finished image: no floating-point instruction where none is allowed, the
declared census of TX and RX paths (a new key-down path that nobody declared fails, and so does a path that loses an
interlock it used to reach), the RAM-resident functions, and the placement of the real-time code.

### How they are wired

Every gate is an **order-only prerequisite** of `monitor.elf`:

```make
monitor.elf: $(SRC) $(INCDEPS) ... | knobscheck rfinitcheck ackcheck ... menuhost settingshost ...
```

Order-only (after the `|`) means each gate must pass before the link, without its timestamp forcing every object to
rebuild. A check that is not wired into `make` is not run, and a check that is not run rots; so a new gate is not
done until it is in that list. The post-link checks are prerequisites of `monitor.bin` instead, because they need
the linked image.

The gate run begins with a syntax-only compile of every translation unit, because the gates read source as text and
would otherwise pass on code that does not compile. It proves itself too: a deliberately broken snippet must be
refused, and a missing cross compiler is an error, not a pass.

Use `make -k` to see every failing gate in one pass (see [building.md](building.md#seeing-every-failure-at-once)).

## Fault injection: how a gate is proven

Every static gate carries a `--selftest`. The self-test:

1. reintroduces, in a scratch copy, the exact defect the gate exists to catch, and asserts the gate **fails**;
2. runs the gate on the unmodified tree and asserts it **passes**;
3. often runs *positive controls* as well: mutations that look similar but are correct, and must **not** fire —
   because a gate that flags correct code is the one that ends up switched off.

`make gateselftests` runs all of them, and it is itself a prerequisite of the build.

Host tests are proven the same way. A unit carries named fault defines (`-D<UNIT>_FAULT_<WHAT>`), each of which
reintroduces one defect; the Makefile rebuilds the host test with each define and requires it to fail. Some tests
apply `sed` mutants to a header instead. The build stops with one of two messages:

- `FAULT-INJECT FAILED: <name> passed <test>` — the test no longer detects its fault;
- `FAULT-INJECT BROKEN: <name> does not compile` — the mutant itself rotted.

A fault define that reaches a firmware image is named in the build stamp, and the About page and boot screen show
`FAULT`, so a mutant image can never pass as a normal one.

`tools/audit_gates.py` reports, for every gate, whether it has a self-test, whether that self-test passes today,
whether the gate is wired into `make`, and whether it passes on the tree. It is the list to read when you suspect a
gate has gone vacuous.

### Traps worth knowing

- **Tokens, not substrings.** A gate that asks "does this text contain `foo`" passes on a comment that mentions
  `foo`. Match the token in its syntactic place.
- **Test the hard case.** A gate tested only on its easy case is untested on the case that matters.
- **A test can pass through the wrong check.** Make the self-test assert *which* rule fired.
- **Missing wiring is invisible.** An orphan unit compiles cleanly on its own; a capability armed on one path of
  two looks exactly like a dead device. That is why the build fails on any unused function, and why
  `check_unit_wiring` exists.

## Shared tables have one source

A table used by more than one program — the baseband's acknowledgement codes, the capture legend, the bench's
radio roles — lives once (for example `tools/capture_legend.json`) and is read by every tool from there. Where the
firmware needs its own copy in C, that copy is a **gated mirror**: a gate fails the build if it drifts from the one
source.

## The golden wire

Two checks hold the baseband write path to a recorded golden copy:

- `wirehost` (in every build) runs the transmit arm on the host and compares the frames it would send with
  `tests/wirehost_expected.txt`, byte for byte. When a change is meant to alter them, re-record with
  `make wirehost-record`, read the diff, and commit it with the change.
- `make wirecheck BENCH=1` (needs both radios flashed with the build under test; like every target that reaches a
  radio, it refuses without `BENCH=1`) compares what the radios actually put on
  the bus — frame bytes, the per-unit calibration values and the timing between commands — with the golden
  recording. Timing is part of it because a change can alter the transmitter without changing a byte. Re-record
  (`make wirerecord BENCH=1`) only for a wire change that is intended and justified; re-recording to make a failing check pass
  blesses a regression into the baseline.

## The parity build

A change that should not alter the image at all — a comment rewrite, a file move — is proven by building both
revisions with a fixed stamp and `-DMON_PARITY` and comparing the images byte for byte. See
[building.md](building.md#5-the-parity-build--proving-a-change-moves-no-code).

## Continuous integration

The build is its own CI: a plain `make` runs every gate, host test and self-test. No hosted CI service is configured
in this repository. A CI job needs only `make`, `git`, a host `gcc` with the sanitizers, `arm-none-eabi-gcc` 12+,
`python3` and `zstd`, and runs:

```sh
make -C crypto-core
make -C firmware/monitor
```

## What the gates cannot do

Gates and host tests read source and run code on a PC. They cannot show what a radio does. A change that drives a
device — the baseband, the RF chip, the codec, the PA — also needs the hardware, and the hardware is the only path
that can refute the others: a clean build, clean source and green gates are routinely consistent with a radio that
does the wrong thing.

On the bench (see [../bench/harness.md](../bench/harness.md)) a device change is tested by provoking **both** the
case where it should fire and the case where it should not, with a control arm run first **and** last, at least
three times before a figure is quoted, and with the fault counters read before and after. See
[../bench/recipes.md](../bench/recipes.md).

When you report a change, say which of these ran: the build, a read of the diff as text, the gates, the hardware.
Silence about the hardware reads as though it passed.
