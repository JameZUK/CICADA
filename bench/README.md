# benchctl — the only thing that should touch the radios

Every bench action goes through `benchctl`. Ad-hoc scripts written over ssh are what produced the
failures this tool exists to prevent.

The bench host and the directory the harness runs from come from the bench's site file (`lab.host`,
`lab.dir`; `site.example.json` is the schema, with fake values — `bench-host` and `~/bench` below):

```
ssh bench-host 'cd ~/bench && python3 benchctl.py status'
ssh bench-host 'cd ~/bench && python3 benchctl.py run selftest'
ssh bench-host 'cd ~/bench && python3 benchctl.py run hvpair window=voice rdfilt=0 max=8'
ssh bench-host 'cd ~/bench && python3 benchctl.py run airpair max=8'
ssh bench-host 'cd ~/bench && python3 benchctl.py safe'     # panic button
./deploy.sh                                                  # push the repo's harness to the bench host
```

Exit codes: `0` ok · `1` recipe failed · `2` signalled · `3` refused, bench busy · `4` teardown could
not PROVE the PA is off.

## The eight invariants, and the failure each one prevents

| Invariant | Prevents (each one observed on a bench) |
|---|---|
| **Exclusive** `flock`, kernel-released | two harnesses driving the same radios; contention misread as an "RX hang" that cost three power-cycles |
| **No orphans** — `start_new_session` + `killpg` | a killed wrapper leaving `oracle_prefill.py` KEYING THE PA unattended |
| **Always PA-safe** — verified in `finally` + signal handlers | assuming the PA was off instead of reading `reg30 & 0x40` |
| **Never hangs** — timeouts kill the group | a wedged command stalling a run indefinitely |
| **No shell quoting** — argv lists, recipes in git | `B.radio('$id')` inside a single-quoted ssh heredoc shipping as `B.radio()` |
| **Provenance or INVALID** | 16 calls scored VOID that never happened (`sub-frames=0` from an untuned RX) |
| **Immutable artifacts** — run-scoped dirs | an A/B's cleanup deleting the healthy capture it had just produced |
| **Preflight or refuse** | starting a run against a radio that is absent or has no build stamp |

## A radio on another host

A radio need not be plugged into the bench host. List it in the bench host's `<lab.dir>/radios.json` (config,
never code — `R-S3`):

```
{ "remote": { "00000002": { "host": "radio-host.example" } } }      # optional "dev": its device path
```

and give that host an entry in the bench host's `~/.ssh/config` (user + `IdentityFile`). The radio then
resolves to `ssh:<host>:<by-id path>`, which `mon_client.Mon` opens like a local port: the remote half is
`mon_client.py --bridge <dev>` (pyserial, exclusive open, re-paces writes >256 B for the radio's 512 B CDC
ring). Everything — preflight, recipes, the PA-safe teardown, the `dfu` self-flash (`flash who=rx`) — goes
through that one path under the one lock. `deploy.sh` pushes and md5-verifies `mon_client.py` on every
remote host.

- **An unreachable remote radio is REFUSED**, even by a recipe with `RX_REQUIRED = False`: it is still
  powered on its host, and the link is the only proof its PA is off. Selftest **T13** injects an
  unreachable host and fails if preflight lets it through or teardown calls it safe.
- **No USB-bootloader path**: `who=recover`/`who=oracle`/`who=new` find radios by the bench host's USB port,
  and a remote radio has none (`known_radio_port()` returns None for it, so a stale port mapping can never
  be mistaken for it). A remote radio that falls into the GD32 bootloader must be recovered on its host.
- **HackRF/tinySA calibrations** taken at the bench do not describe a radio that is somewhere else —
  re-measure its `gain` / `link_apc` entries in the site file after moving one.

## Writing a recipe

`recipes/<name>.py` exposing `run(ctx, args) -> int`. `ctx` gives `log()`, `record(**fields)`
(provenance-gated), `artifact(name)` (run-scoped, append-only) and `procs` (group-managed spawn/run).
Recipes own EXPERIMENT logic only — `oracle_prefill.py` stays the call primitive because it carries
~30 commands of prep (`sct boot 0`, `rf full`, `rf freq 440000` on both radios, the RX knob set); a
minimal loop that skipped it once scored 8/8 "VOID" purely because the RX had never been tuned.
A recipe takes the bench directory from `benchctl.HOME` (the site's `lab.dir`), never a path of its own.

`selftest` proves the invariants without keying the PA and is the thing to run after any change.
