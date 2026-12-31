#include "dfm_aim.h"
#include "dfm_math.h"

void dfm_aim_select(const struct dfm_actor *actors, uint32_t actor_count,
                    const struct dfm_view *view, int32_t local_team,
                    float fov_limit, float max_distance,
                    struct dfm_aim_target *out)
{
    uint32_t index;
    float best_score = 1.0e30f;
    float half_w, half_h, tan_half_fov;

    if (!out)
        return;
    out->valid = 0U;
    out->index = 0U;
    if (!actors || !view || view->screen_w <= 1 || view->screen_h <= 1)
        return;
    half_w = (float)view->screen_w * 0.5f;
    half_h = (float)view->screen_h * 0.5f;
    tan_half_fov = dfm_tanf(view->fov * (3.14159265f / 360.0f));
    if (!(tan_half_fov > 0.0001f))
        return;
    for (index = 0; index < actor_count; ++index) {
        const struct dfm_actor *actor = &actors[index];
        struct dfm_vec3 aim_point;
        float sx, sy, depth, dx, dy, score, angle;

        if (!actor->valid || actor->is_dead)
            continue;
        if (actor->is_teammate || actor->is_ai)
            continue;
        if (local_team >= 0 && actor->team == local_team)
            continue;
        if (max_distance > 0.0f && actor->distance > max_distance)
            continue;
        aim_point = actor->position;
        aim_point.z += DFM_AIM_CHEST_HEIGHT;
        if (!dfm_world_to_screen(view, aim_point, &sx, &sy, &depth))
            continue;
        dx = sx - half_w;
        dy = sy - half_h;
        angle = dfm_atan2f(dfm_fabsf(dx), half_w / tan_half_fov) *
                (180.0f / 3.14159265f);
        if (fov_limit > 0.0f && angle > fov_limit)
            continue;
        score = dx * dx + dy * dy;
        if (score < best_score) {
            best_score = score;
            out->valid = 1U;
            out->index = index;
            out->screen_x = sx;
            out->screen_y = sy;
            out->world_distance = actor->distance;
            out->fov_angle = angle;
        }
    }
}

void dfm_aim_compute(const struct dfm_actor *target,
                     const struct dfm_view *view, float touch_scale,
                     float max_yaw_step, float max_pitch_step,
                     struct dfm_aim_delta *out)
{
    struct dfm_vec3 aim_point;
    float dx, dy, dz, horizontal, target_yaw, target_pitch;
    float yaw_delta, pitch_delta, px_per_degree_x, px_per_degree_y;

    if (!out)
        return;
    out->yaw_degrees = 0.0f;
    out->pitch_degrees = 0.0f;
    out->touch_dx = 0.0f;
    out->touch_dy = 0.0f;
    if (!target || !view)
        return;
    aim_point = target->position;
    aim_point.z += DFM_AIM_CHEST_HEIGHT;
    dx = aim_point.x - view->location.x;
    dy = aim_point.y - view->location.y;
    dz = aim_point.z - view->location.z;
    horizontal = dfm_sqrtf(dx * dx + dy * dy);
    if (!(horizontal > 0.001f))
        return;
    target_yaw = dfm_atan2f(dy, dx) * (180.0f / 3.14159265f);
    target_pitch = dfm_atan2f(dz, horizontal) * (180.0f / 3.14159265f);
    yaw_delta = dfm_wrap_degrees(target_yaw - view->rotation.yaw);
    pitch_delta = dfm_wrap_degrees(target_pitch - view->rotation.pitch);
    if (max_yaw_step > 0.0f)
        yaw_delta = dfm_clampf(yaw_delta, -max_yaw_step, max_yaw_step);
    if (max_pitch_step > 0.0f)
        pitch_delta = dfm_clampf(pitch_delta, -max_pitch_step, max_pitch_step);
    out->yaw_degrees = yaw_delta;
    out->pitch_degrees = pitch_delta;
    if (touch_scale <= 0.0f)
        touch_scale = 1.0f;
    px_per_degree_x = (float)view->screen_w / view->fov;
    px_per_degree_y = (float)view->screen_h / view->fov;
    out->touch_dx = yaw_delta * px_per_degree_x * touch_scale;
    out->touch_dy = -pitch_delta * px_per_degree_y * touch_scale;
}
