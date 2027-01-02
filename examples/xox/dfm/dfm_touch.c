#include "dfm_touch.h"
#include "dfm_math.h"

static uint64_t dfm_touch_next(uint64_t *state)
{
    uint64_t value = *state;

    value ^= value >> 12;
    value ^= value << 25;
    value ^= value >> 27;
    *state = value;
    return value * 2685821657736338717ULL;
}

/* Uniform in [0, 1). */
static float dfm_touch_unit(uint64_t *state)
{
    return (float)(dfm_touch_next(state) >> 40) * (1.0f / 16777216.0f);
}

static float dfm_touch_range(uint64_t *state, float minimum, float maximum)
{
    return minimum + (maximum - minimum) * dfm_touch_unit(state);
}

static uint32_t dfm_q16(float value)
{
    if (value <= 0.0f)
        return 0U;
    if (value >= 1.0f)
        return 65535U;
    return (uint32_t)(value * 65535.0f + 0.5f);
}

static float dfm_from_q16(uint32_t value)
{
    return (float)value * (1.0f / 65535.0f);
}

static uint32_t dfm_touch_vary_q16(uint64_t *state, uint32_t previous,
                                   float minimum, float maximum,
                                   float variation)
{
    float value = dfm_from_q16(previous) +
                  dfm_touch_range(state, -variation, variation);
    uint32_t next;

    if (value < minimum)
        value = minimum;
    if (value > maximum)
        value = maximum;
    next = dfm_q16(value);
    if (next == previous) {
        if (next < dfm_q16(maximum))
            ++next;
        else if (next > dfm_q16(minimum))
            --next;
    }
    return next;
}

static int32_t dfm_round_to_i32(float value)
{
    return value >= 0.0f ? (int32_t)(value + 0.5f) : (int32_t)(value - 0.5f);
}

int dfm_touch_plan_swipe(struct dfm_touch_plan *plan,
                         float from_x, float from_y, float delta_x,
                         float delta_y, int32_t screen_w, int32_t screen_h,
                         uint64_t seed)
{
    uint64_t state;
    float short_side;
    float distance;
    float max_step;
    float jitter;
    float start_x, start_y, end_x, end_y;
    float duration_ms;
    float pressure, size, major, minor;
    uint32_t steps, index;
    uint32_t last_x, last_y;
    float span_x, span_y;

    if (!plan || screen_w < 16 || screen_h < 16)
        return -1;
    if (!dfm_isfinite(delta_x) || !dfm_isfinite(delta_y))
        return -1;
    state = seed ? seed : 0x9e3779b97f4a7c15ULL;

    short_side = (float)(screen_w < screen_h ? screen_w : screen_h);
    distance = dfm_sqrtf(delta_x * delta_x + delta_y * delta_y);
    max_step = short_side * 0.012f;          /* 1.2% < 1.5% rule */
    if (max_step < 1.0f)
        max_step = 1.0f;
    steps = (uint32_t)((distance + max_step - 0.001f) / max_step);
    if (steps < 6U)
        steps = 6U;                           /* >= 5 MOVE events */
    if (steps > DFM_MAX_TOUCH_STEPS - 2U)
        steps = DFM_MAX_TOUCH_STEPS - 2U;

    /* Start/end jitter avoids the "identical start point" hash bucket. */
    jitter = dfm_touch_range(&state, 1.0f, 3.0f);
    start_x = dfm_clampf(from_x + dfm_touch_range(&state, -jitter, jitter),
                         2.0f, (float)screen_w - 3.0f);
    start_y = dfm_clampf(from_y + dfm_touch_range(&state, -jitter, jitter),
                         2.0f, (float)screen_h - 3.0f);
    end_x = dfm_clampf(start_x + delta_x +
                           dfm_touch_range(&state, -jitter, jitter),
                       2.0f, (float)screen_w - 3.0f);
    end_y = dfm_clampf(start_y + delta_y +
                           dfm_touch_range(&state, -jitter, jitter),
                       2.0f, (float)screen_h - 3.0f);

    duration_ms = 260.0f + distance * 0.35f +
                  dfm_touch_range(&state, 0.0f, 140.0f);
    if (duration_ms < 180.0f)
        duration_ms = 180.0f;
    if (duration_ms > 2000.0f)
        duration_ms = 2000.0f;

    pressure = dfm_touch_range(&state, 0.30f, 0.46f);
    size = dfm_touch_range(&state, 0.20f, 0.30f);
    major = dfm_touch_range(&state, 0.16f, 0.26f);
    minor = dfm_touch_range(&state, 0.08f, 0.14f);

    plan->count = 0U;
    plan->steps[plan->count].x = dfm_round_to_i32(start_x);
    plan->steps[plan->count].y = dfm_round_to_i32(start_y);
    plan->steps[plan->count].action = 0U;     /* DOWN */
    plan->steps[plan->count].pressure_q16 = dfm_q16(pressure);
    plan->steps[plan->count].size_q16 = dfm_q16(size);
    plan->steps[plan->count].major_q16 = dfm_q16(major);
    plan->steps[plan->count].minor_q16 = dfm_q16(minor);
    plan->steps[plan->count].delay_ns = 0U;
    ++plan->count;

    span_x = end_x - start_x;
    span_y = end_y - start_y;
    last_x = (uint32_t)plan->steps[0].x;
    last_y = (uint32_t)plan->steps[0].y;
    for (index = 0; index < steps; ++index) {
        float t = (float)(index + 1U) / (float)steps;
        float wobble_x = dfm_touch_range(&state, -0.6f, 0.6f);
        float wobble_y = dfm_touch_range(&state, -0.6f, 0.6f);
        float x = dfm_clampf(start_x + span_x * t + wobble_x, 2.0f,
                             (float)screen_w - 3.0f);
        float y = dfm_clampf(start_y + span_y * t + wobble_y, 2.0f,
                             (float)screen_h - 3.0f);
        int32_t ix = dfm_round_to_i32(x);
        int32_t iy = dfm_round_to_i32(y);
        uint32_t ddx = (uint32_t)(ix < 0 ? 0 : ix);
        uint32_t ddy = (uint32_t)(iy < 0 ? 0 : iy);
        float interval_ms;

        if (plan->count >= DFM_MAX_TOUCH_STEPS)
            break;
        pressure = dfm_from_q16(dfm_touch_vary_q16(
            &state, dfm_q16(pressure), 0.12f, 0.72f, 0.012f));
        size = dfm_from_q16(dfm_touch_vary_q16(
            &state, dfm_q16(size), 0.08f, 0.45f, 0.010f));
        major = dfm_from_q16(dfm_touch_vary_q16(
            &state, dfm_q16(major), 0.06f, 0.40f, 0.010f));
        minor = dfm_from_q16(dfm_touch_vary_q16(
            &state, dfm_q16(minor), 0.04f, 0.24f, 0.008f));
        interval_ms = duration_ms / (float)(steps + 1U);
        interval_ms *= dfm_touch_range(&state, 0.80f, 1.20f);
        if (interval_ms < 5.0f)
            interval_ms = 5.0f;
        if (interval_ms > 45.0f)
            interval_ms = 45.0f;
        plan->steps[plan->count].x = ix;
        plan->steps[plan->count].y = iy;
        plan->steps[plan->count].action = 1U; /* MOVE */
        plan->steps[plan->count].pressure_q16 = dfm_q16(pressure);
        plan->steps[plan->count].size_q16 = dfm_q16(size);
        plan->steps[plan->count].major_q16 = dfm_q16(major);
        plan->steps[plan->count].minor_q16 = dfm_q16(minor);
        plan->steps[plan->count].delay_ns =
            (uint64_t)(interval_ms * 1000000.0f + 0.5f);
        ++plan->count;
        last_x = ddx;
        last_y = ddy;
    }
    (void)last_x;
    (void)last_y;

    if (plan->count < DFM_MAX_TOUCH_STEPS) {
        float up_interval = duration_ms / (float)(steps + 1U) *
                            dfm_touch_range(&state, 0.8f, 1.2f);
        if (up_interval < 5.0f)
            up_interval = 5.0f;
        plan->steps[plan->count].x = dfm_round_to_i32(end_x);
        plan->steps[plan->count].y = dfm_round_to_i32(end_y);
        plan->steps[plan->count].action = 2U; /* UP */
        plan->steps[plan->count].pressure_q16 =
            dfm_q16(dfm_touch_range(&state, 0.02f, 0.06f));
        plan->steps[plan->count].size_q16 =
            dfm_q16(dfm_touch_range(&state, 0.02f, 0.05f));
        plan->steps[plan->count].major_q16 =
            dfm_q16(dfm_touch_range(&state, 0.01f, 0.04f));
        plan->steps[plan->count].minor_q16 =
            dfm_q16(dfm_touch_range(&state, 0.01f, 0.03f));
        plan->steps[plan->count].delay_ns =
            (uint64_t)(up_interval * 1000000.0f + 0.5f);
        ++plan->count;
    }
    return 0;
}

int dfm_touch_plan_validate(const struct dfm_touch_plan *plan,
                            int32_t screen_w, int32_t screen_h)
{
    uint32_t index;
    float threshold;
    uint32_t moves = 0U;
    int pressure_changed = 0;
    int major_changed = 0;
    int32_t previous_x = 0;
    int32_t previous_y = 0;

    if (!plan || plan->count < 7U || plan->count > DFM_MAX_TOUCH_STEPS)
        return 0;
    if (plan->steps[0].action != 0U ||
        plan->steps[plan->count - 1U].action != 2U)
        return 0;
    threshold = (float)(screen_w < screen_h ? screen_w : screen_h) * 0.015f;
    for (index = 0; index < plan->count; ++index) {
        const struct dfm_touch_step *step = &plan->steps[index];
        float dx, dy;

        if (step->x < 0 || step->y < 0 || step->x >= screen_w ||
            step->y >= screen_h)
            return 0;
        if (index && step->delay_ns == 0U)
            return 0;
        if (index) {
            dx = (float)(step->x - previous_x);
            dy = (float)(step->y - previous_y);
            if (dfm_sqrtf(dx * dx + dy * dy) > threshold)
                return 0;
        }
        if (step->action == 1U) {
            ++moves;
            if (index && plan->steps[index - 1U].action == 1U) {
                if (step->pressure_q16 !=
                    plan->steps[index - 1U].pressure_q16)
                    pressure_changed = 1;
                if (step->major_q16 != plan->steps[index - 1U].major_q16)
                    major_changed = 1;
            }
        }
        previous_x = step->x;
        previous_y = step->y;
    }
    if (moves < 5U || !pressure_changed || !major_changed)
        return 0;
    return 1;
}

int dfm_touch_plan_selftest(uint64_t seed)
{
    struct dfm_touch_plan plan;

    if (dfm_touch_plan_swipe(&plan, 640.0f, 360.0f, 120.0f, -40.0f,
                             1280, 720, seed) != 0)
        return 0;
    return dfm_touch_plan_validate(&plan, 1280, 720);
}
