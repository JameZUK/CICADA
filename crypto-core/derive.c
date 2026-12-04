/* The derivation core (derive.h): session keys, per-frame CTR/CMAC, the slow-FH and burst-FH hop PRFs, and the
 * per-channel key. Every label is versioned and domain-separated; changing one changes every value derived under it.
 * Pure functions on caller buffers: reentrant, never block. */
#include "derive.h"
#include "kdf.h"
#include <string.h>

static void be64(uint8_t *p, uint64_t v){ for(int i=0;i<8;i++) p[i]=(uint8_t)(v>>(56-8*i)); }
static void be32(uint8_t *p, uint32_t v){ for(int i=0;i<4;i++) p[i]=(uint8_t)(v>>(24-8*i)); }

#define LBL_KEYS "AESFH/keys/v1"     /* HKDF info for enc+mac key block */
#define LBL_HOP  "AESFH/hop/v1"      /* HMAC label for hop PRF */
#define LBL_CHAN "AESFH/chan/v1"     /* HKDF salt for the per-channel key (aesfh_chan_key) */

void aesfh_session_init(aesfh_session *s, const uint8_t seed[32],
                        uint64_t time_slot, uint32_t tx_nonce)
{
    uint8_t salt[12], okm[64];
    be64(salt, time_slot); be32(salt+8, tx_nonce);
    hkdf_sha256(salt, sizeof salt, seed, 32,
                (const uint8_t*)LBL_KEYS, sizeof(LBL_KEYS)-1, okm, 64);
    aes256_init(&s->enc, okm);        /* bytes  0..31 -> CTR key */
    aes256_init(&s->mac, okm+32);     /* bytes 32..63 -> CMAC key */
    s->tx_nonce  = tx_nonce;
    s->time_slot = time_slot;
    aesfh_wipe(okm, sizeof okm);      /* wipe derived key material from stack (un-elidable) */
}

/* v2: the same derivation with the sender named in the info (derive.h). Its own function, so a build that calls only
 * one version links only that one. */
#define LBL_KEYS2 "AESFH/keys/v2"
int aesfh_session_init_v2(aesfh_session *s, const uint8_t key[32], uint64_t time_slot, uint32_t iv,
                          uint32_t sender_id)
{
    uint8_t salt[12], info[sizeof(LBL_KEYS2) - 1 + 3], okm[64];
    size_t n = sizeof(LBL_KEYS2) - 1;
    if (sender_id == 0u || sender_id > 0xFFFFFFu) { aesfh_wipe(s, sizeof *s); return -1; }
    be64(salt, time_slot); be32(salt + 8, iv);
    memcpy(info, LBL_KEYS2, n);
#ifndef KDF2_FAULT_NO_SENDER            /* fault injection (R-C3): the sender left out -> test_kdf_v2 FAILS */
    info[n++] = (uint8_t)(sender_id >> 16); info[n++] = (uint8_t)(sender_id >> 8); info[n++] = (uint8_t)sender_id;
#endif
    hkdf_sha256(salt, sizeof salt, key, 32, info, n, okm, 64);
    aes256_init(&s->enc, okm);
    aes256_init(&s->mac, okm + 32);
    s->tx_nonce  = iv;
    s->time_slot = time_slot;
    aesfh_wipe(okm, sizeof okm);
    return 0;
}

/* counter block = tx_nonce(32) | frame_index(32) | block_ctr(64=0). The low 64 bits
 * increment per 16-byte block inside aes256_ctr; the high 64 are fixed per frame, so
 * distinct frames (and transmissions) never share keystream. */
void aesfh_frame_crypt(const aesfh_session *s, uint32_t frame_index,
                       const uint8_t *in, uint8_t *out, size_t len)
{
    uint8_t ctr[16] = {0};
    be32(ctr+0, s->tx_nonce);
    be32(ctr+4, frame_index);
    aes256_ctr(&s->enc, ctr, in, out, len);
}

void aesfh_frame_tag(const aesfh_session *s, uint32_t frame_index,
                     const uint8_t *data, size_t len, uint8_t tag[8])
{
    /* CMAC over (frame_index || data). Small heap-free buffer (DMR frames are tiny). */
    uint8_t buf[4+512]; size_t n = 0;
    be32(buf, frame_index); n = 4;
    /* a frame longer than the buffer must not be truncated (its tail would go unauthenticated): it gets an all-ones
     * tag that aesfh_frame_check refuses by length first. No shipped path tags frames (v3 has no per-frame MAC), but
     * the primitive must not lie for the demos and tests that use it. */
    if (len > sizeof(buf)-4) { memset(tag, 0xFF, 8); return; }
    memcpy(buf+4, data, len); n += len;
    uint8_t full[16];
    aes256_cmac(&s->mac, buf, n, full);
    memcpy(tag, full, 8);
}

int aesfh_frame_check(const aesfh_session *s, uint32_t frame_index,
                      const uint8_t *data, size_t len, const uint8_t tag[8])
{
    uint8_t want[8];
    if (len > 512u) return 0;                        /* never judged on a truncated prefix */
    aesfh_frame_tag(s, frame_index, data, len, want);
    uint8_t diff = 0;
    for (int i=0;i<8;i++) diff |= want[i]^tag[i];   /* constant-time */
    return diff == 0;
}

uint32_t aesfh_hop_index(const uint8_t seed[32], uint64_t time_slot,
                         uint32_t hop_counter, uint32_t N)
{
    return aesfh_hop_index_net(seed, 0u, time_slot, hop_counter, N);
}

uint32_t aesfh_hop_index_net(const uint8_t seed[32], uint32_t net, uint64_t time_slot,
                             uint32_t hop_counter, uint32_t N)
{
    if (N == 0) return 0;
    uint8_t msg[sizeof(LBL_HOP)-1 + 16], mac[32];
    size_t n = 0;
    memcpy(msg, LBL_HOP, sizeof(LBL_HOP)-1); n = sizeof(LBL_HOP)-1;
    be64(msg+n, time_slot); n += 8;
    be32(msg+n, hop_counter); n += 4;
#ifndef HOP_FAULT_NET_IGNORED   /* fault injection (R-C3): drop the net -> test_interop's 'independent' check FAILS */
    if (net) { be32(msg+n, net); n += 4; }   /* the net: absent for net 0 = the v1 message exactly */
#endif
    hmac_sha256(seed, 32, msg, n, mac);
    uint64_t v = 0; for (int i=0;i<8;i++) v=(v<<8)|mac[i];
    return (uint32_t)(v % N);          /* tiny modulo bias, negligible for hopping */
}

#ifndef LBL_BFH
#define LBL_BFH "AESFH/bursthop/v1"   /* HMAC label for the burst-FH PRF (domain-separated from LBL_HOP) */
#endif

uint32_t aesfh_bfh_burst(uint32_t iv, uint32_t sub)
{
    return (iv & 0xFFFu) * AESFH_BFH_BURSTS_PER_SF + sub / AESFH_BFH_SUBS_PER_BURST;
}

int aesfh_bfh_is_rendezvous(uint32_t burst)
{
    return ((burst / AESFH_BFH_BURSTS_PER_SF) % AESFH_BFH_RV_EVERY) < AESFH_BFH_RV_LEN;
}

uint32_t aesfh_bfh_index(const uint8_t seed[32], uint64_t time_slot, uint32_t iv,
                         uint32_t burst, uint32_t every, uint32_t N)
{
    return aesfh_bfh_index_net(seed, 0u, time_slot, iv, burst, every, N);
}

uint32_t aesfh_bfh_index_net(const uint8_t seed[32], uint32_t net, uint64_t time_slot, uint32_t iv,
                             uint32_t burst, uint32_t every, uint32_t N)
{
    if (N == 0) return 0;
    if (every == 0) every = 1;
    uint8_t msg[sizeof(LBL_BFH)-1 + 20], mac[32];
    size_t n = 0;
    memcpy(msg, LBL_BFH, sizeof(LBL_BFH)-1); n = sizeof(LBL_BFH)-1;
    be64(msg+n, time_slot); n += 8;
    be32(msg+n, iv & ~0xFFFu); n += 4;        /* the over (role + over counter): a fresh sequence per over */
    be32(msg+n, burst / every); n += 4;       /* the block: the channel holds for `every` bursts */
#ifndef HOP_FAULT_NET_IGNORED
    if (net) { be32(msg+n, net); n += 4; }   /* the net: absent for net 0 = the v1 message exactly */
#endif
    hmac_sha256(seed, 32, msg, n, mac);
    uint64_t v = 0; for (int i=0;i<8;i++) v=(v<<8)|mac[i];
    return (uint32_t)(v % N);
}

void aesfh_chan_key(uint8_t out[32], const uint8_t root[32], uint32_t net)
{
    uint8_t info[4];
#ifndef CHAN_FAULT_NET_IGNORED          /* fault injection (R-C3): every channel the same key -> test_interop FAILS */
    be32(info, net);
#else
    (void)net; be32(info, 0u);
#endif
    hkdf_sha256((const uint8_t *)LBL_CHAN, sizeof(LBL_CHAN) - 1, root, 32, info, sizeof info, out, 32);
}

int aesfh_slot_acceptable(uint64_t rx_slot, uint64_t tx_slot, uint32_t window)
{
    uint64_t d = rx_slot > tx_slot ? rx_slot - tx_slot : tx_slot - rx_slot;
    return d <= window;
}
