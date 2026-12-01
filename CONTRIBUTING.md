# Contributing to CICADA

This page is how CICADA is built and changed: the safety rules, the checks to run before a pull request, and the
engineering method behind both. Source comments cite its rules by ID (`R-B1`, `R-P2`, …), and every ID is defined in
the [rule index](#the-rule-index) at the end.

The method exists because this firmware drives a transmitter and a cipher, and most of its failures look like
something else: a broken receiver looks like an unkeyed transmitter, a rejected write looks like a wrong theory, a
stale counter looks like a result. Each rule below is there to tell those apart cheaply. The ceremony scales with what
a change can break (see [the work loop](#3-the-work-loop)); a typo fix does not need a bench.

## Safety first

These rules come before everything else in this file, and nothing below overrides them.

- **Never erase or write below `0x08004000`.** The radio's bootloader lives at `0x08000000`–`0x08003FFF` and is the
  serial-recovery path. The firmware, the flashing tools and the Makefile write only the application region from
  `0x08004000` up.
- **Back up before you flash.** Each radio's codeplug and factory calibration are on its NAND and are irreplaceable;
  CICADA never writes the calibration, but take a copy anyway (see [getting started](docs/user/getting-started.md)).
- **Transmit only into a dummy load or an attenuator**, or on a band and in a mode your own licence permits.
  Encrypted and frequency-hopping emissions are prohibited or restricted on amateur bands; read the
  [disclaimer](DISCLAIMER.md) and [legal and safety](docs/legal-and-safety.md).
- **The PA is proven off, never assumed off.** The bench harness proves it at the end of every run, and
  `benchctl safe` is the stop button (see [bench safety](docs/bench/safety.md)). The firmware's PA runaway interlock is
  the constant `MP_PA_INTERLOCK_S` (`R-B2`): quote the constant, never a number.
- **Drive safety-critical pins only through the HAL helpers** in `firmware/monitor/src/platform/mon.h` (PTT, PA, the
  antenna switch, the audio amplifier, USB soft-connect). A raw write to the wrong one can key the PA or drop the USB
  console.
- **No audio into or out of a radio on the USB cable.** The cable shares the radio's accessory connector with the
  microphone and speaker, so nothing can be played into a cabled radio or recorded from it. Answer audio questions with
  the firmware's own instruments (the vocoder's frames, the baseband wire tape, codec register reads, an independent
  receiver); a listening test is done by ear with the cable unplugged.
- **Nothing that can flash a radio or key its transmitter runs unattended** (`R-B3`).

## Before you open a pull request

1. **Commit, then build** (`R-D1`). The build bakes the git hash into the image (the console's `id` prints it), and a
   build from an uncommitted tree carries a `*` that traces to no commit. Commit first, build second; never flash a
   `*` build.
2. **Run the crypto tests** if you touched `crypto-core/`:
   ```sh
   make -C crypto-core
   ```
3. **Run every gate at once, then the real build.** The firmware's Makefile runs well over a hundred checks (static
   checks, host tests of the parsers and state machines, the screen renderer, the gates' own fault injections) before
   it will link. `make -k` shows every failing check in one pass instead of stopping at the first:
   ```sh
   make -k -C firmware/monitor     # every gate, keep going past failures
   make -C firmware/monitor        # then the normal build: must finish with monitor.bin
   ```
   A few gates compare our hardware tables with the stock D878 firmware image, which is not in this repository;
   [testing and gates](docs/developer/testing-and-gates.md) explains what those gates need.
4. **If you changed what the screen draws**, regenerate the screenshots and commit them with the change
   (`make -C firmware/monitor screens`); `screenscheck` fails a build whose pictures are stale.
5. **If you changed a document or a docstring**, the documentation gates run in the same build: `readmecheck`,
   `toolmanifestcheck`, `cmdmanifestcheck` and `rulescheck`.
6. **Open a pull request** that says, in its description:
   - the change class (D, T, F, H or M, [below](#3-the-work-loop)) and the evidence that class requires;
   - which of the four paths ran (build, source read as text, gates, hardware), and **which did not** (`R-P1`);
   - for a hardware change, the bench result in the standard form (`R-M8`), with its `n` and its control.
7. **Check what you are about to publish** (`R-D7`): no keys or seeds, no capture dumps, no names or serial numbers of
   real radios, no vendor or licence-restricted material.

Write the commit message to say **why** the change was made and how it was proven; the diff already says what.

## How the project works

### 1. Precedence

When two rules point different ways, the higher one wins:

1. **Safety and legality** — the section above. Never overridden.
2. **An explicit instruction from the maintainers** on the issue or pull request at hand.
3. **The rules in this file.** Where two conflict, the one changed more recently wins.
4. **The developer documentation** (`docs/developer/`).
5. **The convention of the file you are editing.**

Resolve a conflict **in this file, in the same pull request**, saying which rule lost. A conflict that is routed around
silently is rediscovered, at full price, by the next person.

### 2. The principles

Every rule is an instance of one of eight principles. When a situation has no rule, apply the principle; a new rule
says which principle it serves.

- **P0 Safety and bench control.** Nothing touches a radio except through the bench harness. The PA is proven off,
  not assumed off. Limits come from the firmware constant, never from a number in prose.
- **P1 One source of truth.** Every table, constant, identity and capability has one implementation; every other copy
  is a gated mirror or a defect. A second implementation is worse than none, because only one of them is the one you
  measure.
- **P2 Nothing is true until a machine says so.** Name the mechanical check that would catch the change being wrong,
  and run it; if none exists, add one or say plainly that the change is unverified. A gate that has never rejected
  anything is a comment.
- **P3 Independent paths, and a control.** Validate down paths that can disagree. A second path that reads the same
  source as the first is not a second path. The control arm is part of the experiment.
- **P4 Measurement hygiene.** A number without provenance, a baseline, an `n` and a qualified build is not a result.
  Report deltas, not totals, and say which path produced the number.
- **P5 No guessing: the D878 is the spec.** Work out the stock firmware's mechanism and its purpose, then use its
  value. Deviate only deliberately, against the four bars of `R-R2`. Never route around a protocol (`R-R6`). The fault
  is in our code (`R-P5`).
- **P6 The operator's path is the product.** What must work is the front panel, the menus and what the radio does at
  boot. The console is the development surface. A capability is finished when the button runs it.
- **P7 Write it where it will be found.** Commit every compile. Each kind of knowledge has one home
  ([section 5](#5-where-knowledge-goes)). Correct a wrong claim where it was made.

### 3. The work loop

Classify the change, then spend the evidence it needs. Say in the pull request which class you applied.

| Class | What it is | Required evidence |
|---|---|---|
| **D — documentation** | `README.md`, `docs/`, comments, this file | Pass 2 (read the diff as text) and the documentation gates. No bench. |
| **T — tool** | `tools/`, `bench/`, a gate | Passes 1–4, paths B and C, the tool's own `--selftest`, **and a fault injection that proves it fails on the bad input** (`R-C3`, `R-C5`). |
| **F — firmware, no device I/O** | UI, parsing, reporting, counters | Passes 1–4 to a fixpoint, paths A, B and C, every gate touching the changed code. A bench run only to confirm it is inert. |
| **H — firmware that drives a device** | the baseband, the RF chip, the codec, the PA | Everything in F, **plus path D on hardware, provoking both the firing and the non-firing case**, device acknowledgements and `devfail` checked, a control arm, and **n ≥ 3** before any number is quoted. |
| **M — a measurement or a claim** | a number that will be reported | Qualify the build first (`R-M3`), baseline the counters and report deltas (`R-M1`), state `n` and the path, and run the control last as well as first (`R-P3`). |

**The four passes** (`R-P2`). Each is re-run until it finds nothing; a later pass that finds something makes the
earlier ones stale. Record how many runs each took.

1. **Before writing:** does this already exist, and what is the nearest sibling's convention?
2. **After writing:** re-read the diff as text, not as intent. Check every consumer of what you changed, every unit,
   every span.
3. **Before calling it done:** name the mechanical check that would catch this being wrong. Run it, add it, or say it
   is unverified.
4. **No temporary fixes:** the fix is permanent, consistent with the file, fixes the cause at its own level, and gets
   pass 3 itself. If a permanent fix is out of scope, say so and leave it unfixed.

**The four paths** (`R-P1`). None substitutes for another, and only D can refute A to C:

- **A** the build — it compiles and links, and the size change is explicable;
- **B** the source read as text;
- **C** the gates, and each gate's own selftest;
- **D** hardware, provoking both cases.

**Foundation up** (`R-P4`). Prove each layer with a ground-truth test before trusting the one above it. When bugs sit
at more than one layer, fix the lowest broken layer first: a broken lower layer poisons every measurement above it.

**Cheapest instrument first.** Reading the source and running the gates cost nothing, a host test costs seconds, a bench
cycle costs a flash and minutes of hardware. Exhaust the cheap instruments before spending a bench cycle on a
hypothesis.

### 4. The stop rule

Count refuted hypotheses, per defect:

- **One refuted** is normal. Try the next hypothesis.
- **Two refuted** means you are guessing. **Change the instrument class**, not the hypothesis: from the source to a
  wire capture, from counters to raw bytes, from inference to direct observation.
- **Three refuted: stop.** Write down what is known, as a bounded statement, and ask in the issue. Do not run a fourth
  experiment.

The same applies to the passes: if a pass finds a new issue every time it runs, stop and reconsider the change rather
than patching it again.

### 5. Where knowledge goes

Each kind of knowledge has one home, so the next person finds it.

| What you learned | Where it goes | Checked by |
|---|---|---|
| How the hardware or the stock firmware works, or a finding that answers questions you did not ask | a page in `docs/developer/`, linked from [docs/index.md](docs/index.md) (`R-D2`) | review |
| What a tool, recipe, command or knob is for | its docstring, `cmd_help()`, or the knob's declaration comment (`R-D3`) | `toolmanifestcheck`, `cmdmanifestcheck` |
| What the radio can now do | `README.md`, as a capability with its `n` (`R-D4`), and the user guide | `readmecheck` |
| What is open, broken or planned | an issue (`R-D5`) | review |
| Why a change was made | the commit message (`R-D1`) | `stampcheck` |
| An invariant that must not regress | a gate, with its fault injection (`R-C3`) | `gateselftests` |
| What a release contains | [CHANGELOG.md](CHANGELOG.md) | review |
| A claim that turned out wrong | corrected where it was made, and said so in the commit (`R-D6`) | review |

## The rule index

Every rule has a stable ID: `R-`, the principle's letter, a number. Cite the ID in comments, commit messages and pull
requests. "Enforced by" names the build gate (a `make` target in `firmware/monitor/Makefile`) or the harness that
checks the rule; *judgement* means no machine can.

### P0 — Safety and bench control

| ID | Rule | Enforced by | Why |
|---|---|---|---|
| `R-B1` | **Every bench action goes through the bench harness** (`bench/benchctl.py`), as a versioned recipe. Never an ad-hoc loop, a shell one-liner or a one-off driver, however small the test. A result without the harness's provenance is invalid. | the harness and its selftest | The harness gives one owner per radio, kills a run's whole process group, proves the PA off at teardown and refuses to score a call it cannot prove; a hand-rolled script loses all of that, and an orphaned child can leave a radio transmitting. |
| `R-B2` | **One duration limit.** `MP_PA_INTERLOCK_S` in `monparse.h` is the PA runaway interlock and the only hard key-down limit: `rf keydown` defaults to it, the transmit timer ships off, and receive has no limit. Quote the constant, never a number. The value you pass is the hold loop, not the PA-on time; read `hw txlast`. | `keydowncheck` | Several limits on different clocks end a requested key-down early and silently. The interlock is also a cryptographic bound: the voice superframe counter would wrap on a much longer over and repeat the keystream. |
| `R-B3` | **Nothing that can edit and flash firmware, or key a transmitter, runs unattended**: no background job, scheduled task or automated agent with that reach. | judgement | Unattended, a process can flash a radio or key it with nobody watching the load. |
| `R-B4` | **Watch a bench run through its log file only**, with one bounded waiter. Stopping a run stops its waiters in the same step. | the harness selftest | Opening a radio's serial port to check progress can corrupt the transfer being checked; unbounded pollers pile up, exhaust the host and can start duplicate runs. |
| `R-B5` | **On the bench, every transmission (plain, encrypted or hopping) goes into the bench's dummy loads or attenuators**, which stay in place for the whole session; and **a run is a measurement only when the harness shows the transmitter actually keyed.** | harness provenance | An unkeyed window and a dead receiver produce identical results. |
| `R-B6` | **The baseband must report firmware `V2.01.07BA` before any measurement.** | `benchlib.require_sct()` | Older baseband firmware lacks reports the receive path depends on, so results taken on it are not comparable. |
| `R-B7` | **A radio that looks dead is usually just undrained**: run the harness's `rescue` recipe before any power-cycle. | judgement | A console blocked on a host that is not reading recovers once drained, and the retained-RAM fault record that explains the stall is lost at power-off. |
| `R-B8` | **Boot never waits on a device before USB is up.** | `bootordercheck` | The USB console is the recovery path; a boot that blocks on a device takes it away. |

### P1 — One source of truth

| ID | Rule | Enforced by | Why |
|---|---|---|---|
| `R-S1` | **Shared tables live once**, in `tools/capture_legend.json`, read through `iocap_names.py`. A firmware copy is a gated mirror. When new analysis explains a field, register or code, add it to the legend in the same change. | `ackcheck`, `rfinitcheck`, `bandcheck` | A table with several copies fails at the copy nobody remembered to update. |
| `R-S2` | **No verbatim capture replay.** Every device command sequence is a table whose every entry is decoded: proven (from a datasheet or the stock firmware), inferred (and said so), or unknown (with an open issue). Do not delete apparent repeats until they are explained. | `capturecheck`, `rxaudiocheck` | A replayed blob cannot be reasoned about, and it silently carries the band and the unit it was captured on. |
| `R-S3` | **No hardcoded radio names or IDs in executable code.** Which radio code talks to is configuration, resolved through `benchlib.tx_id()`, `rx_id()` and `ref_id()` and the bench's site file. | `radioidcheck` | A stale literal surfaces as "radio not connected", which reads as a hardware fault. |
| `R-S4` | **No knobs** (runtime switches between two ways of doing one thing). Change the one implementation in place, commit, and compare with git. A runtime switch may exist only as instrumentation removed in the same piece of work; one that survives into a shipped mechanism is the defect. | `knobscheck`, `knobconsumercheck` | Every switch doubles the configurations, and only one of them is the one being measured. |
| `R-S5` | **Reuse before build.** Before adding a tool, recipe, command or gate, extend an existing one that serves, or nearly serves, the purpose. | judgement | Every duplicate is another thing to find, document, gate and keep in step. |

### P2 — Nothing is true until a machine says so

| ID | Rule | Enforced by | Why |
|---|---|---|---|
| `R-C1` | **Validate every external-device command** by reading its success response. The response codes live in the legend, and a nonzero code is not automatically a failure. | `ackcheck`, `ackbudgetcheck` | A command that was sent is not a command that worked. |
| `R-C2` | **Every write is checked at the chokepoint, and every failure is recorded** (`devfail_note()`: a counter, a ring of recent failures, the `devfail` command, an on-screen warning). A measurement taken while `devfail` is non-zero is suspect: say so. | `faultcheck` | Otherwise a rejected write, an overwritten write and a wrong theory look the same, and each needs a different next step. |
| `R-C3` | **A gate is proven by reintroducing the fault it exists to catch.** Its selftest runs in the build. | `gateselftests` | A gate that has never rejected anything may not work at all; proving gates this way is how broken ones are found. |
| `R-C4` | **A check that is not wired into `make` rots.** Make it an order-only prerequisite of the build. | the Makefile | A check nobody runs stops matching the code without anyone noticing. |
| `R-C5` | **Gates fail open, and quietly.** Match tokens, not substrings; test the hard case, not only the easy one; and make sure a test passes through the check you meant. | `gateselftests` | A substring standing in for a token hides violations while the gate prints PASS. |
| `R-C6` | **Missing wiring is invisible.** Treat the compiler's unused-symbol list as a lost-wiring detector; a unit left out of the image still compiles and passes its host tests; a capability armed on one path of two looks exactly like a dead device. | `unitwiringcheck`, `undefcheck`, `danglingcheck` | Finished code that nothing calls fails without an error. |

### P3 — Independent paths, and a control

| ID | Rule | Enforced by | Why |
|---|---|---|---|
| `R-P1` | **Validate down four paths**: A the build, B the source read as text, C the gates and their selftests, D hardware, provoking both cases. State which ran, and say when one did not. | judgement | Only hardware can refute the others, A to C passing is routinely consistent with D failing, and silence about D reads as though it passed. |
| `R-P2` | **Four passes, each to a fixpoint** (before writing, after writing, before calling it done, no temporary fixes). A fix is new code and gets the same scrutiny. | judgement | A pass that found something has said nothing yet about the code you just wrote. |
| `R-P3` | **Run the control last as well as first.** | recipe shape | A control that also fails is the only thing that exposes contamination from the order of the runs. |
| `R-P4` | **Work and validate foundation up**: prove each layer before trusting the one above, and when bugs sit at several layers, fix the lowest first. | judgement | A defect low in the stack poisons every layer over it, and every measurement of them. |
| `R-P5` | **The fault is in our code.** Debug by elimination against the stock firmware. "It is internal to the chip" and "the hardware cannot" are not explanations; the chip does what it is told. Three differences from stock are deliberate: the time-rotating key, the hop schedule, and our counter-mode cipher where stock uses output-feedback mode, re-seeded every superframe. Name them before hunting for a fourth. | judgement | The stock firmware works on the same hardware, so a difference in behaviour is a difference in what we told the hardware to do. |
| `R-P6` | **Validate the mechanism, not the aggregate**: the raw bytes and counters must behave as the analysis predicts. Revert a change when the capture does not support its hypothesis. | judgement | "The number moved" can be an instrument artefact. |

### P4 — Measurement hygiene

| ID | Rule | Enforced by | Why |
|---|---|---|---|
| `R-M1` | **Counters count since boot: baseline them and report deltas.** | `counterreadercheck` | A previous run's totals still in a counter look like a new result. |
| `R-M2` | **Measure once.** If a helper already waits or drains, do not wait or drain again. | judgement | A second wait measures the first one, not the device. |
| `R-M3` | **Qualify the build before measuring** (the harness's `qualify` recipe), **and never reach a verdict on n = 1.** | the `qualify` recipe | Single runs on a radio link can point in opposite directions. |
| `R-M4` | **Compare the same window, and read the raw capture.** | judgement | Two captures of different lengths differ in span, not in behaviour. |
| `R-M5` | **Check the notation: hex or decimal.** Monitor arguments are hex by default (`d150` means decimal 150), and some commands take decimal; check the parser for each argument. Choose test values whose two readings differ. Every printed PA level (APC) carries both bases, as `0x44 (68)`. | `notationcheck` | A number read in the wrong base addresses the wrong register, silently. |
| `R-M6` | **Everything in UTC**, converted once, at display. | judgement | Mixed time zones misalign logs from different machines. |
| `R-M7` | **Double-check every conclusion before reporting it.** Treat a delegated or automated analysis as a lead, not a finding, until you have checked it yourself. | judgement | A confident wrong conclusion costs more than an open question. |
| `R-M8` | **Report every test result in one standard form**: what ran (run k of n, the arm, the build); its numbers per direction and per radio; proof the case under test fired, or that the control stayed quiet; the fault deltas; the running comparison against the control, with its `n`, marked preliminary until the series is complete; and, for a series, the next and final result times in UTC from its measured cycle time. | judgement | A result that stands on its own saves the reader asking for the missing half. |

### P5 — No guessing: the D878 is the spec

| ID | Rule | Enforced by | Why |
|---|---|---|---|
| `R-R1` | **Never guess: find the stock firmware's value and use it.** No derived multipliers, no tuning by trial and error. The methods are software-only: datasheets, analysis of the stock firmware for interoperability, and bus captures. | `rfinitcheck`, `bandcheck` | Computed values have overdriven the hardware where the stock value worked at once. |
| `R-R2` | **Stock is the baseline, not the ceiling.** A deliberate deviation needs all four: the stock mechanism understood and its purpose stated; a reason ours is better; a bench measurement with a control; a recorded way back. | judgement | Byte-identical to a capture is not understanding, and a change without the four bars is still a guess. |
| `R-R3` | **The D878 firmware is the spec for every value, order and timing.** The 868 firmware may be read to locate a mechanism and cited only for the baseband layer, and you say so when you do. | `bandcheck`, `rfinitcheck` | The 868 has no AES and its own RF tables; an 868 value in an 878 is simply wrong. |
| `R-R4` | **Never call stock code dead or unused because nothing seems to call it.** The stock firmware dispatches through jump tables and computed calls. | judgement | No references in an analysis means a gap in the analysis. |
| `R-R5` | **The stock firmware produces audio on the same hardware, so when something does not work, the bug is in our code.** For encrypted voice, see the deliberate differences in `R-P5`. | judgement | "The hardware cannot" has not once been the answer. |
| `R-R6` | **No workarounds.** Never route around a broken or unimplemented protocol: implement it as the stock firmware and the DMR standard do. (A deliberate deviation that passes `R-R2`'s four bars is not a workaround.) | judgement | "Tolerate the lost blocks" hides a defect behind a policy. |
| `R-R7` | **The fast path everywhere, as stock does.** Mode changes, overs, re-arms and keys use the warm path that keeps the baseband's channel setup. The full cold entry runs only where the baseband genuinely lost its state (boot, a reset, a real mode change), and the caller says why. Watch `g_rearm_full`, `svc-reenter` and `last-arm-steps`. | judgement, and the re-arm counters | An unneeded cold entry leaves the radio deaf for seconds, and padding a timeout to cover it is a workaround. |

### P6 — The operator's path is the product

| ID | Rule | Enforced by | Why |
|---|---|---|---|
| `R-U1` | **The UI and the console must not diverge.** One implementation, called by both; only policy (hold times, printing, screen ownership) lives with the caller. The console may expose more; it may not do the same thing differently. Name the one function and list its callers. | `uiparitycheck` | A capability reached only through a console command can be measured working while the button never runs it. |
| `R-U2` | **Commands flow from the GUI to the radio, status from the radio to the GUI.** The radio owns the bus and publishes its state; the GUI reads it and never takes the bus. PTT is a caller, never part of receive or transmit. | `panelownercheck` | Two owners of one bus interleave their transactions. |
| `R-U3` | **Radio loops do radio work only.** No painting, menu, console output or storage write inside a loop that drives the baseband, the RF chip or the PA; the GUI paints on its own thread, from published state. | `panelthreadcheck` | A slow screen redraw inside the transmit loop stalls the voice-frame relay and loses calls. |

### P7 — Write it where it will be found

| ID | Rule | Enforced by | Why |
|---|---|---|---|
| `R-D1` | **Commit every compile**: commit, then build, so the image's stamp is a clean hash traceable to one commit. Never flash a dirty build. | `stampcheck` | A binary whose source was never committed cannot be reproduced or bisected. |
| `R-D2` | **A finding that answers questions you did not ask is written up in `docs/developer/` before you move on**: the method, the dead ends, the provenance and anything it overturned. | judgement | Knowledge that lives only in one session is re-derived at full price. |
| `R-D3` | **Every new tool, test, recipe, console command and knob says what it is for**: the first line of its docstring, its `cmd_help()` entry, or the knob's declaration comment. | `toolmanifestcheck`, `cmdmanifestcheck` | A tool whose purpose has to be reconstructed survives every clean-up by default, and a command missing from `help` is undiscoverable. |
| `R-D4` | **The README is the front door, and a capability document.** Update it in the same change as the capability, with measured numbers and their `n`, and update its `status-reviewed` stamp when you re-read it against reality. Defects belong in issues. | `readmecheck` | A front page that falls behind describes a different project. |
| `R-D5` | **Project state is written where the next person will look**: issues for what is open, `docs/` for what is known, the changelog for what shipped. Check them before re-deriving something, and update them when a finding changes. | judgement | State held in one person's head is lost with it. |
| `R-D6` | **Report honestly.** Unverified is said as unverified, n = 1 as n = 1, asserted as asserted. Correct a wrong claim where it was made. | judgement | A wrong "we ruled that out" costs more than an open question. |
| `R-D7` | **Publish through a pull request once a change is validated**: its gates passed and, for a hardware change, its bench evidence is in the description. Before you push, check what would go with it — no keys or seeds, no capture dumps, no names or serials of real radios, no vendor or licence-restricted material — by file names and counts, not by printing their contents. | judgement | Unpublished work has one copy; a published secret cannot be recalled. |

## Licence of contributions

CICADA is published under the [Apache License 2.0](LICENSE). By opening a pull request you agree that your contribution
is licensed under the same terms (section 5 of the licence). Do not contribute vendor code, decompiled vendor firmware or
material you do not have the right to publish; [THIRD-PARTY.md](THIRD-PARTY.md) lists what the repository already
carries under other terms.
