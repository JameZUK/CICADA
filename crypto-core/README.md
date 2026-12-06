# AESFH crypto / derivation core

The cryptographic heart of the project — `state = f(root_seed, time)` → {voice key, CTR
keystream, auth tag, hop frequency}. Pure C, no libc, host-testable now and cross-compiles into the
radio firmware unchanged (~3.9 KB on Cortex-M4). **Hardware-independent**, so it's fully built and
verified ahead of the radios arriving.

## Build & test
```
make            # builds + runs all KATs and the lockstep demo (host gcc)
make v3fixtures # rewrites the synthetic v3 receive fixtures from their damage profiles
```
All primitives are checked against published known-answer vectors before any project logic runs.

The v3 receive tests (`test_v3_pianchor`, `test_v3_reacq`, `test_v3_multicand`) replay fixtures that are
**generated**: `tools/gen_v3_fixtures.c` rebuilds each `v3_*fixture*.h` from a real capture's damage profile
(`testdata/v3_*.damage`: lost sub-frames, non-voice records, bit errors, MI nibbles) with crypto-core's own
transmitter, under the published test seed in `v3_fixture_seed.h` (the bytes 0x00..0x1f). `make` fails if a committed
fixture differs from what its profile gives.

## Files
| File | Contents | Verified against |
|---|---|---|
| `sha256.c` | SHA-256 | FIPS 180-4 (`abc`, empty, 448-bit) |
| `aes256.c` | AES-256 block + CTR | FIPS-197 C.3, NIST SP800-38A F.5.5 |
| `kdf.c` | HMAC-SHA256, HKDF, AES-256-CMAC | RFC 4231, RFC 5869, NIST SP800-38B |
| `curve25519.c` | X25519 ECDH (TweetNaCl-derived) | RFC 7748 §5.2 + §6.1 (`test_curve.c`) |
| `sha512.c` | SHA-512 (for Ed25519) | FIPS 180-4 |
| `ed25519.c` | Ed25519 signatures + edwards point ops | RFC 8032 + `cryptography` lib (`test_ed25519.c`) |
| `spake2.c` | SPAKE2 PAKE (passphrase pairing over the air) | round-trip + negatives (`demo_spake2.c`) |
| `identity.c` | fleet-CA mini-cert (Ed25519-signed identity) | `test_identity.c` |
| `derive.c` | symmetric AESFH derivation API; voice key v2 (the sender's DMR ID in the derivation) | lockstep demo (`demo.c`); pinned vectors (`test_kdf_v2.c`) |
| `kex.c` | pairing (pairwise + group), the SIV wrap with associated data, the join handover, forward ratchet | end-to-end demo (`demo_kex.c`); pinned vectors (`test_siv.c`) |
| `pqpair.c` | the hybrid pairing root (#129): HKDF over the SPAKE2 key AND the ML-KEM-1024 secret, salted with the whole transcript | pinned vector + both-secrets and transcript properties, with fault injections (`test_pqpair.c`) |
| `mlkem1024.c` + `mlkem/` | ML-KEM-1024 (FIPS 203): pqm4's Cortex-M4 code, vendored unmodified (`mlkem/PROVENANCE.md`), with the FIPS 203 input checks added. **Target-only** (Cortex-M4 assembly): not built by this Makefile | the firmware gate `mlkemkat`: NIST ACVP vectors + OpenSSL both ways, under `qemu-arm` |
| `replay_window.c` | per-sender control-plane replay window (128 counters, 24 senders) | model check + edges (`test_replay_window.c`) |
| `registry.c` | the net's member registry: index → DMR ID, merge, plan-object encoding | `test_registry.c` |
| `voice_session.c` | the v3 voice codec: per-superframe v2 keys named for the sender, the in-band IV, the receiver's lock, hold and talker | `test_voice_v3_e2e.c`, `test_v3_*.c` (captured damage), `test_voice_talker.c` (pinned keystream, the talker) |
| (voice bridge) | per-PTT AES-CTR+CMAC over AMBE frames | TX/RX interop (`demo_voice.c`) |

## Asymmetric layer (`kex.c`) — no pre-shared seed
Establishes the `root` that feeds the symmetric core, instead of typing a shared seed:
- **L0 identity:** per-radio X25519 keypair (`aesfh_pubkey`). (Ed25519 identity/cert = next step.)
- **L1 pairing — both topologies:**
  - *pairwise* `aesfh_pair(my_priv, peer_pub)` → root = `HKDF(sorted(pubs), X25519(priv,peer))`.
  - *group* `aesfh_group_wrap`/`aesfh_group_unwrap` — a controller wraps one group root to each
    member's pubkey (AES-256-CTR + CMAC, 48-byte wrap); members unwrap with their key.
- **L2 forward secrecy:** `aesfh_ratchet_advance` hash-ratchets the root **per hour** and deletes the
  past — forward secrecy with **no return channel**, kept in lockstep by the shared clock (with
  catch-up: any step size lands on the same root).
- **L3 runtime:** the per-epoch root drops straight into `aesfh_session_init` — the symmetric scheme
  is unchanged. `demo_kex.c` proves pairing → ratchet → voice frame, with outsiders locked out.

### Three ways to establish the root (pick per deployment)
1. **Out-of-band ECDH** (`aesfh_pair`) — pair physically; channel-authenticated. Best for 2–few radios.
2. **Passphrase / PAKE** (`spake2.c`) — operators agree a spoken passphrase; pair **over the air**, no
   cables/certs, MITM-resistant. Natural UX for radio. `demo_spake2.c`: same passphrase → same key,
   wrong passphrase or eavesdropper → nothing; fresh key per pairing.
3. **Fleet CA cert** (`identity.c`) — each radio carries an Ed25519-signed cert (`radio_id | id_pub |
   kex_pub | valid_until`, 136 B); the CA pubkey is baked in. Any two radios authenticate via certs
   with **no pairwise contact** — the scale answer; supports revocation/expiry. `test_identity.c`
   shows cert-gated pairing + rejection of wrong-CA / tampered / expired certs.

All three converge on the same `root` → ratchet → symmetric runtime. Whole stack is ~14 KB on the M4.

### Honest limits
Not post-quantum (X25519/Ed25519). AES tables not constant-time (moot on the cacheless M4). The real
ceiling is **key-at-rest**: no secure element on the GD32, so a captured radio's private key is
exposed — mitigate by **PIN-wrapping** the private key (powered-off theft → useless) plus the ratchet
(past traffic stays safe) and cert **revocation**. SPAKE2 here is verified by round-trip + negative
tests; exact RFC 9382 wire/KAT interop is a follow-up (the group ops underneath are RFC-8032 KAT'd).

## Design
Both radios share a 256-bit `root_seed` (provisioned out-of-band) and a synchronized clock.

- **Time slot:** `time_slot = floor(unix_time / SLOT_SECONDS)` (slot policy is the caller's).
- **Per-PTT nonce:** `tx_nonce` is chosen at key-up and sent in the in-band header, so the session
  key is unique per **(slot, tx_nonce)** — a fresh key every transmission (OTP/TOTP-style), never a
  static key.
- **Key derivation:** `HKDF-SHA256(salt = slot‖tx_nonce, ikm = root_seed, info = "AESFH/keys/v1")`
  → 64 bytes → `K_tx` (AES-256-CTR) ‖ `K_mac` (AES-256-CMAC). The voice session the firmware runs uses v2, the same
  derivation with the sender's 24-bit DMR ID appended to the info (`"AESFH/keys/v2" ‖ sender`,
  `aesfh_session_init_v2`), so two senders on one IV never share keystream; see `voice_session.h`.
- **Voice encryption:** AES-256-CTR with counter block `tx_nonce(32) ‖ frame_index(32) ‖ ctr(64)`.
  Distinct frames/transmissions get disjoint counter regions → **keystream is never reused** (this
  is the concrete fix for the stock 16-bit-LFSR scrambler's per-frame reseed reuse).
- **Authentication:** 8-byte truncated AES-256-CMAC over `frame_index ‖ ciphertext` (encrypt-then-
  MAC), constant-time verify → rejects forgery, tampering, reorder.
- **Replay/stale guard:** accept only if `|rx_slot − tx_slot| ≤ window`.
- **Frequency hopping:** `hop = HMAC-SHA256(seed, "AESFH/hop/v1" ‖ slot ‖ counter) mod N` indexes a
  shared hopset. Per-PTT retune (within the AT1846S PLL settling budget; not intra-frame FHSS).

The demo shows two radios (Alice/Bob) in lockstep and a wrong-seed radio locked out of all four:
plaintext recovery, auth accept/reject, keystream uniqueness, tamper/replay rejection, hop agreement.

## Security notes / open items
- **AES s-box & GF mul are not constant-time** (table/`xtime`) — fine for a hobby HT but a cache/
  timing side channel on a big core; the M4 has no data cache so it's largely moot on-target.
  Revisit if threat model demands it.
- **CSPRNG for `tx_nonce`** is the caller's job — must be unpredictable per PTT (radio entropy: ADC
  noise / RSSI LSBs / timer jitter at key-up). A repeated (seed,slot,tx_nonce) repeats keystream.
- **Time sync is the real engineering** (GPS vs in-band) and is out of scope here — this core just
  consumes `time_slot`.
- Modulo bias in `aesfh_hop_index` is negligible for hopset sizes in use; switch to rejection
  sampling if a hopset size makes it matter.

## Next
Wire `tx_nonce` generation + the in-band sync header, then integrate this core into the codec-bypass
TX/RX path (`send_externaldataToDSP_*`) once the SCT3258 HPI bus is mapped via the monitor.
