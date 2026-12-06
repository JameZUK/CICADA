# crypto-core

This page describes [`crypto-core/`](../../crypto-core/), the cryptography library: what is in it, how each piece is
tested, and the key schedule the firmware builds from it.

> The cryptography has not been independently audited. See [security-model.md](security-model.md) and
> [DISCLAIMER.md](../../DISCLAIMER.md).

## What it is

Pure C11 with no C library and no dependencies. The same `.c` files compile on the host, where every primitive is
checked against published test vectors, and into the firmware unchanged, where the Makefile links them as
`CRYPTO_SRC`. A primitive is therefore proven on a PC before it ever reaches a radio.

```sh
make -C crypto-core          # build and run every known-answer test, demo and fault injection
```

## The primitives

| File | Provides | Verified against |
|---|---|---|
| `sha256.c` | SHA-256 | FIPS 180-4 vectors |
| `sha512.c` | SHA-512 (for Ed25519) | FIPS 180-4 vectors |
| `aes256.c` | AES-256 block cipher and CTR mode | FIPS-197, NIST SP 800-38A |
| `kdf.c` | HMAC-SHA256, HKDF-SHA256, AES-256-CMAC, and a key wipe the compiler cannot remove | RFC 4231, RFC 5869, NIST SP 800-38B |
| `curve25519.c` | X25519 | RFC 7748 |
| `ed25519.c` | Ed25519 and the edwards25519 group operations | RFC 8032 |
| `spake2.c` | SPAKE2 over edwards25519 (RFC 9382's M and N constants) | round-trip and negative tests; not RFC 9382 vector-interoperable |
| `mlkem/`, `mlkem1024.c` | ML-KEM-1024 (FIPS 203): pqm4's Cortex-M4 implementation, unmodified (THIRD-PARTY.md), with FIPS 203's input checks and its SHA3-256 hash | NIST ACVP keyGen and encapDecap vectors and OpenSSL in both directions, run on the firmware's own objects under `qemu-arm` (`mlkemkat`) |
| `pqpair.c` | the hybrid pairing's root: HKDF over both secrets and the whole transcript | a pinned vector from an independent implementation; fault injections (`test_pqpair`) |
| `golay24.c` | the Golay(24,12) code used by the in-band IV channel | the decoder against an exhaustive search of all 2²⁴ words |

## The CICADA layer

| File | Provides |
|---|---|
| `derive.c` / `derive.h` | the session keys, the per-channel key, the slow-hop and burst-hop indexes |
| `mi.c` / `mi.h` | the in-band IV: the advance, and the encode/decode of a 32-bit IV plus a 4-bit CRC into 18 nibbles |
| `voice_session.c` / `.h` | the voice transmit and receive state machines: per-superframe re-keying, the lock, the hold-then-decrypt head, the nibble guard, burst-hopping concealment |
| `iv_lease.c` / `.h` | the power-loss-safe log that makes the over counter never repeat across reboots |
| `control.c` / `.h` | the control-message format and every message type on it: presence, names, time sync, Radio Check, the range test, plan sharing, calls |
| `kex.c` / `.h` | X25519 pairing, group-wrap and ratchet designs; host-only (the firmware does not link them) |
| `ambe_fec.c` / `.h` | AMBE+2 channel coding, for tests and analysis |
| `identity.c` / `.h` | an Ed25519-signed fleet certificate design; host-tested, not used by the firmware |

## The key schedule

Everything the radios share comes from one 32-byte root, made by pairing.

```
SPAKE2 key K ‖ ML-KEM-1024 secret ss ──HKDF("AESFH/pair/v4", salt = both elements ‖ H(ek) ‖ H(ct))──► root (32 B, sealed on the NAND)
                                                                         │
            channel identity  net = (channel frequency in kHz << 4) | colour code
                                                                         │
root ──HKDF(salt "AESFH/chan/v1", info = net)──────────────────────────► channel key (32 B, never stored)
   │
   ├─ voice, per 360 ms superframe:
   │     HKDF(ikm = channel key, salt = time slot (8 B) ‖ IV (4 B),
   │          info "AESFH/keys/v2" ‖ the sender's DMR ID (3 B)) ─────────────────────► K_enc ‖ K_mac
   │     keystream = AES-256-CTR(K_enc, counter block = IV ‖ sub-frame index ‖ 0)
   │
   ├─ slow hop:   HMAC(channel key, "AESFH/hop/v1"      ‖ slot ‖ dwell counter ‖ net)            mod N
   ├─ burst hop:  HMAC(channel key, "AESFH/bursthop/v1" ‖ slot ‖ the over's IV ‖ burst / every ‖ net) mod N
   ├─ control:    HKDF(channel key, info "aesfh-ctrl-v1" ‖ type) ─► CMAC key ‖ CTR key, per message type
   ├─ pseudonym:  trunc8(HMAC(channel key, "aesfh-id-v1" ‖ index ‖ epoch))
   └─ plan digest: an 8-byte digest binding a hop plan's version and bytes
```

- **The time slot** is 30 s: the start second of the hop dwell divided by 30. An over keys from the slot it starts in.
- **The IV** for an over's first superframe is `role << 31 | over << 12`, where `over` comes from the persistent
  counter and `role` (0 or 1) is assigned by pairing. It advances by one every superframe; the low 12 bits count
  superframes within the over. See [protocols/voice-encryption.md](protocols/voice-encryption.md).
- **The sender** is the transmitting radio's 24-bit DMR ID, the SRC of the call's LC. Two members of a net may send on
  the same IV (each radio's IVs come from its own space); the sender keeps their keystreams unrelated. A receiver
  learns it from the LC and decrypts nothing before it does (`aesfh_voice_rx_set_sender`). The v1 label without the
  sender stays in `derive.c` for the host tests; the firmware does not link it.
- **`K_mac`** is derived with the voice key but not used: voice frames carry no tag.
- **The root** is used for nothing but deriving channel keys, being stored, and fingerprinting.
- Every derived key is wiped from the stack after use.

The NAND seal is separate: `HKDF(salt = the MCU's 96-bit unique ID, ikm = a seal key held in internal flash,
info "aesfh-nvseal-v1")` gives the AES-256-CTR and CMAC keys that protect the stored root. See
[flash-and-nand.md](flash-and-nand.md#the-sealed-root).

## How it is tested

`make` builds 34 test and demo programs and runs them, then rebuilds selected ones with a fault deliberately
reintroduced and requires each of those to **fail**. A test that still passes with its fault in place is reported
as a broken test and the build stops.

| Area | Tests |
|---|---|
| Primitives | `test_prims`, `test_kdf`, `test_curve`, `test_ed25519`, `test_golay24` |
| Two-radio interop | `test_interop` — two radios derive the same keys and channels; a wrong seed or another channel gets nothing; SPAKE2 without its cofactor check, a hop index that ignores the channel, and a channel key that ignores the channel are each injected and must fail |
| The IV and keystream | `test_iv_advance`, `test_iv_reuse` (no two overs share an IV, including across the two roles), `test_iv_lease` (a power cut at any write), `test_sfc_wrap` (an over that exhausts its 4096 superframes stops rather than reuse) |
| The sender in the key | `test_kdf_v2` (pinned vectors, two senders on one IV, refusals), `test_voice_talker` (the same through the voice session, and the receiver's talker: nothing decrypted without one, a late talker, a talker change; six injected faults) |
| Voice | `test_voice_v3_e2e`, `test_v3_pianchor` and `test_v3_multicand` (on real captured overs), `test_v3_reacq`, `test_voice_slot`, `test_rx_resync`, `test_burst_fh` |
| Control messages | `test_control`, `test_ctrl_bounds`, `test_replay`, `test_timesync`, `test_ping`, `test_echo` |
| Hygiene | `test_wipe` (no key material left on the stack) |
| Demos | `demo`, `demo_kex`, `demo_spake2`, `demo_voice` |

## Using it from the firmware

The firmware's Makefile compiles `sha256.c aes256.c kdf.c derive.c sha512.c ed25519.c spake2.c control.c
replay_window.c kex.c curve25519.c registry.c golay24.c mi.c voice_session.c iv_lease.c ambe_fec.c pqpair.c` into the
image with `-I crypto-core`, and `mlkem1024.c` with pqm4's ML-KEM objects (`mlkem/`) as separate objects built with
their own flags, outside the radio's real-time code: ML-KEM runs once per pairing, on the console thread. Nothing in
crypto-core touches hardware; the firmware supplies the clock, the random numbers (hardware noise conditioned with
SHA-256, with health tests) and the radio.

If you change crypto-core, run `make -C crypto-core` first, then the firmware build, which runs the voice and
time-sync tests again (with their fault injections) as one of its gates. A change to a key derivation or a message format is a protocol change: radios on the old
and new builds will not talk to each other, so upgrade every radio in a net together.
