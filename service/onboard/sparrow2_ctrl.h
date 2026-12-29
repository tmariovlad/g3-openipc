/*
 * sparrow2_ctrl.h — Host-testable burst-gated gapless AGC & clip-avoiding antenna promotion.
 *
 * Keeps IQP_F_FAST_GAIN OFF: gain changes are paced between 64-frame USB chunks using
 * unmodified radio_hook.bin's CMD_WRITE message (iqcap_radio_build_gapless_gain_msg).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FALCON_SPARROW2_CTRL_H
#define FALCON_SPARROW2_CTRL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SP2_AGC_MIN_DB             (-20)
#define SP2_AGC_MAX_DB             31
#define SP2_AGC_INTERVAL_US        100000ULL  /* 100 ms normal eval */
#define SP2_AGC_FAST_US            80000ULL   /* 80 ms heavy-saturation backoff */
#define SP2_AGC_CLIMB_FAST_US      200000ULL  /* +2 dB every 200 ms while gain < 0 dB */
#define SP2_AGC_CLIMB_MID_US       300000ULL  /* +2 dB every 300 ms from 0..+31 dB */
#define SP2_AGC_POST_CLIP_HOLD_US  1200000ULL /* 1.2 s post-clip hold */
#define SP2_AGC_HOLD_CLEAR_US      250000ULL  /* clear hold early if eff_peak < 55 & weak/idle >= 250 ms */
#define SP2_AGC_NOSIG_CLIMB_US     300000ULL  /* 300 ms true silence climb (only when eff_peak < 45) */

#define SP2_ANT_PROM_COOLDOWN_US   3000000ULL
#define SP2_ANT_CLEAN_MIN_AC       144ULL /* rms >= 12 -> mean-square >= 144 */

typedef struct {
    int      enabled;
    int      gain_db;
    int      have_eval;
    uint64_t last_eval_us;
    uint64_t last_burst_us;
    uint64_t last_climb_us;
    uint64_t clip_hold_until_us;
    uint64_t low_peak_since_us;
    int      hot_streak;
    int      low_streak;
    int      clip_streak;
} sp2_agc_t;

static inline int sp2_agc_clamp(int db)
{
    if (db < SP2_AGC_MIN_DB) return SP2_AGC_MIN_DB;
    if (db > SP2_AGC_MAX_DB) return SP2_AGC_MAX_DB;
    return db;
}

static inline void sp2_agc_init(sp2_agc_t *a, int enabled, int seed_gain_db)
{
    if (!a) return;
    a->enabled = enabled ? 1 : 0;
    a->gain_db = sp2_agc_clamp(seed_gain_db);
    a->have_eval = 0;
    a->last_eval_us = 0;
    a->last_burst_us = 0;
    a->last_climb_us = 0;
    a->clip_hold_until_us = 0;
    a->low_peak_since_us = 0;
    a->hot_streak = 0;
    a->low_streak = 0;
    a->clip_streak = 0;
}

/* Two-look raw-ADC clip-guarded AGC step (fpvos_rx_gain.h pattern).
 * Returns 1 iff gain should change (*out_new_gain_db written).
 *
 * Raw-ADC peak/clip (raw_peak, raw_clip_permille) is sensed unconditionally on USB IQ
 * frames so heavy saturation CANNOT blind burst detection and trigger a silence climb.
 * Deadband (rms 16..48, eff_peak < 96) emits zero gain writes. */
static inline int sp2_agc_step_ex(sp2_agc_t *a, uint64_t now_us, double burst_rms,
                                  uint32_t burst_peak, uint32_t raw_peak,
                                  uint32_t raw_clip_permille, int had_bursts,
                                  int *out_new_gain_db)
{
    if (!a || !a->enabled) return 0;
    if (!a->have_eval) {
        a->have_eval = 1;
        a->last_eval_us = now_us;
        a->last_burst_us = now_us;
        return 0;
    }

    const uint32_t eff_peak = (raw_peak > burst_peak) ? raw_peak : burst_peak;
    const int heavy_sat = (eff_peak >= 122u || raw_clip_permille >= 10u);
    const int mod_clip = (eff_peak >= 104u);
    const uint64_t min_dt = heavy_sat ? SP2_AGC_FAST_US : SP2_AGC_INTERVAL_US;
    if (now_us < a->last_eval_us || (now_us - a->last_eval_us) < min_dt) {
        return 0;
    }
    a->last_eval_us = now_us;
    if (had_bursts) {
        a->last_burst_us = now_us;
    }

    /* Early post-clip hold clear ONLY when truly quiet/weak for >= 250 ms. */
    if (eff_peak < 55u && (!had_bursts || burst_rms < 12.0)) {
        if (a->low_peak_since_us == 0u) {
            a->low_peak_since_us = now_us;
        } else if (now_us >= a->low_peak_since_us + SP2_AGC_HOLD_CLEAR_US) {
            a->clip_hold_until_us = 0u;
        }
    } else {
        a->low_peak_since_us = 0u;
    }

    int delta = 0;

    if (heavy_sat) {
        /* Unconditional fast saturation backoff: -6 to -8 dB / 80 ms, even if had_bursts == 0.
         * +31 -> -5 dB (36 dB) completes in 5 steps = 400 ms. */
        delta = (eff_peak >= 125u || raw_clip_permille >= 20u) ? -8 : -6;
        a->hot_streak = 0;
        a->low_streak = 0;
        a->clip_streak = 0;
        a->low_peak_since_us = 0u;
        a->clip_hold_until_us = now_us + SP2_AGC_POST_CLIP_HOLD_US;
    } else if (mod_clip) {
        /* HARD CLIP GUARD: never allow upward climb or silence-climb while eff_peak >= 104. */
        a->hot_streak = 0;
        a->low_streak = 0;
        a->low_peak_since_us = 0u;
        a->clip_hold_until_us = now_us + SP2_AGC_POST_CLIP_HOLD_US;
        a->clip_streak++;
        if (a->clip_streak >= 2) {
            delta = (eff_peak >= 114u) ? -4 : -3;
            a->clip_streak = 0;
        }
    } else if (had_bursts && (eff_peak >= 96u || burst_rms > 48.0)) {
        /* Hot non-clipping signal: two consecutive looks before -2 dB step. */
        a->clip_streak = 0;
        a->low_streak = 0;
        a->hot_streak++;
        if (a->hot_streak >= 2) {
            delta = -2;
            a->hot_streak = 0;
            a->clip_hold_until_us = now_us + SP2_AGC_POST_CLIP_HOLD_US;
        }
    } else if (had_bursts && burst_rms >= 16.0 && burst_rms <= 48.0 && eff_peak < 96u) {
        /* Wide rock-steady deadband (fpvos pattern): zero gain writes. */
        a->hot_streak = 0;
        a->low_streak = 0;
        a->clip_streak = 0;
    } else if (eff_peak < 68u && now_us >= a->clip_hold_until_us) {
        /* Two-look damped climb: avoids +18 dB overshoot on brief ~200 ms movement dips. */
        a->hot_streak = 0;
        a->clip_streak = 0;
        const int weak_sig = (had_bursts && burst_rms < 16.0 && eff_peak < 68u);
        const int true_silence = (!had_bursts &&
                                  now_us >= a->last_burst_us + SP2_AGC_NOSIG_CLIMB_US &&
                                  eff_peak < 45u);
        if (weak_sig || true_silence) {
            a->low_streak++;
            if (a->low_streak >= 2) {
                uint64_t ci = (a->gain_db < 0) ? SP2_AGC_CLIMB_FAST_US : SP2_AGC_CLIMB_MID_US;
                if (a->last_climb_us == 0u || (now_us - a->last_climb_us) >= ci) {
                    delta = 2;
                    a->last_climb_us = now_us;
                    a->low_streak = 0;
                }
            }
        } else {
            a->low_streak = 0;
        }
    } else {
        /* Post-clip hold active, brief idle gap (< 300 ms), or high-crest weak burst: hold. */
        a->hot_streak = 0;
        a->low_streak = 0;
        a->clip_streak = 0;
    }

    if (delta == 0) return 0;
    int next = sp2_agc_clamp(a->gain_db + delta);
    if (next == a->gain_db) return 0;
    a->gain_db = next;
    if (out_new_gain_db) *out_new_gain_db = next;
    return 1;
}

static inline int sp2_agc_step(sp2_agc_t *a, uint64_t now_us, double burst_rms,
                               uint32_t peak, int had_bursts, int *out_new_gain_db)
{
    return sp2_agc_step_ex(a, now_us, burst_rms, peak, peak,
                           (peak >= 122u) ? 10u : 0u, had_bursts, out_new_gain_db);
}

typedef struct {
    int      primary;
    int      secondary;
    int      weak_streak;
    int      clip_streak;
    uint64_t cooldown_until_us;
} sp2_ant_prom_t;

static inline void sp2_ant_prom_init(sp2_ant_prom_t *p, int primary, int secondary)
{
    if (!p) return;
    p->primary = (primary >= 0 && primary <= 3) ? primary : 0;
    p->secondary = (secondary >= 0 && secondary <= 3 && secondary != p->primary)
                       ? secondary
                       : ((p->primary + 1) & 3);
    p->weak_streak = 0;
    p->clip_streak = 0;
    p->cooldown_until_us = 0;
}

/* Evaluates one 500 ms health window.
 * ant_ac[a] is per-sample AC mean-square energy (rms^2, so rms >= 12 <-> >= 144).
 * Returns:
 *   0 = keep current primary/secondary
 *   1 = promote *out_new_primary (anti-flap cooldown engaged)
 *   2 = quietly refresh *out_new_secondary (primary unchanged) */
static inline int sp2_ant_prom_step(sp2_ant_prom_t *p, uint64_t now_us,
                                    uint64_t d_fcs_ok, uint64_t d_fcs_bad,
                                    uint64_t d_ant_retries, uint64_t d_ant_recovered,
                                    const uint64_t ant_ac[4], const uint32_t ant_peak[4],
                                    int *out_new_primary, int *out_new_secondary)
{
    if (!p || !ant_ac || !ant_peak) return 0;
    const uint64_t total = d_fcs_ok + d_fcs_bad;
    const double fail_pct = total > 0u ? (100.0 * (double)d_ant_retries / (double)total) : 0.0;

    int best_other = -1;
    uint64_t best_ac = 0u;
    int best_clean = -1;
    uint64_t best_clean_ac = 0u;
    for (int a = 0; a < 4; a++) {
        if (a == p->primary) continue;
        if (ant_peak[a] < 110u && (best_other < 0 || ant_ac[a] > best_ac)) {
            best_other = a;
            best_ac = ant_ac[a];
        }
        if (ant_peak[a] < 95u && ant_ac[a] >= SP2_ANT_CLEAN_MIN_AC &&
            (best_clean < 0 || ant_ac[a] > best_clean_ac)) {
            best_clean = a;
            best_clean_ac = ant_ac[a];
        }
    }

    int cand = (best_clean >= 0) ? best_clean : best_other;
    if (d_ant_recovered >= 6u && ant_peak[p->secondary] < 110u) {
        cand = p->secondary;
    }

    /* Clip-avoiding promotion: works even when sdr_agc=0 and d_ant_retries=0. */
    if (ant_peak[p->primary] >= 104u && best_clean >= 0) {
        p->clip_streak++;
        if (p->clip_streak >= 2 && now_us >= p->cooldown_until_us) {
            int old_p = p->primary;
            int new_s = old_p;
            for (int a = 0; a < 4; a++) {
                if (a == best_clean || a == old_p) continue;
                if (ant_peak[a] < 95u && ant_ac[a] >= SP2_ANT_CLEAN_MIN_AC &&
                    (new_s == old_p || ant_ac[a] > ant_ac[new_s])) {
                    new_s = a;
                }
            }
            p->primary = best_clean;
            p->secondary = new_s;
            p->weak_streak = 0;
            p->clip_streak = 0;
            p->cooldown_until_us = now_us + SP2_ANT_PROM_COOLDOWN_US;
            if (out_new_primary) *out_new_primary = p->primary;
            if (out_new_secondary) *out_new_secondary = p->secondary;
            return 1;
        }
    } else {
        p->clip_streak = 0;
    }

    const int rescuer_trigger =
        (d_ant_recovered >= 8u && (fail_pct > 3.0 || d_ant_recovered * 2u >= d_ant_retries));
    const int weak_trigger =
        (fail_pct > 3.0 && total >= 30u && cand >= 0 && ant_ac[cand] > ant_ac[p->primary]);

    if (rescuer_trigger || weak_trigger) {
        p->weak_streak++;
        if (p->weak_streak >= 2 && now_us >= p->cooldown_until_us &&
            cand >= 0 && ant_peak[cand] < 110u) {
            int old_p = p->primary;
            int new_s = old_p;
            for (int a = 0; a < 4; a++) {
                if (a == cand || a == old_p) continue;
                if (ant_peak[a] < 110u && ant_ac[a] > ant_ac[old_p] * 2u &&
                    (new_s == old_p || ant_ac[a] > ant_ac[new_s])) {
                    new_s = a;
                }
            }
            p->primary = cand;
            p->secondary = new_s;
            p->weak_streak = 0;
            p->clip_streak = 0;
            p->cooldown_until_us = now_us + SP2_ANT_PROM_COOLDOWN_US;
            if (out_new_primary) *out_new_primary = p->primary;
            if (out_new_secondary) *out_new_secondary = p->secondary;
            return 1;
        }
    } else {
        p->weak_streak = 0;
    }

    /* Non-disruptive secondary refresh when another clean antenna is >= 2x stronger. */
    if (p->weak_streak == 0 && p->clip_streak == 0 && best_other >= 0 && best_other != p->secondary &&
        ant_peak[best_other] < 105u && ant_ac[best_other] > ant_ac[p->secondary] * 2u) {
        p->secondary = best_other;
        if (out_new_primary) *out_new_primary = p->primary;
        if (out_new_secondary) *out_new_secondary = p->secondary;
        return 2;
    }

    return 0;
}

#ifdef __cplusplus
}
#endif
#endif /* FALCON_SPARROW2_CTRL_H */
