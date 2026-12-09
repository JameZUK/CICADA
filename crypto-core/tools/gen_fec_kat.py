#!/usr/bin/env python3
"""gen_fec_kat — writes kat/rs_reedsolo.txt, the Reed–Solomon vectors test_fec checks fec.c against (#146), computed by
the independent `reedsolo` library (RSCodec(nsym, fcr=0, prim=0x11d, generator=2, c_exp=8)).

Each case (k data symbols, nsym parity symbols) gives three messages — all zero, all 0xFF, and random — and for each:
  enc <k> <nsym> <message hex> <parity hex>                       reedsolo's encode
  dec <k> <nsym> <erased positions> <codeword hex, erased = 00> <message hex>
                                                                   reedsolo's erasure decode of exactly nsym erasures
The decode line is checked against reedsolo here (it must give the message back) before it is written, so a vector the
reference itself cannot decode never reaches the test.

Usage:  python3 tools/gen_fec_kat.py > kat/rs_reedsolo.txt        (needs `pip install reedsolo==1.7.0`; the build does not)
"""
import random
import sys

import reedsolo

# (k, nsym): the transport's own shapes (control k <= 10 with 3 parity, fresh parity up to 55; the key blob 198 + 32) and
# the edges (one data symbol, one parity symbol, the 255-symbol codeword, the coder's 64-parity bound).
CASES = [(1, 1), (1, 3), (2, 3), (3, 3), (5, 3), (8, 3), (10, 3), (13, 3), (4, 8), (10, 16), (10, 55), (1, 64),
         (64, 32), (150, 64), (191, 64), (198, 32), (223, 32), (252, 3)]


def main():
    rnd = random.Random(146)
    print("# Reed-Solomon GF(2^8) vectors from reedsolo %s, RSCodec(nsym, fcr=0, prim=0x11d, generator=2, c_exp=8)."
          % getattr(reedsolo, "__version__", "1.7.0"))
    print("# Made by tools/gen_fec_kat.py (seed 146). Checked by test_fec.")
    for k, nsym in CASES:
        rs = reedsolo.RSCodec(nsym, nsize=255, fcr=0, prim=0x11d, generator=2, c_exp=8)
        for msg in (bytes(k), bytes([0xFF]) * k, bytes(rnd.randrange(256) for _ in range(k))):
            cw = bytes(rs.encode(msg))
            assert cw[:k] == msg and len(cw) == k + nsym
            print("enc %d %d %s %s" % (k, nsym, msg.hex(), cw[k:].hex()))
            er = sorted(rnd.sample(range(k + nsym), nsym))
            rx = bytearray(cw)
            for p in er:
                rx[p] = 0
            dec = bytes(rs.decode(rx, erase_pos=er)[0])
            if dec != msg:
                sys.exit("reedsolo could not decode its own vector: k=%d nsym=%d" % (k, nsym))
            print("dec %d %d %s %s %s" % (k, nsym, ",".join(map(str, er)), bytes(rx).hex(), dec.hex()))


if __name__ == "__main__":
    main()
