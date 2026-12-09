# Bench recipes

This page says what each bench recipe measures, grouped by the question it answers. Every recipe runs through
`benchctl` (see [harness.md](harness.md)); `benchctl list` prints them, and each file's first docstring line is its
own one-line purpose.

> Recipes marked **TX** key a radio. Run them only into a dummy load or attenuator, and read [safety.md](safety.md),
> [DISCLAIMER.md](../../DISCLAIMER.md) and [legal-and-safety.md](../legal-and-safety.md) first.

## How to use a recipe as a measurement

A recipe's output is a measurement only when:

1. the build was **qualified** first (`qualify`), and the baseband version is checked (the harness does this);
2. the case was **proven to fire** — the transmitter keyed, the call was received — and, for a change that should
   *not* act in some case, that case was provoked too;
3. a **control** ran first and last;
4. it was repeated — **n ≥ 3** before a number is quoted — and the counters were read as differences;
5. it says which path it measured (the console, or the front-panel path an operator uses).

Measured figures in these docs carry their `n` and conditions for that reason. All of them were taken on a bench, two
radios a short distance apart inside a shielded box, into attenuators; none says anything about on-air range.

## Harness, set-up and recovery

| Recipe | What it does | |
|---|---|---|
| `selftest` | proves the harness's guarantees (lock, teardown, provenance, refusals) without keying | |
| `flash` | puts a build on a radio under the lock and proves it took (the stamp read back) | |
| `stockflash` | flashes a stock image to a radio held in its USB bootloader | |
| `provision` | sets both radios to a known DMR + encryption configuration that survives a reboot; imports or exports a channel list | |
| `con` | runs one console command and saves the complete reply as an artifact | |
| `bootstate` | reads what state a radio came up in: build, clock, links, faults, last transmission (read-only) | |
| `bootarm` | reboots bench radios n times together and classifies each boot's DMR arm from its HPI ring: receiver idle first, or an SCT restart after the AMBE load. `python3 bootarm.py --tally runs` (host only) tallies every `flash` run's boot check the same way, per build | |
| `rescue` | a patient probe for a radio that enumerates but does not answer; usually it was only undrained | |
| `sctrecover` | revives a baseband that has stopped answering (non-keying) | |
| `sctflash` | upgrades the baseband's own firmware image: `probe=1` first, then an explicit erase-and-write | |
| `usbrepresent` | proves the USB re-attach mechanism | |
| `pttdisable` | turns front-panel PTT keying off on both radios (a safety mitigation) | |
| `nandbackup` | a read-only whole-chip NAND backup, every chunk read twice; arms the settings store after it verifies | |
| `nandcli` | runs the user tool `firmware/tools/nandtool.py` (status, backup, arm, fonts) on a bench radio exactly as a user would | |
| `caldump` | dumps and diffs both radios' calibration (read-only) | |

## Does the build make working calls?

| Recipe | Measures | |
|---|---|---|
| `qualify` | three calls on the flashed build — run before measuring anything | TX |
| `dmr2rx` | one radio transmits, the other receives and decrypts, on the console path | TX |
| `uirx` | whether the **front-panel** receive path decrypts | TX |
| `bootrx` | whether a radio receives after a boot and nothing else | TX |
| `rearmrx`, `turnaround` | whether a radio hears the next over right after its own | TX |
| `txburst` | many short keys, each scored on its own: is the link intermittent? | TX |
| `e2evoice` | encrypted, hopping voice end to end with self-synchronising decryption | TX |
| `e2e_aesfh` | the whole chain in one run: pair over the air, then an encrypted hopping call, decrypted | TX |
| `walkie`, `walktrace` | puts both radios in hold-to-talk for keying by hand, and traces each over's audio gates | TX |
| `earsetup`, `eardebrief` | stages both radios for a by-ear test and reads them afterwards (the ear test itself is done with the USB cable unplugged) | |

## Streaming quality

| Recipe | Measures | |
|---|---|---|
| `vbert` | the streaming voice bit-error test: every sub-frame is a known function of its position and is scored at the receiver; encrypted and clear, fixed and hopping (slow or burst), both directions (or `dir=matrix`: every ordered pair of the bench's radios), with controls first and last; long overs, a mid-call interruption to test rejoin, timed presses near a dwell edge | TX |
| `txtransport` | whether the MCU → baseband → air → baseband → MCU path is one-to-one (nothing dropped, duplicated or reordered), and each burst's channel as an independent receiver saw it | TX |
| `txqual` | whether our transmitted bitstream is as clean as a stock radio's, judged by the same receiver | TX |
| `paircap` | an SDR and an independent DMR decoder: is each over real, decodable DMR? | TX |

## Hopping

| Recipe | Measures | |
|---|---|---|
| `fhrejoin` | a hopping receiver follows a hopping transmitter from cold | TX |
| `fhreboot` | it rejoins a running hop net across a reboot | TX |
| `retuneband` | whether a cross-band retune locks where a same-band one does (non-keying) | |
| `hopauto`, `hopidle`, `hopclear` | the clock-derived schedule on one radio; idle hopping and lock failures; read and clear the hop plan | |
| `calspan` | how wide one RF-chip calibration stays valid (non-keying) | |
| `chanfast` | rapid channel switching | |

## Control plane, pairing and time

| Recipe | Measures | |
|---|---|---|
| `ctlqual` | the authenticated control plane radio to radio: calls, the roster, time sync, Radio Check | TX |
| `ctlrx` | control-message reception on an actively listening radio | TX |
| `ctldump` | the control transport's counters on both radios (non-keying) | |
| `pairota` | pairing over the air: both roots equal, the plan converged, all of it surviving a reboot; optionally a wrong code or a cancel | TX |
| `joinota` | a radio joins an existing net: the master unchanged (key, role, term, plan version, IV counter), the joiner on the net's key at the master's next member index with its plan, the registry moved on, then voice both ways; with two radios the rx role re-joins under a new DMR ID and is put back afterwards, with three the third member joins and stays | TX |
| `ivlease` | the voice IV counter never re-issues a value across a reboot; `who=all` runs it on every member and checks every (sender, IV) is distinct across the net (the N-radio IV matrix) | TX |
| `ksprobe` | two members with an equal key slot and IV are keyed apart by their sender DMR ID: every member's key check value differs, and the control (all derive as one sender) is equal on all (`voice kcv`, keys nothing) | |
| `rtcskew` | the clock difference between the two radios, optionally corrected (non-keying) | |

## RF and the receiver

| Recipe | Measures | |
|---|---|---|
| `accept` | whether a radio never run before is fit to use: its factory record and calibration, the carrier near each band's edges and middle, its receiver against the reference radio on a common signal, then three calls each way | TX |
| `hrfsens` | both radios' receivers against one common source (an SDR replaying a real DMR call) | TX (the SDR) |
| `txcarrier` | the transmitter's carrier offset, on a spectrum analyser | TX |
| `sqmeasure`, `sqcal`, `sqlive`, `sqbisect` | squelch: the noise-floor sampling, its inputs under a real signal, and which receive step moves it | |
| `eyesweep`, `oracleeye` | the 4FSK eye, and a direct comparison with the stock reference radio's | TX |
| `txwatch`, `wdgrx` | the PLL is polled through a key on the shipped path; the PLL watchdog does not disturb the receiver | TX |

## The baseband and the wire

These capture exactly what goes over the MCU–baseband bus, for comparison with the stock firmware.

| Recipe | Captures | |
|---|---|---|
| `sctinit`, `sctquery`, `sctverify` | whether the boot-time baseband commands are accepted; the baseband's read path; which field a key-down has refused (non-keying where possible) | |
| `lcwire`, `svcwire` | the bus across a key-down, and while the background receive service runs | TX |
| `montx`, `stocktx` | our key-down and the stock firmware's own, in the same record format, for a like-for-like diff | TX |
| `oraclecap`, `smscap`, `chancap` | what our transmitter puts on the air as the stock reference radio receives it; a stock data call; stock channel changes and key-ups | TX |
| `codecack`, `fsmstuck`, `poison`, `rfarrive` | narrow investigation instruments for specific receive-path questions | TX |

## Safety proofs

| Recipe | Proves | |
|---|---|---|
| `painterlock` | fires the PA runaway interlock on purpose and checks it switches the PA off | TX |
| `wdtproof` | the independent watchdog actually resets a wedged radio | |
| `slotgateproof` | the TDMA slot gate's interrupt works, in software, with the PA off | |

`sctensure` is kept only as a record of why that approach is invalid; do not run it.

## Shared code

`recipes/_common.py` holds the call primitive every call-making recipe uses (it carries the receive and transmit
preparation a minimal loop would skip), and `recipes/_chanconf.py` the one reader and writer of the console's
channel format. Use them rather than re-implementing either.
