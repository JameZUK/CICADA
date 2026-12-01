/* arm_step.h — the declarative arm-table grammar.
 *
 * A mode driver's entry / key-down / terminator / RX sequences are arrays of `arm_step`, walked by one interpreter
 * (run_table, arm_table.inc.c) on the target and, for wire-vs-intent validation, on the host: one code path, so target
 * and host cannot drift. As much as possible stays data: the step vocabulary below is rich enough that a mode arm is
 * almost entirely a table, and ST_IF and ST_CALL are the escape hatches for the rare conditional or genuinely imperative
 * step, so logic is not smeared across the data.
 */
#ifndef ARM_STEP_H
#define ARM_STEP_H

#include <stdint.h>

typedef enum {
    ST_END = 0,   /* sentinel: end of table                                                            */
    ST_FIELD,     /* MANAGED SCT field via converge: hw_set(a=field_id, b=value); hw_touch; converge.
                   *   One-writer-per-field (arbiter-checked). The field's wire TYPE comes from its
                   *   descriptor, not from a global mode flag.                                         */
    ST_RAW,       /* raw sct_send(a=type, bytes[0..nbytes-1]) for NON-managed fields (bytes[0]=field).  */
    ST_LC,        /* an LC / DMR_DATA_FRAME 0x43 burst via hw_burst_build: a=kind (LC_FILLER/PI/VOICE/
                   *   TERM). Field-property + LC PDU handled by the builder.                            */
    ST_CHAND,     /* chan_d_ctrl(a=n): the CHAN_D 0x01 control frame {relay_fid, 0xff, n}.              */
    ST_ECHO,      /* guarded transition: sct_wait_field_echo(a=field, 0x00, b=ms, real time).            */
    ST_DELAY,     /* rf_msdelay(((a<<8)|b) ms).                                                         */
    ST_CODEC,     /* codec (AIC3204) reg write via the 0x40 I2C relay: page a, reg b, val c.            */
    ST_RFIC,      /* AT1846S reg a = ((b<<8)|c).                                                        */
    ST_PIN,       /* HAL pin op (PA / antenna / audio): a=pin id (PINID_*), b=level. Never a raw poke.  */
    ST_IF,        /* run the next `c` steps only if predicate a (COND_*) holds; else skip them.         */
    ST_CALL,      /* escape hatch: fn() — the rare genuinely-imperative step.                           */
} step_kind;

/* ST_IF predicates. Resolved by run_table against the live call context (mode/band/encryption). */
/* COND_RXRELAY = the RX arm engages the MCU relay (02=18, ff 06, 3e=0c): always when the call context is encrypted, and
 * on a clear one unless the Clear RX setting is Stock (arm_table.inc.c g_rx_clear_stock). */
enum { COND_ENC = 1, COND_PLAIN, COND_UHF, COND_VHF, COND_RXRELAY };

/* ST_PIN ids — resolved to the mon.h HAL helpers by run_table (never a raw GPIO poke). */
enum { PINID_PA = 1, PINID_ANT, PINID_AUDIO, PINID_RXPATH };

typedef struct arm_step {
    uint8_t  kind;                 /* step_kind                                                        */
    uint8_t  a, b, c;              /* kind-specific operands (see step_kind comments)                  */
    const uint8_t *bytes;          /* ST_RAW payload (field byte + values)                             */
    uint8_t  nbytes;
    void    (*fn)(void);           /* ST_CALL                                                          */
} arm_step;

/* ---- readability macros: a table reads like the stock wire it was derived from ---- */
#define S_FIELD(field, val)    { .kind = ST_FIELD, .a = (field), .b = (val) }
#define S_RAW(type, ...)       { .kind = ST_RAW, .a = (type), \
                                 .bytes = (const uint8_t[]){ __VA_ARGS__ }, \
                                 .nbytes = (uint8_t)sizeof((const uint8_t[]){ __VA_ARGS__ }) }
/* S_RAWP: an ST_RAW step whose payload is a named buffer of n bytes (field byte first) instead of an inline literal — for
 * a record chosen at run time (the equaliser profile, mode_dmr.inc.c EQ_STEPS). Same runner case, same ACK wait. */
#define S_RAWP(type, ptr, n)   { .kind = ST_RAW, .a = (type), .bytes = (ptr), .nbytes = (uint8_t)(n) }
#define S_LC(lc_kind)          { .kind = ST_LC, .a = (lc_kind) }
#define S_CHAND(n)             { .kind = ST_CHAND, .a = (n) }
/* The 2nd argument is milliseconds (sct_wait_field_echo is time-based), clamped to the whole-arm ceiling (arm_step_run).
 * No call sites at present: S_ECHO(0x10,50) directly after S_FIELD(F_VOCODER) was measured never to fire (echo-guard
 * hit=0 miss=3), because the converge's generic drain had already taken the echo it waited for; such a pair is a single
 * S_RAW(0x00,0x10,0x0c), whose type-derived wait is the field-echo wait (stock's shape). The primitive is kept for an arm
 * that sends through a path that does not already wait for the echo; arm_step_run counts hit/miss so a future use cannot
 * go dark. */
#define S_ECHO(field, ms)      { .kind = ST_ECHO, .a = (field), .b = (ms) }
#define S_DELAY(ms)            { .kind = ST_DELAY, .a = (uint8_t)((ms) >> 8), .b = (uint8_t)(ms) }
#define S_CODEC(page, reg, v)  { .kind = ST_CODEC, .a = (page), .b = (reg), .c = (v) }
#define S_RFIC(reg, val16)     { .kind = ST_RFIC, .a = (reg), .b = (uint8_t)((val16) >> 8), .c = (uint8_t)(val16) }
#define S_PIN(pinid, level)    { .kind = ST_PIN, .a = (pinid), .b = (level) }
#define S_IF(cond, nsteps)     { .kind = ST_IF, .a = (cond), .c = (nsteps) }
#define S_CALL(fnptr)          { .kind = ST_CALL, .fn = (fnptr) }
#define S_END                  { .kind = ST_END }

#define ARM_TABLE(name, ...)   static const arm_step name[] = { __VA_ARGS__, S_END }

#endif /* ARM_STEP_H */
