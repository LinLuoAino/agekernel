#ifndef DFM_TYPES_H
#define DFM_TYPES_H

#include <stddef.h>
#include <stdint.h>

#define DFM_MAX_ACTORS 64U
#define DFM_MAX_DRAW_COMMANDS 768U
#define DFM_MAX_TOUCH_STEPS 48U

struct dfm_vec3 {
    float x;
    float y;
    float z;
};

struct dfm_rotator {
    float pitch;
    float yaw;
    float roll;
};

struct dfm_view {
    struct dfm_vec3 location;
    struct dfm_rotator rotation;
    float fov;
    float aspect;
    int32_t screen_w;
    int32_t screen_h;
};

struct dfm_actor {
    uint64_t address;
    struct dfm_vec3 position;
    float health;
    float max_health;
    float distance;
    int32_t team;
    int32_t hero;
    uint8_t is_ai;
    uint8_t is_dead;
    uint8_t is_teammate;
    uint8_t valid;
};

struct dfm_scan_result {
    uint32_t actors;
    uint32_t levels;
    uint32_t rejected;
    uint64_t world;
    uint64_t persistent_level;
    uint64_t controller;
};

#endif
