/* nvhost_seam.h — the host harnesses' one binding of the NAND settings store: nvstore.h over the chip model (nandsim.h), with
 * the firmware's CRC. One copy for settingsstorehost.c and radiocfghost.c (P1). The firmware's binding is flash.inc.c
 * (nvs_get / nvs_put / nvs_del / nvs_unreadable). Includer provides: <stdint.h>, <string.h>. */
#ifndef NVHOST_SEAM_H
#define NVHOST_SEAM_H
/* the same CRC32 the firmware uses (dfu.inc.c) — table-free reflected CRC-32/ISO-HDLC */
static uint32_t dfu_crc32(const uint8_t *d, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) {
        c ^= d[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1u)));
    }
    return ~c;
}

/* ---- the one seam: the NAND settings store (nvstore.h) over the chip model (nandsim.h) --------------------------------- */
static uint32_t nv_crc32(const uint8_t *d, uint32_t n) { return dfu_crc32(d, n); }   /* the firmware's: dfu_crc32 */
#include "nvobj.h"
#include "nandsim.h"
static int hio_read(void *c, uint32_t b, uint32_t p, uint32_t off, uint8_t *dst, uint32_t n) { (void)c; return sim_read(b, p, off, dst, n); }
static int hio_erased(void *c, uint32_t b, uint32_t p) { (void)c; return sim_erased(b, p); }
static int hio_program(void *c, uint32_t b, uint32_t p, const uint8_t *src, uint32_t n) { (void)c; return sim_program(b, p, src, n); }
static int hio_erase(void *c, uint32_t b) { (void)c; return sim_erase(b); }
static int hio_isbad(void *c, uint32_t b) { (void)c; return g_sim[b].bad; }
static nv_io g_hnv_io = { hio_read, hio_erased, hio_program, hio_erase, hio_isbad, 4u, 0 };
static nv_state g_hnv; static int g_hnv_scanned;
static int g_nvs_refuse;                  /* the next put / delete is REFUSED (an un-armed radio, a refused write): nothing changes */
static int g_nvs_cut = -1;                /* a power cut after this many more puts: every later one is lost (-1 = none) */
static void hnv_ready(void) { if (!g_hnv_scanned) { nv_scan(&g_hnv_io, &g_hnv); g_hnv_scanned = 1; } }
static void hnv_reboot(void) { memset(&g_hnv, 0, sizeof g_hnv); g_hnv_scanned = 0; nandsim_power_on(); }   /* RAM gone, the chip kept */
static void hnv_blank(void) { for (uint32_t b = 0; b < SIM_BLOCKS; b++) nandsim_blank(b); hnv_reboot(); }
static int nvs_get(uint32_t id, uint32_t ver, void *dst, uint32_t n)
{ hnv_ready(); return nv_get_exact(&g_hnv_io, &g_hnv, id, ver, (uint8_t *)dst, n); }
static int nvs_put(uint32_t id, uint32_t ver, const void *src, uint32_t n)
{ if (g_nvs_refuse) { g_nvs_refuse = 0; return 0; }
  if (g_nvs_cut == 0) return 0;
  if (g_nvs_cut > 0) g_nvs_cut--;
  hnv_ready(); return nv_put(&g_hnv_io, &g_hnv, id, ver, (const uint8_t *)src, n); }
/* the firmware's rule (flash.inc.c nvs_del): deleting what is not stored is no write at all */
static int nvs_del(uint32_t id) { hnv_ready(); return (g_hnv.active >= 0 && g_hnv.pg[id]) ? nvs_put(id, 0u, 0, 0u) : 1; }
/* a record written straight into the store, as another firmware would have written it (the fault injections), then a reboot */
static void hnv_inject(uint32_t id, uint32_t ver, const void *src, uint32_t n)
{ hnv_ready(); (void)nv_put(&g_hnv_io, &g_hnv, id, ver, (const uint8_t *)src, n); hnv_reboot(); }
static uint32_t host_progs(void) { uint32_t n = 0; for (uint32_t b = 0; b < SIM_BLOCKS; b++) n += g_sim[b].progs; return n; }   /* chip programs */
/* the firmware's rule (flash.inc.c nvs_unreadable): stored, but its page cannot be read now */
static __attribute__((unused)) int nvs_unreadable(uint32_t id) { hnv_ready(); return nv_unreadable(&g_hnv_io, &g_hnv, id); }
/* a read error on an object already stored: its page's load reports uncorrectable (nandsim flag) */
static __attribute__((unused)) void hnv_make_unreadable(uint32_t id) { hnv_ready(); if (g_hnv.active >= 0 && g_hnv.pg[id]) g_sim[g_hnv.active].flag[g_hnv.pg[id]] = 1u; }
#endif
