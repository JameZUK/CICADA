"""e2e_aesfh — THE FULL CHARTER CHAIN, one command, scored: OTA pair -> encrypted+FH voice -> decrypt.

Chains the proven primitives end to end so the whole charter is demonstrated in one run:
  1. pairota   — two radios derive the SAME 32-byte root over the air (SPAKE2).
  2. e2evoice real — one radio keys an ENCRYPTED, FREQUENCY-HOPPING voice call on THAT OTA-derived
     seed; the other DECRYPTS it. Machine-checked: matched>0 real plaintext frames recovered.
  3. e2evoice ctrl — the control: a WRONG seed MUST fail to decrypt (proves `matched` is real).

The e2e verdict credits the charter claim: encrypted voice is decrypted (delivered>0, matched>0) AND the control fails
(matched<=0). Decrypt-lock stability (synced/desyncs) is REPORTED as a sub-metric, not gated: it is the separate
channel/phase-recovery limit, not an e2e blocker.

Between the pair and the voice stage the hop plan is cleared on both (a clean handoff; the firmware
also clears any pairing reply-beacon at each fresh listen so a `pairota` run can no longer leave the
RX airing pairing replies into the voice listen).

Keys the PA (encrypted + FH: dummy load). A successful pair OVERWRITES the provisioned seed; the run ends by noting it,
and `provision` restores the known bench seed.

Args: base=440000  rxsecs=55 txsecs=12 (pair)  secs=14 (TX hold)  step=25000 n=6 (FH plan)
"""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import benchctl as B
import pairota
import e2evoice

RX_REQUIRED = True


def run(ctx, args):
    base = args.get("base", "440000")
    stages = []

    ctx.log("══════ STAGE 1/3 — OTA SPAKE2 PAIRING (both derive the same root) ══════")
    rc = pairota.run(ctx, {"base": base, "rxsecs": args.get("rxsecs", "55"),
                           "txsecs": args.get("txsecs", "12")})
    pair_ok = (rc == 0)
    stages.append(("OTA pair", pair_ok))
    if not pair_ok:
        ctx.log("  ⇒ E2E ABORT: pairing did not complete — voice stages skipped")
        _summary(ctx, stages)
        ctx.record(kind="e2e_aesfh", relayed=1, sub_frames=0, rx_answered=False)
        return 1

    # clean handoff: clear the hop plan on both (e2evoice re-arms its own; belt-and-braces vs
    # persisted-hop-state contamination between back-to-back FH runs).
    for sid in (B.TX_ID, B.RX_ID):
        B.mon(sid, "hop clear", read_secs=6)

    ctx.log("══════ STAGE 2/3 — ENCRYPTED + FH VOICE → DECRYPT (on the OTA-paired seed) ══════")
    e2evoice.run(ctx, {"mode": "real", "secs": args.get("secs", "14"), "base": base,
                       "step": args.get("step", "25000"), "n": args.get("n", "6")})
    real = dict(e2evoice.LAST)
    # the CHARTER claim: encrypted voice was received AND real plaintext was recovered.
    voice_ok = (real.get("delivered", 0) > 0) and (real.get("matched", 0) > 0)
    stages.append(("enc+FH voice decrypted", voice_ok))

    ctx.log("══════ STAGE 3/3 — CONTROL (a WRONG seed MUST fail to decrypt) ══════")
    e2evoice.run(ctx, {"mode": "ctrl", "secs": args.get("secs", "12"), "base": base,
                       "step": args.get("step", "25000"), "n": args.get("n", "6")})
    ctrl = dict(e2evoice.LAST)
    ctrl_ok = (ctrl.get("matched", 1) <= 0) and (ctrl.get("synced", 1) == 0)
    stages.append(("control fails to decrypt", ctrl_ok))

    ok = all(p for _, p in stages)
    ctx.log("")
    ctx.log("── STABILITY (the separate decrypt-lock metric, NOT an e2e gate) ──")
    ctx.log("   real: matched=%s of %s  synced=%s desyncs=%s  hops=%s"
            % (real.get("matched"), real.get("tot"), real.get("synced"),
               real.get("desyncs"), real.get("hops")))
    _summary(ctx, stages)
    if ok:
        ctx.log("  ⇒ E2E PASS — the charter chain works end to end: two radios paired over the air, "
                "then encrypted+FH voice was DECRYPTED to real plaintext (control-verified). "
                "Decrypt-lock stability is measured separately.")
    else:
        ctx.log("  ⇒ E2E CHECK — see the stage table; a FALSE stage is the real blocker.")
    ctx.log("  ⚠ the OTA pair OVERWROTE the provisioned seed — run `provision` to restore the bench seed.")
    ctx.record(kind="e2e_aesfh", relayed=1, sub_frames=max(real.get("matched", 0), 0),
               rx_answered=(real.get("delivered", 0) > 0))
    return 0 if ok else 1


def _summary(ctx, stages):
    ctx.log("  ── e2e stage summary ──")
    for name, passed in stages:
        ctx.log("     %s  %s" % ("PASS" if passed else "FAIL", name))
