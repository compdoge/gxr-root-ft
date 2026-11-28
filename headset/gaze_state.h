/* Portable per-eye gaze conditioning state and maths.
 *
 * This header is deliberately free of Android, tracefs and socket code so the
 * same logic can be compiled by a host C compiler and exercised with a fake
 * clock (tools/gaze_math_selftest.c). gxr_alvr.c includes it for the real
 * filter; the trust decision itself stays in gxr_alvr.c because it uses the
 * device's lid/pupil heuristics.
 *
 * Why the time argument is seconds: a One Euro filter is
 *   alpha = 1 / (1 + (1 / (2*pi*fc)) / dt)
 * and fc is in Hz, so dt must be seconds. The relay used to pass milliseconds,
 * which made alpha ~0.99 at 16 ms instead of ~0.13. That is fixed here.
 *
 * The derivative is the difference between the previous RAW sample and the
 * current RAW sample (what the vendor filter does), not between the filtered
 * output and the current sample. Using the filtered output confuses residual
 * tracking error with actual sample velocity and biases the adaptive cutoff.
 *
 * A sample is only fed in when that eye actually has a new raw direction. The
 * caller compares a per-eye sequence/timestamp; re-running this state machine
 * on an unchanged raw sample (at a different compute tick) is not harmless: it
 * advances the filter toward a value it already equals and pollutes dt.
 */
#ifndef GXR_GAZE_STATE_H
#define GXR_GAZE_STATE_H

#include <math.h>
#include <string.h>

#define GXR_GAZE_AXES 3
#define GXR_GAZE_TAU 6.283185307179586476925286766559

/* A dropout longer than GXR_GAZE_GAP_STEPS nominal update periods is
 * represented by at most GXR_GAZE_REACQ_STEPS periods in one filter step. The
 * derivative is reset on that step, so a multi-second hole cannot move the
 * emitted direction in one jump and then have beta amplify it. These are
 * reacquire bounds, not cutoff tunes: normal direction samples (up to ~4x the
 * compute period) still use their real dt. */
#define GXR_GAZE_GAP_STEPS 4.0
#define GXR_GAZE_REACQ_STEPS 1.0

typedef struct {
    int have;                       /* a trusted sample seeded the filter */
    int prev_valid;                 /* raw_prev/t are usable */
    int resync;                     /* next step resets the derivative */
    double t;                       /* seconds of the previous raw sample */
    float raw_prev[GXR_GAZE_AXES];  /* previous RAW direction */
    float s[GXR_GAZE_AXES];         /* filtered direction */
    float dx[GXR_GAZE_AXES];        /* filtered derivative, units/second */
} gxr_gaze_euro;

/* Recent emitted outputs, newest last, for the blink-onset rollback. 16
 * entries cover >= 250 ms at the eye probe's rate, well past any rollback. */
#define GXR_GAZE_HIST 16

typedef struct {
    double t;                       /* seconds of the sample that produced v */
    float v[GXR_GAZE_AXES];
} gxr_gaze_hist_ent;

typedef struct {
    gxr_gaze_euro f;
    float out[GXR_GAZE_AXES];       /* emitted direction (held while untrusted) */
    int have_out;
    int held;
    gxr_gaze_hist_ent hist[GXR_GAZE_HIST];
    int hist_n;                     /* valid entries */
    int hist_i;                     /* next write slot */
    int settling;                   /* trusted again, still inside the settle window */
    double settle_t;                /* first trusted sample of the current settle */
} gxr_gaze_eye;

typedef struct {
    int active;
} gxr_gaze_wink_gate;

static inline int gxr_gaze_finite3(const float v[GXR_GAZE_AXES]) {
    return isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]);
}

/* One Euro alpha. cutoff_hz <= 0, non-finite values and dt <= 0 return 0
 * rather than a NaN or a divide-by-zero. */
static inline double gxr_gaze_alpha(double cutoff_hz, double dt_s) {
    if (!isfinite(cutoff_hz) || !isfinite(dt_s) || cutoff_hz <= 0.0 || dt_s <= 0.0)
        return 0.0;
    double x = GXR_GAZE_TAU * cutoff_hz * dt_s;
    return x / (1.0 + x);
}

/* A per-eye input timestamp is fresh only inside a non-negative age window. A
 * zero timestamp means "never seen" (the relay's monotonic clock is never 0
 * this late in boot), and a backwards clock step is not freshness. */
static inline int gxr_gaze_fresh(long long now_ms, long long seen_ms,
                                 long long max_age_ms) {
    if (seen_ms <= 0 || max_age_ms < 0) return 0;
    long long age = now_ms - seen_ms;
    return age >= 0 && age <= max_age_ms;
}

static inline void gxr_gaze_eye_init(gxr_gaze_eye *eye) {
    memset(eye, 0, sizeof(*eye));
}

/* No raw sample for this eye: keep the last good emitted direction and make the
 * next real sample reacquire with a reset derivative. A caller that has no
 * have_out yet must emit neutral rather than inventing a centre value here. */
static inline void gxr_gaze_eye_stale(gxr_gaze_eye *eye) {
    eye->held = 1;
    for (int a = 0; a < GXR_GAZE_AXES; a++) eye->f.dx[a] = 0.0f;
    if (eye->f.have) eye->f.resync = 1;
}

static inline void gxr_gaze_hist_push(gxr_gaze_eye *eye, double t_s) {
    gxr_gaze_hist_ent *h = &eye->hist[eye->hist_i];
    h->t = t_s;
    memcpy(h->v, eye->out, sizeof(h->v));
    eye->hist_i = (eye->hist_i + 1) % GXR_GAZE_HIST;
    if (eye->hist_n < GXR_GAZE_HIST) eye->hist_n++;
}

/* Blink-onset rollback. The device's eye direction goes bad a frame or so
 * BEFORE the face model's openness reports the lid shut. In field logs on
 * I610UEU2AZF3 the last logged frame before a detected blink carries about
 * twice the normal left/right vergence error (p90 10 deg against a 2.9 deg
 * open-eye baseline). Holding the last trusted output therefore held that
 * corrupted onset sample for the whole blink, which read as the avatar going
 * cross-eyed on blinks. Instead, hold the newest output that is at least
 * rollback_s older than the first untrusted sample (or the oldest one kept,
 * if nothing is that old). */
static inline void gxr_gaze_rollback(gxr_gaze_eye *eye, double t_s,
                                     double rollback_s) {
    if (!(rollback_s > 0.0) || eye->hist_n <= 0) return;
    const gxr_gaze_hist_ent *pick = NULL;
    for (int j = 0; j < eye->hist_n; j++) {
        int q = (eye->hist_i - 1 - j + 2 * GXR_GAZE_HIST) % GXR_GAZE_HIST;
        pick = &eye->hist[q];                 /* walks newest -> oldest */
        if (pick->t <= t_s - rollback_s) break;
    }
    if (!pick) return;
    memcpy(eye->out, pick->v, sizeof(eye->out));
    memcpy(eye->f.s, pick->v, sizeof(eye->f.s));
    /* The history is consumed: a second blink right after this one must not
     * jump back to values from before the first blink. */
    eye->hist_n = 0;
    eye->hist_i = 0;
}

/* Keep the sample clock moving while the emitted output is held, so release
 * uses an ordinary dt and a reset derivative, not the hold length. */
static inline void gxr_gaze_hold_clock(gxr_gaze_eye *eye,
                                       const float raw[GXR_GAZE_AXES],
                                       double t_s) {
    eye->held = 1;
    if (eye->f.have) {
        eye->f.t = t_s;
        memcpy(eye->f.raw_prev, raw, sizeof(eye->f.raw_prev));
        eye->f.prev_valid = 1;
        eye->f.resync = 1;
        for (int a = 0; a < GXR_GAZE_AXES; a++) eye->f.dx[a] = 0.0f;
    }
}

/* Feed one raw direction sample.
 *
 * Return:
 *   1  seeded or filtered
 *   0  untrusted: state kept, no seed, no emitted change
 *   2  duplicate/coalesced sample (dt <= 0): no filter step
 *   3  trusted, but still inside the reopen settle window: output held
 *  -1  non-finite input or invalid timestamp
 *
 * nominal_dt_s is the expected update interval (the relay's compute period,
 * floored at its 16 ms design cadence). It only bounds a dropout/reacquire
 * step; it is not a filter coefficient.
 *
 * rollback_s: on the first untrusted sample after trusted output, hold the
 * output from at least this long before it (see gxr_gaze_rollback). 0 = off.
 * settle_s: after a hold (untrusted or stale), keep holding until trusted
 * samples have been arriving for this long, because the first frames after a
 * lid reopens are still noisy. 0 = off (resume on the first trusted sample).
 */
static inline int gxr_gaze_eye_sample_ex(gxr_gaze_eye *eye,
                                         const float raw[GXR_GAZE_AXES],
                                         double t_s, int trusted,
                                         double nominal_dt_s,
                                         double fmin_hz, double dcut_hz,
                                         double beta,
                                         double rollback_s,
                                         double settle_s) {
    if (!gxr_gaze_finite3(raw) || !isfinite(t_s) ||
        !isfinite(nominal_dt_s) || !isfinite(fmin_hz) ||
        !isfinite(dcut_hz) || !isfinite(beta))
        return -1;
    /* Match the old fmax(..., 0.01f) floors: a zero/negative --gaze-* cutoff is
     * a silly setting, not a request to freeze the gaze. */
    if (!(fmin_hz > 0.0)) fmin_hz = 0.01;
    if (!(dcut_hz > 0.0)) dcut_hz = 0.01;

    if (!isfinite(rollback_s) || rollback_s < 0.0) rollback_s = 0.0;
    if (!isfinite(settle_s) || settle_s < 0.0) settle_s = 0.0;

    if (!trusted) {
        /* Never seed the filter from an input the trust gate rejected. If it
         * already holds a good output, keep that output (rolled back past the
         * blink onset on the first untrusted sample) and keep the clock moving. */
        if (!eye->held && eye->have_out) gxr_gaze_rollback(eye, t_s, rollback_s);
        eye->settling = 0;
        gxr_gaze_hold_clock(eye, raw, t_s);
        return 0;
    }

    if (eye->held && eye->f.have && settle_s > 0.0) {
        if (!eye->settling) {
            eye->settling = 1;
            eye->settle_t = t_s;
        }
        if (t_s - eye->settle_t < settle_s) {
            gxr_gaze_hold_clock(eye, raw, t_s);
            return 3;
        }
    }
    eye->settling = 0;

    if (!eye->f.have) {
        memcpy(eye->f.s, raw, sizeof(eye->f.s));
        memcpy(eye->f.raw_prev, raw, sizeof(eye->f.raw_prev));
        memcpy(eye->out, raw, sizeof(eye->out));
        for (int a = 0; a < GXR_GAZE_AXES; a++) eye->f.dx[a] = 0.0f;
        eye->f.t = t_s;
        eye->f.have = 1;
        eye->f.prev_valid = 1;
        eye->f.resync = 0;
        eye->have_out = 1;
        eye->held = 0;
        gxr_gaze_hist_push(eye, t_s);
        return 1;
    }

    double dt = t_s - eye->f.t;
    if (!(dt > 0.0)) {
        /* Same-millisecond event or a backwards clock. Coalesce the latest raw
         * sample so the next derivative uses it, but never divide by zero. */
        memcpy(eye->f.raw_prev, raw, sizeof(eye->f.raw_prev));
        eye->f.prev_valid = 1;
        return 2;
    }

    int gap = 0;
    if (nominal_dt_s > 0.0 && dt > GXR_GAZE_GAP_STEPS * nominal_dt_s) {
        dt = GXR_GAZE_REACQ_STEPS * nominal_dt_s;
        gap = 1;
    }
    if (eye->held || gap) eye->f.resync = 1;

    for (int a = 0; a < GXR_GAZE_AXES; a++) {
        if (eye->f.resync || !eye->f.prev_valid) {
            eye->f.dx[a] = 0.0f;
        } else {
            float raw_dx = (float)((double)(raw[a] - eye->f.raw_prev[a]) / dt);
            double ad = gxr_gaze_alpha(dcut_hz, dt);
            eye->f.dx[a] = (float)(ad * (double)raw_dx +
                                   (1.0 - ad) * (double)eye->f.dx[a]);
        }
        double fc = fmin_hz + beta * fabs((double)eye->f.dx[a]);
        if (!(fc > 0.01)) fc = 0.01;    /* old fmax(..., 0.01f) floor */
        double fl = gxr_gaze_alpha(fc, dt);
        eye->f.s[a] = (float)(fl * (double)raw[a] +
                              (1.0 - fl) * (double)eye->f.s[a]);
    }
    eye->f.t = t_s;
    eye->f.resync = 0;
    eye->f.prev_valid = 1;
    memcpy(eye->f.raw_prev, raw, sizeof(eye->f.raw_prev));
    memcpy(eye->out, eye->f.s, sizeof(eye->out));
    eye->have_out = 1;
    eye->held = 0;
    gxr_gaze_hist_push(eye, t_s);
    return 1;
}

/* v1.4.0 entry point: no rollback, no settle. Kept for the existing tests. */
static inline int gxr_gaze_eye_sample(gxr_gaze_eye *eye,
                                      const float raw[GXR_GAZE_AXES],
                                      double t_s, int trusted,
                                      double nominal_dt_s,
                                      double fmin_hz, double dcut_hz,
                                      double beta) {
    return gxr_gaze_eye_sample_ex(eye, raw, t_s, trusted, nominal_dt_s,
                                  fmin_hz, dcut_hz, beta, 0.0, 0.0);
}

/* Is either eye inside a blink/squint glitch window? glitch_ms[e] is the last
 * time (relay ms clock) that eye was untrusted, in the narrowed-lid band, or
 * held; 0 = never. The vergence limit below is applied ONLY inside this
 * window, so a deliberate cross-eye with open eyes is never limited. */
static inline int gxr_gaze_glitch_window(long long now_ms,
                                         const long long glitch_ms[2],
                                         long long window_ms) {
    if (window_ms < 0) window_ms = 0;
    for (int e = 0; e < 2; e++) {
        if (glitch_ms[e] <= 0) continue;
        long long age = now_ms - glitch_ms[e];
        if (age >= 0 && age <= window_ms) return 1;
    }
    return 0;
}

/* Left/right vergence limit, on yaw angles in radians (+ = look right).
 * yaw_l - yaw_r > 0 is convergence (crossing). Around blinks and squints a
 * per-eye DNN glitch shows up as one eye swinging across the other. The caller
 * applies this only inside gxr_gaze_glitch_window(); with open eyes the pair is
 * passed through untouched, including a deliberate cross-eye. When the pair is
 * outside [-div_max, conv_max] both eyes are moved by half the excess, which
 * keeps the shared gaze direction. A limit <= 0 (or non-finite) disables that
 * side. Returns 1 if it clamped. */
static inline int gxr_gaze_verg_clamp(float *yaw_l, float *yaw_r,
                                      float conv_max, float div_max) {
    if (!isfinite(*yaw_l) || !isfinite(*yaw_r)) return 0;
    float v = *yaw_l - *yaw_r, excess = 0.0f;
    if (isfinite(conv_max) && conv_max > 0.0f && v > conv_max)
        excess = v - conv_max;
    else if (isfinite(div_max) && div_max > 0.0f && v < -div_max)
        excess = v + div_max;
    if (excess == 0.0f) return 0;
    *yaw_l -= 0.5f * excess;
    *yaw_r += 0.5f * excess;
    return 1;
}

/* Wink-shape gate with modest hysteresis. gap is signed for one eye
 * (closed_this - closed_other); enter_gap <= 0 disables the gate, preserving
 * --wink-gap 0. The exit threshold is normally 20% below the entry threshold.
 * A bilateral blink or symmetric squint has both gaps near zero and never
 * enters. */
static inline int gxr_gaze_wink_update(gxr_gaze_wink_gate *gate, float gap,
                                       float enter_gap, float exit_gap) {
    if (!isfinite(gap) || !isfinite(enter_gap) || !(enter_gap > 0.0f)) {
        gate->active = 0;
        return 0;
    }
    if (!isfinite(exit_gap) || exit_gap <= 0.0f || exit_gap >= enter_gap)
        exit_gap = enter_gap * 0.8f;
    if (!gate->active) {
        if (gap > enter_gap) gate->active = 1;
    } else if (gap < exit_gap) {
        gate->active = 0;
    }
    return gate->active;
}

/* Linear eyelid fold animation, with no invented elapsed time. The caller
 * resets boost on a missing face/long gap; the first step after such a gap is
 * zero rather than the old 100 ms shortcut (half a 200 ms wink). */
static inline float gxr_gaze_wink_boost(float boost, int active,
                                       double dt_ms, double ramp_ms) {
    if (!isfinite(boost) || boost < 0.0f) boost = 0.0f;
    if (boost > 1.0f) boost = 1.0f;
    if (!isfinite(dt_ms) || dt_ms <= 0.0 || dt_ms > 500.0) return boost;
    if (!isfinite(ramp_ms) || ramp_ms < 1.0) ramp_ms = 1.0;
    double step = dt_ms / ramp_ms;
    return active ? (float)fmin((double)boost + step, 1.0)
                  : (float)fmax((double)boost - 2.0 * step, 0.0);
}

/* Gaze distrust from the RAW wink shape, before the 200 ms lid-fold ramp has
 * caught up. Kept inside the same soft-lid/pitch-guard bounds as the existing
 * heuristics so a look-down (where the face model collapses openness) cannot
 * turn a small one-eye difference into a freeze. */
static inline int gxr_gaze_wink_untrust(int wink_active, float open,
                                        float pitch_deg, float soft_open,
                                        float pitch_guard) {
    if (!wink_active) return 0;
    if (!isfinite(open) || !isfinite(pitch_deg) ||
        !isfinite(soft_open) || !isfinite(pitch_guard))
        return 0;
    return open < soft_open && pitch_deg > pitch_guard;
}

#endif /* GXR_GAZE_STATE_H */
