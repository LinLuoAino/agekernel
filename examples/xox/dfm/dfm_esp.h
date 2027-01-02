#ifndef DFM_ESP_H
#define DFM_ESP_H

#include "dfm_types.h"

enum dfm_draw_kind {
    DFM_DRAW_RECT = 1,
    DFM_DRAW_FILL = 2,
    DFM_DRAW_LINE = 3,
};

struct dfm_draw_cmd {
    uint32_t kind;
    uint32_t color;          /* 0xAARRGGBB */
    int32_t x0;
    int32_t y0;
    int32_t x1;
    int32_t y1;
};

struct dfm_draw_list {
    uint32_t count;
    uint32_t overflow;
    struct dfm_draw_cmd commands[DFM_MAX_DRAW_COMMANDS];
};

void dfm_esp_reset(struct dfm_draw_list *list);
void dfm_esp_build(struct dfm_draw_list *list, const struct dfm_actor *actors,
                   uint32_t actor_count, const struct dfm_view *view,
                   int32_t local_team, float fov_limit);
void dfm_esp_rasterize(const struct dfm_draw_list *list, uint8_t *pixels,
                       uint32_t width, uint32_t height, uint32_t stride);

#endif
