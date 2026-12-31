#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dfm_aim.h"
#include "dfm_esp.h"
#include "dfm_game.h"
#include "dfm_math.h"
#include "dfm_offsets.h"
#include "dfm_touch.h"
#include "dfm_types.h"

static int failures;

#define CHECK(condition, message)                                          \
    do {                                                                   \
        if (!(condition)) {                                                \
            printf("FAIL: %s (%s:%d)\n", message, __FILE__, __LINE__);     \
            ++failures;                                                    \
        }                                                                  \
    } while (0)

static void test_touch_plans(void)
{
    static const int32_t sizes[][2] = {
        {1280, 720}, {2400, 1080}, {720, 720}, {1080, 2400},
    };
    uint32_t size_index;
    uint64_t seed;

    for (size_index = 0; size_index < 4; ++size_index) {
        for (seed = 1; seed < 200; ++seed) {
            struct dfm_touch_plan plan;
            float dx = (float)((int)(seed % 301) - 150);
            float dy = (float)((int)((seed * 7) % 201) - 100);
            int status = dfm_touch_plan_swipe(
                &plan, sizes[size_index][0] * 0.5f,
                sizes[size_index][1] * 0.5f, dx, dy, sizes[size_index][0],
                sizes[size_index][1], seed * 0x9e3779b97f4a7c15ULL);
            CHECK(status == 0, "touch plan generation");
            CHECK(dfm_touch_plan_validate(&plan, sizes[size_index][0],
                                          sizes[size_index][1]),
                  "touch plan validation");
        }
    }
    CHECK(dfm_touch_plan_selftest(12345) == 1, "touch self-test");
}

static void test_view_projection(void)
{
    struct dfm_view view;
    float sx, sy, depth;

    memset(&view, 0, sizeof(view));
    view.location = (struct dfm_vec3){0.0f, 0.0f, 0.0f};
    view.rotation = (struct dfm_rotator){0.0f, 0.0f, 0.0f};
    view.fov = 90.0f;
    view.aspect = 16.0f / 9.0f;
    view.screen_w = 1280;
    view.screen_h = 720;
    CHECK(dfm_world_to_screen(&view, (struct dfm_vec3){100, 0, 0}, &sx, &sy,
                              &depth),
          "center projection");
    CHECK(sx > 639.0f && sx < 641.0f && sy > 359.0f && sy < 361.0f,
          "center projection coordinates");
    CHECK(dfm_world_to_screen(&view, (struct dfm_vec3){100, 100, 0}, &sx,
                              &sy, &depth),
          "right projection");
    CHECK(sx > 800.0f, "right projection falls on right half");
    CHECK(!dfm_world_to_screen(&view, (struct dfm_vec3){-100, 0, 0}, &sx,
                               &sy, &depth),
          "behind camera is rejected");
}

static void test_aim_and_esp(void)
{
    struct dfm_view view;
    struct dfm_actor actors[3];
    struct dfm_aim_target target;
    struct dfm_aim_delta delta;
    struct dfm_draw_list list;

    memset(&view, 0, sizeof(view));
    view.location = (struct dfm_vec3){0.0f, 0.0f, 0.0f};
    view.fov = 90.0f;
    view.screen_w = 1280;
    view.screen_h = 720;

    memset(actors, 0, sizeof(actors));
    actors[0].valid = 1;
    actors[0].position = (struct dfm_vec3){500.0f, 12.0f, 0.0f};
    actors[0].health = 80.0f;
    actors[0].max_health = 100.0f;
    actors[0].team = 2;
    actors[0].distance = 5.0f;
    actors[1].valid = 1;
    actors[1].position = (struct dfm_vec3){500.0f, 90.0f, 0.0f};
    actors[1].health = 90.0f;
    actors[1].max_health = 100.0f;
    actors[1].team = 2;
    actors[1].distance = 5.1f;
    actors[2].valid = 1;
    actors[2].position = (struct dfm_vec3){600.0f, 10.0f, 0.0f};
    actors[2].health = 100.0f;
    actors[2].max_health = 100.0f;
    actors[2].team = 1;
    actors[2].distance = 6.0f;

    dfm_aim_select(actors, 3, &view, 1, 30.0f, 200.0f, &target);
    CHECK(target.valid && target.index == 0, "aim selects nearest to center");
    dfm_aim_compute(&actors[0], &view, 1.0f, 5.0f, 5.0f, &delta);
    CHECK(delta.yaw_degrees > 0.0f && delta.yaw_degrees < 1.6f,
          "yaw delta is small and positive");
    CHECK(delta.pitch_degrees > 0.0f && delta.pitch_degrees < 20.0f,
          "pitch delta is upward");
    CHECK(delta.touch_dx > 0.0f, "touch dx points right");

    dfm_esp_build(&list, actors, 3, &view, 1, 30.0f);
    CHECK(list.count > 0, "ESP draw list is non-empty");
    CHECK(list.count < DFM_MAX_DRAW_COMMANDS, "ESP draw list does not overflow");
    (void)memcmp;
}

struct fake_region {
    uint64_t base;
    uint8_t *data;
    size_t size;
};

static struct fake_region fake_regions[24];
static unsigned fake_region_count;

static uint8_t *fake_alloc(uint64_t base, size_t size)
{
    uint8_t *data = calloc(1, size);

    if (!data)
        exit(2);
    fake_regions[fake_region_count].base = base;
    fake_regions[fake_region_count].data = data;
    fake_regions[fake_region_count].size = size;
    ++fake_region_count;
    return data;
}

static void fake_put(uint64_t base, size_t size, size_t offset,
                     const void *value, size_t value_size)
{
    unsigned index;

    (void)size;
    for (index = 0; index < fake_region_count; ++index) {
        if (fake_regions[index].base == base &&
            offset + value_size <= fake_regions[index].size) {
            memcpy(fake_regions[index].data + offset, value, value_size);
            return;
        }
    }
    fprintf(stderr, "missing fake region base=%llx off=%zu\n",
            (unsigned long long)base, offset);
    exit(2);
}

static int fake_read(void *context, uint64_t address, void *buffer,
                     uint32_t size)
{
    unsigned index;

    (void)context;
    for (index = 0; index < fake_region_count; ++index) {
        struct fake_region *region = &fake_regions[index];
        if (address >= region->base &&
            address + size <= region->base + region->size) {
            memcpy(buffer, region->data + (address - region->base), size);
            return 1;
        }
    }
    return 0;
}

static void test_game_scan(void)
{
    const uint64_t module_base = 0x10000000ULL;
    const uint64_t world = 0x20000000ULL;
    const uint64_t chain1 = 0x21000000ULL;
    const uint64_t chain2 = 0x21001000ULL;
    const uint64_t chain3 = 0x21002000ULL;
    const uint64_t controller = 0x21003000ULL;
    const uint64_t camera = 0x21004000ULL;
    const uint64_t persistent = 0x22000000ULL;
    const uint64_t actor_pointer_array = 0x22001000ULL;
    const uint64_t actor = 0x23000000ULL;
    const uint64_t root_component = 0x23100000ULL;
    const uint64_t team_object = 0x23200000ULL;
    const uint64_t health_chain = 0x23300000ULL;
    const uint64_t health_object = 0x23400000ULL;
    uint64_t pointer;
    int32_t integer;
    float value;
    struct dfm_view view;
    struct dfm_actor actors[4];
    struct dfm_scan_result result;
    struct dfm_raw_view raw;
    struct { uint64_t data; int32_t count; int32_t capacity; } array;

    fake_alloc(module_base + DFM_OFF_GWORLD, 8);
    fake_alloc(world, 0x200);
    fake_alloc(chain1, 0x100);
    fake_alloc(chain2, 0x100);
    fake_alloc(chain3, 0x100);
    fake_alloc(controller, 0x500);
    fake_alloc(camera, 0x2000);
    fake_alloc(persistent, 0x200);
    fake_alloc(actor_pointer_array, 0x100);
    fake_alloc(actor, 0x2000);
    fake_alloc(root_component, 0x300);
    fake_alloc(team_object, 0x200);
    fake_alloc(health_chain, 0x300);
    fake_alloc(health_object, 0x200);

    pointer = world;
    fake_put(module_base + DFM_OFF_GWORLD, 8, 0, &pointer, 8);
    pointer = chain1;
    fake_put(world, 0x200, DFM_OFF_UWORLD_LOCAL_PLAYERS, &pointer, 8);
    pointer = chain2;
    fake_put(chain1, 0x100, DFM_OFF_LOCAL_PLAYER_1, &pointer, 8);
    pointer = chain3;
    fake_put(chain2, 0x100, DFM_OFF_LOCAL_PLAYER_2, &pointer, 8);
    pointer = controller;
    fake_put(chain3, 0x100, DFM_OFF_LOCAL_PLAYER_3, &pointer, 8);
    pointer = camera;
    fake_put(controller, 0x500, DFM_OFF_CONTROLLER_CAMERA, &pointer, 8);

    memset(&raw, 0, sizeof(raw));
    raw.location[0] = 0.0f;
    raw.location[1] = 0.0f;
    raw.location[2] = 0.0f;
    raw.rotation[0] = 0.0f;
    raw.rotation[1] = 0.0f;
    raw.rotation[2] = 0.0f;
    raw.fov = 90.0f;
    raw.aspect_ratio = 16.0f / 9.0f;
    fake_put(camera, 0x2000, DFM_OFF_VIEW_TARGET_POV, &raw, sizeof(raw));

    pointer = persistent;
    fake_put(world, 0x200, DFM_OFF_UWORLD_PERSISTENT_LEVEL, &pointer, 8);
    memset(&array, 0, sizeof(array));
    array.data = actor_pointer_array;
    array.count = 1;
    array.capacity = 1;
    fake_put(persistent, 0x200, DFM_OFF_LEVEL_ACTORS, &array, sizeof(array));
    pointer = actor;
    fake_put(actor_pointer_array, 0x100, 0, &pointer, 8);

    pointer = root_component;
    fake_put(actor, 0x2000, DFM_OFF_OBJ_ROOT_COMP, &pointer, 8);
    value = 520.0f;
    fake_put(root_component, 0x300, DFM_OFF_ROOT_COMP_POS, &value, 4);
    value = 35.0f;
    fake_put(root_component, 0x300, DFM_OFF_ROOT_COMP_POS + 4, &value, 4);
    value = 0.0f;
    fake_put(root_component, 0x300, DFM_OFF_ROOT_COMP_POS + 8, &value, 4);
    pointer = team_object;
    fake_put(actor, 0x2000, DFM_OFF_OBJ_TEAM_PTR, &pointer, 8);
    integer = 2;
    fake_put(team_object, 0x200, DFM_OFF_TEAM_ID, &integer, 4);
    pointer = health_chain;
    fake_put(actor, 0x2000, DFM_OFF_OBJ_HEALTH_CHAIN1, &pointer, 8);
    pointer = health_object;
    fake_put(health_chain, 0x300, DFM_OFF_HEALTH_CHAIN2, &pointer, 8);
    value = 73.0f;
    fake_put(health_object, 0x200, DFM_OFF_HEALTH_CURRENT, &value, 4);
    integer = 0;
    fake_put(actor, 0x2000, DFM_OFF_OBJ_DEAD_FLAG, &integer, 1);
    integer = 0;
    fake_put(actor, 0x2000, DFM_OFF_OBJ_AI_FLAG, &integer, 1);

    CHECK(dfm_game_read_view(fake_read, 0, module_base, 1280, 720, &view),
          "fake view read");
    CHECK(view.fov == 90.0f, "fake view fov");
    memset(actors, 0, sizeof(actors));
    memset(&result, 0, sizeof(result));
    CHECK(dfm_game_scan(fake_read, 0, module_base, &view, actors, 4,
                        &result) == 1,
          "fake actor scan count");
    CHECK(actors[0].health == 73.0f && actors[0].team == 2 &&
          actors[0].position.x == 520.0f,
          "fake actor fields");
    CHECK(actors[0].distance > 4.9f && actors[0].distance < 5.5f,
          "fake actor distance");
}

int main(void)
{
    test_touch_plans();
    test_view_projection();
    test_aim_and_esp();
    test_game_scan();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("dfm xox host tests: OK\n");
    return 0;
}
