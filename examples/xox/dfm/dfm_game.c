#include "dfm_game.h"
#include "dfm_offsets.h"
#include "dfm_math.h"

static int dfm_valid_pointer(uint64_t pointer)
{
    return pointer > 0x10000000ULL && pointer < 0x10000000000ULL &&
           (pointer & 7ULL) == 0ULL;
}

static int dfm_read_pointer(dfm_read_fn read, void *context, uint64_t address,
                            uint64_t *out)
{
    return read(context, address, out, sizeof(*out)) ? 1 : 0;
}

int dfm_game_read_view(dfm_read_fn read, void *context, uint64_t module_base,
                       int32_t screen_w, int32_t screen_h,
                       struct dfm_view *view)
{
    uint64_t world = 0;
    uint64_t chain = 0;
    uint64_t controller = 0;
    uint64_t camera = 0;
    struct dfm_raw_view raw;

    if (!read || !view || !module_base || screen_w <= 1 || screen_h <= 1)
        return 0;
    if (!dfm_read_pointer(read, context, module_base + DFM_OFF_GWORLD, &world) ||
        !dfm_valid_pointer(world))
        return 0;
    if (!dfm_read_pointer(read, context,
                          world + DFM_OFF_UWORLD_LOCAL_PLAYERS, &chain) ||
        !dfm_valid_pointer(chain))
        return 0;
    if (!dfm_read_pointer(read, context, chain + DFM_OFF_LOCAL_PLAYER_1,
                          &chain) ||
        !dfm_valid_pointer(chain))
        return 0;
    if (!dfm_read_pointer(read, context, chain + DFM_OFF_LOCAL_PLAYER_2,
                          &chain) ||
        !dfm_valid_pointer(chain))
        return 0;
    if (!dfm_read_pointer(read, context, chain + DFM_OFF_LOCAL_PLAYER_3,
                          &chain) ||
        !dfm_valid_pointer(chain))
        return 0;
    controller = chain;
    if (!dfm_read_pointer(read, context,
                          controller + DFM_OFF_CONTROLLER_CAMERA, &camera) ||
        !dfm_valid_pointer(camera))
        return 0;
    if (!read(context, camera + DFM_OFF_VIEW_TARGET_POV, &raw, sizeof(raw))) {
        if (!read(context, camera + DFM_OFF_PRIVATE_CURRENT_POV, &raw,
                  sizeof(raw)))
            return 0;
    }
    if (!dfm_isfinite(raw.location[0]) || !dfm_isfinite(raw.location[1]) ||
        !dfm_isfinite(raw.location[2]) || !dfm_isfinite(raw.rotation[0]) ||
        !dfm_isfinite(raw.rotation[1]) || !dfm_isfinite(raw.rotation[2]) ||
        !(raw.fov > 1.0f) || !(raw.fov < 179.0f))
        return 0;
    view->location.x = raw.location[0];
    view->location.y = raw.location[1];
    view->location.z = raw.location[2];
    view->rotation.pitch = raw.rotation[0];
    view->rotation.yaw = raw.rotation[1];
    view->rotation.roll = raw.rotation[2];
    view->fov = raw.fov;
    view->aspect = raw.aspect_ratio;
    view->screen_w = screen_w;
    view->screen_h = screen_h;
    return 1;
}

static int dfm_read_actor(dfm_read_fn read, void *context, uint64_t actor,
                          const struct dfm_vec3 *camera_location,
                          struct dfm_actor *out)
{
    uint64_t root_component = 0;
    uint64_t team_pointer = 0;
    uint64_t player_state = 0;
    uint64_t health_chain1 = 0;
    uint64_t health_object = 0;
    float position[3];
    float health = 0.0f;
    int32_t team = -1;
    int32_t hero = 0;
    uint8_t ai = 0;
    uint8_t dead = 0;

    (void)player_state;
    if (!read(context, actor + DFM_OFF_OBJ_ROOT_COMP, &root_component,
              sizeof(root_component)) ||
        !dfm_valid_pointer(root_component))
        return 0;
    if (!read(context, root_component + DFM_OFF_ROOT_COMP_POS, position,
              sizeof(position)))
        return 0;
    if (!dfm_isfinite(position[0]) || !dfm_isfinite(position[1]) ||
        !dfm_isfinite(position[2]))
        return 0;
    if ((dfm_fabsf(position[0]) > 1000000.0f) ||
        (dfm_fabsf(position[1]) > 1000000.0f) ||
        (dfm_fabsf(position[2]) > 1000000.0f))
        return 0;
    (void)read(context, actor + DFM_OFF_OBJ_DEAD_FLAG, &dead, sizeof(dead));
    (void)read(context, actor + DFM_OFF_OBJ_AI_FLAG, &ai, sizeof(ai));
    (void)read(context, actor + DFM_OFF_OBJ_HERO_ID, &hero, sizeof(hero));
    if (read(context, actor + DFM_OFF_OBJ_TEAM_PTR, &team_pointer,
             sizeof(team_pointer)) &&
        dfm_valid_pointer(team_pointer))
        (void)read(context, team_pointer + DFM_OFF_TEAM_ID, &team,
                   sizeof(team));
    if (read(context, actor + DFM_OFF_OBJ_NAME_PTR, &player_state,
             sizeof(player_state)) &&
        dfm_valid_pointer(player_state) && team < 0)
        (void)read(context, player_state + DFM_OFF_PS_TEAM_ID, &team,
                   sizeof(team));
    if (!read(context, actor + DFM_OFF_OBJ_HEALTH_CHAIN1, &health_chain1,
              sizeof(health_chain1)) ||
        !dfm_valid_pointer(health_chain1))
        return 0;
    if (!read(context, health_chain1 + DFM_OFF_HEALTH_CHAIN2, &health_object,
              sizeof(health_object)) ||
        !dfm_valid_pointer(health_object))
        return 0;
    if (!read(context, health_object + DFM_OFF_HEALTH_CURRENT, &health,
              sizeof(health)))
        return 0;
    if (!dfm_isfinite(health) || health <= 0.0f || health > 2000.0f)
        return 0;
    (void)camera_location;
    out->address = actor;
    out->position.x = position[0];
    out->position.y = position[1];
    out->position.z = position[2];
    out->health = health;
    out->max_health = 100.0f;
    out->distance = 0.0f;
    out->team = team;
    out->hero = hero;
    out->is_ai = ai ? 1U : 0U;
    out->is_dead = dead ? 1U : 0U;
    out->is_teammate = 0U;
    out->valid = dead ? 0U : 1U;
    return 1;
}

typedef struct {
    uint64_t data;
    int32_t count;
    int32_t capacity;
} dfm_remote_array;

static int dfm_validate_array(const dfm_remote_array *array, int32_t limit)
{
    if (array->count < 0 || array->count > limit)
        return 0;
    if (array->capacity < array->count || array->capacity > limit * 4)
        return 0;
    if (array->count && !dfm_valid_pointer(array->data))
        return 0;
    return 1;
}

int dfm_game_scan(dfm_read_fn read, void *context, uint64_t module_base,
                  const struct dfm_view *view, struct dfm_actor *actors,
                  uint32_t capacity, struct dfm_scan_result *result)
{
    uint64_t world = 0;
    uint64_t persistent = 0;
    uint64_t levels[128];
    uint32_t level_count = 0U;
    uint32_t level_index;
    dfm_remote_array level_array;
    uint32_t output = 0U;

    if (!read || !actors || !capacity || !view || !module_base)
        return 0;
    if (result) {
        result->actors = 0U;
        result->levels = 0U;
        result->rejected = 0U;
        result->world = 0U;
        result->persistent_level = 0U;
        result->controller = 0U;
    }
    if (!dfm_read_pointer(read, context, module_base + DFM_OFF_GWORLD, &world) ||
        !dfm_valid_pointer(world))
        return -1;
    if (!dfm_read_pointer(read, context,
                          world + DFM_OFF_UWORLD_PERSISTENT_LEVEL,
                          &persistent) ||
        !dfm_valid_pointer(persistent))
        return -1;
    if (result) {
        result->world = world;
        result->persistent_level = persistent;
    }
    levels[level_count++] = persistent;
    if (read(context, world + DFM_OFF_UWORLD_LEVELS, &level_array,
             sizeof(level_array)) &&
        dfm_validate_array(&level_array, 128)) {
        uint32_t index;
        for (index = 0; index < (uint32_t)level_array.count &&
                        level_count < 128U; ++index) {
            uint64_t level = 0;
            if (!dfm_read_pointer(read, context,
                                  level_array.data + (uint64_t)index * 8ULL,
                                  &level) ||
                !dfm_valid_pointer(level))
                continue;
            levels[level_count++] = level;
        }
    }
    for (level_index = 0; level_index < level_count && output < capacity;
         ++level_index) {
        dfm_remote_array actor_array;
        uint32_t actor_index;

        if (!read(context, levels[level_index] + DFM_OFF_LEVEL_ACTORS,
                  &actor_array, sizeof(actor_array)) ||
            !dfm_validate_array(&actor_array, 8192)) {
            if (result)
                ++result->rejected;
            continue;
        }
        for (actor_index = 0;
             actor_index < (uint32_t)actor_array.count && output < capacity;
             ++actor_index) {
            uint64_t actor = 0;
            struct dfm_actor sample;
            struct dfm_vec3 camera_here = view->location;

            if (!dfm_read_pointer(
                    read, context,
                    actor_array.data + (uint64_t)actor_index * 8ULL,
                    &actor) ||
                !dfm_valid_pointer(actor))
                continue;
            if (!dfm_read_actor(read, context, actor, &camera_here, &sample)) {
                if (result)
                    ++result->rejected;
                continue;
            }
            sample.distance = dfm_distance3(&sample.position,
                                            &view->location) * 0.01f;
            actors[output++] = sample;
        }
    }
    if (result) {
        result->actors = output;
        result->levels = level_count;
    }
    return (int)output;
}
