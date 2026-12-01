/* engine_model.h — the engine's state model and the mode-driver interface.
 *
 * The control layer (the FSM) owns exactly one engine_state and drives modes through the mode_driver vtable; it never
 * names a mode. Each mode (analog, dmr, dpmr) provides one mode_driver built from declarative arm tables (arm_step.h)
 * plus its voice loops.
 */
#ifndef ENGINE_MODEL_H
#define ENGINE_MODEL_H

#include <stdint.h>

enum e_mode  { EM_OFF = 0, EM_ANALOG, EM_DMR, EM_DPMR };
enum e_dir   { ED_RX = 0, ED_TX };
enum e_phase { EP_IDLE = 0, EP_ENTERING, EP_ARMED, EP_ACTIVE, EP_LEAVING };

/* The ONE authoritative engine state (control layer). No mode/phase state anywhere else. */
typedef struct {
    uint8_t mode;    /* e_mode  */
    uint8_t dir;     /* e_dir   */
    uint8_t phase;   /* e_phase */
} engine_state;

/* Per-call context passed to every driver entry point — one struct, so signatures never churn. */
typedef struct engine_ctx {
    uint8_t  cc;       /* DMR colour code / analog: unused                                     */
    uint32_t khz;      /* channel frequency                                                    */
    uint8_t  enc;      /* 1 = encrypted (AES) — the ST_IF(COND_ENC) predicate                  */
    uint32_t nonce;    /* RX pre-PI bootstrap only; ignored on TX. A TX key-down draws a fresh
                        * CSPRNG nonce at the chokepoint (voice_keyup_fresh, voice.inc.c), so
                        * setting this for a TX ctx has no effect. RX seeds from it and then
                        * re-seeds from the received on-air MI.                                 */
    uint32_t hold_ms;  /* TX sustain bound (bench safety / TOT)                                */
    uint8_t  pl1;      /* data over power: 0 = the radio's Tx Power setting (every other caller —
                        * designated initialisers leave it 0); 1..5 = key this over at level 0..4
                        * (Very Low..Turbo); PL1_PAIR|e8 = a pairing rung (txpower.h).
                        * Read only by dmr_data_key, through rf_apc_pl1.                        */
} engine_ctx;

/* A mode driver. Entry points are table-driven where possible; the voice loops are mode-specific
 * (DMR tx_sustain = commit-on-delivery; analog = codec passthrough). */
typedef struct mode_driver {
    const char *name;
    void (*enter)     (const engine_ctx *);   /* channel-setup: HW into this mode, RX-armed          */
    void (*rx_run)    (const engine_ctx *);   /* RX voice loop until carrier-lost/end                */
    void (*tx_key)    (const engine_ctx *);   /* keydown arm + open the TX VOICE call                 */
    void (*data_key)  (const engine_ctx *);   /* key-down arm for a data call (no vocoder/relay);
                                               * NULL for modes without one. See dmr_data_key.        */
    void (*tx_sustain)(const engine_ctx *);   /* TX voice loop for ctx->hold_ms                      */
    void (*tx_unkey)  (const engine_ctx *);   /* terminator + un-key                                 */
    void (*leave)     (const engine_ctx *);   /* teardown to idle                                    */
} mode_driver;

#endif /* ENGINE_MODEL_H */
