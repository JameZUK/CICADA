/* MON-TU-GUARD */
#ifndef MON_UNIT_PHONEBOOK
#error "about.inc.c must be #included AFTER phonebook.inc.c — it reports on every subsystem"
#endif
#define MON_UNIT_ABOUT 1
/* about.inc.c — amalgamation unit: "what is this radio, and is it healthy?" on one screen (the menu's About page).
 *
 * Interface: about_info(id, buf) produces the text of one About row; menu_render.inc.c forward-declares it. It is
 * called by the menu's painter and only reads variables and formats text (no I/O).
 *
 * Why it is included last: every value here belongs to a different subsystem — the build stamp to the Makefile, the
 * baseband version to sct.inc.c, uptime and faults to devcheck.inc.c, the clock to rtc_hop.inc.c, the link counters
 * to gps_nmea/bt, identity to radio_id.inc.c. menu_render.inc.c is included early (it is a renderer, not a driver),
 * so producing these values there would need a forward declaration per value. One late unit and one forward
 * declaration (about_info) does the same job and reads the variables directly.
 *
 * The baseband row is not cosmetic: SCT V2.01.07BA is a precondition of every measurement (R-B6) — V2.01.05NJ does
 * not emit field 0x77 and cannot do the encrypted AMBE relay at all. This row is the only way to check that without
 * a console, so it shows what was actually read from field 0x32 and says NOT READ until something has queried it. A
 * hardcoded version here would assert the exact thing the screen is opened to verify.
 *
 * The boot log is retained, not re-run: ui.inc.c records every boot step into g_blog whether or not the verbose
 * console was on screen (the live log only appears if MENU was held at power-on), because "why did this radio come
 * up strangely?" is asked after the boot, when holding a key is no longer an option.
 */

/* small formatting helpers (buf is the menu's 14-byte scratch: 13 chars + NUL) */
static char *ab_str(char *p, const char *s, unsigned max)
{ for (unsigned i = 0; i < max && s[i]; i++) *p++ = s[i]; return p; }

/* The two-digit pad is mr_2d, in menu_render.inc.c (the menu's Date Time row uses it too). */

/* The one place an About row's text is produced. menu_render.inc.c forward-declares this. */
static const char *about_info(uint8_t id, char *buf)
{
    char *p = buf;
    switch (id) {
    case INF_AB_BUILD:  return BUILD_VER_SHOWN;   /* "<hash> FAULT" on a fault build (cmd_sys.inc.c) */
    case INF_AB_DATE:
        /* BUILD_DATE carries a time as well; the date alone is what identifies a build to a person,
         * and it is all that fits. */
        p = ab_str(p, BUILD_DATE, 10u); *p = 0; return buf;

    case INF_AB_SCT:
        /* Never a constant — see the header. Empty means nothing has queried field 0x32 yet. */
        if (!g_sct_swver[0]) return "NOT READ";
        p = ab_str(p, g_sct_swver, 13u); *p = 0; return buf;

    case INF_AB_RADIO:  p = ab_str(p, rid_name(), 13u); *p = 0; return buf;
    case INF_AB_DMRID:  p = ui_u32(p, g_dmr_id); *p = 0; return buf;

    case INF_AB_UPTIME: {
        uint32_t s = g_boot_ms / 1000u, d = s / 86400u;
        if (d) { p = ui_u32(p, d); *p++ = 'D'; *p++ = ' '; }
        p = mr_2d(p, (s / 3600u) % 24u); *p++ = ':';
        p = mr_2d(p, (s / 60u) % 60u);
        if (!d) { *p++ = ':'; p = mr_2d(p, s % 60u); }   /* seconds only while they still fit */
        *p = 0; return buf;
    }

    case INF_AB_CLOCK: {
        /* Three facts in one row: whether the clock runs, which oscillator the backup domain selected, and whether
         * the sub-second read is working. A clock that is running but coarse is a different problem from one that
         * is stopped. */
        uint32_t src = (RCU_BDCTL >> 8) & 3u;
        uint32_t sec; uint16_t ms;
        if (!rtc_running()) return "STOPPED";        /* one definition, in rtc_hop.inc.c */
        p = ab_str(p, src == 1u ? "LSE" : src == 2u ? "LSI" : "???", 3u);
        p = ab_str(p, rtc_fine(&sec, &ms) ? " FINE" : " 1HZ", 5u);
        *p = 0; return buf;
    }

    case INF_AB_FAULTS:
        if (!g_fault_tot) return "NONE";
        { static const char H[] = "0123456789ABCDEF";
          *p++ = 'E'; *p++ = '-';
          *p++ = H[(g_fault_last >> 12) & 0xF]; *p++ = H[(g_fault_last >> 8) & 0xF];
          *p++ = H[(g_fault_last >> 4)  & 0xF]; *p++ = H[g_fault_last & 0xF];
          *p++ = ' '; *p++ = 'X'; p = ui_u32(p, g_fault_tot); *p = 0; }
        return buf;

    case INF_AB_RF:
        /* Read live. 0x1846 is the AT1846S saying hello; anything else means the RFIC did not answer, which the
         * boot note reports in red. */
        if (g_rf_final == 0x1846u) return "1846 OK";
        *p++ = 'B'; *p++ = 'A'; *p++ = 'D'; *p++ = ' ';
        { static const char H[] = "0123456789ABCDEF";
          *p++ = H[(g_rf_final >> 12) & 0xF]; *p++ = H[(g_rf_final >> 8) & 0xF];
          *p++ = H[(g_rf_final >> 4)  & 0xF]; *p++ = H[g_rf_final & 0xF]; }
        *p = 0; return buf;

    case INF_AB_LINKS:
        /* Shows the vector, not the behaviour: irq>0 is the only proof the interrupt fired at all; bytes arriving
         * without it would mean something else delivered them. '+' means the vector has fired, '-' that it never
         * has — which reads the same as "no module fitted", and saying so honestly is the point. */
        p = ab_str(p, "GPS", 3u); *p++ = g_gps_irq_entries ? '+' : '-';
        *p++ = ' ';
        p = ab_str(p, "BT", 2u);  *p++ = g_bt_irq_entries  ? '+' : '-';
        *p = 0; return buf;

    case INF_AB_MEM:
        /* Labelled MSP deliberately: this figure says nothing about the per-thread stacks, which are the tight
         * ones (see io.inc.c); a row reading "free RAM" would invite that misreading. */
        p = ui_u32(p, stack_free_bytes()); *p++ = 'B'; *p++ = ' ';
        p = ab_str(p, "MSP", 3u); *p = 0; return buf;

    default: return "";
    }
}

/* The two full-screen views, about_paint_logo() and about_paint_bootlog(), live in ui.inc.c beside the retained boot
 * log they render, in the module that is the only thing drawing on the panel. They need nothing from the late
 * subsystems this file exists to reach, and keeping them there lets uirender.c render the real painter rather than a
 * copy. */
