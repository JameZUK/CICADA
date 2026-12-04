# The bench harness

This page explains `benchctl`, the one program that drives the bench: what it guarantees, how to run and watch a
recipe, the site file that describes your bench, and how to write a recipe.

> The bench transmits. Read [safety.md](safety.md), [DISCLAIMER.md](../../DISCLAIMER.md) and
> [legal-and-safety.md](../legal-and-safety.md) first. Every transmission goes into a dummy load or an attenuator, with the radios inside a shielded box.

## The rule

**Every bench action goes through `benchctl`** — never an ad-hoc loop, a one-off script, or a command typed at a
radio's serial port while a run is going, however small the test. `benchctl` holds the guarantees below; a script
that goes around it holds none of them, and a result produced without its record is not a result.

## What it guarantees

| Guarantee | How | Prevents |
|---|---|---|
| **Exclusive** | a kernel `flock`, released when the holder dies | two harnesses driving the same radios, misread as a hung receiver |
| **No orphans** | every child in its own process group, killed as a group | a killed wrapper leaving a child keying the PA unattended |
| **Always PA-safe** | the teardown runs in `finally` and in the signal handlers, and **proves** the PA is off (see [safety.md](safety.md)) | assuming the PA was off instead of reading it |
| **Never hangs** | every command has a timeout that kills its group | one wedged command stalling a run indefinitely |
| **No shell quoting** | argument lists only; recipes are files in git | a quoted command silently arriving changed |
| **Provenance or INVALID** | a result is recorded only with proof the case happened (for example, that the transmitter actually keyed) | scoring calls that never happened; an unkeyed window and a dead receiver look identical |
| **Immutable artifacts** | every run writes to its own new directory, append-only | a cleanup deleting the capture the next experiment needed |
| **Preflight or refuse** | radios present, a build stamp on each, the baseband version checked, no two radios on one DMR ID | measuring against an absent radio or the wrong build |

The baseband must read **V2.01.07BA** before any measurement: some receive behaviour depends on it.

## Running a recipe

```sh
python3 bench/benchctl.py list                         # every recipe
python3 bench/benchctl.py run selftest                 # prove the harness, without keying
python3 bench/benchctl.py run qualify                  # does the flashed build make working calls?
python3 bench/benchctl.py run <recipe> key=value ...   # recipe arguments are key=value
python3 bench/benchctl.py start <recipe> ...           # the same run, detached; prints its run directory
python3 bench/benchctl.py watch [--wait N]             # is the newest run done, and what did it say?
python3 bench/benchctl.py status                       # the lock holder and each radio's PA state
python3 bench/benchctl.py stop                         # end the run in progress, through its teardown
python3 bench/benchctl.py safe                         # the panic button: force every radio's PA off
```

Exit codes: `0` ok · `1` the recipe failed · `2` signalled · `3` refused, the bench is busy · `4` the teardown could
not prove the PA is off.

`start` moves the waiting to the bench host: the run survives the session that launched it, and it is the same run as
`run` — the same lock, teardown and checks.

### Watching a run

- **Read the run's `run.log`, and nothing else.** A file read touches no serial port. Opening a radio's port during a
  run — including by polling `status` — can corrupt the transfer the run is making.
- **One waiter, bounded.** Use `watch --wait N`, or one loop with a time limit. Waiters that pile up can exhaust the
  bench host's SSH sessions; a waiter left behind can start a duplicate run. Stopping a run stops its waiter.

### Before a series

- **Deploy first, then run.** Push the recipes and libraries to the bench host and verify them (`bench/deploy.sh`
  copies them and checks each file's hash), and never edit a script while a run is using it.
- **Qualify the build** (`qualify`) before measuring anything, and never draw a conclusion from one run.
- **Read the counters before and after**: the firmware's counters are since boot, so report differences.
- **Run the control first and last.** A control that fails at the end exposes contamination from the runs in between.

## The site file

Nothing about a particular bench — radio identities, the shared root seed, host names, instrument calibrations — is
written in code. A **site file** describes one bench, and `tools/benchlib.py` is its only reader.

**Make one:** copy `bench/site.example.json` to `bench/site.json` (git-ignored) and replace every value. The example
shows every key with fake values, and its `_comment` keys explain each one (any key that starts with `_` is a comment).

| Key | What it holds |
|---|---|
| `lab.host` | the SSH name of the bench host, the machine the radios are plugged into |
| `lab.dir` | the directory on the bench host the harness is installed in and runs from; its `runs/`, `radios.json` and `radio_ports.json` live there |
| `seed` | the 32-byte root seed the bench radios share, as 64 hex digits (spaces allowed). The example's placeholder (32 zero bytes) must be replaced with your own random bytes: `python3 -c 'import secrets; print(secrets.token_hex(32))'`. `benchctl run provision` writes it to both radios of a pair |
| `radios` | friendly name → USB serial. The serial is the unique ID in the radio's USB serial name (`/dev/serial/by-id/…_<serial>-if00`, 8 lower-case hex digits), which does not change when the port number does. A name is `R-` and four letters or digits, by convention the serial's last four (`R-1A2B`) |
| `members` | the bench's radios that run the monitor, in order, at least two: `members[0]` is the `tx` role and `members[1]` the `rx` role. Each entry names its radio (`"radio"`, by serial or name) and may carry that radio's own `dmr_id`, `gain`, `link_apc` and `link_apc_spans` (the same values as the tables below, given in one place or the other, never both) and `remote` (`{"host": …, "dev": …}`: the radio is plugged into another host). Without a `members` list the members are `roles.tx` and `roles.rx` |
| `roles` | the default radio for each part, by serial or name: `tx` keys, `rx` listens, `ref` (optional) is a radio running stock firmware for comparison, never a member. With a `members` list, `tx` and `rx` may be left out; if given they must name `members[0]` and `members[1]` |
| `gain` | serial → `[LNA, VGA]`: the SDR receiver's gains that put that radio's transmission inside the capture's amplitude band at its place on your bench. A radio not listed uses the bench default |
| `link_apc` | the transmit level (a raw PA drive in hex, written with its base: `"0x2c"`) at which the receiver is neither starved nor overloaded: `levels` per transmitting radio, measured on the channel `khz` and trusted within `tol_khz` of it; `spans` adds a level measured clean on a frequency range (a hop plan). A link-level run on frequencies with no measured level is refused |

**Where it is read from**, first match wins: the file `$BENCH_SITE` names (a missing one is an error, never a fall-through
to another file); `site.json` beside `benchlib.py` (the bench host); a checkout's own `bench/site.json`. It is read
once, on first use, and validated: a missing or malformed site file stops a tool with a message naming the file and the
key at fault. A tool that never asks for a site value needs no site file. A site is refused when it lists fewer than two
members, names one radio twice, gives a value twice, or holds DMR IDs a net cannot: each member's `dmr_id` is
1..16776415, no two share one or its low 16 bits (the radios' mastership names a radio by them), and those bits are
neither 0 nor 0xFFFF.

**Every member, every run.** The preflight checks and prepares every member, not only the two a recipe keys: the build
stamp, the fault baseline, frequency hopping cleared to the bench channel, background time sync paused, the sticky
knobs, the clock, and each radio's DMR ID (two radios on one ID, or a radio whose ID is not the one in the site file,
refuse the run). A member the run does not use may be unplugged or have a silent baseband — the run log says so and the
run continues — unless the recipe declares `ALL_MEMBERS` (as `vbert dir=matrix` does). Every teardown proves every
member's PA off and hands each back as it was, whether or not the run used it.

**Deploy it:** `bench/deploy.sh` finds the site file the same way, reads `lab.host` and `lab.dir` from it, and copies the
harness, the tools and the site file itself (as `<lab.dir>/site.json`, beside `benchlib.py`) to the bench host, then
checks every file's hash there. It refuses a site file that still holds the placeholder seed. Settings snapshots for
`provision chans=` sit in a `snapshots/` directory beside the site file and are deployed with it.

**Choosing radios per run or per host.** The roles resolve in this order: the environment (`DMR_TX_ID`, `DMR_RX_ID`,
`DMR_REF_ID`, by serial or name) for a single run; then `<lab.dir>/radios.json` on the bench host
(`{"tx": …, "rx": …, "ref": …}`), the host's own persistent choice; then the site file's `roles`. `radios.json` also
names radios attached to **another host** — `"remote": {"<serial>": {"host": "<ssh host>", "dev": "<device>"}}` (the
device defaults to the radio's by-id path); a member's own `remote` entry in the site file says the same, and
`radios.json` wins where both do. Such a radio is driven over SSH through the same client and the same lock,
and a remote radio that cannot be reached is refused, because the link is the only proof its PA is off.

Recipes resolve every radio through the bench library (`tx_id()`, `rx_id()`, `ref_id()`, and for a recipe that drives
more than the pair `members()` / `member(i)`; `bench/recipes/_common.py` adds every ordered sender-receiver pair and the
name of each direction), never by a literal. A build
gate (`check_radio_ids.py`) fails on a radio serial or name in executable code, and on any value from a real site file —
a serial, a radio name, the seed in any written form, the bench host — anywhere in the public tree, comments and file
names included. The build's own host self-tests use the example's fake values (the Makefile sets `BENCH_SITE` to it), so
a checkout builds without a site file of its own.

## Writing a recipe

A recipe is `bench/recipes/<name>.py` with a docstring whose first line says what it measures, and a
`run(ctx, args) -> int`:

| `ctx` | Gives |
|---|---|
| `ctx.log(...)` | a line in the run's `run.log` |
| `ctx.record(**fields)` | a result, accepted only with its provenance fields |
| `ctx.artifact(name)` | a file in the run's own directory, append-only |
| `ctx.procs` | spawn and run children inside the run's process group |

- Use the shared call primitive and the bench library for anything they already do (tuning both radios, the receive
  set-up, the channel import). Reuse an existing recipe before writing a new one.
- Give the recipe a `--selftest` that runs without hardware; the build runs every recipe's self-test.
- A recipe that drives every member declares `ALL_MEMBERS = True` (or a function of its arguments), so the preflight
  refuses a run with a member missing or unhealthy.
- Make the recipe prove its own case happened (the key was keyed, the call was received) and run a control.
- A recipe that changes a radio's settings restores them in its teardown.

`selftest` (`run selftest`) proves the harness's own guarantees without keying the PA — including injected cases such
as an unreachable remote radio — and is the thing to run after any change to the harness.

## See also

- [recipes.md](recipes.md) — what each recipe measures.
- [safety.md](safety.md) — the PA, the interlocks and the dummy load.
- [../developer/testing-and-gates.md](../developer/testing-and-gates.md) — where the bench fits in the testing.
