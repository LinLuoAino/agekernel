#ifndef DFM_AIM_H
#define DFM_AIM_H

#include "dfm_types.h"

#define DFM_AIM_CHEST_HEIGHT 110.0f
#define DFM_AIM_HEAD_HEIGHT 170.0f

struct dfm_aim_target {
    uint32_t valid;
    uint32_t index;
    float screen_x;
    float screen_y;
    float world_distance;
    float fov_angle;
};

struct dfm_aim_delta {
    float yaw_degrees;
    float pitch_degrees;
    float touch_dx;
    float touch_dy;
};

void dfm_aim_select(const struct dfm_actor *actors, uint32_t actor_count,
                    const struct dfm_view *view, int32_t local_team,
                    float fov_limit, float max_distance,
                    struct dfm_aim_target *out);

void dfm_aim_compute(const struct dfm_actor *target,
                     const struct dfm_view *view, float touch_scale,
                     float max_yaw_step, float max_pitch_step,
                     struct dfm_aim_delta *out);

#endif
