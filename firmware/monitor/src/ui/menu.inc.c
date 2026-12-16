/* menu.inc.c — the menu engine: navigation, editing, and the value chokepoint.
 *
 * #included by main.c and driven from the panel via menu_key_route() + menu_tick_1ms() (panel.inc.c), on the UI
 * thread (t_ui). menu_render.inc.c draws it; settings.inc.c implements the chokepoint it writes through.
 *
 * ── The shape, and why
 * RAM decides this design. The panel is 160x128; a framebuffer would be 160*128*2 = 40 KB and there are ~23 KB of
 * SRAM free. There is therefore no retained-mode UI and no back buffer: the renderer paints changed cells straight
 * to the panel, which is what ui_tick already does. Everything below is built to make that affordable — the engine
 * holds only a cursor, and the tree itself is `const` data in flash.
 *
 *   RAM cost of the whole menu system:  sizeof(menu_ui) — a 6-deep nav stack and an edit scratch.
 *   Adding a setting costs zero RAM and one table row.
 *
 * ── The chokepoint is the architecture: nothing is called directly
 * Items carry a setting id, never a function pointer. Every read goes through menu_get(id) and every write through
 * menu_set(id,val) — two functions, implemented by the settings layer, which is the only thing that talks to
 * drivers. Consequences that matter:
 *   * the menu cannot reach a driver even by accident; it has no way to name one;
 *   * the table stays pure `const` (no relocations, no RAM copy);
 *   * one place to check/record a rejected write (R-C2);
 *   * the engine is host-testable by stubbing two functions — which is how it is tested (menuhost).
 * The renderer never reaches for the bus either (R-U2).
 *
 * ── Names come from stock
 * Labels are stock's own wherever stock has the concept — including ones that might look new: stock already ships
 * `AES Type`, `Encrypt Type`, `Pairing`, `Pin Code`, `Private Call`, `Time Zone`. Only frequency hopping has no
 * stock name. A user coming from a stock 878 should not have to learn new words for the same ideas. */
#define MON_UNIT_MENU 1
#include "txpower.h"   /* the Tx Power levels */
#include "keyfunc.h"   /* the Key Func lists, defaults and press timing */
#include "subaudio.h"   /* the CTCSS / DCS value range (TCDT / RCDT rows) */

#define MENU_DEPTH   6u    /* nav stack; the tree below is 3 deep, so this is generous */
#define MENU_ROWS   6u     /* visible rows: six 14 px rows in the BIG face (y 31-114); in the text of record cell
                            * rows 3..8 — rows 0-1 are the status bar, 2 the title. */
#define MENU_EXIT_MS 15000u /* stock calls this "Menu Exit Time" */
/* The usable DMR ID range (source ID and talkgroup) — one constant for the menu controls below and the console's
 * parse_dmrid (radio_id.inc.c): a console value above the menu's bound could not be represented by the menu shadow,
 * settings_sync_from_radio would keep the stale one, and prefs_save (replayed last at boot) would bring it back. */
#define DMR_ID_MIN 1u
#define DMR_ID_MAX 16776415u

typedef enum {
    MI_SUBMENU = 0,   /* descends into another page      */
    MI_BOOL,          /* Off / On                        */
    MI_ENUM,          /* one of opts[]                   */
    MI_U32,           /* bounded number, lo..hi step     */
    MI_ACTION,        /* fires once, no value            */
    MI_TEXT,          /* a name, typed on the keypad     */
    MI_INFO,          /* read-only display               */
    /* a link: `sub` = the home page, `id` = the home row's id. The row is its home row (mi_res) — label, value, help,
     * edit — so the Quick page cannot drift from the one home of each setting (P1). Label 0. */
    MI_LINK
} mi_type;

/* Setting ids. The menu never names a driver — only these.
 * Ids that must not come back as simple controls (a control that silently does nothing — or the wrong thing — is
 * worse than none):
 *   hop on/off    `g_hop_mode` is not an enable, it selects RANGE vs LIST; hopping is on when hop_N() is non-zero,
 *                 which needs a configured range or list (Freq Hop is SET_FH_EN, the channel's).
 *   hop dwell     FH_DWELL_S is a compile-time #define and a network parameter: both radios derive the slot from
 *                 it, so changing it on one silently desyncs the pair. It needs an agreement mechanism first.
 *   cipher type   the only cipher is AES.
 *   time zone     nothing displays local time, and the rule is UTC everywhere (R-M6).
 * The prefs layout (settings_store.inc.c PREFS_N_IDS / PREFS_VER) stores the ids below PREFS_N_IDS by number: a
 * radio-wide setting goes there with a PREFS_VER bump; channel fields and views come after it and are never stored
 * by number. */
enum {
    SET_NONE = 0,
    SET_RADIO_ID, SET_SQUELCH, SET_TX_POWER, SET_BEEP, SET_BACKLIGHT,
    SET_ENCRYPT, SET_TIME_SYNC,
    SET_COLOUR_CODE, SET_TALKGROUP, SET_CALL_TYPE, SET_ROGER, SET_RADIO_NAME, SET_PLAN_ADVERT,
    /* Volume, via the deferred-apply path: hw_set_volume is a device call that can take g_bus, so the drain records
     * intent and settings_service() performs it (settings_apply.inc.c). */
    SET_VOLUME,
    SET_SCREEN_FX,          /* main-screen motion: Off / Live / Full */
    /* SET_CLEAR_RX sits in the retired pairing-code slot (the Pair Radios wizard has its own code entry and joins
     * through ACT_PAIR_JOIN): the same number, so the prefs layout does not move. Safe by construction: that slot
     * was never persistable, so every saved record holds 0 there, and 0 is SET_CLEAR_RX's default (Always relay).
     * Values: 0 Always relay, 1 Stock. */
    SET_CLEAR_RX,
    /* stock's 5-level Mic Gain (table -> P1/R0x3B + P0/R0x56 + P0/R0x58; engine.inc.c hw_mic_gain_*). Deferred-apply
     * like SET_VOLUME. */
    SET_MIC_GAIN,
    /* the background time-sync period once converged: Off/5/10/30/60 min. */
    SET_AUTO_SYNC,
    /* stock's GPS On/Off: powers the AT6558 through AT1846S reg 0x1F GPIO2 (rf.inc.c at1846_wire_val). Default On. */
    SET_GPS,
    /* S-Meter hold: Stock (~0.2 s) / Slow (~1 s) / Raw. */
    SET_SMETER,
    /* stock's Bluetooth On/Off: PA1 module power + stock's AT init (bt.inc.c BT_SEQ_ON/OFF). Default Off. */
    SET_BT,
    /* Range Replies: this radio answers a paired radio's range test (the report, then the echo — echo_wire.inc.c).
     * 0 On (the default), 1 Off. In the layout slot SET_FH_BAND once held: prefs wrote 0 there after Band Change
     * moved to the plan, so every saved record already holds this setting's default. */
    SET_ECHO_REPLIES,
    /* the DMR TX time slot (stock's channel slot): TS1 / TS2. Default TS1. Value = slot - 1. */
    SET_DMR_TS,
    /* stock's "No-Signal Ste": Off / 55.2 Hz / 259.2 Hz — the analog squelch-tail tone sent at un-key and detected
     * on receive (rf.inc.c g_ste). Default 259.2 Hz = stock factory. */
    SET_STE,
    /* An id with no tree row is refused by menu_set (the SET_VOLUME precedent), so an id is inert until its row and
     * its apply land together. Names and option sets are stock's. */
    SET_FH_EN,      /* Freq Hop On/Off — the channel's (chanrec.h cc byte bit 5); never prefs (one store) */
    SET_ANA_MIC,    /* stock "AnaMic Level" -> AT1846S 0x44/0x64 */
    SET_TOT,        /* stock "TX Timer" Off/30..240 s */
    SET_BANDWIDTH,  /* stock "Band width" Narrow/Wide (FM) */
    SET_KEY_PF1S, SET_KEY_PF1L, SET_KEY_PF2S, SET_KEY_PF2L, SET_KEY_TOPS, SET_KEY_TOPL,   /* stock "Key Func" */
    SET_MODE,       /* DMR / FM — a channel-entry transition, radio_cfg owns it (not a prefs value) */
    SET_FREQ,       /* the channel frequency in kHz — a retune, radio_cfg owns it (not a prefs value) */
    /* stock's P1/P2 Short/Long */
    SET_KEY_P1S, SET_KEY_P1L, SET_KEY_P2S, SET_KEY_P2L,
    /* burst-FH concealment Off/On, default Off. A radio-wide setting (a prefs id). */
    SET_BFH_CONCEAL,
    /* Security > Garble Mute (the nibble guard, g_rx_nibguard) and Other > Busy Hold (g_ptt_busy), both default On.
     * Radio-wide prefs ids. */
    SET_RX_NIBGUARD, SET_PTT_BUSY,
    /* SET_BFH_CLPARK: Hopping > Carrier Park, RETIRED 2026-12-14 (#70, operator after s_f70b: a burst-FH receiver
     * follows a fade instead of parking on the carrier lost). No row, no read, not persistable: the id stays so the
     * prefs layout and every id after it keep theirs (PREFS_VER unchanged; a stored value there is skipped at load).
     * Voice > Talk Permit (g_talk_permit: Off / After Hold / Every Key). A radio-wide prefs id. */
    SET_BFH_CLPARK, SET_TALK_PERMIT,
    /* Hopping > Advanced > TX Lead-in (g_tx_leadin, bfh.h TXLEAD_*: Off / Full, default Full). A radio-wide prefs id.
     * Multi-valued on purpose: further timed lead-ins take further values of this id, not another id. */
    SET_TX_LEADIN,
    /* Audio > Sound — stock's Radio Set > Voice Func > Enhance Sound, the baseband's audio-equaliser profile
     * (0 Normal / 1 Mic Enhance / 2 Indoor / 3 Outdoor, sct.inc.c g_eq_prof; default ENH_SOUND_DEFAULT) — and
     * Audio > Mic Gate (the codec's microphone noise gate on a digital transmit path, audio.inc.c g_micgate_on;
     * default On). Radio-wide prefs ids. */
    SET_ENH_SOUND, SET_MIC_GATE,
    /* Audio > Vocoder — the vocoder's own options (voc_opt.h: 0 Stock, 1 No NS, 2 AGC, 3 both; default Stock = what
     * stock sends). A radio-wide prefs id, the last one. */
    SET_VOCODER,
    /* the channel's sub-audio (stock Chan Set TCDT / RCDT / Squelch mode), past the prefs layout: channel fields,
     * persisted in the channel record (chanrec.h tx_tone / rx_tone / CS_F_SQTONE), never in prefs. Values:
     * subaudio.h's (0 Off, 1..51 CTCSS, 52..1075 DCS N/I); Squelch mode 0 Carrier, 1 CTC/DCS. */
    SET_TX_TONE, SET_RX_TONE, SET_SQ_MODE,
    SET_TX_FREQ,    /* the FM channel's Tx Freq, kHz — a channel field (never prefs) */
    SET_BURST_FH,   /* the DMR channel's Burst FH: 0 Off, 1..4 = every 1/2/3/6 bursts — a channel field */
    /* the Hop Plan page (plan_menu.inc.c): which range the rows show, and that range's start (kHz), step (an
     * OPT_PLSTEP index), channels and In Use. Views of the band plan (g_bp), never prefs; plan_menu_read answers for
     * them. Note: contiguous, SEL..ON — plan_menu_dead tests the range. */
    SET_PLAN_SEL, SET_PLAN_BASE, SET_PLAN_STEP, SET_PLAN_COUNT, SET_PLAN_ON,
    SET_FH_BAND,    /* the plan's Band Change (Live / Per Over): a view of the plan's flag, never prefs */
    /* the Channel page's one Hopping row: 0 Off, 1 Slow, 2..5 Burst every 1/2/3/6 — a view over SET_FH_EN +
     * SET_BURST_FH (its apply sets both; never stored by number). */
    SET_FH_MODE,
    SET__COUNT
};
/* Action ids — things that do something rather than hold a value. Deliberately disjoint from the setting ids
 * (0x80+): both live in the item's one `id` field, and overlapping ranges would leave only the item type at every
 * lookup site between "pair" and "radio ID". Disjoint by construction; the type filter is belt-and-braces. */
#define ACT_BASE 0x80u
enum { ACT_NONE = 0, ACT_SAVE = ACT_BASE, ACT_PAIR_START,
       ACT_ABOUT_LOGO,      /* full-screen CICADA badge — display only, keys nothing */
       ACT_ABOUT_BOOTLOG,   /* the retained boot log, viewable on any boot            */
       ACT_ABOUT_FAULTLOG,  /* the timestamped fault-history ring, browsable on-radio */
       ACT_PLAN_FORCE,      /* seize band-plan mastership — confirm-gated             */
       ACT_RADIO_CHECK,     /* open the Radio Check screen — keys nothing itself */
       ACT_SYNC_NOW,        /* ask the master's chain for the time now — keys the PA, confirm-gated */
       ACT_HOP_VIEW,        /* full-screen hop graph with per-channel quality — display only, keys nothing */
       ACT_RC_ECHO,         /* the Radio Check echo request: value = flags | target << 8 — keys the PA */
       ACT_SIGNAL,          /* live received signal (dB above this radio's cal) — keys nothing */
       ACT_FMRADIO,         /* FM broadcast receiver (RDA5802N) — keys nothing */
       ACT_PAIR_WIZARD,     /* open the Pair Radios wizard (a full-screen view) — keys nothing itself */
       ACT_PAIR_JOIN,       /* the wizard's JOIN: the queued value is the 6-digit code — arms + listens, no key */
       ACT_PAIR_CANCEL,     /* the wizard's CANCEL — anything the exchange put in use comes back out */
       ACT_RESET_SETTINGS,  /* menu settings -> defaults (prefs wiped), then reboot — confirm-gated */
       ACT_WIPE_KEYS,       /* = `cfg wipe` (seed, keys, plan role, menu settings), then reboot — confirm-gated */
       ACT_PAIR_CHAN,       /* the wizard's channel page: the value is the pairing channel (kHz) — keys nothing */
       ACT_CHAN_SELECT,     /* select a memory channel: the queued value is the slot (0..63) — keys nothing */
       ACT_CHAN_NEW,        /* a copy of the channel in use, in the first free slot, selected — keys nothing */
       ACT_CHAN_DEL,        /* delete the channel in use (the next is selected); not the last — confirm-gated */
       ACT_CHAN_LIST,       /* the Channels list (a full-screen view): pick the channel to use — keys nothing itself */
       ACT_PLAN_ADD,        /* Hop Plan: a new range (one channel, on the channel in use) — keys nothing */
       ACT_PLAN_DEL,        /* Hop Plan: delete the range shown — confirm-gated */
       ACT_PLAN_PUSH,       /* Hop Plan: send the plan to the paired radios (`plan push`) — keys the PA, confirm */
       ACT_RC_SILENT,       /* the Radio Check screen's `#`: the silent check (a power-ramped ping) — keys the PA */
       ACT_RC_STOP,         /* the Radio Check screen's Stop: give up the test in progress — keys nothing */
       ACT_PAIR_INVITE,     /* the wizard's "Invite to my net" (the master only): `pair invite` — the offer beacon keys */
       ACT__END };

/* MI_INFO rows that show a live value. Same disjoint-range trick as ACT_BASE directly above, for the same reason:
 * `id` is shared with the setting-id space, so a separate base makes a collision impossible by construction rather
 * than by everyone remembering to check. An INFO row with id 0 renders blank. */
#define INF_BASE 0xC0u
enum { INF_NONE = 0,
       INF_FH_STATE = INF_BASE,  /* OFF / ARMED / RUN n — configured vs actually hopping */
       INF_FH_DWELL,             /* retired (no row, no answer): the id stays so the ones after it keep theirs */
       INF_FH_LAST,              /* the channel the last hop landed on                   */
       /* The shared band plan. The digest row is the important one: two radios that hold different hopsets hop
        * differently and never meet, with no symptom but a dead link. The fingerprint on the glass lets a user read
        * it off both radios and see agreement without either needing to hear the other — the manual form of the
        * CFG_ADVERT check. */
       INF_PLAN_DIGEST,          /* first 4 bytes of the plan digest — compare across radios */
       INF_PLAN_ROLE,            /* MASTER / SLAVE, and the mastership term                  */
       INF_PLAN_SET,             /* ranges enabled and total channels in the hopset          */
       INF_PB_COUNT,             /* roster size, and how many are present right now      */
       INF_PB_RECENT,            /* most recently heard NAMED peer                       */
       /* Live radio state: each row answers with an accessor; a label with an empty value on a tuned radio would lie
        * by omission (`make screens` renders them). */
       INF_RF_FREQ,              /* retired (the main screen shows the frequency) */
       INF_RF_MODE,              /* retired (the main screen shows the mode)      */
       INF_ENC_TYPE,             /* the cipher in use: AES-256 is the only one           */
       INF_TIME_NOW,             /* UTC time of day, or NOT SET when the RTC is stopped  */
       INF_TS_STATE,             /* MASTER / MASTER GPS / SYNC R<n> <name> / NOT SYNCED / SYNCING */
       /* Submenu summaries: `id` on an MI_SUBMENU names a summary value shown beside the chevron (kept: it says the
        * row descends). The menu root is a 3x3 icon grid, which shows no values; System > About carries the build. */
       /* About. Everything below is answered by about.inc.c, which the amalgamation includes late precisely so it can
        * see every subsystem it reports on without a forest of accessors. */
       INF_AB_BUILD,             /* CICADA build stamp (git short hash)                  */
       INF_AB_DATE,              /* build date                                           */
       INF_AB_SCT,               /* SCT baseband version as read — never a constant      */
       INF_AB_RADIO,             /* this radio's friendly name                           */
       INF_AB_DMRID,             /* this radio's 24-bit DMR id                           */
       INF_AB_UPTIME,            /* since power-on                                       */
       INF_AB_CLOCK,             /* RTC source + whether the sub-second read is live      */
       INF_AB_FAULTS,            /* count + the most recent E-code                       */
       INF_AB_RF,                /* AT1846S chip-id readback — the boot log used to say this */
       INF_AB_LINKS,             /* GPS / BT vector liveness at a glance                 */
       INF_AB_MEM,               /* free stack headroom                                  */
       INF__END };
#define ACT__COUNT (ACT__END - ACT_BASE + 1u)   /* count of real actions, +1 for the NONE slot */
/* MI_TEXT ids that are not settings — a name stored outside prefs (the channel's own record). The same disjoint-range
 * trick: no setting, action or info id can be one of these, so menu_get_text / menu_set_text dispatch on the id alone. */
#define TXT_BASE 0xE0u
enum { TXT_CHAN_NAME = TXT_BASE,     /* the name of the channel in use (channels.inc.c chan_set_name) */
       TXT_CHAN_LABEL };                /* read-only: its number + name ("14 BFH UHF") — the Channel(s) rows' value */
_Static_assert(INF__END <= TXT_BASE, "text ids must stay above the info ids");

typedef struct {
    const char *label;
    uint8_t     type;
    uint8_t     id;        /* setting id (value types) or action id (MI_ACTION) */
    uint8_t     sub;       /* page index (MI_SUBMENU) */
    uint8_t     nopt;      /* MI_ENUM */
    const char *const *opts;
    /* a MI_U32 row's lo / hi / step are not here: they are its setting's, in MENU_BOUNDS (below), read through mi_lo /
     * mi_hi / mi_step — so a setting shown on two rows (Mic Level) has one set of bounds, and rows that need none cost
     * no flash for them. */
    /* One line of context, shown under the list when the page leaves room. Last in the struct on purpose: an
     * initialiser that stops short of it gets 0, so a row without help costs nothing to declare.
     * Only where the truth is not on the row already: "Squelch: sets the squelch" is noise; that a menu action keys
     * the PA, or that a beep is local and the far end hears nothing, is not. Every string here restates a fact this
     * file's own comments already establish. */
    const char *help;
    /* This action must be confirmed. Trailing for the same reason `help` is. Set it on any MI_ACTION that transmits,
     * erases, or changes state shared with another radio.
     * Note: do not set it on ordinary settings. A confirm on Volume is noise, and noise trains a user to press through
     * confirmations without reading them — which would make the one on `Pairing` worthless. The value of a confirm is
     * that it is rare. */
    uint8_t confirm;
    /* the mode a row applies to (MR_ANY / MR_DMR / MR_FM); a row for the other mode is hidden (menu_row_shown).
     * Trailing for the same reason as `help` and `confirm`. */
    uint8_t modes;
} menu_item;
_Static_assert(sizeof(void *) != 4u || sizeof(menu_item) == 20u, "a row is 20 B on the radio - a new field "
               "belongs in the trailing bytes, or in a side table like MENU_BOUNDS");
enum { MR_ANY = 0, MR_DMR = 1, MR_FM = 2 };

typedef struct { const char *title; const menu_item *items; uint8_t n; } menu_page;

/* The bounds of every numeric setting — one entry per MI_U32 setting id, one source for every row that shows it (the
 * Quick page's copies included), the menu's range check (settings.inc.c), its stepping (menu_step, Key Func) and its
 * digit entry. A MI_U32 row whose id has no entry reads lo = hi = step = 0: menuhost's tree check refuses it. */
typedef struct { uint8_t id; uint32_t lo, hi, step; } menu_bounds;
static const menu_bounds MENU_BOUNDS[] = {
    { SET_FREQ,        136000u, 480000u, 25u },
    { SET_MIC_GAIN,    1u, 5u, 1u },
    { SET_SQUELCH,     0u, 9u, 1u },
    { SET_COLOUR_CODE, 0u, 15u, 1u },
    { SET_TX_FREQ,     136000u, 480000u, 25u },
    { SET_TALKGROUP,   DMR_ID_MIN, DMR_ID_MAX, 1u },
    { SET_TX_TONE,     SA_OFF, SA_MAX, 1u },
    { SET_RX_TONE,     SA_OFF, SA_MAX, 1u },
    { SET_ANA_MIC,     1u, 5u, 1u },
    { SET_RADIO_ID,    DMR_ID_MIN, DMR_ID_MAX, 1u },   /* DMR 24-bit usable range */
    { SET_PLAN_SEL,    1u, 8u, 1u },
    { SET_PLAN_BASE,   136000u, 480000u, 25u },
    { SET_PLAN_COUNT,  1u, 2000u, 1u },
};
static const menu_bounds *mi_bounds(const menu_item *it)
{
    static const menu_bounds none = { 0u, 0u, 0u, 0u };
    for (unsigned i = 0; i < sizeof MENU_BOUNDS / sizeof MENU_BOUNDS[0]; i++)
#ifndef MENU_FAULT_BOUNDS_NEXT     /* R-C3: settingshost t_bounds FAILS (a setting reads its neighbour's bounds) */
        if (MENU_BOUNDS[i].id == it->id) return &MENU_BOUNDS[i];
#else
        if (MENU_BOUNDS[i].id == it->id) return &MENU_BOUNDS[(i + 1u) % (sizeof MENU_BOUNDS / sizeof MENU_BOUNDS[0])];
#endif
    return &none;
}
static uint32_t mi_lo(const menu_item *it)   { return mi_bounds(it)->lo; }
static uint32_t mi_hi(const menu_item *it)   { return mi_bounds(it)->hi; }
static uint32_t mi_step(const menu_item *it) { return mi_bounds(it)->step; }

/* ── the tree (const, in flash) ───────────────────────────────────────────────────────────────── */
static const char *const OPT_OFFON[]  = { "Off", "On" };
static const char *const OPT_ONOFF[] = { "On", "Off" };   /* a setting whose stored 0 is On (Range Replies) */
/* Very Low below stock's four; index = the level (txpower.h), so the option order is the level order. Short names: a
 * row is a BIG label + a value in 144 px. */
static const char *const OPT_POWER[]  = { "Very Low", "Low", "Middle", "High", "Turbo", "Auto" };
_Static_assert(sizeof OPT_POWER / sizeof OPT_POWER[0] == PWR_LEVELS + 1u && PWR_SET_AUTO == PWR_LEVELS,
               "one Tx Power option per level (txpower.h), then Auto at PWR_SET_AUTO");
static const char *const OPT_LIGHT[]  = { "Always", "10S", "30S", "60S" };
static const char *const OPT_FX[]     = { "Off", "Live", "Full" };   /* screen motion */
static const char *const OPT_FHBAND[] = { "Live", "Per Over" };  /* index = FHB_MODE_* (fhband.h) */
static const char *const OPT_SMETER[] = { "Stock", "Slow", "Raw" };  /* index = UI_SMETER_* (ui_status.h) */
static const char *const OPT_TS[]     = { "Slot 1", "Slot 2" };       /* index = slot - 1 */
static const char *const OPT_STE[]    = { "Off", "55.2 Hz", "259.2 Hz" };   /* stock's own option names */
static const char *const OPT_SQMODE[] = { "Carrier", "CTC/DCS" };   /* stock Squelch mode 0 / 1 (2-4 need Opt Signal) */
#include "bfh.h"
#include "voc_opt.h"   /* Audio > Vocoder: VOC_OPT_N and the bit function */
/* index = bfh.h's encoding (0 Off, v = every BFH_EVERY[v-1]); settingsstorehost t_chan_burstfh checks each label's
 * number */
static const char *const OPT_BFH[]    = { "Off", "Every 1", "Every 2", "Every 3", "Every 6" };
/* the Hopping row: Off, Slow (the 8 s dwell), then Burst every N (OPT_BFH's intervals, bfh.h BFH_EVERY) */
static const char *const OPT_FHMODE[] = { "Off", "Slow", "Burst 1", "Burst 2", "Burst 3", "Burst 6" };
/* the Hop Plan's Step row: plan_menu.inc.c PLAN_STEP_HZ, the same order; Other = a step typed on the console */
static const char *const OPT_PLSTEP[] = { "6.25 kHz", "12.5 kHz", "20 kHz", "25 kHz", "30 kHz", "40 kHz", "50 kHz", "100 kHz", "Other" };
_Static_assert(sizeof OPT_BFH / sizeof OPT_BFH[0] == BFH_EVERY_N + 1u, "one Burst FH option per bfh.h interval, after Off");
static const char *const OPT_TALKPERMIT[] = { "Off", "After Hold", "Every Key" };
static const char *const OPT_TXLEAD[] = { "Off", "Full" };   /* bfh.h TXLEAD_OFF / TXLEAD_FULL (TXLEAD_N of them) */
#define ENH_SOUND_N 4u       /* stock's four Enhance Sound values (sct.inc.c profiles) */
static const char *const OPT_ENH[] = { "Normal", "Mic Enhance", "Indoor", "Outdoor" };   /* stock's own value names */
_Static_assert(sizeof OPT_ENH / sizeof OPT_ENH[0] == ENH_SOUND_N, "one Enhance Sound option per profile");
static const char *const OPT_VOCODER[] = { "Stock", "No NS", "AGC", "No NS+AGC" };   /* voc_opt.h's values */
_Static_assert(sizeof OPT_VOCODER / sizeof OPT_VOCODER[0] == VOC_OPT_N, "one Vocoder option per voc_opt.h value");
static const char *const OPT_AUTOSYNC[] = { "Off", "5 Min", "10 Min", "30 Min", "60 Min" };
static const char *const OPT_CALLT[]  = { "Private Call", "Group Call" };   /* stock's own names */
/* stock's TX Timer; index x 30 s */
static const char *const OPT_TOT[]    = { "Off", "30S", "60S", "90S", "120S", "150S", "180S", "210S", "240S" };
/* stock's Band width names, Wide first: index 0 = Wide = the default. A record saved before this setting was
 * persistable holds 0 in this slot (prefs_save writes 0 for an id not yet persistable), so 0 must mean what the radio
 * has always done (Wide). Stock lists Narrow first; the order on the glass is a presentation choice, the setting is
 * the same. Stock's factory TX Timer is 120S; here it ships Off (R-B2). */
static const char *const OPT_BW[]     = { "Wide", "Narrow" };
static const char *const OPT_CLEARRX[] = { "Always relay", "Stock" };   /* index = g_rx_clear_stock */
static const char *const OPT_MODE[]   = { "DMR", "FM" };   /* stock "Channel Type" Dig / Ana; index = SET_MODE value */
/* Key Func — stock's function names, in keyfunc.h's list order (a row stores the index into its list). */
static const char *const OPT_KF_SD[]  = { "Off", "Volt", "Tx Power", "FM/DMR", "Digi Encrypt", "Monitor", "FM Radio",
                                          "TBST Send", "Freq Hop", "Radio Check", "Sq Level" };   /* PF1/PF2 Short */
static const char *const OPT_KF_S[]   = { "Off", "Volt", "Tx Power", "FM/DMR", "Digi Encrypt", "Monitor", "FM Radio",
                                          "Freq Hop", "Radio Check", "Sq Level" };                /* Top/P1/P2 Short */
static const char *const OPT_KF_L[]   = { "Off", "Volt", "Tx Power", "FM/DMR", "Digi Encrypt", "FM Radio",
                                          "Freq Hop", "Radio Check", "Sq Level" };                /* every Long */
_Static_assert(sizeof OPT_KF_SD / sizeof OPT_KF_SD[0] == KF_NSHORT_DIRECT && sizeof OPT_KF_S / sizeof OPT_KF_S[0] == KF_NSHORT
               && sizeof OPT_KF_L / sizeof OPT_KF_L[0] == KF_NLONG, "one option name per keyfunc.h list entry");
/* A Key Func id -> (key, slot). The ids are two contiguous runs (PF1S..TOPL, then P1S..P2L appended last),
 * each S,L per key in stock's key order. Returns 0 for any other id. Shared by the apply, the read-back and the tests. */
__attribute__((unused)) static int menu_kf_of(uint8_t id, int *k, int *slot)
{
    if (id >= SET_KEY_PF1S && id <= SET_KEY_TOPL) { unsigned o = (unsigned)(id - SET_KEY_PF1S); *k = (int)(o / 2u); *slot = (int)(o % 2u); return 1; }
    if (id >= SET_KEY_P1S  && id <= SET_KEY_P2L)  { unsigned o = (unsigned)(id - SET_KEY_P1S); *k = KFK_P1 + (int)(o / 2u); *slot = (int)(o % 2u); return 1; }
    return 0;
}
/* A bitmask read as four options — bit0 = my over ended, bit1 = theirs. Index 1 is the old boolean's "on", so an
 * older record restores as "My Over". Both are heard in your speaker; nothing is transmitted. */
static const char *const OPT_ROGER[]  = { "Off", "My Over", "Their Over", "Both" };

/* The tree. Nine groups on the 3x3 grid in keypad order, so a digit at the root opens its group:
 *     1 Quick     2 Channel   3 Security
 *     4 Hopping   5 Audio     6 Display
 *     7 Tools     8 Keys      9 System
 * Rules:
 *   * One home per setting (P1): the Quick page holds links. A channel's settings, its hopping and its plan are on
 *     the Channel page; the radio-wide pages say "all channels".
 *   * Read-only rows may sit on a settings page (the cursor skips them); the other mode's rows are hidden.
 *   * Plain names, not stock's: for row labels this supersedes the stock-names note in the header.
 *   * Nothing is saved by hand: a changed value is stored by the settings drain after the edit (settings_apply.inc.c,
 *     store-on-change), held while a call is up.
 *   * No help text names the console: a user of the radio has none.
 * The grid's icons are g_ui_group_icons (ui.inc.c), by position: MI_MAIN[i] is icon i. */
enum { PG_MAIN = 0, PG_QUICK, PG_CHANNEL, PG_SECURITY, PG_HOP, PG_AUDIO, PG_DISPLAY, PG_TOOLS, PG_KEYS, PG_SYSTEM,
       PG_PLAN, PG_HOPADV, PG_SIDEKEYS, PG_TIMEGPS, PG_STATUS, PG_ABOUT, PG__COUNT };

/* The root's label is the GRID's caption (8 columns at most — menurenderhost checks it); the page title is the long
 * name, shown in the title row once the group is open. The grid's icons are g_ui_group_icons (ui.inc.c), by POSITION. */
static const menu_item MI_MAIN[] = {
  { "Quick", MI_SUBMENU, SET_NONE, PG_QUICK, 0,0 },
  { "Channel", MI_SUBMENU, SET_NONE, PG_CHANNEL, 0,0 },
  { "Security", MI_SUBMENU, SET_NONE, PG_SECURITY, 0,0 },
  { "Hopping", MI_SUBMENU, SET_NONE, PG_HOP, 0,0 },
  { "Audio", MI_SUBMENU, SET_NONE, PG_AUDIO, 0,0 },
  { "Display", MI_SUBMENU, SET_NONE, PG_DISPLAY, 0,0 },
  { "Tools", MI_SUBMENU, SET_NONE, PG_TOOLS, 0,0 },
  { "Keys", MI_SUBMENU, SET_NONE, PG_KEYS, 0,0 },
  { "System", MI_SUBMENU, SET_NONE, PG_SYSTEM, 0,0 },
};
_Static_assert(sizeof MI_MAIN / sizeof MI_MAIN[0] == 9u, "the root is a 3x3 grid on keys 1-9");

/* ── 1 Quick — links, not copies. Each row is its home row on the Channel page (mi_res): the same label, value, help
 * and edit, so a copy can never drift. */
static const menu_item MI_QUICK[] = {
  { 0, MI_LINK, ACT_CHAN_LIST, PG_CHANNEL, 0,0 },   /* -> Channel > Channel List */
  { 0, MI_LINK, SET_TX_POWER, PG_CHANNEL, 0,0 },   /* -> Channel > Tx Power */
  { 0, MI_LINK, SET_ENCRYPT, PG_CHANNEL, 0,0 },   /* -> Channel > Encryption (DMR) */
  { 0, MI_LINK, SET_FH_MODE, PG_CHANNEL, 0,0 },   /* -> Channel > Hopping (DMR) */
};

/* ── 2 Channel — the channel in use (its record, written back by the save): stock's Chan Set plus its hopping. The
 * other mode's rows are hidden. Every value row edits this channel. */
static const menu_item MI_CHANNEL[] = {
  { "Channel",     MI_ACTION, ACT_CHAN_LIST, 0, 0,0,
    "The channel in use. OK lists them all, to pick another." },
  { "Name",        MI_TEXT,   TXT_CHAN_NAME, 0, 0,0,
    "This channel's name, up to 12 letters." },
  /* stock's "Switch ChType" as a row — the same hw_set_mode as `hw mode` (settings_service). */
  { "Mode",        MI_ENUM, SET_MODE,      0, 2, OPT_MODE,
    "DMR or FM. Changes at once, and is saved." },
  /* the channel frequency in kHz (radio_set_channel_khz, the setter `rf freq` and the knob use). Type it on the keypad
   * (440000 = 440.000 MHz) or step UP/DOWN 25 kHz — stock's "25K" Freq Step option (its default 12.5K needs sub-kHz
   * tuning, which this firmware's kHz-integer tune does not have: a recorded deviation). Refused outside this radio's
   * TX bands. */
  { "Frequency",   MI_U32,  SET_FREQ,      0, 0,0,
    "Type in kHz: 440000 is 440.000 MHz." },
  { "Tx Power",    MI_ENUM, SET_TX_POWER,  0, 6, OPT_POWER,
    "Auto: the lowest power the other radio hears." },
  { "Encryption",  MI_BOOL, SET_ENCRYPT,   0, 2, OPT_OFFON,
    "AES-256 voice. Both radios must be paired.", 0, MR_DMR },
  /* One row for the channel's hopping: a view (SET_FH_MODE, never stored) over the two channel fields Freq Hop
   * (SET_FH_EN) and Burst FH (SET_BURST_FH) — its apply sets both through their own cases, so the write-back, Key
   * Func "Freq Hop" and the console are unchanged. Off keeps the burst interval, so Off and back restores it. Burst
   * needs Encryption on (the burst clock is the cipher's). */
  { "Hopping",     MI_ENUM, SET_FH_MODE,   0, 6, OPT_FHMODE,
    "Off: stays put. Slow: hops the plan every 8 s. Burst N: encrypted calls hop every N bursts. Both radios the same.", 0, MR_DMR },
  /* the plan's ranges, edited here (the summary is INF_PLAN_SET's: ranges and channels) */
  { "Hop Plan",    MI_SUBMENU, INF_PLAN_SET, PG_PLAN, 0,0, 0, 0, MR_DMR },
  { "Colour Code",          MI_U32,  SET_COLOUR_CODE,0,0,0,
    "DMR colour code. Both radios must use the same one.", 0, MR_DMR },
  /* stock's channel time slot, for transmit (the receiver follows whichever slot a call arrives on). */
  { "Time Slot",   MI_ENUM, SET_DMR_TS,    0, 2, OPT_TS,
    "The DMR slot this radio transmits in. Radios that talk to each other use the same slot.", 0, MR_DMR },
  { "Call Type",   MI_ENUM, SET_CALL_TYPE, 0, 2, OPT_CALLT, 0, 0, MR_DMR },
  { "Talk Group",  MI_U32,  SET_TALKGROUP, 0, 0,0, 0, 0, MR_DMR },
  /* stock's Tx Freq for an FM channel — a repeater split. Stock stores it as an offset from Rx Freq, so changing
   * Frequency moves it too; equal to Frequency = simplex. Refused outside this radio's TX bands (bp_band_of, the key's
   * own gate — stock refuses such a key too). FM only: on DMR an offset is repeater operation, which is not built.
   * Typed in kHz like Frequency. */
  { "Tx Freq",     MI_U32,  SET_TX_FREQ,   0, 0,0,
    "FM transmit frequency. Same as Frequency: simplex. It moves when Frequency does.", 0, MR_FM },
  /* stock's per-channel Band width: the FM receive + transmit profile, the 0x30 band bits and the squelch base
   * (rf_ana_profile / rf_bw_base). Wide = the default. */
  { "Bandwidth",  MI_ENUM, SET_BANDWIDTH, 0, 2, OPT_BW,
    "FM channel width: Wide 25 kHz or Narrow 12.5 kHz. Both radios must match.", 0, MR_FM },

  /* stock's TCDT / RCDT / Squelch mode: the channel's CTCSS tone or DCS code (subaudio.h, shown 67.0 / D023N / D023I)
   * and whether the receiver opens on the carrier or only on its tone. Stock keeps RCDT and Squelch mode separate: an
   * RCDT with Carrier squelch opens on any carrier — said in the help, not changed. */
  { "Tx Tone",        MI_U32,  SET_TX_TONE,   0, 0,0,
    "Tone this channel sends: a CTCSS tone, a DCS code (N or I), or Off.", 0, MR_FM },
  { "Rx Tone",        MI_U32,  SET_RX_TONE,   0, 0,0,
    "Tone this channel listens for. Squelch Type CTC/DCS makes it open only for it.", 0, MR_FM },
  { "Squelch Type",MI_ENUM, SET_SQ_MODE,   0, 2, OPT_SQMODE,
    "Carrier opens on any signal; CTC/DCS opens only for the Rx Tone.", 0, MR_FM },
  { "New Channel", MI_ACTION, ACT_CHAN_NEW, 0, 0,0,
    "A copy of this channel, in the next free slot." },
  { "Delete Channel", MI_ACTION, ACT_CHAN_DEL, 0, 0,0,
    "Deletes this channel. The last one cannot go.", 1 },
};

/* ── 2.1 Hop Plan — the channel in use's own plan (each channel has one). */
static const menu_item MI_PLAN[] = {
  { "Range",       MI_U32,  SET_PLAN_SEL,   0, 0,0,
    "Which range the rows below show. Only the plan master edits the plan." },
  { "Start",       MI_U32,  SET_PLAN_BASE,  0, 0,0,
    "First channel. Type in kHz: 433000 is 433.000 MHz." },
  { "Step",        MI_ENUM, SET_PLAN_STEP,  0, 9, OPT_PLSTEP},
  { "Channels",    MI_U32,  SET_PLAN_COUNT, 0, 0,0,
    "How many, up to 2000. A range stays in one band." },
  { "In Use",      MI_BOOL, SET_PLAN_ON,    0, 2, OPT_OFFON,
    "Off keeps the range but does not hop it." },
  /* Band Change is the channel's plan's: edited here by the master, saved with the plan, carried by Send to Net.
   * Only a VHF+UHF plan has a band to change (else ONE BAND). */
  { "Band Change", MI_ENUM, SET_FH_BAND,   0, 2, OPT_FHBAND,
    "Per Over keeps an over in one band; Live follows the hop. Send to Net shares it.", 0, MR_DMR },
  { "Add Range",   MI_ACTION, ACT_PLAN_ADD, 0, 0,0,
    "A new range: one channel, here. Then edit it." },
  { "Delete Range",MI_ACTION, ACT_PLAN_DEL, 0, 0,0, 0, 1 },
  { "Send to Net", MI_ACTION, ACT_PLAN_PUSH,0, 0,0,
    "TRANSMITS the plan to the paired radios.", 1 },
  { "Plan",        MI_INFO, INF_PLAN_SET,   0, 0,0 },
  { "Plan ID",     MI_INFO, INF_PLAN_DIGEST, 0, 0,0,
    "Must MATCH on every radio, or they hop different sets and never hear each other." },
};

/* ── 3 Security — pairing and the keys. Encryption is a channel row. */
static const menu_item MI_SECURITY[] = {
  /* One guided entry: the wizard asks which radio starts, shows or takes the code, and walks both radios to PAIRED.
   * Opening it keys nothing, so no confirm on the row: the wizard's START screen is the deliberate step, and it says
   * it transmits. */
  { "Pair Radios", MI_ACTION, ACT_PAIR_WIZARD, 0, 0,0,
    "Pair this radio with another: start on one, join on it." },
  { "Wipe Keys",   MI_ACTION, ACT_WIPE_KEYS, 0, 0,0,
    "ERASES keys + menu settings, then restarts. Pair again.", 1 },
};

/* ── 4 Hopping — all channels: the net-wide hopping behaviour (a channel's own hopping and plan are on its Channel
 * page). */
static const menu_item MI_HOP[] = {
  { "Plan Master",   MI_INFO, INF_PLAN_ROLE,   0, 0,0,
    "Only the MASTER may edit the plan. Term rises on every handover; higher always wins." },
  /* the escape hatch for an unavailable master, behind the confirm. Deliberately not a timeout: the protocol cannot
   * tell "master off" from "master out of range". It bumps the term, so a returning old master steps down. */
  { "Take Master", MI_ACTION, ACT_PLAN_FORCE, 0, 0,0,
    "Takes over the plan, if the master is gone." , 1 },
  /* automatic advertising. Note: it transmits — default Off, and it announces every advert through ui_notify, so
   * the user is always told. */
  { "Plan Advert", MI_BOOL, SET_PLAN_ADVERT, 0, 2, OPT_OFFON,
    "TRANSMITS every 2 min to keep plans in step." },
  { "Advanced", MI_SUBMENU, SET_NONE, PG_HOPADV, 0,0 },
};

/* ── 4.1 Advanced — the burst-FH and decrypt behaviours as switches, off the everyday page. */
static const menu_item MI_HOPADV[] = {
  /* burst-FH concealment — here, beside Clear RX, because both say how received calls are handled, and this one
   * exists only on encrypted calls (the hop check reads the v3 MI). Hopping has no room: a 7th row there leaves its
   * help pane 2 rows, which cuts every hint on the page (menurenderhost t_help_fits). Receive-side and local — the
   * other radio does not need the same setting. Default Off: with the receiver re-latch the repeats are what clicks
   * (rtc_hop.inc.c g_bfh_conceal). */
  { "Hop Conceal", MI_BOOL, SET_BFH_CONCEAL, 0, 2, OPT_OFFON,
    "Burst FH: a frame a hop damaged is replaced by the one before.", 0, MR_DMR },
  /* the nibble guard — beside Hop Conceal: both say how a received encrypted call is played. Default On. */
  { "Garble Mute", MI_BOOL, SET_RX_NIBGUARD, 0, 2, OPT_OFFON,
    "Mutes a call whose decrypt has lost its place, not plays it.", 0, MR_DMR },
  /* the receive path for clear calls when encryption is off (on: both values relay, as stock). */
  { "Clear RX",    MI_ENUM,   SET_CLEAR_RX, 0, 2, OPT_CLEARRX,
    "Encryption off: Stock lets the baseband play clear calls itself.", 0, MR_DMR },
  /* the TX Lead-in — last, so the rows above keep their numbers. Transmit-side: it is the sender's setting that cleans
   * the other radio's audio. Applies on a hopping channel only (Slow or Burst); a fixed channel keeps stock's slot
   * gating whatever this says (bfh.h txlead_hold_of). Default Full. */
  { "TX Lead-in",  MI_ENUM,   SET_TX_LEADIN, 0, TXLEAD_N, OPT_TXLEAD,
    "Hopping: carrier on before each burst. Cleaner, more battery.", 0, MR_DMR },
};

/* ── 5 Audio — all channels. (Bluetooth is hidden until its audio works — SET_BT stays a setting: MENU_ROWLESS.) */
static const menu_item MI_AUDIO[] = {
  /* stock's two mic rows; Radio > Mic Level is whichever one the current mode uses */
  { "Mic Level DMR",MI_U32, SET_MIC_GAIN,  0, 0,0,
    "Mic level in DMR + the FM preamp. 3 is normal." },
  /* stock's AnaMic Level (0..4, factory 2 — shown 1..5): the AT1846S FM transmit gain */
  { "Mic Level FM",MI_U32,  SET_ANA_MIC,   0, 0,0,
    "Mic level in FM. 3 is normal, as on stock.", 0, MR_FM },
  { "Squelch Level",     MI_U32,  SET_SQUELCH,   0, 0,0,
    "Higher: only strong signals are heard.", 0, MR_FM },
  { "Key Tone",    MI_BOOL, SET_BEEP,      0, 2, OPT_OFFON},
  /* Both halves sound in your speaker and transmit nothing (tones.inc.c).
   * Note: their over is DMR-only (the edge is a CHAN_D delivery stamp). */
  { "Roger Beep",  MI_ENUM, SET_ROGER,     0, 4, OPT_ROGER,
    "Beep at an over's end: yours, theirs, both." },
  /* stock's "No-Signal Ste": an FM over ends with this tone for 250 ms, and a radio hearing it mutes first. */
  { "Squelch Tail",MI_ENUM, SET_STE,      0, 3, OPT_STE,
    "FM: a tail tone mutes the other radio first.", 0, MR_FM },
  /* last, so the rows above keep their numbers. Stock's Enhance Sound (Voice Func): the baseband chip's
   * audio-equaliser profile, DMR and FM. What each profile does to the microphone and the speaker is stock's; this
   * sends its bytes. The row is "Sound", not stock's "Enhance Sound": that label (97 px) leaves no room for any of
   * stock's value names beside it (uirender's row-fit check); the values keep stock's names and the help card says
   * which stock setting it is. */
  { "Sound",       MI_ENUM, SET_ENH_SOUND, 0, ENH_SOUND_N, OPT_ENH,
    "Stock's Enhance Sound: mic and speaker tone profiles." },
  /* the codec's noise gate on the microphone, digital transmit only (CICADA's, not stock's): it takes the hop click
   * and room noise out of the pauses. Read by every digital arm's mic stage, so a change lands with the next over. */
  { "Mic Gate",    MI_BOOL, SET_MIC_GATE,  0, 2, OPT_OFFON,
    "DMR: quiets the mic between words.", 0, MR_DMR },
  /* the vocoder's own options, saved (default Stock): its noise suppression off and / or its own gain control on,
   * from the next key, on the radio that talks (voc_opt.h). */
  { "Vocoder",     MI_ENUM, SET_VOCODER,  0, VOC_OPT_N, OPT_VOCODER,
    "DMR mic: noise suppression / vocoder AGC.", 0, MR_DMR },
};

/* ── 6 Display — all channels. */
static const menu_item MI_DISPLAY[] = {
  { "Backlight",  MI_ENUM, SET_BACKLIGHT, 0, 4, OPT_LIGHT,
    "How long the screen stays lit after a key or a call." },
  { "Screen Fx",   MI_ENUM, SET_SCREEN_FX, 0, 3, OPT_FX,
    "LIVE moves only what means something: the hop marker, a blink on CLEAR or a fault. OFF: no motion." },
  { "S-Meter",     MI_ENUM, SET_SMETER,    0, 3, OPT_SMETER,
    "How long the signal bars hold a peak. STOCK 0.2 s as stock, SLOW 1 s steadier, RAW no hold." },
};

/* ── 7 Tools — things you run. */
static const menu_item MI_TOOLS[] = {
  { "Radio Check", MI_ACTION, ACT_RADIO_CHECK, 0, 0,0,
    "Who is here, and a range test: hold PTT and talk - each paired radio plays you back. # checks silently." },
  { "Signal",      MI_ACTION, ACT_SIGNAL,   0, 0,0,
    "Live received signal with its peak, in dB above this radio's own calibration. Keys nothing." },
  { "Hop View",    MI_ACTION, ACT_HOP_VIEW, 0, 0,0,
    "Each hop channel: heard, decoded. UP/DOWN." },
  { "FM Radio",    MI_ACTION, ACT_FMRADIO,  0, 0,0,
    "FM broadcast receiver, 76-108 MHz. UP/DOWN tunes; any other key turns it off. Keys nothing." },
};

/* ── 8 Keys & PTT — what happens when you press PTT, and the side keys. */
static const menu_item MI_KEYS[] = {
  /* stock's TX Timer, its first Other Func row: the TOT every over checks (hw_tot_expired). Ships Off — the PA
   * interlock (MP_PA_INTERLOCK_S) is the only limit unless the user sets one (R-B2); every option is under it. */
  { "TX Timer",    MI_ENUM, SET_TOT,       0, 9, OPT_TOT,
    "Ends a transmission after this long. Off as shipped." },
  /* the busy hold — beside TX Timer, the other PTT rule. Default On. Stock refuses the press (its Busy Lock); this
   * holds it and keys when the channel is free. DMR only: it reads the DMR receive. */
  { "Busy Hold",   MI_BOOL, SET_PTT_BUSY,  0, 2, OPT_OFFON,
    "PTT waits while a call is received, then keys when it ends." },
  /* the range test's answering side (Tools > Radio Check on the asking radio). Value 0 = On: see SET_ECHO_REPLIES. */
  { "Range Replies", MI_ENUM, SET_ECHO_REPLIES, 0, 2, OPT_ONOFF,
    "On: when a paired radio runs a range test this radio reports, then plays its last over back." },
  /* stock's Bluetooth On/Off (bt.inc.c). The status bar shows it: grey = on, blue = headset connected. */

  /* stock's Talk Permit (Voice Func) — DMR; After Hold = only once the busy hold has let a press go */
  { "Talk Permit", MI_ENUM, SET_TALK_PERMIT, 0, 3, OPT_TALKPERMIT,
    "A go tone: after a busy wait, or every key.", 0, MR_DMR },
  { "Side Keys", MI_SUBMENU, SET_NONE, PG_SIDEKEYS, 0,0 },
};

static const menu_item MI_SIDEKEYS[] = {
  { "PF1 Short",   MI_ENUM, SET_KEY_PF1S,  0, KF_NSHORT_DIRECT, OPT_KF_SD},
  { "PF1 Long",    MI_ENUM, SET_KEY_PF1L,  0, KF_NLONG,         OPT_KF_L},
  { "PF2 Short",   MI_ENUM, SET_KEY_PF2S,  0, KF_NSHORT_DIRECT, OPT_KF_SD},
  { "PF2 Long",    MI_ENUM, SET_KEY_PF2L,  0, KF_NLONG,         OPT_KF_L},
  { "Top Short",   MI_ENUM, SET_KEY_TOPS,  0, KF_NSHORT,        OPT_KF_S},
  { "Top Long",    MI_ENUM, SET_KEY_TOPL,  0, KF_NLONG,         OPT_KF_L},
  { "P1 Short",    MI_ENUM, SET_KEY_P1S,   0, KF_NSHORT,        OPT_KF_S},
  { "P1 Long",     MI_ENUM, SET_KEY_P1L,   0, KF_NLONG,         OPT_KF_L},
  { "P2 Short",    MI_ENUM, SET_KEY_P2S,   0, KF_NSHORT,        OPT_KF_S},
  { "P2 Long",     MI_ENUM, SET_KEY_P2L,   0, KF_NLONG,         OPT_KF_L},
};

/* ── 9 System — identity, the clock, status, about, reset. */
static const menu_item MI_SYSTEM[] = {
  { "Radio Name",  MI_TEXT, SET_RADIO_NAME,0, 0,0 },
  { "Radio ID",    MI_U32,  SET_RADIO_ID,  0, 0,0 },  /* DMR 24-bit usable range */
  { "Time & GPS", MI_SUBMENU, SET_NONE, PG_TIMEGPS, 0,0 },
  { "Status", MI_SUBMENU, SET_NONE, PG_STATUS, 0,0 },
  { "About",       MI_SUBMENU, INF_AB_BUILD, PG_ABOUT, 0,0 },
  /* Stock has no on-radio reset (CPS only), so both are CICADA's: Reset Settings and a separate Wipe Keys. Each is
   * confirm-gated and reboots, so the radio comes up on the defaults rather than half-applied. */
  { "Reset Settings", MI_ACTION, ACT_RESET_SETTINGS, 0, 0,0,
    "Defaults + restart. Keeps keys, channel, ID, encrypt, Cc, power.", 1 },   /* what radio_cfg / rid keep */
};

/* ── 9.1 Time & GPS, under System. The clock read-outs sit beside the settings they describe. */
static const menu_item MI_TIMEGPS[] = {
  { "Clock",   MI_INFO, INF_TIME_NOW,  0, 0,0 },
  { "Source",        MI_INFO, INF_TS_STATE,  0, 0,0,
    "MASTER = this radio is the time authority. SYNC R2 R-3C4 = following R-3C4, 2 hops from the master." },
  /* SET_TIME_SYNC writes g_ts_on, read live on the peer-clock accept path (timesync_wire.inc.c). */
  { "Time Sync",   MI_BOOL, SET_TIME_SYNC, 0, 2, OPT_OFFON,
    "Follow the net's time. The plan master is the authority." },
  { "Auto Sync",   MI_ENUM, SET_AUTO_SYNC, 0, 5, OPT_AUTOSYNC,
    "How often to re-check the master's time. Off: boot, pairing, Sync Now." },
  { "Sync Now",    MI_ACTION, ACT_SYNC_NOW, 0, 0,0,
    "TRANSMITS: asks the master for the time now. Clock above shows it." , 1 /* confirm: keys the PA */ },
  /* the receiver that disciplines the clock. */
  { "GPS",         MI_BOOL, SET_GPS,       0, 2, OPT_OFFON,
    "Powers the GPS receiver. Used if the master runs on GPS." },
};

/* ── 9.2 Status — live read-outs. (Freq and Mode are on the main screen.) */
static const menu_item MI_STATUS[] = {
  { "Hopping",     MI_INFO, INF_FH_STATE,  0, 0,0,
    "OFF, ARMED (configured) or RUN n - n hops that actually happened." },
  { "Last Hop",    MI_INFO, INF_FH_LAST,   0, 0,0 },   /* the last hop frequency (not a memory channel) */
  { "Last Heard",  MI_INFO, INF_PB_RECENT, 0, 0,0 },
  { "Paired",      MI_INFO, INF_PB_COUNT,  0, 0,0 },
};

static const menu_item MI_ABOUT[] = {
  { "Build",       MI_INFO,   INF_AB_BUILD,      0, 0,0 },
  { "Built",       MI_INFO,   INF_AB_DATE,       0, 0,0 },
  { "Baseband",    MI_INFO,   INF_AB_SCT,        0, 0,0 },
  { "Radio",       MI_INFO,   INF_AB_RADIO,      0, 0,0 },
  { "DMR ID",      MI_INFO,   INF_AB_DMRID,      0, 0,0 },
  { "Uptime",      MI_INFO,   INF_AB_UPTIME,     0, 0,0 },
  { "Clock",       MI_INFO,   INF_AB_CLOCK,      0, 0,0 },
  { "Faults",      MI_INFO,   INF_AB_FAULTS,     0, 0,0 },
  { "Fault Log",   MI_ACTION, ACT_ABOUT_FAULTLOG,0, 0,0 },
  { "RFIC",        MI_INFO,   INF_AB_RF,         0, 0,0 },
  { "GPS / BT",    MI_INFO,   INF_AB_LINKS,      0, 0,0 },
  { "Free Stack",  MI_INFO,   INF_AB_MEM,        0, 0,0 },
  { "Boot Errors", MI_ACTION, ACT_ABOUT_BOOTLOG, 0, 0,0 },
  { "Cipher",    MI_INFO, INF_ENC_TYPE,  0, 0,0 },   /* AES-256 is the only cipher */
  { "Logo",        MI_ACTION, ACT_ABOUT_LOGO,    0, 0,0 },
};
/* Settings with no row of their own — still settings: Key Func, the console (`hop on|off`, `chan burst`, `bt`) and the
 * bench set them through menu_set, which validates against these (set_bounds' fallback). Never drawn: not in any
 * page. Freq Hop and Burst FH are the channel's Hopping row (SET_FH_MODE, a view over both); Bluetooth is hidden
 * until its audio works. settingshost t_ids_covered counts these as the setting's control. */
static const menu_item MENU_ROWLESS[] = {
  { "Freq Hop",    MI_BOOL, SET_FH_EN,     0, 2, OPT_OFFON },
  { "Burst FH",    MI_ENUM, SET_BURST_FH,  0, BFH_EVERY_N + 1u, OPT_BFH },
  { "Bluetooth",   MI_BOOL, SET_BT,        0, 2, OPT_OFFON },
};

#define PG(a) (a), (uint8_t)(sizeof(a)/sizeof((a)[0]))
static const menu_page MENU_TREE[PG__COUNT] = {
  { "Menu",        PG(MI_MAIN)      },
  { "Quick",       PG(MI_QUICK)     },
  { "Channel",     PG(MI_CHANNEL)   },
  { "Security",    PG(MI_SECURITY)  },
  { "Hopping",     PG(MI_HOP)       },
  { "Audio",       PG(MI_AUDIO)     },
  { "Display",     PG(MI_DISPLAY)   },
  { "Tools",       PG(MI_TOOLS)     },
  { "Keys & PTT",  PG(MI_KEYS)      },
  { "System",      PG(MI_SYSTEM)    },
  { "Hop Plan",    PG(MI_PLAN)      },
  { "Advanced",    PG(MI_HOPADV)    },
  { "Side Keys",   PG(MI_SIDEKEYS)  },
  { "Time & GPS",  PG(MI_TIMEGPS)   },
  { "Status",      PG(MI_STATUS)    },
  { "About",       PG(MI_ABOUT)     },
};
#undef PG

/* ═══ Multi-tap text entry ═════════════════════════════════════════════════════════════════════
 *
 * Why multi-tap and not predictive T9: T9 predicts words from a dictionary. What gets typed here is radio names,
 * callsigns and people's names — proper nouns that are in no dictionary, so prediction would actively fight
 * "KOWALSKI" or "G4ABC". Multi-tap is deterministic, needs no dictionary, and costs ~24 bytes.
 *
 * Uppercase only: the 5x7 font is ASCII 0x20..0x5F and ui_cell_set folds a-z to A-Z, so a case-toggle key would be a
 * control with no visible effect.
 *
 * The limit is 23 (RID_NAME_MAX): the radio keeps the whole name; a NAME advert still carries only the first
 * AESFH_PB_NAME characters.
 *
 * Keys:
 *   0-9  multi-tap (0 = '_' then '0'; 1 = '-', '_', '1' — see the table below)
 *   *    backspace          (RED stays CANCEL — the menu's existing meaning, not overloaded)
 *   OK   commit             BACK  cancel                                                        */
#define MENU_TEXT_MAX 23u          /* = RID_NAME_MAX: a console-set name is not cut on seed */
#define MENU_TAP_MS  800u          /* same key within this window advances; after it, a new char */
/* the sets hold only what a name may: rid_write_cfg would rewrite a space or '.' to '_' silently */

static const char *const MENU_T9[10] = {
    "_0", "-_1", "ABC2", "DEF3", "GHI4", "JKL5", "MNO6", "PQRS7", "TUV8", "WXYZ9"   /* only what a name may hold */
};

typedef struct {
    char     buf[MENU_TEXT_MAX + 1];
    uint8_t  len;
    uint8_t  tap_key;              /* 0xFF = no multi-tap in flight */
    uint8_t  tap_idx;              /* position within that key's set */
    uint32_t tap_ms;
} menu_text_t;

static void menu_text_begin(menu_text_t *t, const char *initial)
{
    unsigned i = 0;
    if (initial) while (initial[i] && i < MENU_TEXT_MAX) { t->buf[i] = initial[i]; i++; }
    t->buf[i] = 0; t->len = (uint8_t)i;
    t->tap_key = 0xFFu; t->tap_idx = 0; t->tap_ms = 0;
}

/* Settle any multi-tap in flight so the next keypress starts a NEW character. Called on a timeout,
 * on a different key, and before commit — the cursor must not still be "inside" a letter. */
static void menu_text_settle(menu_text_t *t) { t->tap_key = 0xFFu; t->tap_idx = 0; }

/* One digit key. Returns 1 if it changed anything. */
static int menu_text_key(menu_text_t *t, uint8_t d, uint32_t now_ms)
{
    const char *set;
    unsigned n;
    if (d > 9u) return 0;
    set = MENU_T9[d];
    for (n = 0; set[n]; n++) { }

    if (t->tap_key == d && (int32_t)(now_ms - t->tap_ms) < (int32_t)MENU_TAP_MS && t->len > 0u) {
        t->tap_idx = (uint8_t)((t->tap_idx + 1u) % n);      /* advance in place, wrapping the set */
        t->buf[t->len - 1u] = set[t->tap_idx];
        t->tap_ms = now_ms;
        return 1;
    }
    if (t->len >= MENU_TEXT_MAX) { menu_text_settle(t); return 0; }   /* full: refuse, do not wrap */
    t->buf[t->len++] = set[0];
    t->buf[t->len] = 0;
    t->tap_key = d; t->tap_idx = 0; t->tap_ms = now_ms;
    return 1;
}

static int menu_text_backspace(menu_text_t *t)
{
    if (t->len == 0u) return 0;
    t->buf[--t->len] = 0;
    menu_text_settle(t);                                   /* the deleted char is no longer in flight */
    return 1;
}

/* From the tick. Settles a multi-tap whose window has expired, so the next press starts a new char
 * even if it is the same key. Returns 1 if it settled one. */
static int menu_text_tick(menu_text_t *t, uint32_t now_ms)
{
    if (t->tap_key == 0xFFu) return 0;
    if ((int32_t)(now_ms - t->tap_ms) < (int32_t)MENU_TAP_MS) return 0;
    menu_text_settle(t);
    return 1;
}

/* ── The chokepoint. Defined by the settings layer, never by the menu. ────────────────────────── */
static uint32_t menu_get(uint8_t id);              /* current value of a setting  */
static int      menu_set(uint8_t id, uint32_t v);  /* 1 = accepted, 0 = refused   */
static int      menu_action(uint8_t id);           /* fire an action              */
/* Text settings do not fit a uint32, so they get their own pair rather than being smuggled through
 * the numeric one. Same chokepoint discipline: the menu still names only an id. */
static void     menu_get_text(uint8_t id, char *out, unsigned max);
static int      menu_set_text(uint8_t id, const char *s);
/* the radio's mode as a row sees it: MR_DMR or MR_FM. Defined by the settings layer (it reads g_mode); a host test
 * defines its own, which is how the FM half of the mode-aware rules is tested without a radio. */
static int      menu_mode_now(void);
/* a counter that moves whenever the channel in use changes — bumped by chan_select (channels.inc.c, later in the TU;
 * a host test bumps it itself). An edit records it at its start and is cancelled, not committed, if it moved: the
 * value on the glass was the old channel's. One writer (the console thread's chan_select), a word the menu thread
 * only reads. */
static uint32_t g_chan_gen;
static uint32_t menu_chan_gen(void) { return g_chan_gen; }
/* a Hop Plan row that cannot be used now (MASTER ONLY / no ranges): the firmware routes this to plan_menu_dead
 * (main.c); a host build without the page has none */
#ifndef MENU_PLAN_DEAD
#define MENU_PLAN_DEAD(id) ((const char *)0)
#endif
/* The link resolver — every read of a row that could be a link goes through it (menu_cur_item, the painter, the
 * engine's row tests). A link names its home page and the home row's id; the first non-link row there with that id
 * is it. */
static const menu_item *mi_res(const menu_item *it)
{
    if (it->type != MI_LINK || it->sub >= PG__COUNT) return it;
    const menu_page *h = &MENU_TREE[it->sub];
    for (unsigned i = 0; i < h->n; i++)
        if (h->items[i].id == it->id && h->items[i].type != MI_LINK) return &h->items[i];
    return it;                                   /* menuhost t_links refuses a link with no home */
}
/* A row for the other mode is not shown — it is not drawn, numbered or scrolled past. */
static int menu_row_shown(const menu_item *it)
{
    it = mi_res(it);
#ifndef MENU_FAULT_SHOW_OTHER_MODE    /* R-C3: menuhost t_mode_rows FAILS (the other mode's rows are drawn and counted again) */
    return it->modes == MR_ANY || it->modes == (uint8_t)menu_mode_now();
#else
    return 1;
#endif
}
static int menu_row_live(const menu_item *it)
{ it = mi_res(it); return !MENU_PLAN_DEAD(it->id) && menu_row_shown(it); }
/* A settings page — one with a shown value row (Off/On, an option, a number, a name): there the cursor steps over
 * read-only rows (info rows may sit on a settings page). A page of read-only rows and actions (Status, About) keeps
 * the cursor on every row, so it can walk and scroll them all (an About whose cursor only visited its three actions
 * could never show its first rows in a 6-row window). */
static int menu_page_has_setting(const menu_page *pg)
{
    for (unsigned i = 0; i < pg->n; i++) {
        const uint8_t t = mi_res(&pg->items[i])->type;
        if ((t == MI_BOOL || t == MI_ENUM || t == MI_U32 || t == MI_TEXT) && menu_row_shown(&pg->items[i])) return 1;
    }
    return 0;
}
/* Can the cursor stop on row i? Shown, live, and not a read-only row on a page that has settings. */
static int menu_row_sel(const menu_page *pg, unsigned i)
{
    const menu_item *it = &pg->items[i];
    if (!menu_row_live(it)) return 0;
#ifndef MENU_FAULT_CURSOR_ON_INFO      /* R-C3: menuhost t_info_skip FAILS (the cursor lands on Plan Master) */
    if (mi_res(it)->type == MI_INFO && menu_page_has_setting(pg)) return 0;
#endif
    return 1;
}
/* Positions among the shown rows — what the screen counts ("3/12"), scrolls by, and numbers for a digit. */
static unsigned mv_n(const menu_page *pg)
{ unsigned k = 0; for (unsigned i = 0; i < pg->n; i++) k += menu_row_shown(&pg->items[i]) ? 1u : 0u; return k; }
static unsigned mv_pos(const menu_page *pg, unsigned idx)          /* shown rows before item idx */
{ unsigned k = 0; for (unsigned i = 0; i < idx && i < pg->n; i++) k += menu_row_shown(&pg->items[i]) ? 1u : 0u; return k; }
static unsigned mv_item(const menu_page *pg, unsigned pos)         /* the item index of shown row `pos`; pg->n = none */
{ for (unsigned i = 0; i < pg->n; i++) if (menu_row_shown(&pg->items[i]) && pos-- == 0u) return i; return pg->n; }
/* the setting a row reads and writes — every value read/write of a row goes through this one resolver (a link is
 * resolved before a row gets here — mi_res). */
static uint8_t menu_row_id(const menu_item *it) { return it->id; }

/* ── engine state (the entire RAM cost) ───────────────────────────────────────────────────────── */
typedef struct { uint8_t page, sel, top; } nav_ent;
typedef struct {
    nav_ent  st[MENU_DEPTH];
    uint8_t  sp;            /* stack depth; 0 = menu closed */
    uint8_t  editing;           /* 0 = no, 1 = value under edit, 2 = TEXT under edit */
    uint32_t edit_val;
    uint8_t  edit_id;           /* the setting this edit writes, resolved once at its start (menu_row_id): a mode
                                 * change mid-edit must not send the seeded DigiMic value to AnaMic */
    uint8_t  edit_fresh;        /* no digit typed yet in this edit: the first digit replaces the seeded value */
    menu_text_t txt;            /* the text scratch; only meaningful while editing == 2 */
    uint32_t t_key_ms;      /* last key — drives the inactivity exit */
    uint8_t  confirming;    /* a confirm-required action is armed, awaiting a second OK */
    uint32_t edit_gen;      /* menu_chan_gen() when the edit began */
    uint32_t n_set_ok, n_set_rej, n_action, n_cancel, n_deep, n_armed;
} menu_ui;

typedef enum { MK_MENU = 0, MK_UP, MK_DOWN, MK_OK, MK_BACK, MK_EXIT } menu_key;

/* Zero the whole struct, not a hand-kept list of fields: a list misses the next field added (an uninitialised confirm
 * flag would swallow the first keypress of a session as a "cancel"). A byte-wise clear removes that class. (Byte
 * loop, not memset: this file's own convention, and it needs no libc in the freestanding build.) */
static void menu_init(menu_ui *m)
{
    unsigned char *p = (unsigned char *)m;
    for (unsigned i = 0; i < sizeof *m; i++) p[i] = 0;
}

static int menu_is_open(const menu_ui *m) { return m->sp != 0; }
/* Note: the clamp is not decoration. With the menu closed sp is 0, so `m->st[m->sp-1]` would index st[-1] — an
 * out-of-bounds read one forgetful caller away. Every caller checks menu_is_open() first; the clamp means the next
 * one that forgets reads st[0] (initialised, harmless) instead of whatever precedes the struct. */
static unsigned menu_depth_idx(const menu_ui *m) { return m->sp ? (unsigned)m->sp - 1u : 0u; }
static const menu_page *menu_cur_page(const menu_ui *m)
{ return &MENU_TREE[m->st[menu_depth_idx(m)].page]; }
static const menu_item *menu_cur_item(const menu_ui *m)
{ const menu_page *p = menu_cur_page(m);
  uint8_t sel = m->st[menu_depth_idx(m)].sel;
  return mi_res(&p->items[sel < p->n ? sel : 0u]); }  /* sel clamped too; a link is its home row */

static void menu_open(menu_ui *m, uint32_t now_ms)
{ menu_init(m); m->sp = 1; m->st[0].page = PG_MAIN; m->t_key_ms = now_ms; }

/* Forced shut by something with a stronger claim on the screen — an incoming call, a fault banner.
 * The UI layer decides that; the menu just obeys, and never fights for the panel. */
static void menu_close(menu_ui *m) { m->sp = 0; m->editing = 0; }

/* Keep the scroll window over the selection. */
/* `top` is a position among the shown rows (mv_pos), not an item index. At the first / last selectable row the window
 * also takes in the read-only rows before / after it (Plan Master; Plan, Plan ID), which the cursor never visits. */
static void menu_scroll(menu_ui *m)
{
    nav_ent *e = &m->st[m->sp-1];
    const menu_page *pg = menu_cur_page(m);
    const unsigned p = mv_pos(pg, e->sel), n = mv_n(pg);
    unsigned top = e->top, i, before = 0, after = 0;
    for (i = 0; i < e->sel; i++) before |= (unsigned)menu_row_sel(pg, i);
    for (i = e->sel + 1u; i < pg->n; i++) after |= (unsigned)menu_row_sel(pg, i);
    if (p < top) top = p;
    else if (p >= top + MENU_ROWS) top = p - MENU_ROWS + 1u;
    if (!before) top = (p + 1u > MENU_ROWS) ? p + 1u - MENU_ROWS : 0u;
    if (!after && n > MENU_ROWS && top < n - MENU_ROWS) { top = n - MENU_ROWS; if (top > p) top = p; }
    e->top = (uint8_t)top;
}

/* Step a value item by +1/-1 of its own kind. Bounded; enums and bools WRAP (a 2-option bool that
 * would not wrap needs two different keys to toggle), numbers CLAMP (holding Up must not roll a
 * radio ID from max to min). */
static uint32_t menu_step(const menu_item *it, uint32_t v, int dir)
{
    if (it->type == MI_BOOL || it->type == MI_ENUM) {
        uint32_t n = (it->nopt ? it->nopt : 2u);
        return (dir > 0) ? ((v + 1u) % n) : ((v + n - 1u) % n);
    }
    if (it->type == MI_U32) {
        const uint32_t st = mi_step(it) ? mi_step(it) : 1u, lo = mi_lo(it), hi = mi_hi(it);
        if (dir > 0) return (v + st > hi || v + st < v) ? hi : v + st;
        return (v < lo + st) ? lo : v - st;
    }
    return v;
}

/* An edit belongs to the channel it started on. The menu edits the channel in use; if the channel changes under an
 * open edit (the console's `chan`, a pairing, Key Func) the value on the glass is the old channel's, and committing
 * it would write it into the new one. Cancelled instead — at the commit, and by the menu's tick (menu_edit_drop_stale)
 * as soon as it happens. Returns 1 if it cancelled one. */
static int menu_edit_drop_stale(menu_ui *m)
{
#ifndef MENU_FAULT_EDIT_KEEPS_STALE    /* R-C3: menuhost t_edit_chan_change FAILS (the old channel's value lands in the new one) */
    if (m->editing && menu_chan_gen() != m->edit_gen) { m->editing = 0; m->n_cancel++; return 1; }
#endif
    return 0;
}

/* ── The one entry point for input. Returns 1 if anything changed (the renderer should repaint). */
static int menu_key_press(menu_ui *m, menu_key k, uint32_t now_ms)
{
    const menu_item *it;
    nav_ent *e;

    m->t_key_ms = now_ms;

    if (!menu_is_open(m)) {                       /* closed: only MENU opens it */
        if (k == MK_MENU) { menu_open(m, now_ms); return 1; }
        return 0;
    }
    e  = &m->st[m->sp-1];
    it = menu_cur_item(m);
    if (menu_edit_drop_stale(m)) return 1;        /* the key that would commit it is consumed by the cancel */

    if (m->editing == 2) {                        /* ── TEXT-edit mode */
        switch (k) {
        case MK_OK:
            menu_text_settle(&m->txt);            /* never commit with a tap still in flight */
            if (menu_set_text(it->id, m->txt.buf)) m->n_set_ok++; else m->n_set_rej++;
            m->editing = 0; return 1;
        case MK_BACK: case MK_MENU:               /* cancel: must not write */
            m->editing = 0; m->n_cancel++; return 1;
        case MK_EXIT: m->editing = 0; m->n_cancel++; menu_close(m); return 1;
        default: return 0;                        /* UP/DOWN do nothing while typing */
        }
    }
    if (m->editing) {                             /* ── value-edit mode */
        switch (k) {
        case MK_UP:   m->edit_val = menu_step(it, m->edit_val, +1); return 1;
        case MK_DOWN: m->edit_val = menu_step(it, m->edit_val, -1); return 1;
        case MK_OK:
            if (menu_set(m->edit_id, m->edit_val)) m->n_set_ok++; else m->n_set_rej++;
            m->editing = 0; return 1;
        case MK_BACK: case MK_MENU:               /* cancel: must not write */
            m->editing = 0; m->n_cancel++; return 1;
        case MK_EXIT: m->editing = 0; m->n_cancel++; menu_close(m); return 1;
        default: return 0;
        }
    }

    /* While an action is armed, only a second OK confirms it. Every other key cancels and is consumed — deliberately:
     * a key that both cancels the arm and does its normal job leaves the user unable to tell which happened, and this
     * state exists precisely to be unambiguous. */
    if (m->confirming && k != MK_OK) { m->confirming = 0u; m->n_cancel++; return 1; }

    switch (k) {                                  /* ── list mode */
    case MK_UP: case MK_DOWN: {
        /* Step over a row the cursor cannot stop on (menu_row_sel; another mode's rows are not shown at all). A page
         * with no selectable row keeps the plain step (never a dead loop). */
        const menu_page *pg = menu_cur_page(m);
        unsigned n = pg->n, i, any = 0;
        for (i = 0; i < n; i++) if (menu_row_sel(pg, i)) { any = 1; break; }
        do {
            if (k == MK_UP) e->sel = (uint8_t)((e->sel == 0) ? n - 1u : e->sel - 1u);   /* wraps */
            else            e->sel = (uint8_t)((e->sel + 1u >= n) ? 0u : e->sel + 1u);
#ifdef MENU_FAULT_NO_MODE_SKIP
            break;
#endif
        } while (any && !menu_row_sel(pg, e->sel));   /* terminates: a selectable row exists */
        menu_scroll(m); return 1; }
    case MK_OK:
        if (it->type == MI_SUBMENU) {
            if (m->sp >= MENU_DEPTH) { m->n_deep++; return 0; }   /* never overrun the stack */
            m->st[m->sp].page = it->sub; m->st[m->sp].sel = 0; m->st[m->sp].top = 0;
            m->sp++;
            { const menu_page *pg = menu_cur_page(m); uint8_t i = 0;      /* first stoppable row */
              while (i < pg->n && !menu_row_sel(pg, i)) i++;
              if (i < pg->n) m->st[m->sp-1].sel = i;
              menu_scroll(m); }
            return 1;
        }
        if (it->type == MI_ACTION) {
            /* Arm, then fire on the second OK: an action that keys the PA must never run on a single keypress, where
             * a mis-navigation would transmit. */
            if (it->confirm && !m->confirming) { m->confirming = 1u; m->n_armed++; return 1; }
            m->confirming = 0u;
            if (menu_action(it->id)) m->n_action++;
            return 1;
        }
        if (it->type == MI_INFO)   return 0;                      /* nothing to edit */
#ifndef MENU_FAULT_EDIT_DEAD_ROW
        if (!menu_row_live(it))    return 0;                      /* the other mode's row: nothing to change here */
#endif
        if (it->type == MI_TEXT) {
            char cur[MENU_TEXT_MAX + 1];
            menu_get_text(it->id, cur, sizeof cur);
            menu_text_begin(&m->txt, cur);
            m->edit_gen = menu_chan_gen();                        /* a channel's name is the channel's too */
            m->editing = 2; return 1;                             /* seed from the current text */
        }
        m->editing = 1; m->edit_id = menu_row_id(it); m->edit_val = menu_get(m->edit_id); m->edit_fresh = 1u;
        m->edit_gen = menu_chan_gen();
        return 1;                                                 /* seed from the current value */
    case MK_BACK: case MK_MENU:
        if (m->sp > 1) m->sp--; else menu_close(m);
        return 1;
    case MK_EXIT: menu_close(m); return 1;
    default: return 0;
    }
}

/* Digit entry for a number under edit. Reuses the edit scratch — there is no second mode and no
 * second cursor. Shift-and-append with a clamp, not a wrap: a 6-digit pairing code or a 7-digit
 * radio ID is unusable one UP-press at a time, and this is the same machinery every numeric setting
 * already goes through, so `commit` and `cancel` behave identically.
 * Returns 1 if the digit was consumed. */
static int menu_digit(menu_ui *m, uint8_t d)
{
    const menu_item *it;
    uint32_t v;
    if (!menu_is_open(m) || d > 9u) return 0;

    /* Jump to item N in list mode. Stock AnyTone numbers its menu rows and jumps on a digit, so this is the muscle
     * memory a user already has; it also turns a 13-row page like About into one keypress instead of twelve DOWNs.
     * `1` is the first row, not row 0 — the screen counts from 1 in the title ("3/13"). `0` is not a row: it would
     * have to mean either the 10th item or nothing, and a key that means two things is worse than a key that means
     * none. Out of range is consumed and ignored rather than falling through, so a mistyped digit cannot leak into
     * the rest of the firmware mid-menu. */
    if (!m->editing) {
        nav_ent *e = &m->st[m->sp-1];
        /* a digit is "any other key" to an armed action: it cancels and is consumed. Moving the selection with the arm
         * still set would let the next OK fire whichever row the digit landed on — a second confirm-flagged action
         * on one press. */
#ifndef MENU_FAULT_DIGIT_KEEPS_ARM
        if (m->confirming) { m->confirming = 0u; m->n_cancel++; return 1; }
#endif
        if (d == 0u) return 0;                      /* not a row — let it fall through */
        /* digit d = the d-th shown row (the screen's numbering), and only if the cursor may stop there */
        { const menu_page *pg = menu_cur_page(m); const unsigned i = mv_item(pg, d - 1u);
          if (i >= pg->n || !menu_row_sel(pg, i)) return 1;            /* consumed, nothing to select */
          e->sel = (uint8_t)i; menu_scroll(m); }
        /* At the root a digit opens its group. The root is a 3x3 grid laid out like the keypad, so the digit is the
         * group's key — selecting it and waiting for OK would be a second press that says nothing new. Deeper pages
         * keep select-only: there a row may be an action or an edit. */
        if (m->sp == 1u && menu_cur_item(m)->type == MI_SUBMENU)
            (void)menu_key_press(m, MK_OK, m->t_key_ms);
        return 1;
    }
    if (m->editing == 2) return menu_text_key(&m->txt, d, m->t_key_ms);   /* typing a name */
    it = menu_cur_item(m);
    if (it->type != MI_U32) return 0;              /* enums/bools are stepped, not typed */
    /* a tone row is a list (Off / 62.5..254.1 / D000N..D777I) held as an index: a typed digit would pick an index,
     * not a tone — stepped only, the digit consumed (as an enum's would be). */
    if (it->id == SET_TX_TONE || it->id == SET_RX_TONE) return 1;
    /* The first digit replaces. The edit is seeded from the current value (so UP/DOWN step from it); appending the
     * digits onto that seed would turn a Radio ID 1234 + "5678" into 12345678. */
    { int ovf = 0;
      if (m->edit_fresh) { m->edit_fresh = 0u; v = d; }
      else { v = m->edit_val * 10u + d; ovf = v < m->edit_val; }
    if (ovf || v > mi_hi(it)) {    /* overflow, or past the ceiling: start over at d.
                                                    * Silently clamping to hi would leave the user
                                                    * staring at a number they did not type. */
        v = d;
        if (v > mi_hi(it)) return 1;                  /* even one digit is out of range: consume, ignore */
    } }
    m->edit_val = v;
    return 1;
}

/* Backspace, bound to `*` while typing. Returns 1 if consumed. */
static int menu_backspace(menu_ui *m)
{
    if (!menu_is_open(m) || m->editing != 2) return 0;
    (void)menu_text_backspace(&m->txt);
    return 1;
}

/* Inactivity exit — stock's "Menu Exit Time". Returns 1 if it closed the menu. */
static int menu_tick(menu_ui *m, uint32_t now_ms)
{
    if (!menu_is_open(m)) return 0;
    if (m->editing == 2) (void)menu_text_tick(&m->txt, now_ms);   /* settle a stale multi-tap */
    if ((int32_t)(now_ms - m->t_key_ms) >= (int32_t)MENU_EXIT_MS) {
        if (m->editing) m->n_cancel++;            /* an abandoned edit is a cancel, never a write */
        menu_close(m); return 1;
    }
    return 0;
}

/* Label for a value, or 0 when the item has no enumerated label (numbers, actions, info). */
static const char *menu_value_label(const menu_item *it, uint32_t v)
{
    if ((it->type == MI_BOOL || it->type == MI_ENUM) && it->opts && v < it->nopt) return it->opts[v];
    return 0;
}
