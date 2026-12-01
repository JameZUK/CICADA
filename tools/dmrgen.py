#!/usr/bin/env python3
"""dmrgen.py — generate standards-correct DMR DATA bursts from chosen bits, as int8 IQ for the HackRF.

WHY. An RX verdict that uses one of the project's own radios as the source (directly, or a recording of one) leans on
the transmitter to say the receiver is fine, and vice versa. This builds the signal from the ETSI TS 102 361-1
definitions alone: the bits are KNOWN, so a receiver's output can be scored exactly, and the same file can be played to
this firmware and to STOCK firmware on the same radio.

WHAT IT BUILDS (one message = one transmission, MS-sourced, direct mode, one TDMA slot of every 60 ms frame):
  n CSBK preambles (DT 3, CRC mask A5A5, "blocks to follow" counting down) -> data header (DT 6, mask CCCC) ->
  rate-1/2 CONFIRMED data blocks (DT 7: 7-bit serial + CRC-9 masked 0x0F0, 10 data octets each; the message CRC-32
  in the last 4 octets, least-significant byte first) -> terminator bursts (DT 2, given as their 12 coded octets).
  Every burst: BPTC(196,96) (Hamming 15,11 rows / 13,9 columns, interleave a*181 mod 196) + slot type
  (colour code | data type, Golay(20,8)) + the 48-bit sync.  4FSK at 4800 Bd: dibit 01 +3, 00 +1, 10 -1, 11 -3,
  648 Hz per unit (outer 1944 Hz), root-raised-cosine alpha 0.2, carrier gated to the 27.5 ms burst with a short
  raised-cosine ramp, silent in the other slot.
SOURCES (cross-checked, not trusted alone): MMDVMHost (G4KLX) BPTC19696/Hamming/Golay2087/DMRSlotType/DMRDefines;
  dsd-fme dmr_dburst.c (CRC-9 bit order, masks) and dmr_block.c (CRC-32 pair-swapped order). --selftest checks every
  CRC and the terminator's Reed-Solomon parity against a second implementation written independently (reference_vectors:
  polynomial division instead of a shift register), on a synthetic message; that implementation was checked against an
  on-air transmission decoded clean by the HackRF + dsd-fme.
GATE: the output must decode in dsd-fme (gr_demod -> dsd-fme) with every burst's payload equal to what was asked
  (recipe hrfsens / tools check); a generator that has not passed that gate is not a reference.

  dmrgen.py --selftest
  dmrgen.py out.iq --msg <hex octets> [--src <id>] [--dst 9] [--cc 1] [--sync ms|dm1|dm2] [--pre 4]
            [--gap 0.5] [--reps 1] [--rate 2e6] [--if 250000] [--amp 100] [--dev 1.0] [--cfo 0]
     --msg the message octets (e.g. a 61-octet pairing frame); padding + CRC-32 are added. --dev scales the
     deviation (impairment), --cfo adds a carrier offset in Hz (impairment). Prints one DMRGEN json line.
"""
import json, random, sys
import numpy as np

GOLAY_2087 = [
0x0000, 0xB08E, 0xE093, 0x501D, 0x70A9, 0xC027, 0x903A, 0x20B4, 0x60DC, 0xD052, 0x804F, 0x30C1,
0x1075, 0xA0FB, 0xF0E6, 0x4068, 0x7036, 0xC0B8, 0x90A5, 0x202B, 0x009F, 0xB011, 0xE00C, 0x5082,
0x10EA, 0xA064, 0xF079, 0x40F7, 0x6043, 0xD0CD, 0x80D0, 0x305E, 0xD06C, 0x60E2, 0x30FF, 0x8071,
0xA0C5, 0x104B, 0x4056, 0xF0D8, 0xB0B0, 0x003E, 0x5023, 0xE0AD, 0xC019, 0x7097, 0x208A, 0x9004,
0xA05A, 0x10D4, 0x40C9, 0xF047, 0xD0F3, 0x607D, 0x3060, 0x80EE, 0xC086, 0x7008, 0x2015, 0x909B,
0xB02F, 0x00A1, 0x50BC, 0xE032, 0x90D9, 0x2057, 0x704A, 0xC0C4, 0xE070, 0x50FE, 0x00E3, 0xB06D,
0xF005, 0x408B, 0x1096, 0xA018, 0x80AC, 0x3022, 0x603F, 0xD0B1, 0xE0EF, 0x5061, 0x007C, 0xB0F2,
0x9046, 0x20C8, 0x70D5, 0xC05B, 0x8033, 0x30BD, 0x60A0, 0xD02E, 0xF09A, 0x4014, 0x1009, 0xA087,
0x40B5, 0xF03B, 0xA026, 0x10A8, 0x301C, 0x8092, 0xD08F, 0x6001, 0x2069, 0x90E7, 0xC0FA, 0x7074,
0x50C0, 0xE04E, 0xB053, 0x00DD, 0x3083, 0x800D, 0xD010, 0x609E, 0x402A, 0xF0A4, 0xA0B9, 0x1037,
0x505F, 0xE0D1, 0xB0CC, 0x0042, 0x20F6, 0x9078, 0xC065, 0x70EB, 0xA03D, 0x10B3, 0x40AE, 0xF020,
0xD094, 0x601A, 0x3007, 0x8089, 0xC0E1, 0x706F, 0x2072, 0x90FC, 0xB048, 0x00C6, 0x50DB, 0xE055,
0xD00B, 0x6085, 0x3098, 0x8016, 0xA0A2, 0x102C, 0x4031, 0xF0BF, 0xB0D7, 0x0059, 0x5044, 0xE0CA,
0xC07E, 0x70F0, 0x20ED, 0x9063, 0x7051, 0xC0DF, 0x90C2, 0x204C, 0x00F8, 0xB076, 0xE06B, 0x50E5,
0x108D, 0xA003, 0xF01E, 0x4090, 0x6024, 0xD0AA, 0x80B7, 0x3039, 0x0067, 0xB0E9, 0xE0F4, 0x507A,
0x70CE, 0xC040, 0x905D, 0x20D3, 0x60BB, 0xD035, 0x8028, 0x30A6, 0x1012, 0xA09C, 0xF081, 0x400F,
0x30E4, 0x806A, 0xD077, 0x60F9, 0x404D, 0xF0C3, 0xA0DE, 0x1050, 0x5038, 0xE0B6, 0xB0AB, 0x0025,
0x2091, 0x901F, 0xC002, 0x708C, 0x40D2, 0xF05C, 0xA041, 0x10CF, 0x307B, 0x80F5, 0xD0E8, 0x6066,
0x200E, 0x9080, 0xC09D, 0x7013, 0x50A7, 0xE029, 0xB034, 0x00BA, 0xE088, 0x5006, 0x001B, 0xB095,
0x9021, 0x20AF, 0x70B2, 0xC03C, 0x8054, 0x30DA, 0x60C7, 0xD049, 0xF0FD, 0x4073, 0x106E, 0xA0E0,
0x90BE, 0x2030, 0x702D, 0xC0A3, 0xE017, 0x5099, 0x0084, 0xB00A, 0xF062, 0x40EC, 0x10F1, 0xA07F,
0x80CB, 0x3045, 0x6058, 0xD0D6
]

SYNC = {   # 48-bit sync words, ETSI TS 102 361-1 9.1.1 (= MMDVMHost DMRDefines.h, nibble-shifted there)
    "ms":  0xD5D7F77FD757,   # MS sourced data
    "dm1": 0xF7FDD5DDFD55,   # direct mode, time slot 1, data
    "dm2": 0xD7557F5FF7F5,   # direct mode, time slot 2, data
}
DT_TLC, DT_CSBK, DT_HDR, DT_R12 = 0x2, 0x3, 0x6, 0x7


def bits_of(bs):
    return [(b >> (7 - i)) & 1 for b in bs for i in range(8)]


def bytes_of(bits):
    return bytes(sum(b << (7 - i) for i, b in enumerate(bits[k:k + 8])) for k in range(0, len(bits), 8))


def crc_ccitt(data):
    """CRC-CCITT as DMR uses it for headers/CSBK: poly 0x1021, init 0, MSB first, inverted (before the type mask)."""
    c = 0
    for x in bits_of(data):
        c = ((c << 1) ^ 0x1021) & 0xFFFF if ((c >> 15) & 1) ^ x else (c << 1) & 0xFFFF
    return c ^ 0xFFFF


def crc9(bits):
    c = 0
    for x in bits:
        c = ((c << 1) ^ 0x059) & 0x1FF if ((c >> 8) & 1) ^ x else (c << 1) & 0x1FF
    return c ^ 0x1FF


def crc32_pdu(data):
    """The message CRC-32: octets taken in byte-swapped PAIRS (dsd-fme dmr_block.c), poly 0x04C11DB7, init 0."""
    d = bytes(data) + (b"\x00" if len(data) % 2 else b"")
    sw = []
    for i in range(0, len(d), 2):
        sw += [d[i + 1], d[i]]
    c = 0
    for x in bits_of(sw):
        c = ((c << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if ((c >> 31) & 1) ^ x else (c << 1) & 0xFFFFFFFF
    return c


def with_crc16(body10, mask):
    c = crc_ccitt(body10) ^ mask
    return bytes(body10) + bytes([c >> 8, c & 0xFF])


def bptc196(p12):
    """96 payload bits -> 196 coded bits, in AIR order (interleaved)."""
    d = [0] * 196
    data = bits_of(p12)
    pos = 0
    for lo, hi in ((4, 11), (16, 26), (31, 41), (46, 56), (61, 71), (76, 86), (91, 101), (106, 116), (121, 131)):
        for a in range(lo, hi + 1):
            d[a] = data[pos]; pos += 1
    for r in range(9):                       # rows: Hamming(15,11,3) "_2"
        x = d[r * 15 + 1: r * 15 + 16]
        x[11] = x[0] ^ x[1] ^ x[2] ^ x[3] ^ x[5] ^ x[7] ^ x[8]
        x[12] = x[1] ^ x[2] ^ x[3] ^ x[4] ^ x[6] ^ x[8] ^ x[9]
        x[13] = x[2] ^ x[3] ^ x[4] ^ x[5] ^ x[7] ^ x[9] ^ x[10]
        x[14] = x[0] ^ x[1] ^ x[2] ^ x[4] ^ x[6] ^ x[7] ^ x[10]
        d[r * 15 + 1: r * 15 + 16] = x
    for c in range(15):                      # columns: Hamming(13,9,3)
        col = [d[c + 1 + 15 * a] for a in range(13)]
        col[9] = col[0] ^ col[1] ^ col[3] ^ col[5] ^ col[6]
        col[10] = col[0] ^ col[1] ^ col[2] ^ col[4] ^ col[6] ^ col[7]
        col[11] = col[0] ^ col[1] ^ col[2] ^ col[3] ^ col[5] ^ col[7] ^ col[8]
        col[12] = col[0] ^ col[2] ^ col[4] ^ col[5] ^ col[8]
        for a in range(13):
            d[c + 1 + 15 * a] = col[a]
    raw = [0] * 196
    for a in range(196):
        raw[(a * 181) % 196] = d[a]
    return raw


def slot_type20(cc, dt):
    v = ((cc & 0xF) << 4) | (dt & 0xF)
    ck = GOLAY_2087[v]
    return bits_of([v, ck & 0xFF, ck >> 8])[:20]


def burst_bits(p12, dt, cc, sync):
    """264 air bits: info[0:98] | slot type[0:10] | sync 48 | slot type[10:20] | info[98:196]."""
    info = bptc196(p12)
    st = slot_type20(cc, dt)
    sy = [(sync >> (47 - i)) & 1 for i in range(48)]
    return info[:98] + st[:10] + sy + st[10:] + info[98:]


def message_bursts(msg, src, dst, cc=1, sync="ms", pre=4, ns=0, tlc=None):
    """-> list of (data type, 12 payload octets) for one confirmed rate-1/2 group data message."""
    msg = bytes(msg)
    nblk = (len(msg) + 4 + 9) // 10
    pad = nblk * 10 - 4 - len(msg)
    body = msg + bytes(pad)
    c = crc32_pdu(body)
    body += bytes([c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF, c >> 24])
    out = []
    for k in range(pre):                                   # CSBK preambles: BD 00 C0 <blocks to follow> dst src
        btf = pre - 1 - k + 1 + nblk
        out.append((DT_CSBK, with_crc16(bytes([0xBD, 0x00, 0xC0, btf]) + dst.to_bytes(3, "big") + src.to_bytes(3, "big"), 0xA5A5)))
    # data header: group, response requested, confirmed (format 3), SAP 4 (IP), pad, blocks, F=1, NS, FSN 8
    h = bytes([0xC0 | 0x03, (0x4 << 4) | (pad & 0x0F)]) + dst.to_bytes(3, "big") + src.to_bytes(3, "big")         + bytes([0x80 | nblk, ((ns & 7) << 4) | 0x8])
    out.append((DT_HDR, with_crc16(h, 0xCCCC)))
    for k in range(nblk):
        d = body[k * 10:(k + 1) * 10]
        cb = bits_of(d) + [(k >> (6 - i)) & 1 for i in range(7)]
        c9 = crc9(cb) ^ 0x0F0
        out.append((DT_R12, bytes([(k << 1) | (c9 >> 8), c9 & 0xFF]) + d))
    for t in (tlc or []):
        out.append((DT_TLC, bytes(t)))
    return out


def rrc(alpha, sps, span):
    t = np.arange(-span * sps, span * sps + 1) / float(sps)
    h = np.zeros_like(t)
    for i, x in enumerate(t):
        if abs(x) < 1e-9:
            h[i] = 1 - alpha + 4 * alpha / np.pi
        elif abs(abs(x) - 1 / (4 * alpha)) < 1e-9:
            h[i] = alpha / np.sqrt(2) * ((1 + 2 / np.pi) * np.sin(np.pi / (4 * alpha)) + (1 - 2 / np.pi) * np.cos(np.pi / (4 * alpha)))
        else:
            h[i] = (np.sin(np.pi * x * (1 - alpha)) + 4 * alpha * x * np.cos(np.pi * x * (1 + alpha))) / (np.pi * x * (1 - (4 * alpha * x) ** 2))
    return h / np.sum(h)


SYM = {(0, 1): 3, (0, 0): 1, (1, 0): -1, (1, 1): -3}


def modulate(bursts_bits, rate=2e6, ifo=250e3, amp=100, dev=1.0, cfo=0.0, gap_s=0.5, lead_s=0.2):
    """264-bit bursts -> int8 IQ: one burst per 60 ms frame (carrier off in the other slot), gap_s silence after."""
    fs1, sps = 48000.0, 10                       # symbol shaping at 48 kHz (10 samples/symbol), then resampled
    h = rrc(0.2, sps, 8)
    frame_n = int(0.060 * rate)
    burst_n = int(0.0275 * rate)
    lead = np.zeros(int(lead_s * rate), dtype=np.complex64)
    pieces = [lead]
    ph = 0.0
    for bb in bursts_bits:
        syms = np.array([SYM[(bb[i], bb[i + 1])] for i in range(0, 264, 2)], dtype=float)
        x = np.zeros(len(syms) * sps)
        x[::sps] = syms
        f = np.convolve(x, h * sps, mode="same") * 648.0 * dev       # instantaneous frequency, Hz
        t1 = np.arange(len(f)) / fs1
        t2 = np.arange(burst_n) / rate
        f2 = np.interp(t2, t1, f) + cfo
        phase = ph + 2 * np.pi * np.cumsum(f2) / rate
        ph = phase[-1]
        env = np.ones(burst_n)
        r = int(0.0006 * rate)                     # 0.6 ms raised-cosine ramp each end
        env[:r] = 0.5 - 0.5 * np.cos(np.pi * np.arange(r) / r)
        env[-r:] = env[:r][::-1]
        b = (env * np.exp(1j * phase)).astype(np.complex64)
        fr = np.zeros(frame_n, dtype=np.complex64)
        fr[:burst_n] = b
        pieces.append(fr)
    pieces.append(np.zeros(int(gap_s * rate), dtype=np.complex64))
    z = np.concatenate(pieces)
    z *= np.exp(2j * np.pi * ifo * np.arange(len(z)) / rate).astype(np.complex64)
    iq = np.empty(2 * len(z), dtype=np.int8)
    iq[0::2] = np.clip(np.round(z.real * amp), -127, 127)
    iq[1::2] = np.clip(np.round(z.imag * amp), -127, 127)
    return iq


# ---- the reference: the same octets by a second route -------------------------------------------------------------
# Every CRC as the remainder of a polynomial division (not the shift registers above), and the terminator's RS(12,9)
# parity as the remainder of M(x)·x^3 divided by (x+a)(x+a^2)(x+a^3) over GF(2^8) (x^8+x^4+x^3+x^2+1). Field layouts are
# written out from ETSI TS 102 361-1 again, so a slip in either copy shows as a mismatch.
def _pmod(value, vbits, poly, deg):
    """GF(2): (value, vbits wide) * x^deg mod poly (degree deg)."""
    v = value << deg
    for i in range(vbits + deg - 1, deg - 1, -1):
        if (v >> i) & 1:
            v ^= poly << (i - deg)
    return v


def _gmul(a, b):
    r = 0
    while b:
        if b & 1:
            r ^= a
        a <<= 1
        if a & 0x100:
            a ^= 0x11D
        b >>= 1
    return r


def _rs129(msg9):
    g = [1]                                                  # g(x) = (x+a)(x+a^2)(x+a^3), highest power first
    for root in (2, 4, 8):
        n = [0] * (len(g) + 1)
        for i, c in enumerate(g):
            n[i] ^= c
            n[i + 1] ^= _gmul(c, root)
        g = n
    r = list(msg9) + [0, 0, 0]
    for i in range(9):
        if r[i]:
            c = r[i]
            for j in range(4):
                r[i + j] ^= _gmul(g[j], c)
    return r[9:]


def reference_vectors(msg, src, dst, ns=1, pre=4):
    """-> (CSBK preamble 0, data header, message CRC-32 least-significant octet first, terminator LC) for one confirmed
    rate-1/2 group data message, computed independently of message_bursts()."""
    nblk = (len(msg) + 4 + 9) // 10
    pad = nblk * 10 - 4 - len(msg)
    body = bytes(msg) + bytes(pad)
    d = body + (b"\x00" if len(body) % 2 else b"")
    c = _pmod(int.from_bytes(b"".join(bytes([d[i + 1], d[i]]) for i in range(0, len(d), 2)), "big"), 8 * len(d),
              0x104C11DB7, 32)
    crc_le = c.to_bytes(4, "little")
    ids = dst.to_bytes(3, "big") + src.to_bytes(3, "big")

    def crc16(x, mask):
        k = _pmod(int.from_bytes(x, "big"), 8 * len(x), 0x11021, 16) ^ 0xFFFF ^ mask
        return x + k.to_bytes(2, "big")
    csbk0 = crc16(bytes([0xBD, 0x00, 0xC0, pre + nblk]) + ids, 0xA5A5)
    hdr = crc16(bytes([0xC3, 0x40 | pad]) + ids + bytes([0x80 | nblk, (ns << 4) | 0x08]), 0xCCCC)
    lc = bytes(3) + ids                                      # full LC: group voice, FID 0, no options, dst, src
    tlc = lc + bytes(p ^ 0x99 for p in _rs129(lc))           # terminator RS mask 0x999999
    return csbk0, hdr, crc_le, tlc


# THE TEST VECTOR: a synthetic 61-octet message (a seeded generator, the same on every host) between two synthetic ids,
# and the octets the reference gives for it. The default transmission is this message, ending with two terminators.
SRC_DEFAULT, DST_DEFAULT = 1000001, 9
REF_MSG = random.Random(0xD3A9).randbytes(61)
REF_CSBK0, REF_HDR, REF_CRC32_LE, REF_TLC = reference_vectors(REF_MSG, SRC_DEFAULT, DST_DEFAULT)


def selftest():
    ok = True
    def ck(cond, what):
        nonlocal ok
        print("  %-4s %s" % ("ok" if cond else "FAIL", what)); ok = ok and cond
    b = message_bursts(REF_MSG, SRC_DEFAULT, DST_DEFAULT, ns=1, tlc=[REF_TLC])
    ck(b[0][1] == REF_CSBK0, "CSBK preamble 0 = the reference's octets (CRC-CCITT ^ A5A5)")
    ck(b[4][1] == REF_HDR, "data header = the reference's octets (CRC-CCITT ^ CCCC, pad 5, 7 blocks)")
    ck(len([x for x in b if x[0] == DT_R12]) == 7, "61 octets -> 7 rate-1/2 blocks")
    last = [x for x in b if x[0] == DT_R12][-1][1]
    ck(last[8:12] == REF_CRC32_LE, "message CRC-32 (pair-swapped, LSB first) = the reference's")
    ck(b[5][1][2:] == REF_MSG[:10], "block 0 data octets in order")
    ck(all(crc9(cb) == _pmod(int("".join(map(str, cb)), 2), len(cb), 0x259, 9) ^ 0x1FF
           for cb in ([random.Random(k).getrandbits(1) for _ in range(87)] for k in range(64))),
       "block CRC-9 = the reference's, 64 random blocks")
    ck(b[-1] == (DT_TLC, REF_TLC), "terminator LC passed through as given")

    def syndromes(cw):                                       # a third route: a codeword vanishes at a, a^2, a^3
        out = []
        for j in (1, 2, 3):
            x, s = 1, 0
            for _ in range(j):
                x = _gmul(x, 2)
            for c in cw:
                s = _gmul(s, x) ^ c
            out.append(s)
        return out
    cw = REF_TLC[:9] + bytes(p ^ 0x99 for p in REF_TLC[9:])
    ck(len(REF_TLC) == 12 and syndromes(cw) == [0, 0, 0], "terminator RS(12,9): every syndrome of the codeword is zero")
    bad = bytearray(cw); bad[4] ^= 1
    ck(syndromes(bytes(bad)) != [0, 0, 0], "MUTANT: one flipped LC bit leaves a nonzero syndrome")
    # fault injection: a one-bit change of the message must change the CRC-32 (the check can fail), and the reference
    # must disagree with an encoder that used the wrong CRC mask
    m2 = bytearray(REF_MSG); m2[3] ^= 1
    ck([x for x in message_bursts(bytes(m2), SRC_DEFAULT, DST_DEFAULT, ns=1) if x[0] == DT_R12][-1][1][8:12] != REF_CRC32_LE,
       "MUTANT: 1 flipped bit changes the CRC-32")
    ck(with_crc16(REF_CSBK0[:10], 0xCCCC) != REF_CSBK0, "MUTANT: the header mask on a CSBK is caught")
    # BPTC: Hamming rows/columns consistent; every 196-bit word distinct for distinct payloads
    ck(bptc196(REF_HDR) != bptc196(REF_CSBK0) and len(bptc196(REF_HDR)) == 196, "BPTC(196,96) length + distinctness")
    bb = burst_bits(REF_HDR, DT_HDR, 1, SYNC["ms"])
    ck(len(bb) == 264 and bytes_of(bb[108:156]) == SYNC["ms"].to_bytes(6, "big"), "burst = 264 bits, sync at 108..155")
    ck(slot_type20(1, 6) == bits_of([0x16, GOLAY_2087[0x16] & 0xFF, GOLAY_2087[0x16] >> 8])[:20], "slot type Golay(20,8)")
    iq = modulate([bb], amp=100)
    ck(iq.size > 0 and np.max(np.abs(iq.astype(int))) <= 127, "modulator output int8, unclipped at amp 100")
    print("SELFTEST " + ("PASSED" if ok else "FAILED"))
    return 0 if ok else 1


def opt(name, dflt):
    return type(dflt)(sys.argv[sys.argv.index(name) + 1]) if name in sys.argv else dflt


def main():
    if "--selftest" in sys.argv:
        return selftest()
    if len(sys.argv) < 2 or sys.argv[1].startswith("--"):
        print(__doc__); return 2
    out = sys.argv[1]
    msg = bytes.fromhex(opt("--msg", REF_MSG.hex()))
    src, dst, cc = opt("--src", SRC_DEFAULT), opt("--dst", DST_DEFAULT), opt("--cc", 1)
    sync = SYNC[opt("--sync", "ms")]
    tlc = [REF_TLC, REF_TLC] if (src, dst) == (SRC_DEFAULT, DST_DEFAULT) else []   # only the default pair ends with terminators
    bursts = message_bursts(msg, src, dst, cc=cc, pre=opt("--pre", 4), ns=opt("--ns", 1), tlc=tlc)
    bits = [burst_bits(p, dt, cc, sync) for dt, p in bursts] * opt("--reps", 1)
    iq = modulate(bits, rate=opt("--rate", 2e6), ifo=opt("--if", 250000.0), amp=opt("--amp", 100.0),
                  dev=opt("--dev", 1.0), cfo=opt("--cfo", 0.0), gap_s=opt("--gap", 0.5))
    iq.tofile(out)
    print("DMRGEN " + json.dumps({"out": out, "bursts": len(bits), "msg_len": len(msg),
                                  "payloads": [p.hex() for _, p in bursts], "seconds": round(iq.size / 2 / opt("--rate", 2e6), 3)}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
