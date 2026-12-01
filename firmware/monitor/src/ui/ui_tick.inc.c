/* ui_tick.inc.c — gather, then render.
 * ui.inc.c renders and deliberately does not reach into the state globals. This is the other half: it collects them
 * into a ui_state and calls ui_main(). It is included after mode_dmr.inc.c because the RX counters
 * (g_dmr_rxdlv/g_dmr_rxdec) live there, and after channels.inc.c for the channel name.
 *
 * One owner: every caller that wants the dashboard drawn calls ui_tick(); nothing else drives ui_main(). Only t_ui
 * paints (or a borrower — ui_panel_mine()). The radio publishes and this only reads published state (R-U2), so no
 * device and no bus is touched here, and none of it belongs inside a radio loop (R-U3). The full-screen views'
 * gatherers (Hop View, Signal Meter, Channels list, FM Radio, Radio Check) live here too. */
static void ui_gather(ui_state *sp);
static void ui_tick(void){
    /* Yield the panel to an open menu. As the one renderer this is the right place for the check: every caller —
     * the idle repaint, the RX service render, the heartbeat, `dash` — reaches ui_main() through here, so without it
     * all of them would paint the dashboard over an open menu (see menu_owns_panel(), menu_render.inc.c).
     * A plain early return is correct, not a stopgap: the menu drives its own repaint while it holds the panel, and
     * menu_screen_leave() calls ui_foreign(), which forces a full dashboard repaint on the next frame — so nothing is
     * left stale behind the menu. */
    ui_state st;
    if (!ui_panel_mine()) { g_ui_offthread++; return; }   /* only t_ui paints (or a borrower); counted */
    if (menu_owns_panel()) {
        /* except the status bar: the menu tree leaves rows 0-1 to it (menu_render.inc.c), so it stays live while
         * you are in a menu; Radio Check leaves the bar's rows alone too. Any other full-screen view keeps the whole
         * panel. */
        if (menu_tree_up() || g_menu_view == MV_RADIOCHECK) { ui_gather(&st); ui_menu_bar(&st); }
        return;
    }
    ui_gather(&st);
    ui_main(&st);
}

/* Collect everything one frame shows. One gatherer for the dashboard and the menu's status bar. */
static void ui_gather(ui_state *sp){
    ui_state st;
    st.khz  = g_cur_khz;
    st.mode = mon_mode_name(g_mode);
    /* the channel name: the gatherer takes the datum and the renderer owns the pixels (nothing else draws it). The
     * channel in use's own name (the store), not a table entry. */
    st.chan = chan_cur_name();
    /* Encryption is DMR-only: an analog channel is never "encrypted". During a voice over the screen shows what that
     * over airs (`dmr2 tx plain` with Encrypt on airs clear; a bare `dmr2 tx` with Encrypt off airs AES). */
    st.enc  = (uint8_t)(g_mode == MODE_DMR && (g_tx_voice_enc != 0xFFu ? g_tx_voice_enc : g_enc_on));
    /* The big board's crypto and net zones. This unit is the last of the state units, so it reads mode_dmr's FH
     * accessors and the phonebook directly — the same route st.khz and st.chan take, so the renderer needs no new
     * forward declarations. hop_hops is a count of hops that happened, never "hopping is configured": the board
     * says ARM for configured-but-idle, as the FH menu page does. */
    st.hop_on   = (uint8_t)(fh_shown() ? 1u : 0u);   /* DMR only: FM never hops (mode_dmr.inc.c fh_shown) */
    { uint32_t n = fh_channels(); st.hop_n = (uint16_t)(n > 65535u ? 65535u : n); }
    st.hop_idx  = fh_last_idx();
    /* how many of the set's channels are POOR (ui_hopq_class) — line 2 says so, amber, while any are (the hop ribbon
     * shows the set and where the radio is in it) */
    {   uint32_t n = st.hop_on ? fh_channels() : 0u, i; uint16_t dl, dc;
        st.hop_poor = 0;
        for(i = 0; i < n; i++){
            if(fh_q(i, &dl, &dc) < 0) break;                    /* past FH_QMAX: not tracked */
            if(ui_hopq_class(dl, dc) == 2u && st.hop_poor < 255u) st.hop_poor++;
        } }
    /* This call's hops, not the counter. g_fh_hops is reset only by the console's own listen / TX paths
     * (mode_dmr.inc.c), never on the front-panel path, so shown raw it would climb between calls on an idle radio.
     * The GUI baselines it at the call's start edge (TX keyed or a call arriving) and shows the delta; 0 between
     * calls. A count measured from a baseline, not a total (R-M1). */
    {   static uint32_t base; static uint8_t was;
        const uint8_t in_call = (uint8_t)((g_tx_active || radio_rx_call_active()) ? 1u : 0u);
        const uint32_t h = fh_hops();
        if(in_call && !was) base = h;
        was = in_call;
        st.hop_hops = in_call ? h - base : 0u; }
    /* Burst FH, gathered from the engine itself (rtc_hop's bfh_on/bfh_every = the channel's setting or the bench
     * override; mode_dmr's bfh_enabled = can it run now; g_bfh_live = this call is burst-hopping). A burst channel
     * does not borrow the slow-FH graph and dwell bar — those describe the 8 s rendezvous, not the air. It gets the
     * big frequency, held 250 ms so a 60 ms hop reads (ui_khzhold_step); the hop strip — in a call the last burst
     * retunes mode_dmr recorded (g_bfh_ring), between calls the one channel it listens on, each placed by its index
     * in this channel's hopset (hop_pos_of_khz, so a two-band set has no gap); the measured retune rate
     * (ui_hoprate_step over g_bfh_call_hops: what the radio did, not what E<n> promises); and the channel's bands
     * (hb_label of hop_sel, the same selection the hop layer walks). R-U2: all read, none written. */
    {   static ui_hoprate hr; static ui_khzhold kh;
        const uint32_t now = xch_now();
        st.hop_burst = 0u; st.hop_every = (uint8_t)bfh_every(); st.hop_rate = 0u; st.hop_bands = ""; st.hop_bs_n = 0u; st.hop_bs_edge_n = 0u;
        /* the hop ribbon is drawn for every hopping channel (slow FH: one marker where the radio is now), so the set's
         * bands and edges are gathered for both kinds */
        if(st.hop_on){
            const uint32_t n = hop_N();
            st.hop_bands = hb_label(hop_sel());
            {   uint32_t e[3], k, ne = hop_band_edges(e, 3u);
                for(k = 0; k < ne; k++) st.hop_bs_edge[k] = (uint8_t)ui_bs_x(e[k], n, UI_RIB_W);
                st.hop_bs_edge_n = (uint8_t)ne; }
            if(!bfh_on()){ const uint32_t pos = hop_pos_of_khz(g_cur_khz);
                           if(pos < n){ st.hop_bs_x[0] = (uint8_t)ui_bs_x(pos, n, UI_RIB_W); st.hop_bs_n = 1u; } }
        }
        if(st.hop_on && bfh_on()){
            const uint32_t n = hop_N();
            if(g_bfh_live){
                st.hop_burst = 2u; st.hop_hops = g_bfh_call_hops;
                const uint32_t w = g_bfh_ring_w, h = g_bfh_call_hops;
                uint32_t c = h < BFH_RING_N ? h : BFH_RING_N, i;
                if(c > w) c = w;
                for(i = 0; i < c; i++){
                    const uint32_t pos = hop_pos_of_khz(g_bfh_ring[(w - c + i) % BFH_RING_N]);
                    if(pos < n) st.hop_bs_x[st.hop_bs_n++] = (uint8_t)ui_bs_x(pos, n, UI_RIB_W);
                }
            } else {
                st.hop_burst = (bfh_cfg() && !pair_hop_parked_peek()) ? 1u : 3u;   /* read-only: no park restore */
                const uint32_t pos = hop_pos_of_khz(g_cur_khz);
                if(pos < n){ st.hop_bs_x[0] = (uint8_t)ui_bs_x(pos, n, UI_RIB_W); st.hop_bs_n = 1u; }
            }
            st.hop_rate = ui_hoprate_step(&hr, now, g_bfh_call_hops, g_bfh_live != 0);
            st.khz = ui_khzhold_step(&kh, now, g_cur_khz, 250u);
        } else { (void)ui_hoprate_step(&hr, now, 0u, 0); kh.khz = 0u; }
    }
    st.cc   = (uint8_t)(g_dmr_cc & 0x0f);
    st.tx   = g_tx_active;
    st.tg   = g_dmr_tg;
    /* the channel row's number and the call row: the live values the menu itself syncs from (settings_read_one) —
     * the screen and the menu read one reader, so they cannot disagree about a channel's slot, talk group or tones. */
    _Static_assert(CS_NAME_LEN <= UI_CHAN_NAME_MAX, "the main screen's name field holds a whole channel name");
    {   uint32_t v;
        st.chan_no   = (uint8_t)chan_cur_no();
        st.ts        = (uint8_t)((settings_read_one(SET_DMR_TS, &v) && v) ? 2u : 1u);
        st.grp       = (uint8_t)(settings_read_one(SET_CALL_TYPE, &v) ? (v ? 1u : 0u) : 1u);
        st.fm_narrow = (uint8_t)(settings_read_one(SET_BANDWIDTH, &v) && v == 1u);
        st.sq_tone   = (uint8_t)(settings_read_one(SET_SQ_MODE, &v) && v);
        st.tx_tone   = (uint16_t)(settings_read_one(SET_TX_TONE, &v) ? v : 0u);
        st.rx_tone   = (uint16_t)(settings_read_one(SET_RX_TONE, &v) ? v : 0u);
        st.tx_khz    = settings_read_one(SET_TX_FREQ, &v) ? v : 0u; }
    {   /* the activity band's timers: how long this over / this received call has run, latched on
         * the edge (xch_now — the time base that also runs before the kernel). */
        static uint32_t tx_t0, rx_t0, rx_m0; static uint8_t tx_was, rx_was;
        uint32_t now = xch_now(); uint8_t rxc = (uint8_t)radio_rx_call_active();
        if(st.tx && !tx_was) tx_t0 = now;
        if(rxc && !rx_was){ rx_t0 = now; rx_m0 = g_menu_ms ? g_menu_ms : 1u; }   /* + the roster's clock */
        tx_was = (uint8_t)(st.tx ? 1u : 0u); rx_was = rxc;
        uint32_t ts = st.tx ? (now - tx_t0) / 1000u : 0u, rs = rxc ? (now - rx_t0) / 1000u : 0u;
        st.tx_secs = (uint16_t)(ts > 5999u ? 5999u : ts); st.rx_secs = (uint16_t)(rs > 5999u ? 5999u : rs);
        /* who: in a received call its caller (from the call's own LCs), else whoever was heard last, and when */
        st.peer_age_s = 0; st.peer = pb_who(rxc ? rx_m0 : 0u, &st.peer_heard, &st.peer_age_s); }
    /* the hardware state, not the setting — see the note in ui.inc.c's header block. Analog needs no arm: boot
     * leaves the analog audio path up, so an analog radio genuinely is in analog. */
    st.armed = (uint8_t)((g_mode == MODE_DMR) ? g_mode_armed : 1u);
    /* RADIO -> GUI: is a call arriving this instant? Published by the RX tick (a delivery inside the last 400 ms),
     * so the screen distinguishes "listening" from "being talked to". */
    st.rx_call = (uint8_t)radio_rx_call_active();
    /* The GUI never touches the bus: the radio owns the RFIC and publishes its RSSI from radio_rx_service(); this
     * only reads the published value. Do not add a fallback that takes g_bus here: g_bus is not recursive, so a
     * console command holding it that drives a repaint would deadlock ui_tick on a mutex its own thread already
     * owns. A momentarily stale signal bar is cosmetic; a deadlock is not. A render must never block. */
    st.rssi_rel = radio_rssi_rel();            /* the one conversion: dB above the cal anchor */
    st.rx_bar   = ui_rx_bar(g_radio_rel_held, UI_BAR_SEG);   /* held; the bars' scale (ui_status.h) */
    /* the status-bar S-meter: stock's gate (receiving only) + thresholds + 20-sample hold. The radio steps the meter
     * at the 0x1B read's own rate and publishes it; the gate is re-checked here so the bars clear at once when a call
     * ends or the radio keys (the radio stops publishing while TX owns the RFIC). */
    st.sig_bars = radio_rx_call_active() ? g_radio_sig_bars : 0u;
    /* TX audio level. g_tx_vu is raw AMBE frame-to-frame activity (voice.inc.c); the scale is UI_MICVU_FS
     * (audio.inc.c, a fixed constant). Scaling here rather than at the source is deliberate: this unit is included
     * last, so it can see both, and the renderer stays free of state lookups. */
    { uint32_t vu = g_tx_vu;
      if(vu > UI_MICVU_FS) vu = UI_MICVU_FS;     /* clamp: a shout must not overflow the bar */
      st.af_bar = (uint8_t)((vu * UI_BAR_SEG) / UI_MICVU_FS);
      st.af_pct = (uint8_t)((vu * 100u) / UI_MICVU_FS); }
    st.dlv = g_dmr_rxdlv; st.dec = g_dmr_rxdec;
    st.muted_pct = (uint8_t)(g_dmr_rxdlv > g_dmr_rxdec && g_dmr_rxdlv
                             ? (100u * (g_dmr_rxdlv - g_dmr_rxdec)) / g_dmr_rxdlv : 0u);
    /* the radio's own identity, so the live screen says which radio it is. Prefer the user-set name; fall back to the
     * MCU-UID tag, which is what benchctl and the USB serial already use to address these radios, so the screen
     * matches the name in the bench logs. */
    { static char rid[20];
      if(g_radio_name[0]){ st.rid = g_radio_name; }
      else { static const char H[]="0123456789ABCDEF"; uint32_t t = rid_uid_tag(); int p=0;
             rid[p++]='I'; rid[p++]='D'; rid[p++]=' ';
             for(int i=7;i>=0;i--) rid[p++]=H[(t>>(i*4))&0xF];
             rid[p]=0; st.rid = rid; } }
    st.naks = g_sct_naks;
    st.faults = g_fault_tot; st.fault_code = g_fault_last;
    st.pwr_lvl = g_tx_pl; st.pwr_auto = g_ap_on;   /* the power the next over keys at, and whether Auto chose it */
    /* The status bar. Every field is state the radio already publishes (R-U2) — no device is touched here.
     * ui_status.h decides what each one looks like; this only collects. */
    /* only what the board does not already carry — ui_main takes enc/hop/tx/signal/faults/name from st */
    st.sb.sync  = (uint8_t)(!g_ts_on ? UI_SYNC_OFF : bp_is_master() ? UI_SYNC_MASTER
                           : tsw_rank() != TS_STRATUM_NONE ? UI_SYNC_OK : UI_SYNC_NONE);
    {   /* DATA: a burst train on the air now (the keyer's own flag); one received in the last 1.5 s (the
         * RX message counter moved); or a job that has aired and is still open — asked, no answer yet. */
        static uint32_t rx_seen, rx_at;
        uint32_t now = xch_now(); uint8_t wait = 0;   /* the one time base that runs before the kernel too */
        if(g_ctlb_rx_msgs != rx_seen){ rx_seen = g_ctlb_rx_msgs; rx_at = now ? now : 1u; }
        for(unsigned j = 0; j < XCH__N; j++) if(g_xch[j].active && g_xch[j].done) wait = 1;
        st.sb.data = (uint8_t)(g_ctlb_keying ? UI_DATA_TX
                             : (rx_at && (uint32_t)(now - rx_at) < 1500u) ? UI_DATA_RX
                             : wait ? UI_DATA_WAIT : UI_DATA_IDLE); }
    {   /* GPS: off (the setting), a valid fix within the last 5 s (g_gps_fixes counts accepted RMC 'A'
         * sentences, ~1/s while fixed), else searching. */
        static uint32_t fx_seen, fx_at;
        uint32_t now = xch_now();
        if(g_gps_fixes != fx_seen){ fx_seen = g_gps_fixes; fx_at = now ? now : 1u; }
        st.sb.batt = (uint8_t)(g_batt_level < BATT_LEVELS ? g_batt_level + 1u : 0u);   /* published by batt_service */
        st.sb.batt_low = g_batt_low;
        st.sb.bt = bt_ui_state();                                                       /* published by bt_service */
        st.sb.gps = (uint8_t)(!g_gps_on ? UI_GPS_OFF
                            : (fx_at && (uint32_t)(now - fx_at) < 5000u) ? UI_GPS_FIX : UI_GPS_SEARCH); }
    {   /* the clock: UTC HH:MM, "--:--" while the RTC is stopped (never a plausible fake) */
        char *c = st.sb.clock;
        if(rtc_running()){ uint32_t t = rtc_read() % 86400u, h = t / 3600u, m = (t / 60u) % 60u;
            c[0]=(char)('0'+h/10u); c[1]=(char)('0'+h%10u); c[2]=':'; c[3]=(char)('0'+m/10u); c[4]=(char)('0'+m%10u); }
        else { c[0]='-'; c[1]='-'; c[2]=':'; c[3]='-'; c[4]='-'; }
        c[5]=0; }
    *sp = st;
}

/* ═══ Hop View — the gather half (ui.inc.c's ui_paint_hopview draws). Menu > Hopping > Hop View; console twin
 * `hop quality` reads the same fh_q() counts (R-U1). The cursor starts on the live channel. */
static uint32_t g_hv_cursor;
static uint32_t hv_khz_of(uint32_t idx){ return hop_freq_hz(idx) / 1000u; }
static uint8_t g_view_full;           /* the open view paints its chrome once, then only its fields */
static void hopview_open(void){ g_hv_cursor = fh_channels() ? fh_last_idx() : 0u; g_view_full = 1; g_menu_view = MV_HOPVIEW; }
static void hopview_step(int d){
    uint32_t n = fh_channels();
    if(!n) return;
    g_hv_cursor = (uint32_t)((g_hv_cursor + n + (uint32_t)(d > 0 ? 1 : n - 1u)) % n);
}
static void hopview_paint(void){
    ui_hopview_t h;
    h.n = fh_channels(); h.live = fh_last_idx(); h.cursor = h.n ? g_hv_cursor % h.n : 0u;
    h.lo_khz = h.hi_khz = 0; (void)hop_span_khz(&h.lo_khz, &h.hi_khz);
    h.hops = fh_hops(); h.khz_of = hv_khz_of; h.q_of = fh_q;
    ui_paint_hopview(&h, g_view_full); g_view_full = 0;
}

/* ═══ Signal Meter — the gather half (ui.inc.c's ui_paint_signal draws). Console twin (R-U1, the same data):
 * `rf cal` prints radio_rssi_rel(). (Who's Here is part of the Radio Check screen — its gatherer is below.) */
static int16_t  g_sig_peak;
/* The Channels list. The cursor is an index into the stored channels in slot order (empty slots are not rows). It
 * opens on the channel in use; GREEN queues ACT_CHAN_SELECT — the same chan_select as the knob and `chan <n>` (R-U1).
 * Reads the channel store from this (the console) thread, which is also its only writer. */
static unsigned g_chl_cur, g_chl_top;
static unsigned chanlist_count(void){ unsigned n = 0; for(int s = 0; s < (int)CS_SLOTS; s++) n += (unsigned)chan_used(s); return n; }
static int chanlist_slot(unsigned i){ for(int s = 0; s < (int)CS_SLOTS; s++) if(chan_used(s)){ if(!i) return s; i--; } return -1; }
static void chanlist_open(void){
    unsigned i = 0;
    for(int s = 0; s < chan_cur_slot() && s < (int)CS_SLOTS; s++) if(chan_used(s)) i++;
    g_chl_cur = i; g_chl_top = i >= UI_CHL_ROWS ? i - UI_CHL_ROWS + 1u : 0u;
    g_view_full = 1; g_menu_view = MV_CHANLIST;
}
static void chanlist_step(int d){                    /* UP (d > 0) moves up the list */
    unsigned n = chanlist_count();
    if(d > 0 && g_chl_cur > 0u) g_chl_cur--;
    if(d < 0 && g_chl_cur + 1u < n) g_chl_cur++;
    if(g_chl_cur < g_chl_top) g_chl_top = g_chl_cur;
    if(g_chl_cur >= g_chl_top + UI_CHL_ROWS) g_chl_top = g_chl_cur - UI_CHL_ROWS + 1u;
}
static void chanlist_use(void){ int s = chanlist_slot(g_chl_cur); if(s >= 0) (void)menu_action_arg(ACT_CHAN_SELECT, (uint32_t)s); }
/* One gatherer: the painter and `display text` read the same rows */
static void chanlist_gather(ui_chl_t *c, ui_chl_row *vis, char names[][CS_NAME_LEN + 1]){
    c->n = chanlist_count();
    if(g_chl_cur >= c->n) g_chl_cur = c->n ? c->n - 1u : 0u;   /* a channel deleted under the cursor */
    if(g_chl_top > g_chl_cur) g_chl_top = g_chl_cur;
    c->top = g_chl_top; c->cur = g_chl_cur; c->nvis = 0; c->rows = vis;
    for(unsigned r = 0; r < UI_CHL_ROWS && c->top + r < c->n; r++){
        int s = chanlist_slot(c->top + r); cs_rec rec; unsigned k = 0;
        if(s < 0 || !chan_get(s, &rec)) break;
        for(; k < CS_NAME_LEN && rec.name[k]; k++) names[r][k] = rec.name[k];
        names[r][k] = 0;
        vis[r].name = names[r]; vis[r].khz = rec.rx_khz; vis[r].slot = (uint8_t)s;
        vis[r].fm = rec.type ? 1u : 0u; vis[r].inuse = (uint8_t)(s == chan_cur_slot());
        c->nvis++;
    }
}
static void chanlist_paint(void){
    ui_chl_row vis[UI_CHL_ROWS]; char nm[UI_CHL_ROWS][CS_NAME_LEN + 1]; ui_chl_t c;
    chanlist_gather(&c, vis, nm);
    ui_paint_chanlist(&c, g_view_full); g_view_full = 0;
}
static void signal_open(void){ g_sig_peak = radio_rssi_rel(); g_view_full = 1; g_menu_view = MV_SIGNAL; }
/* Tools > FM Radio — the console's own rda_* driver (audio.inc.c, R-U1), behaving as stock's FM radio:
 *   open   init the RDA once, tune the last frequency at the knob's volume, hold the speaker gate (g_fm_audio)
 *   UP/DN  +-50 kHz, 87.50..108.00 MHz, wrapping — regs 02..05 only (fast: no per-step reset)
 *   GREEN  scan: step 50 kHz until the tuner reports a station (reg0B FM_TRUE), then stop and play.
 *          Deliberate: stock holds a found station for 1000 ticks of a timer whose rate is not known, then scans
 *          on; this stops (a seek) — GREEN again finds the next. Way back: resume after a hold here.
 *   poll   (50 ms) reads reg0A/0B for the meter (RSSI, station, stereo) and steps the scan; follows the volume knob
 *          (stock: RDA reg05 = the volume level, gate closed at level 0); mutes the RDA while a radio call is
 *          received and resumes after it (as stock).
 *   leave  every way out powers the RDA to standby and releases the gate: broadcast never outlives its view. */
static int8_t  g_fm_nak = -1;      /* last tune's NAK count; -1 = not tuned since boot */
static uint16_t g_fm_nak_ctl = 0;  /* call-mute / power-off writes the tuner NAKed */
static uint8_t g_fm_st[4];         /* last reg0A..0B read */
static uint8_t g_fm_st_ok;
static uint8_t g_fm_scan;          /* 1 = scanning up */
static uint16_t g_fm_scan_from;    /* where the scan started: a full lap with no station stops it */
static uint8_t g_fm_call_muted;
static uint8_t fmradio_vol(void){ return hw_vol_level(g_vol_pct); }
static void fmradio_gate(void){
    g_fm_audio = (uint8_t)(g_menu_view == MV_FMRADIO && !g_fm_call_muted && !g_fm_scan && fmradio_vol() > 0u);
    stock_indicator_update(1, radio_rx_call_active(), 0);
}
static void fmradio_open(void){
    g_fm_scan = 0; g_fm_call_muted = 0; g_fm_st_ok = 0;
    g_fm_nak = (int8_t)(rda_init() + rda_set(g_fm_f10k, fmradio_vol()));
    g_view_full = 1; g_menu_view = MV_FMRADIO;
    fmradio_gate();
}
static void fmradio_tune(uint32_t f){
    if(f < FM_F_MIN) f = FM_F_MAX; else if(f > FM_F_MAX) f = FM_F_MIN;
    g_fm_nak = (int8_t)rda_set(f, fmradio_vol()); g_fm_st_ok = 0;
}
static void fmradio_step(int d){
    g_fm_scan = 0;
    fmradio_tune((uint32_t)((int32_t)g_fm_f10k + d * (int32_t)FM_F_STEP));
    fmradio_gate();
}
static void fmradio_scan(void){
    if(g_fm_scan){ g_fm_scan = 0; fmradio_gate(); return; }          /* GREEN again: stop where it is */
    g_fm_scan = 1; g_fm_scan_from = g_fm_f10k;
    fmradio_gate();                                                    /* muted between stations, as stock */
    fmradio_tune((uint32_t)g_fm_f10k + FM_F_STEP);
}
static int fmradio_scanning(void){ return g_fm_scan != 0; }
static void fmradio_close(void){ g_fm_scan = 0; if(rda_off()) g_fm_nak_ctl++; g_menu_view = MV_TREE; fmradio_gate(); }
static void fmradio_poll(void){
    if(g_menu_view != MV_FMRADIO) return;
    int call = radio_rx_call_active() || g_tx_active;
    if(call != g_fm_call_muted){ g_fm_call_muted = (uint8_t)call; if(rda_mute(call)) g_fm_nak_ctl++; fmradio_gate(); }
    /* Nothing else while keyed: the RDA5802N bit-bang holds PRIMASK ~1 ms per byte, so the volume/status/scan
     * transactions below would delay the EXTI0 slot gate (PA drive on/off per TDMA slot) by up to ~1 ms every 50 ms
     * of the over. The mute above is the one transaction a key needs.
     * A received call is deliberately not held off the same way: there the poll costs ~3.3 ms masked per 50 ms in
     * sub-1 ms blocks (5 bytes x ~0.67 ms), SysTick is held pending not lost, and no RX deadline is that tight (the
     * SCT FIFO is serviced on a 30 ms slot). The asymmetry is a choice, not an oversight. */
    if(g_tx_active) return;
    uint8_t v = fmradio_vol();
    if(v != g_fm_vol && !g_fm_scan){ (void)rda_set(g_fm_f10k, v); fmradio_gate(); }
    g_fm_st_ok = (uint8_t)rda_status(g_fm_st);
    if(g_fm_scan && g_fm_st_ok && RDA_STC(g_fm_st)){
        if(RDA_STATION(g_fm_st)){ g_fm_scan = 0; fmradio_gate(); return; }              /* found: stop and play */
        uint32_t nf = (uint32_t)g_fm_f10k + FM_F_STEP; if(nf > FM_F_MAX) nf = FM_F_MIN;
        if(nf == g_fm_scan_from){ g_fm_scan = 0; fmradio_tune(nf); fmradio_gate(); return; }   /* a lap, nothing */
        fmradio_tune(nf);
    }
}
static void fmradio_paint(void){
    ui_fm_t f = { g_fm_f10k, fmradio_vol(), g_fm_nak, g_fm_scan, g_fm_call_muted,
                  g_fm_st_ok, g_fm_st_ok ? (uint8_t)RDA_RSSI(g_fm_st) : 0u,
                  (uint8_t)(g_fm_st_ok && RDA_STATION(g_fm_st)), (uint8_t)(g_fm_st_ok && RDA_STEREO(g_fm_st)) };
    ui_paint_fmradio(&f, g_view_full); g_view_full = 0;
}
/* No roster-sized copy: a 32-entry row array costs .bss the MSP headroom does not have (the link refuses it).
 * Sort a byte index over g_pb (HERE first, then most recently heard) and build only the visible rows. */
static unsigned who_order(uint8_t *ord, unsigned *here){
    unsigned n = pb_count(), i, j; *here = 0;
    if(n > AESFH_PB_MAX) n = AESFH_PB_MAX;
    for(i = 0; i < n; i++){ ord[i] = (uint8_t)i; if(g_pb.e[i].present) (*here)++; }
    for(i = 1; i < n; i++)
        for(j = i; j > 0; j--){
            const aesfh_pb_entry *a = &g_pb.e[ord[j - 1]], *b = &g_pb.e[ord[j]];
            int swap = (b->present > a->present) ||
                       (b->present == a->present && (uint32_t)(b->last_heard - a->last_heard) < 0x80000000u
                        && b->last_heard != a->last_heard);
            if(!swap) break;
            uint8_t t = ord[j - 1]; ord[j - 1] = ord[j]; ord[j] = t;
        }
    return n;
}
/* ═══ Radio Check — the gather half and the keys (ui.inc.c ui_paint_rc draws). The roster in who_order's order
 * (HERE first, then most recently heard), three rows around the highlight, each with the last test's result for that
 * radio. Everything is read from what the radio publishes (R-U2): the range test's record and the silent check's
 * (radiocheck.h), the roster, g_tx_active. A key never touches the radio from here — it queues an action
 * (settings_apply runs echo_request / png_request on the console thread, the same functions `ctl echo` / `ctl ping`
 * call: R-U1). Console twin of the screen: `ctl echo` + `ctl ping show` + `pb`. */
static uint8_t  g_rc_cur = 0xFFu;      /* the highlighted roster row, in who_order's order; 0xFF = none (Replay asks every radio) */
static uint8_t  g_rc_talk;             /* the over on the air was keyed with this screen up (main.c's PTT poll sets it) */
static uint32_t g_rc_talk_t0;
static void rc_open(void){ g_rc_cur = 0xFFu; g_view_full = 1; g_menu_view = MV_RADIOCHECK; }
static void rc_step(int d){            /* DOWN: none -> first -> ... -> last -> none; UP the other way */
    const unsigned n = pb_count() > AESFH_PB_MAX ? AESFH_PB_MAX : pb_count();
    if(!n){ g_rc_cur = 0xFFu; return; }
    if(d < 0) g_rc_cur = (uint8_t)(g_rc_cur == 0xFFu ? 0u : g_rc_cur + 1u >= n ? 0xFFu : g_rc_cur + 1u);
    else      g_rc_cur = (uint8_t)(g_rc_cur == 0xFFu ? n - 1u : g_rc_cur == 0u ? 0xFFu : g_rc_cur - 1u);
}
static uint8_t rc_pct(unsigned a, unsigned b){ const unsigned p = b ? a * 100u / b : 0u; return (uint8_t)(p > 100u ? 100u : p); }
/* "% they heard of you": the report's sub-frames of the over the test followed. No over known (a replay asked with
 * nothing talked since boot) is unknown — UI_RC_NA, drawn "--" — never 0 %: 0 % says they heard nothing. */
static uint8_t rc_up(unsigned frames){ return g_echo_sent_sf ? rc_pct(frames, g_echo_sent_sf) : UI_RC_NA; }
/* a radio's name as the roster holds it (its own case: the smoothed faces have lower case), else "ID <dmr id or index>" */
static void rc_name(char *d, const aesfh_pb_entry *e, uint16_t idx){
    unsigned i = 0;
    if(e && e->named && e->name[0]){ for(; i < PNG_NAME && i < AESFH_PB_NAME && e->name[i]; i++) d[i] = e->name[i]; d[i] = 0; return; }
    { char *q = d; *q++ = 'I'; *q++ = 'D'; *q++ = ' '; q = ui_u32(q, (e && e->dmr_id) ? e->dmr_id % 100000u : idx); *q = 0; }
}
static uint8_t rc_kind_of(uint8_t status){
    return status == AESFH_ECHO_ST_NOVOICE ? RC_K_NOVOICE : status == AESFH_ECHO_ST_OFF ? RC_K_OFF
         : status == AESFH_ECHO_ST_BUSY ? RC_K_BUSY : status == ECHO_ROW_NORPT ? RC_K_NORPT : RC_K_NOKEPT;
}
/* One gatherer: the painter and `display text` (ui_view_text) read the same fields */
static void rc_gather(ui_rc_t *v){
    uint8_t ord[AESFH_PB_MAX]; unsigned here = 0, i, k, top;
    const unsigned n = who_order(ord, &here);
    const echo_row_t *pl = 0;                       /* the report whose echo is on the air: the oldest OK one not yet heard */
    { uint8_t *z = (uint8_t *)v; for(i = 0; i < sizeof *v; i++) z[i] = 0; }
    v->sel = 0xFFu; v->pct = 0xFFu; v->who_kind = RC_K_RESULT;
    v->silent = (uint8_t)(g_rc_mode == 2u); v->replay = (uint8_t)((g_echo_flags & AESFH_ECHO_F_REPLAY) != 0u);
    v->can_replay = (uint8_t)(g_echo_state == ECHO_ST_DONE && g_echo_nrow != 0u);
    if(g_rc_mode == 1u && g_echo_state == ECHO_ST_WAITING)
        for(i = 0; i < g_echo_nrow; i++) if(g_echo_row[i].status == AESFH_ECHO_ST_OK && !g_echo_row[i].echoed){ pl = &g_echo_row[i]; break; }
    if(g_tx_active && g_rc_talk){
        const uint32_t ds = (uint32_t)(xch_now() - g_rc_talk_t0) / 100u;
        v->state = RC_S_TALK; v->talk_ds = (uint8_t)(ds > 250u ? 250u : ds); v->pct = rc_pct(ds, 51u);
    } else if(g_rc_mode == 2u){
        v->state = g_png_state == PNG_ST_WAITING ? RC_S_SILENT : g_png_state == PNG_ST_FAILED ? RC_S_FAILED
                 : g_png_state == PNG_ST_DONE ? RC_S_DONE : RC_S_READY;
        v->answered = g_png_nrep; v->expect = g_png_target; v->lvl = g_png_lvl;
    } else if(g_rc_mode == 1u){
        v->answered = g_echo_nrow; v->expect = g_echo_expect;
        v->state = g_echo_state == ECHO_ST_WAITING ? (pl ? RC_S_ECHO : RC_S_ASK) : g_echo_state == ECHO_ST_FAILED ? RC_S_FAILED
                 : g_echo_state == ECHO_ST_DONE ? RC_S_DONE : RC_S_READY;
        if(pl){
            rc_name(v->who, g_pb_ready ? aesfh_pb_find(&g_pb, pl->idx) : 0, pl->idx);
            v->who_pct = rc_up(pl->frames);
            /* how far the echo has got: this radio's own recording of it, of what the report said was coming */
            v->pct = (g_echo_rec_n && (int32_t)(g_echo_rec_t0 - pl->rpt_tk) >= 0) ? rc_pct(g_echo_rec_vn, pl->frames) : 0u;
        } else if(v->state == RC_S_DONE){
            for(i = 0; i < g_echo_nrow; i++) if(g_echo_row[i].status != AESFH_ECHO_ST_OK){
                rc_name(v->who, g_pb_ready ? aesfh_pb_find(&g_pb, g_echo_row[i].idx) : 0, g_echo_row[i].idx);
                v->who_kind = rc_kind_of(g_echo_row[i].status); break; }
        }
    }
    top = (g_rc_cur != 0xFFu && g_rc_cur >= UI_RC_ROWS) ? (unsigned)g_rc_cur - (UI_RC_ROWS - 1u) : 0u;
    for(i = 0; i < UI_RC_ROWS && top + i < n; i++){
        const aesfh_pb_entry *e = &g_pb.e[ord[top + i]]; ui_rc_row *o = &v->row[i];
        rc_name(o->name, e, e->idx); o->bars = (uint8_t)ui_sig_bars(e->rssi);
        o->kind = e->present ? RC_K_HERE : RC_K_GONE;
        if(top + i == g_rc_cur) v->sel = (uint8_t)i;
        if(g_rc_mode == 1u && g_echo_state != ECHO_ST_NEVER){
            const echo_row_t *r = 0;
            for(k = 0; k < g_echo_nrow; k++) if(g_echo_row[k].idx == e->idx) r = &g_echo_row[k];
            if(r && r->status == AESFH_ECHO_ST_OK){
                if(r->echoed){ o->kind = RC_K_RESULT; o->up = rc_up(r->frames); o->dn = rc_pct(r->back, r->frames); }
                else o->kind = (r == pl) ? RC_K_PLAY : RC_K_NEXT;
            } else if(r) o->kind = rc_kind_of(r->status);
            else if(e->present) o->kind = g_echo_state == ECHO_ST_WAITING ? RC_K_WAIT : RC_K_NOREPLY;
        } else if(g_rc_mode == 2u && g_png_state != PNG_ST_NEVER){
            const png_reply_t *r = 0;
            for(k = 0; k < g_png_nrep; k++) if(g_png_rep[k].idx == e->idx) r = &g_png_rep[k];
            if(r){ o->kind = RC_K_LEVEL; o->up = r->level; }
            else if(e->present) o->kind = g_png_state == PNG_ST_WAITING ? RC_K_WAIT : RC_K_NOREPLY;
        }
    }
    v->nrow = (uint8_t)i;
}
static void rc_paint(void){ ui_rc_t v; rc_gather(&v); ui_paint_rc(&v, g_view_full); g_view_full = 0; }
/* The screen's keys (menu_key_route, the panel thread). 1 = handled here; 0 = not this screen's (RED with nothing
 * running: the view closes, as every view does). While a test runs only RED (Stop) does anything; no other key closes
 * the screen. */
static int rc_key(const char *name){
    const int busy = (g_rc_mode == 1u && g_echo_state == ECHO_ST_WAITING) || (g_rc_mode == 2u && g_png_state == PNG_ST_WAITING);
    if(streq(name, "RED")){ if(!busy) return 0; (void)menu_action(ACT_RC_STOP); return 1; }
    if(busy || g_tx_active) return 1;
    if(streq(name, "UP") || streq(name, "DOWN")){ rc_step(streq(name, "UP") ? 1 : -1); return 1; }
    if(streq(name, "GREEN")){
        uint8_t ord[AESFH_PB_MAX]; unsigned here = 0; const unsigned n = who_order(ord, &here);
        const uint32_t target = (g_rc_cur != 0xFFu && g_rc_cur < n) ? g_pb.e[ord[g_rc_cur]].idx : AESFH_ECHO_ALL;
        (void)menu_action_arg(ACT_RC_ECHO, (uint32_t)AESFH_ECHO_F_REPLAY | (target << 8));
        return 1;
    }
    if(streq(name, "#")) (void)menu_action(ACT_RC_SILENT);
    return 1;
}
static void signal_gather(ui_sig_t *g){
    g->rel = radio_rssi_rel(); if(g->rel > g_sig_peak) g_sig_peak = g->rel;
    g->peak = g_sig_peak; g->rx_call = (uint8_t)radio_rx_call_active();
    g->khz = g_cur_khz; g->mode = mon_mode_name(g_mode);
}
static void signal_paint(void){
    ui_sig_t g;
    signal_gather(&g);
    ui_paint_signal(&g, g_view_full); g_view_full = 0;
}
static void putsdec_(int32_t v){ putc_(v < 0 ? '-' : '+'); putdec((uint32_t)(v < 0 ? -v : v)); }

/* `display text`'s view line: which full-screen view owns the panel, and the fields its painter was handed */
static void ui_view_text(void){
    static const char *const VN[] = { "none (tree)", "logo", "bootlog", "faultlog", "radiocheck", "hopview", "signal", "fmradio",
                                      "pair", "chanlist" };   /* one name per view, the pair view included */
    _Static_assert(sizeof VN / sizeof VN[0] == MV_CHANLIST + 1, "one name per menu view (menu_render.inc.c MV_*)");
    puts_("  view: "); puts_(g_menu_view < sizeof VN / sizeof VN[0] ? VN[g_menu_view] : "?");
    if(!menu_is_open(&g_menu)) puts_(" (menu closed)");
    putc_('\n');
    /* panel traffic since boot — read twice, report the delta (R-M1) */
    puts_("  lcd: px="); putdec(g_lcd_px); puts_(" win="); putdec(g_lcd_win); puts_(" clears="); putdec(g_lcd_full);
    puts_("  repaints: statusbar="); putdec(g_ui_n_sb); puts_(" home="); putdec(g_ui_n_home);
    puts_(" screen="); putdec(g_ui_n_inval); puts_(" frames="); putdec(g_ui_frames); putc_('\n');
    if(g_menu_view == MV_RADIOCHECK){   /* the same fields the painter was handed */
        static const char *const SN[] = { "ready", "talk", "ask", "echo", "done", "silent", "failed" };
        ui_rc_t v; unsigned r;
        rc_gather(&v);
        puts_("    state "); puts_(v.state < sizeof SN / sizeof SN[0] ? SN[v.state] : "?");
        puts_(" answered "); putdec(v.answered); puts_(" of "); putdec(v.expect); puts_(" bar "); putdec(v.pct);
        puts_(" who "); puts_(v.who[0] ? v.who : "-"); puts_(" sel "); putdec(v.sel); puts_(" replay-ok "); putdec(v.can_replay); putc_('\n');
        for(r = 0; r < v.nrow; r++){
            puts_(r == v.sel ? "  > " : "    "); puts_(v.row[r].name); puts_(" kind="); putdec(v.row[r].kind);
            puts_(" bars="); putdec(v.row[r].bars); puts_(" up="); putdec(v.row[r].up); puts_(" dn="); putdec(v.row[r].dn); putc_('\n');
        }
    } else if(g_menu_view == MV_CHANLIST){   /* the same rows the painter was handed */
        ui_chl_row vis[UI_CHL_ROWS]; char nm[UI_CHL_ROWS][CS_NAME_LEN + 1]; ui_chl_t c; unsigned r;
        chanlist_gather(&c, vis, nm);
        puts_("    channels "); putdec(c.n); puts_(" cursor "); putdec(c.cur); puts_(" top "); putdec(c.top); putc_('\n');
        for(r = 0; r < c.nvis; r++){
            puts_(c.top + r == c.cur ? "  > " : "    "); putdec(cs_no_of_slot(vis[r].slot)); puts_(vis[r].inuse ? " * " : "   ");
            puts_(vis[r].name); puts_(" "); putdec(vis[r].khz); puts_(vis[r].fm ? " FM\n" : " DMR\n");
        }
    } else if(g_menu_view == MV_SIGNAL){
        ui_sig_t g; signal_gather(&g);
        puts_("    rel="); putsdec_(g.rel); puts_(" peak="); putsdec_(g.peak); puts_(" bars="); putdec(ui_sig_bars(g.rel));
        puts_(g.rx_call ? " RECEIVE" : " NO CALL"); putc_('\n');
    } else if(g_menu_view == MV_FMRADIO){   /* the same fields the painter was handed */
        puts_("    fm="); putdec(g_fm_f10k / 100u); putc_('.'); putdec((g_fm_f10k % 100u) / 10u); putdec(g_fm_f10k % 10u);
        puts_(" MHz vol="); putdec(g_fm_vol); puts_(g_fm_scan ? " SCANNING" : ""); puts_(g_fm_call_muted ? " CALL-MUTED" : "");
        if(g_fm_st_ok){ puts_(" rssi="); putdec(RDA_RSSI(g_fm_st)); puts_(RDA_STATION(g_fm_st) ? " STATION" : ""); puts_(RDA_STEREO(g_fm_st) ? " STEREO" : ""); }
        puts_(g_fm_nak == 0 ? " TUNED" : g_fm_nak < 0 ? " NOT TUNED" : " NO TUNER (NAK)");
        if(g_fm_nak_ctl){ puts_(" mute/off-NAKs="); putdec(g_fm_nak_ctl); }
        putc_('\n');
    }
}
