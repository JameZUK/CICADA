# Third-party material

CICADA's own code is published under the [Apache License 2.0](LICENSE). This page lists everything in the repository that
was not written for CICADA, where it came from, and the terms it comes under.

## X25519 and Ed25519 — adapted from TweetNaCl (public domain)

`crypto-core/curve25519.c` and `crypto-core/ed25519.c` are adapted from **TweetNaCl** by Daniel J. Bernstein, Bernard van
Gastel, Wesley Janssen, Tanja Lange, Peter Schwabe and Sjaak Smetsers, which its authors placed in the **public domain**
(https://tweetnacl.cr.yp.to/). The adaptations are CICADA's and are covered by the Apache License 2.0.

## ML-KEM-1024 (FIPS 203) — from pqm4 and mupq (Apache-2.0 or CC0)

`crypto-core/mlkem/` is the Cortex-M4 stack-optimised ML-KEM-1024 of **pqm4** (https://github.com/mupq/pqm4, the
`crypto_kem/ml-kem-1024/m4fstack` implementation and `common/keccakf1600.S`) and the Keccak/SHA-3 code of **mupq**
(https://github.com/mupq/mupq, `common/fips202.c`, `fips202.h`, `keccakf1600.h`), copied unmodified. pqm4 dual-licenses
that code under the Apache License 2.0 and CC0; `fips202.c` is Apache-2.0 or CC0-1.0, and `keccakf1600.S` is dedicated to
the public domain under CC0. [`crypto-core/mlkem/PROVENANCE.md`](crypto-core/mlkem/PROVENANCE.md) records the exact
upstream commits. CICADA's interface to it (`crypto-core/mlkem1024.c`, `crypto-core/mlkem_port/`) is its own.

The ML-KEM-1024 test vectors in `crypto-core/kat/mlkem1024_acvp.txt` are selected from NIST's ACVP-Server
(https://github.com/usnistgov/ACVP-Server), a work of the US Government not subject to copyright in the United States.

## Chakra Petch typeface — SIL Open Font License 1.1

The radio's smoothed on-screen fonts are generated from **Chakra Petch** (Medium and SemiBold),
Copyright 2018 The Chakra Petch Project Authors (https://github.com/m4rc1e/Chakra-Petch.git), licensed under the
**SIL Open Font License, Version 1.1**. The font files and the full licence are in
[`assets/fonts/chakrapetch/`](assets/fonts/chakrapetch/) (`OFL.txt`). The generated tables built into the firmware are a
derivative of the font and are covered by the same licence.

## The SCT3258 baseband's first-stage boot loader — vendor code, redistributed as is

`firmware/monitor/src/radio/sct_blob.h` holds the 2,048-byte first-stage boot loader that the radio's SCT3258 baseband
receives at power-up. It is **copied byte for byte from the manufacturer's stock application firmware** (AnyTone
AT-D868UV application V2.40) and is the property of its owner(s). **It is not covered by the Apache License.** It is
included only so that the firmware can start the baseband the same way the stock firmware does, on radios its owner
already runs that stock firmware on.

To build without the copy in this repository, delete `sct_blob.h` and regenerate it from a stock image you obtained
yourself:

```sh
rm firmware/monitor/src/radio/sct_blob.h
make -C firmware/monitor src/radio/sct_blob.h STOCK=/path/to/your/868_app_v240.bin
```

(`firmware/monitor/tools/gen_sct_blob.py` reads the blob from the image at the address it occupies there and writes the
same header.)

## Hardware information

Register addresses, command codes and timing values for the radio's chips (the GD32F303 MCU, the SCT3258 baseband, the
AT1846S RF transceiver, the TLV320AIC3204 audio codec) come from the manufacturers' published datasheets and from
analysing how the stock firmware drives the hardware, for interoperability. No vendor source code, SDK or header file is
included in this repository.
