#ifndef DFM_TOUCH_H
#define DFM_TOUCH_H

#include "dfm_types.h"

struct dfm_touch_step {
    int32_t x;
    int32_t y;
    uint32_t action;
    uint32_t pressure_q16;
    uint32_t size_q16;
    uint32_t major_q16;
    uint32_t minor_q16;
    uint64_t delay_ns;
};

struct dfm_touch_plan {
    uint32_t count;
    uint32_t reserved;
    struct dfm_touch_step steps[DFM_MAX_TOUCH_STEPS];
};

/*
 * Build a humanised swipe plan: random start jitter, smooth but always
 * changing pressure/size/major/minor, small interpolated MOVE steps and
 * jittered inter-event timing.  Returns 0 on success.
 */
int dfm_touch_plan_swipe(struct dfm_touch_plan *plan,
                         float from_x, float from_y, float delta_x,
                         float delta_y, int32_t screen_w, int32_t screen_h,
                         uint64_t seed);

/* Validate a plan against the thresholds used by the mrpcs touch rules
 * (step threshold, event ordering, non-constant pressure/size). */
int dfm_touch_plan_validate(const struct dfm_touch_plan *plan,
                            int32_t screen_w, int32_t screen_h);

/* Deterministic touch plan for the self-test (no dependency on game state). */
int dfm_touch_plan_selftest(uint64_t seed);

#endif
