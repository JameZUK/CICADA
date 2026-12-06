# Vendored ML-KEM-1024 (FIPS 203) — provenance

These files are copied **unmodified** from two upstream projects (symlinks resolved). CICADA's own code is outside
this folder: `crypto-core/mlkem1024.c` (the interface and the FIPS 203 input checks), `crypto-core/mlkem_port/` (the
symbol namespace and the stand-in `randombytes.h`), and the firmware gate that verifies them (`mlkemkat`).

| Files | Upstream | Commit | Licence |
|---|---|---|---|
| everything except the four below (`crypto_kem/ml-kem-1024/m4fstack`, whose links point into `m4fspeed` and `ml-kem-768/m4fspeed`) | [pqm4](https://github.com/mupq/pqm4) | `0dd10ee5c4572bcf3abb80f46b997edc3055d48c` | Apache-2.0 or CC0-1.0 (pqm4 README: "All other code in this repository is dual-licensed under Apache-2.0 and under the conditions of CC0") |
| `keccakf1600.S` | pqm4 `common/` | same | CC0 (the file's header: the implementer has waived all copyright) |
| `fips202.c`, `fips202.h`, `keccakf1600.h` | [mupq](https://github.com/mupq/mupq) `common/` (pqm4's submodule) | `0a7c576923c7d00de49e4ce25b446451dc4fad3f` | Apache-2.0 or CC0-1.0 (`fips202.c` SPDX header) |

**What it is:** the Cortex-M4 stack-optimised ML-KEM-1024 from pqm4 ("m4fstack"). It is FIPS 203 ML-KEM, not
round-3 Kyber: key generation hashes `d ‖ k` (`indcpa.c`), and decapsulation uses implicit rejection (`rkprf` and a
constant-time `cmov`, `kem.c`). The NIST ACVP vectors prove it on every build (`mlkemkat`).

**Why this one:** linked, it is 20.2 KB of flash, and its worst-case stack is 3.4 KB for key generation,
encapsulation and decapsulation alike. mlkem-native v2.1.0 was measured too: 9.6 KB of flash but 19–24.5 KB of stack,
more RAM than the radio has to spare (#129 S0, 2026-12-04).

**Target-only:** the assembly is Thumb-2 for the Cortex-M4 (it uses the FPU registers as spill space; the RTOS saves
them per thread). It is not built by `make -C crypto-core` on the host. It is compiled with the firmware's own flags
and run under user-mode `qemu-arm` by the firmware gate `mlkemkat`.

**Updating:** copy the same paths from a newer commit, update the table, and run `make -C firmware/monitor mlkemkat`;
the gate also fails if a new global symbol escapes the `aesfh_mlkem_` namespace (`mlkem_port/ns.h`).
