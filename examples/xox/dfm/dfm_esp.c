#include "dfm_esp.h"
#include "dfm_math.h"

static void dfm_draw_push(struct dfm_draw_list *list, uint32_t kind,
                          uint32_t color, int32_t x0, int32_t y0,
                          int32_t x1, int32_t y1)
{
    struct dfm_draw_cmd *cmd;

    if (list->count >= DFM_MAX_DRAW_COMMANDS) {
        ++list->overflow;
        return;
    }
    cmd = &list->commands[list->count++];
    cmd->kind = kind;
    cmd->color = color;
    cmd->x0 = x0;
    cmd->y0 = y0;
    cmd->x1 = x1;
    cmd->y1 = y1;
}

void dfm_esp_reset(struct dfm_draw_list *list)
{
    if (!list)
        return;
    list->count = 0U;
    list->overflow = 0U;
}

void dfm_esp_build(struct dfm_draw_list *list, const struct dfm_actor *actors,
                   uint32_t actor_count, const struct dfm_view *view,
                   int32_t local_team, float fov_limit)
{
    uint32_t index;

    if (!list || !actors || !view)
        return;
    dfm_esp_reset(list);
    for (index = 0; index < actor_count; ++index) {
        const struct dfm_actor *actor = &actors[index];
        struct dfm_vec3 head;
        float foot_x, foot_y, head_x, head_y, foot_depth, head_depth;
        float center_x, center_y, half_w, box_top, box_bottom, box_height;
        float screen_center_x, screen_center_y;
        uint32_t color;
        int32_t x0, y0, x1, y1;
        int32_t health_x0, health_y0, health_x1, health_y1;
        float health;

        if (!actor->valid || actor->is_dead || actor->is_teammate)
            continue;
        if (local_team >= 0 && actor->team == local_team)
            continue;
        head = actor->position;
        head.z += 180.0f;
        if (!dfm_world_to_screen(view, actor->position, &foot_x, &foot_y,
                                 &foot_depth))
            continue;
        if (!dfm_world_to_screen(view, head, &head_x, &head_y, &head_depth))
            continue;
        if (foot_depth <= 1.0f || head_depth <= 1.0f)
            continue;
        box_bottom = foot_y;
        box_top = head_y;
        if (box_bottom < box_top) {
            float swap = box_bottom;
            box_bottom = box_top;
            box_top = swap;
        }
        box_height = box_bottom - box_top;
        if (box_height < 3.0f)
            continue;
        half_w = box_height * 0.225f;
        center_x = (foot_x + head_x) * 0.5f;
        center_y = (box_top + box_bottom) * 0.5f;
        if (center_x < -half_w || center_x > (float)view->screen_w + half_w ||
            center_y < -box_height ||
            center_y > (float)view->screen_h + box_height)
            continue;
        {
            float dx = center_x - (float)view->screen_w * 0.5f;
            float dy = center_y - (float)view->screen_h * 0.5f;
            float half_angle = (float)view->screen_w * 0.5f /
                               dfm_tanf(view->fov * (3.14159265f / 360.0f));
            float angle = dfm_atan2f(dfm_fabsf(dx), half_angle) *
                          (180.0f / 3.14159265f);
            if (fov_limit > 0.0f && angle > fov_limit)
                continue;
            (void)dy;
        }
        if (actor->is_ai)
            color = 0xFFFFC040U;
        else
            color = 0xFFFF4040U;
        x0 = (int32_t)(center_x - half_w);
        x1 = (int32_t)(center_x + half_w);
        y0 = (int32_t)box_top;
        y1 = (int32_t)box_bottom;
        dfm_draw_push(list, DFM_DRAW_RECT, color, x0, y0, x1, y1);
        /* small head tick */
        dfm_draw_push(list, DFM_DRAW_LINE, color,
                      (int32_t)center_x - 4, y0, (int32_t)center_x + 4, y0);
        health = actor->health;
        if (health < 0.0f)
            health = 0.0f;
        if (health > actor->max_health)
            health = actor->max_health;
        if (actor->max_health > 0.0f) {
            float ratio = health / actor->max_health;
            int32_t bar_h = (int32_t)(box_height * ratio);
            health_x0 = x0 - 5;
            health_x1 = x0 - 2;
            health_y0 = y1 - bar_h;
            health_y1 = y1;
            dfm_draw_push(list, DFM_DRAW_FILL, 0xFF40FF40U,
                          health_x0, health_y0, health_x1, health_y1);
        }
        screen_center_x = (float)view->screen_w * 0.5f;
        screen_center_y = (float)view->screen_h * 0.5f;
        dfm_draw_push(list, DFM_DRAW_LINE, color,
                      (int32_t)screen_center_x, (int32_t)screen_center_y,
                      (int32_t)center_x, y0);
    }
}

static void dfm_blend_pixel(uint8_t *pixels, uint32_t width, uint32_t height,
                            uint32_t stride, int32_t x, int32_t y,
                            uint32_t argb)
{
    uint8_t *pixel;
    uint32_t alpha;

    if (x < 0 || y < 0 || (uint32_t)x >= width || (uint32_t)y >= height ||
        !pixels)
        return;
    pixel = pixels + (uint32_t)y * stride + (uint32_t)x * 4U;
    alpha = (argb >> 24) & 0xffU;
    if (alpha == 0U) {
        pixel[0] = (uint8_t)(argb & 0xffU);
        pixel[1] = (uint8_t)((argb >> 8) & 0xffU);
        pixel[2] = (uint8_t)((argb >> 16) & 0xffU);
        pixel[3] = 0U;
        return;
    }
    if (alpha == 255U) {
        pixel[0] = (uint8_t)(argb & 0xffU);
        pixel[1] = (uint8_t)((argb >> 8) & 0xffU);
        pixel[2] = (uint8_t)((argb >> 16) & 0xffU);
        pixel[3] = 255U;
        return;
    }
    /* Straight-alpha blend into a premultiplied destination. */
    {
        uint32_t inv = 255U - alpha;
        uint32_t dst_b = pixel[0];
        uint32_t dst_g = pixel[1];
        uint32_t dst_r = pixel[2];
        uint32_t dst_a = pixel[3];
        uint32_t src_b = argb & 0xffU;
        uint32_t src_g = (argb >> 8) & 0xffU;
        uint32_t src_r = (argb >> 16) & 0xffU;
        uint32_t out_a = alpha + (dst_a * inv) / 255U;
        uint32_t out_r;
        uint32_t out_g;
        uint32_t out_b;

        if (!out_a)
            out_a = 1U;
        out_r = (src_r * alpha * 255U + dst_r * inv * dst_a) /
                (out_a * 255U);
        out_g = (src_g * alpha * 255U + dst_g * inv * dst_a) /
                (out_a * 255U);
        out_b = (src_b * alpha * 255U + dst_b * inv * dst_a) /
                (out_a * 255U);
        pixel[0] = (uint8_t)(out_b > 255U ? 255U : out_b);
        pixel[1] = (uint8_t)(out_g > 255U ? 255U : out_g);
        pixel[2] = (uint8_t)(out_r > 255U ? 255U : out_r);
        pixel[3] = (uint8_t)(out_a > 255U ? 255U : out_a);
    }
}

static void dfm_draw_line(uint8_t *pixels, uint32_t width, uint32_t height,
                          uint32_t stride, int32_t x0, int32_t y0,
                          int32_t x1, int32_t y1, uint32_t color)
{
    int32_t dx = x1 - x0;
    int32_t dy = y1 - y0;
    int32_t sx = dx < 0 ? -1 : 1;
    int32_t sy = dy < 0 ? -1 : 1;
    int32_t ax = dx < 0 ? -dx : dx;
    int32_t ay = dy < 0 ? -dy : dy;
    int32_t err = ax - ay;
    uint32_t guard = 0U;

    if (ax > 4096 || ay > 4096)
        return;
    ax = dx < 0 ? -dx : dx;
    ay = dy < 0 ? -dy : dy;
    for (;;) {
        dfm_blend_pixel(pixels, width, height, stride, x0, y0, color);
        if (x0 == x1 && y0 == y1)
            break;
        if (++guard > 8192U)
            break;
        if (2 * err >= -ay) {
            err -= ay;
            x0 += sx;
        }
        if (2 * err <= ax) {
            err += ax;
            y0 += sy;
        }
    }
}

static void dfm_draw_rect(uint8_t *pixels, uint32_t width, uint32_t height,
                          uint32_t stride, int32_t x0, int32_t y0,
                          int32_t x1, int32_t y1, uint32_t color)
{
    dfm_draw_line(pixels, width, height, stride, x0, y0, x1, y0, color);
    dfm_draw_line(pixels, width, height, stride, x1, y0, x1, y1, color);
    dfm_draw_line(pixels, width, height, stride, x1, y1, x0, y1, color);
    dfm_draw_line(pixels, width, height, stride, x0, y1, x0, y0, color);
}

static void dfm_draw_fill(uint8_t *pixels, uint32_t width, uint32_t height,
                          uint32_t stride, int32_t x0, int32_t y0,
                          int32_t x1, int32_t y1, uint32_t color)
{
    int32_t y;

    if (x0 > x1) {
        int32_t tmp = x0;
        x0 = x1;
        x1 = tmp;
    }
    if (y0 > y1) {
        int32_t tmp = y0;
        y0 = y1;
        y1 = tmp;
    }
    for (y = y0; y <= y1; ++y) {
        int32_t x;

        for (x = x0; x <= x1; ++x)
            dfm_blend_pixel(pixels, width, height, stride, x, y, color);
    }
}

void dfm_esp_rasterize(const struct dfm_draw_list *list, uint8_t *pixels,
                       uint32_t width, uint32_t height, uint32_t stride)
{
    uint32_t index;

    if (!list || !pixels || !width || !height || stride < width * 4U)
        return;
    for (index = 0; index < list->count; ++index) {
        const struct dfm_draw_cmd *cmd = &list->commands[index];

        switch (cmd->kind) {
        case DFM_DRAW_RECT:
            dfm_draw_rect(pixels, width, height, stride, cmd->x0, cmd->y0,
                          cmd->x1, cmd->y1, cmd->color);
            break;
        case DFM_DRAW_FILL:
            dfm_draw_fill(pixels, width, height, stride, cmd->x0, cmd->y0,
                          cmd->x1, cmd->y1, cmd->color);
            break;
        case DFM_DRAW_LINE:
            dfm_draw_line(pixels, width, height, stride, cmd->x0, cmd->y0,
                          cmd->x1, cmd->y1, cmd->color);
            break;
        default:
            break;
        }
    }
}
