# Third-party material

CICADA's own code is published under the [Apache License 2.0](LICENSE). This page lists everything in the repository that
was not written for CICADA, where it came from, and the terms it comes under.

## X25519 and Ed25519 — adapted from TweetNaCl (public domain)

`crypto-core/curve25519.c` and `crypto-core/ed25519.c` are adapted from **TweetNaCl** by Daniel J. Bernstein, Bernard van
Gastel, Wesley Janssen, Tanja Lange, Peter Schwabe and Sjaak Smetsers, which its authors placed in the **public domain**
(https://tweetnacl.cr.yp.to/). The adaptations are CICADA's and are covered by the Apache License 2.0.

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
