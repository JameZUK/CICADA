/* fec.h — Reed–Solomon erasure coding over GF(2^8) for the data transport (#146): parity rows that rebuild lost or
 * damaged blocks.
 *
 * The code is the one the `reedsolo` Python library computes with RSCodec(nsym, fcr=0, prim=0x11d, generator=2, c_exp=8):
 * primitive polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x11d), generator alpha = 2, the generator polynomial's roots alpha^0 ..
 * alpha^(nsym-1). That library is the independent reference for both directions (kat/rs_reedsolo.txt, made by
 * tools/gen_fec_kat.py; test_fec checks every vector byte for byte).
 *
 * How the transport uses it. A message is k DATA ROWS of `width` bytes (a block's 8 data bytes); each byte column across
 * the rows is one RS codeword of n = k + nsym symbols: positions 0 .. k-1 are the data rows, k .. n-1 the PARITY rows. Any
 * k positions rebuild the data (the code is MDS). The block CRC says which rows arrived intact; every other position is
 * an ERASURE, and up to nsym erasures are corrected. This is erasure decoding only: a row is either known good (its CRC
 * checked) or absent — never a "maybe".
 *
 * Pure C, no libc, no tables, no heap: GF(2^8) products are computed (a carry-less multiply and reduce), so the coder costs
 * no RAM in the firmware, where RAM is the binding constraint. Stack: aesfh_rs_encode ~2*nsym bytes; aesfh_rs_decode
 * ~(width+3)*nsym + nsym bytes (~0.7 KB at width 8, nsym 64). */
#ifndef AESFH_FEC_H
#define AESFH_FEC_H
#include <stdint.h>

#define AESFH_RS_MAXN    255u   /* symbols per codeword: GF(2^8) has 255 nonzero locators */
#define AESFH_RS_MAXSYM   64u   /* parity rows: bounds the coder's stack (the transport uses 3 + fresh parity, or 32) */
#define AESFH_RS_MAXW      8u   /* bytes per row: a block's data bytes */

/* Parity rows for k data rows. Data row i is at data + i*dstride, parity row p (codeword position k + p) is written at
 * parity + p*pstride; `width` bytes each. Returns 0, or -1 on bad parameters (k = 0, nsym = 0, k + nsym > 255,
 * nsym > AESFH_RS_MAXSYM, width = 0 or > AESFH_RS_MAXW), when nothing is written. */
int aesfh_rs_encode(const uint8_t *data, unsigned k, unsigned dstride, unsigned width,
                    uint8_t *parity, unsigned nsym, unsigned pstride);

/* Only parity rows first .. first+count-1 of the nsym-parity code (codeword positions k+first ..), written at
 * parity + t*pstride for t = 0 .. count-1. A retry airs FRESH parity rows of one large code: the sender computes just the
 * rows this airing carries instead of holding them all (RAM). aesfh_rs_encode is this with first = 0, count = nsym.
 * Returns -1, writing nothing, on the bad parameters above or when count = 0 or first + count > nsym. */
int aesfh_rs_encode_rows(const uint8_t *data, unsigned k, unsigned dstride, unsigned width, unsigned nsym,
                         unsigned first, unsigned count, uint8_t *parity, unsigned pstride);

/* The row at codeword position `pos` (0 .. k+nsym-1) if it arrived intact, else 0 (an erasure). */
typedef const uint8_t *(*aesfh_rs_row_fn)(void *ctx, unsigned pos);

/* Rebuild the k data rows from whatever positions `row` returns. All k data rows are written to out + i*ostride (a held
 * data row is copied, an erased one computed). Returns 0; -1 when fewer than k positions are present (more than nsym
 * erasures: the code cannot rebuild them, and out is left untouched) or on bad parameters (as aesfh_rs_encode). */
int aesfh_rs_decode(unsigned k, unsigned nsym, unsigned width, aesfh_rs_row_fn row, void *ctx,
                    uint8_t *out, unsigned ostride);

/* GF(2^8) product and the field generator's powers (0x11d): exported for the tests. */
uint8_t aesfh_gf_mul(uint8_t a, uint8_t b);
uint8_t aesfh_gf_pow2(unsigned e);   /* alpha^e, alpha = 2 */
uint8_t aesfh_gf_inv(uint8_t a);     /* a^-1 (0 for 0) */

#endif
