#ifndef DFM_GAME_H
#define DFM_GAME_H

#include "dfm_types.h"

typedef int (*dfm_read_fn)(void *context, uint64_t address, void *buffer,
                           uint32_t size);

struct dfm_raw_view {
    float location[3];
    uint32_t pad0;
    float rotation[3];
    float fov;
    float desired_fov;
    float ortho_width;
    float ortho_near;
    float ortho_far;
    float aspect_ratio;
    uint8_t constrain_aspect;
    uint8_t pad1[3];
};

int dfm_game_read_view(dfm_read_fn read, void *context, uint64_t module_base,
                       int32_t screen_w, int32_t screen_h,
                       struct dfm_view *view);
int dfm_game_scan(dfm_read_fn read, void *context, uint64_t module_base,
                  const struct dfm_view *view, struct dfm_actor *actors,
                  uint32_t capacity, struct dfm_scan_result *result);

#endif
