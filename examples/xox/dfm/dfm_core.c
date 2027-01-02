#include "dfm_core.h"
#include "age/ext_ops.h"
#include "age/interfaces.h"
#include "dfm_aim.h"
#include "dfm_esp.h"
#include "dfm_game.h"
#include "dfm_math.h"
#include "dfm_touch.h"

#define DFM_CONTROL_METHOD_SET_TARGET 1U
#define DFM_CONTROL_METHOD_SET_SCREEN 2U
#define DFM_CONTROL_METHOD_SET_SIM 3U
#define DFM_CONTROL_METHOD_SET_AIM 4U
#define DFM_CONTROL_METHOD_GET_STATUS 5U
#define DFM_NAME_MAX 15U

#ifndef DFM_TARGET_PID
#define DFM_TARGET_PID 0U
#endif
#ifndef DFM_MODULE_BASE
#define DFM_MODULE_BASE 0ULL
#endif
#ifndef DFM_LOCAL_TEAM
#define DFM_LOCAL_TEAM 1
#endif

struct dfm_set_target_request {
    uint32_t pid;
    uint32_t flags;
    uint64_t start_time;
    uint64_t module_base;
};

struct dfm_set_screen_request {
    int32_t width;
    int32_t height;
    int32_t orientation;
    int32_t reserved;
};

struct dfm_set_sim_request {
    uint32_t enable;
    uint32_t reserved;
};

struct dfm_set_aim_request {
    float fov_limit;
    float max_distance;
    float touch_scale;
    float max_yaw_step;
    float max_pitch_step;
    int32_t local_team;
    uint32_t enabled;
    uint32_t reserved;
};

struct dfm_status_response {
    uint32_t pid;
    uint32_t actor_count;
    uint32_t esp_frames;
    uint32_t aim_ticks;
    uint32_t touch_plans;
    uint32_t touch_events;
    uint32_t errors;
    uint32_t display_ready;
    uint32_t sim_enabled;
    uint32_t surface_frames;
    uint32_t gesture_active;
    uint32_t screen_width;
    uint32_t screen_height;
    uint32_t reserved;
};

struct dfm_read_cookie {
    age_object_handle_t snapshot;
    age_object_handle_t task;
};

struct dfm_state {
    const struct age_xox_runtime *runtime;
    age_module_id_t module_id;
    const struct age_memory_ops_v1 *memory;
    const struct age_process_ops_v1 *process;
    const struct age_ext_ops_v1 *ext;
    age_thread_id_t esp_thread;
    age_thread_id_t aim_thread;
    age_object_handle_t surface;
    uint8_t *surface_pixels;
    size_t surface_size;
    uint32_t surface_width;
    uint32_t surface_height;
    uint32_t surface_stride;
    uint32_t surface_format;
    int32_t screen_width;
    int32_t screen_height;
    uint32_t pid;
    uint64_t start_time;
    uint64_t module_base;
    uint32_t sim_enabled;
    int32_t local_team;
    float fov_limit;
    float max_distance;
    float touch_scale;
    float max_yaw_step;
    float max_pitch_step;
    uint32_t aim_enabled;
    struct dfm_view view;
    struct dfm_actor actors[DFM_MAX_ACTORS];
    uint32_t actor_count;
    struct dfm_draw_list draw;
    struct dfm_scan_result scan;
    uint64_t esp_frames;
    uint64_t aim_ticks;
    uint64_t touch_plans;
    uint64_t touch_events;
    uint64_t errors;
    uint64_t surface_frames;
    uint64_t gesture_until_ns;
    uint64_t touch_seed;
    uint32_t service_ready;
};

static struct dfm_state state;

static void dfm_zero(void *address, size_t size)
{
    uint8_t *bytes = address;

    while (size--)
        *bytes++ = 0;
}

static void dfm_copy(void *destination, const void *source, size_t size)
{
    uint8_t *output = destination;
    const uint8_t *input = source;

    while (size--)
        *output++ = *input++;
}

static uint64_t dfm_read_counter(void)
{
    uint64_t value = 0;
    uint64_t frequency = 0;

    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(value));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (!frequency)
        return 0;
    return value * 1000000000ULL / frequency;
}

static uint64_t dfm_now_ns(void)
{
    if (state.ext && state.ext->now_ns && state.runtime) {
        uint64_t value = state.ext->now_ns(state.runtime->context);

        if (value)
            return value;
    }
    return dfm_read_counter();
}

static void dfm_heartbeat(void)
{
    if (state.runtime && state.runtime->heartbeat)
        (void)state.runtime->heartbeat(state.runtime->context, state.module_id);
}

static age_status_t dfm_sleep(age_thread_id_t thread, uint64_t delay_ns)
{
    if (!state.process || !state.process->thread_sleep)
        return AGE_ENOTSUP;
    return state.process->thread_sleep(state.runtime->context, thread,
                                       delay_ns);
}

static int dfm_module_read(void *context, uint64_t address, void *buffer,
                           uint32_t size)
{
    struct dfm_read_cookie *cookie = context;

    if (!state.runtime || !state.memory || !cookie || !cookie->snapshot ||
        !cookie->task)
        return 0;
    return state.memory->task_read(state.runtime->context, cookie->snapshot,
                                   cookie->task, address, buffer, size) ==
           AGE_OK;
}

static void dfm_mark_teammates(void)
{
    uint32_t index;

    for (index = 0; index < state.actor_count; ++index)
        state.actors[index].is_teammate =
            (state.local_team >= 0 &&
             state.actors[index].team == state.local_team) ? 1U : 0U;
}

static int dfm_scan_game(void)
{
    age_object_handle_t snapshot = AGE_OBJECT_HANDLE_INVALID;
    age_object_handle_t task = AGE_OBJECT_HANDLE_INVALID;
    struct age_task_selector selector;
    struct age_task_info info;
    struct dfm_read_cookie cookie;
    age_status_t status;

    if (!state.runtime || !state.memory || !state.pid ||
        !state.module_base)
        return 0;
    state.actor_count = 0U;
    status = state.memory->snapshot_begin(state.runtime->context, &snapshot);
    if (status != AGE_OK) {
        ++state.errors;
        return 0;
    }
    dfm_zero(&selector, sizeof(selector));
    selector.abi_version = AGE_TASK_ABI_VERSION;
    selector.struct_size = sizeof(selector);
    selector.pid = state.pid;
    selector.flags = 0U;
    selector.start_time = 0U;
    dfm_zero(&info, sizeof(info));
    status = state.memory->task_open(state.runtime->context, snapshot, &selector,
                                     &task, &info);
    if (status != AGE_OK) {
        ++state.errors;
        goto out;
    }
    cookie.snapshot = snapshot;
    cookie.task = task;
    if (!dfm_game_read_view(dfm_module_read, &cookie, state.module_base,
                            state.screen_width, state.screen_height,
                            &state.view)) {
        ++state.errors;
        goto out;
    }
    (void)dfm_game_scan(dfm_module_read, &cookie, state.module_base,
                        &state.view, state.actors, DFM_MAX_ACTORS, &state.scan);
    state.actor_count = state.scan.actors < DFM_MAX_ACTORS
                            ? state.scan.actors
                            : DFM_MAX_ACTORS;
    dfm_mark_teammates();
out:
    if (task != AGE_OBJECT_HANDLE_INVALID)
        (void)state.memory->handle_close(state.runtime->context, task);
    (void)state.memory->snapshot_end(state.runtime->context, snapshot);
    return state.actor_count != 0U;
}

static void dfm_add_sim_actor(uint32_t index, float x, float y, float z,
                              int32_t team, uint8_t is_ai)
{
    struct dfm_actor *actor = &state.actors[index];

    dfm_zero(actor, sizeof(*actor));
    actor->address = 0x1000ULL + index;
    actor->position.x = x;
    actor->position.y = y;
    actor->position.z = z;
    actor->health = 75.0f + (float)index * 7.0f;
    actor->max_health = 100.0f;
    actor->team = team;
    actor->hero = 0;
    actor->is_ai = is_ai;
    actor->is_dead = 0U;
    actor->valid = 1U;
    actor->distance = dfm_distance3(&actor->position, &state.view.location) *
                      0.01f;
}

static void dfm_scan_sim(void)
{
    state.view.location.x = 0.0f;
    state.view.location.y = 0.0f;
    state.view.location.z = 0.0f;
    state.view.rotation.pitch = 0.0f;
    state.view.rotation.yaw = 0.0f;
    state.view.rotation.roll = 0.0f;
    state.view.fov = 90.0f;
    state.view.aspect = 16.0f / 9.0f;
    state.view.screen_w = state.screen_width;
    state.view.screen_h = state.screen_height;
    dfm_zero(state.actors, sizeof(state.actors));
    dfm_add_sim_actor(0U, 520.0f, -110.0f, 0.0f, 2, 0U);
    dfm_add_sim_actor(1U, 610.0f, 90.0f, 15.0f, 2, 0U);
    dfm_add_sim_actor(2U, 700.0f, -20.0f, -10.0f, 2, 0U);
    dfm_add_sim_actor(3U, 430.0f, 70.0f, 0.0f, 2, 1U);
    dfm_add_sim_actor(4U, 560.0f, -30.0f, 0.0f, 1, 0U);
    state.actor_count = 5U;
    dfm_mark_teammates();
}

static int dfm_ensure_surface(void)
{
    struct age_ext_display_info info;
    age_object_handle_t surface = AGE_OBJECT_HANDLE_INVALID;
    void *mapping = 0;
    size_t size = 0;
    uint32_t width, height;
    age_status_t status;

    if (state.surface)
        return 1;
    if (!state.runtime || !state.ext || !state.ext->display_info ||
        !state.ext->surface_create)
        return 0;
    dfm_zero(&info, sizeof(info));
    status = state.ext->display_info(state.runtime->context, &info);
    if (status != AGE_OK || !info.width || !info.height)
        return 0;
    width = info.width;
    height = info.height;
    if (state.screen_width > 1 && state.screen_height > 1 &&
        (uint32_t)state.screen_width <= width &&
        (uint32_t)state.screen_height <= height) {
        width = (uint32_t)state.screen_width;
        height = (uint32_t)state.screen_height;
    }
    status = state.ext->surface_create(state.runtime->context, width, height,
                                       info.format, &surface, &mapping, &size);
    if (status != AGE_OK || !surface || !mapping || !size) {
        ++state.errors;
        return 0;
    }
    state.surface = surface;
    state.surface_pixels = mapping;
    state.surface_size = size;
    state.surface_width = width;
    state.surface_height = height;
    state.surface_stride = info.stride ? info.stride : width * 4U;
    state.surface_format = info.format;
    if (state.screen_width <= 1)
        state.screen_width = (int32_t)width;
    if (state.screen_height <= 1)
        state.screen_height = (int32_t)height;
    return 1;
}

static age_status_t dfm_esp_thread(age_thread_id_t thread,
                                   uintptr_t user_context, uint64_t run_count)
{
    (void)user_context;
    (void)run_count;
    dfm_heartbeat();
    if (state.pid && state.module_base) {
        (void)dfm_scan_game();
    } else if (state.sim_enabled) {
        dfm_scan_sim();
    } else {
        state.actor_count = 0U;
    }
    (void)dfm_ensure_surface();
    if (state.actor_count && state.view.screen_w > 1 &&
        state.view.screen_h > 1) {
        dfm_esp_build(&state.draw, state.actors, state.actor_count,
                      &state.view, state.local_team, state.fov_limit);
        if (state.surface_pixels && state.surface_width &&
            state.surface_height) {
            dfm_esp_rasterize(&state.draw, state.surface_pixels,
                              state.surface_width, state.surface_height,
                              state.surface_stride);
        }
    } else {
        dfm_esp_reset(&state.draw);
    }
    if (state.surface && state.ext && state.ext->surface_commit) {
        if (state.ext->surface_commit(state.runtime->context, state.surface, 0,
                                      0U) == AGE_OK)
            ++state.surface_frames;
    }
    ++state.esp_frames;
    return dfm_sleep(thread, 16000000ULL);
}

static age_status_t dfm_aim_thread(age_thread_id_t thread,
                                   uintptr_t user_context, uint64_t run_count)
{
    uint64_t now;

    (void)user_context;
    (void)run_count;
    dfm_heartbeat();
    ++state.aim_ticks;
    if (!state.aim_enabled || !state.actor_count || !state.ext ||
        !state.ext->input_touch)
        return dfm_sleep(thread, 8000000ULL);
    now = dfm_now_ns();
    if (now < state.gesture_until_ns)
        return dfm_sleep(thread, 8000000ULL);
    {
        struct dfm_aim_target target;
        struct dfm_aim_delta delta;

        dfm_aim_select(state.actors, state.actor_count, &state.view,
                       state.local_team, state.fov_limit, state.max_distance,
                       &target);
        if (!target.valid)
            return dfm_sleep(thread, 8000000ULL);
        dfm_aim_compute(&state.actors[target.index], &state.view,
                        state.touch_scale, state.max_yaw_step,
                        state.max_pitch_step, &delta);
        if (dfm_fabsf(delta.touch_dx) < 0.5f &&
            dfm_fabsf(delta.touch_dy) < 0.5f)
            return dfm_sleep(thread, 8000000ULL);
        {
            struct dfm_touch_plan plan;
            uint64_t seed = now ^ (state.touch_seed +=
                                   0x9e3779b97f4a7c15ULL);
            uint64_t when = now;
            uint32_t index;

            if (dfm_touch_plan_swipe(&plan,
                                     (float)state.view.screen_w * 0.5f,
                                     (float)state.view.screen_h * 0.5f,
                                     delta.touch_dx, delta.touch_dy,
                                     state.view.screen_w, state.view.screen_h,
                                     seed) != 0)
                return dfm_sleep(thread, 8000000ULL);
            for (index = 0; index < plan.count; ++index) {
                struct age_ext_touch_event event;

                dfm_zero(&event, sizeof(event));
                when += plan.steps[index].delay_ns;
                event.slot = 0;
                event.x = plan.steps[index].x;
                event.y = plan.steps[index].y;
                event.screen_width = state.view.screen_w;
                event.screen_height = state.view.screen_h;
                event.action = plan.steps[index].action;
                event.pressure_q16 = plan.steps[index].pressure_q16;
                event.size_q16 = plan.steps[index].size_q16;
                event.major_q16 = plan.steps[index].major_q16;
                event.minor_q16 = plan.steps[index].minor_q16;
                event.timestamp_ns = when;
                if (state.ext->input_touch(state.runtime->context, &event) !=
                    AGE_OK)
                    ++state.errors;
            }
            ++state.touch_plans;
            state.touch_events += plan.count;
            state.gesture_until_ns = when + 25000000ULL;
            state.touch_seed = seed;
        }
    }
    return dfm_sleep(thread, 8000000ULL);
}

static age_status_t dfm_control_set_target(
    struct age_call_context *call, void *implementation_context,
    const void *request, size_t request_size, void *response,
    size_t *response_size)
{
    struct dfm_set_target_request value;

    (void)call;
    (void)implementation_context;
    (void)response;
    (void)response_size;
    if (!request || request_size < sizeof(value))
        return AGE_EINVAL;
    dfm_copy(&value, request, sizeof(value));
    state.pid = value.pid;
    state.start_time = value.start_time;
    state.module_base = value.module_base;
    state.actor_count = 0U;
    return AGE_OK;
}

static age_status_t dfm_control_set_screen(
    struct age_call_context *call, void *implementation_context,
    const void *request, size_t request_size, void *response,
    size_t *response_size)
{
    struct dfm_set_screen_request value;

    (void)call;
    (void)implementation_context;
    (void)response;
    (void)response_size;
    if (!request || request_size < sizeof(value))
        return AGE_EINVAL;
    dfm_copy(&value, request, sizeof(value));
    if (value.width <= 1 || value.height <= 1 || value.width > 4096 ||
        value.height > 4096)
        return AGE_EINVAL;
    if (!state.surface) {
        state.screen_width = value.width;
        state.screen_height = value.height;
    }
    return AGE_OK;
}

static age_status_t dfm_control_set_sim(
    struct age_call_context *call, void *implementation_context,
    const void *request, size_t request_size, void *response,
    size_t *response_size)
{
    struct dfm_set_sim_request value;

    (void)call;
    (void)implementation_context;
    (void)response;
    (void)response_size;
    if (!request || request_size < sizeof(value))
        return AGE_EINVAL;
    dfm_copy(&value, request, sizeof(value));
    state.sim_enabled = value.enable ? 1U : 0U;
    return AGE_OK;
}

static age_status_t dfm_control_set_aim(
    struct age_call_context *call, void *implementation_context,
    const void *request, size_t request_size, void *response,
    size_t *response_size)
{
    struct dfm_set_aim_request value;

    (void)call;
    (void)implementation_context;
    (void)response;
    (void)response_size;
    if (!request || request_size < sizeof(value))
        return AGE_EINVAL;
    dfm_copy(&value, request, sizeof(value));
    if (!dfm_isfinite(value.fov_limit) || value.fov_limit <= 0.0f ||
        value.fov_limit > 90.0f)
        return AGE_EINVAL;
    if (!dfm_isfinite(value.touch_scale) || value.touch_scale <= 0.0f ||
        value.touch_scale > 10.0f)
        return AGE_EINVAL;
    state.fov_limit = value.fov_limit;
    state.max_distance = value.max_distance;
    state.touch_scale = value.touch_scale;
    state.max_yaw_step = value.max_yaw_step;
    state.max_pitch_step = value.max_pitch_step;
    state.local_team = value.local_team;
    state.aim_enabled = value.enabled ? 1U : 0U;
    return AGE_OK;
}

static age_status_t dfm_control_get_status(
    struct age_call_context *call, void *implementation_context,
    const void *request, size_t request_size, void *response,
    size_t *response_size)
{
    struct dfm_status_response status;

    (void)call;
    (void)implementation_context;
    (void)request;
    (void)request_size;
    if (!response || !response_size || *response_size < sizeof(status))
        return AGE_ENOSPC;
    dfm_zero(&status, sizeof(status));
    status.pid = state.pid;
    status.actor_count = state.actor_count;
    status.esp_frames = (uint32_t)state.esp_frames;
    status.aim_ticks = (uint32_t)state.aim_ticks;
    status.touch_plans = (uint32_t)state.touch_plans;
    status.touch_events = (uint32_t)state.touch_events;
    status.errors = (uint32_t)state.errors;
    status.display_ready = state.surface ? 1U : 0U;
    status.sim_enabled = state.sim_enabled;
    status.surface_frames = (uint32_t)state.surface_frames;
    status.gesture_active = dfm_now_ns() < state.gesture_until_ns ? 1U : 0U;
    status.screen_width = (uint32_t)state.screen_width;
    status.screen_height = (uint32_t)state.screen_height;
    dfm_copy(response, &status, sizeof(status));
    *response_size = sizeof(status);
    return AGE_OK;
}

static void dfm_publish_service(void)
{
    struct age_service_descriptor descriptor;
    struct age_method_descriptor methods[5];
    static const uint8_t uuid[16] = {
        0x44, 0x46, 0x4d, 0x2d, 0x58, 0x4f, 0x58, 0x2d,
        0x43, 0x54, 0x52, 0x4c, 0x2d, 0x30, 0x31, 0x00,
    };

    if (!state.runtime || !state.runtime->service_publish || state.service_ready)
        return;
    dfm_zero(&descriptor, sizeof(descriptor));
    dfm_zero(methods, sizeof(methods));
    dfm_copy(descriptor.uuid.bytes, uuid, sizeof(uuid));
    descriptor.interface_version = 0x00010000U;
    descriptor.flags = 0U;
    descriptor.required_capabilities = 0U;
    descriptor.name = "dfm.control";
    descriptor.description =
        "dfm控制面：set_target/set_screen/set_sim/set_aim/get_status";

    methods[0].method_id = DFM_CONTROL_METHOD_SET_TARGET;
    methods[0].implementation = dfm_control_set_target;
    methods[1].method_id = DFM_CONTROL_METHOD_SET_SCREEN;
    methods[1].implementation = dfm_control_set_screen;
    methods[2].method_id = DFM_CONTROL_METHOD_SET_SIM;
    methods[2].implementation = dfm_control_set_sim;
    methods[3].method_id = DFM_CONTROL_METHOD_SET_AIM;
    methods[3].implementation = dfm_control_set_aim;
    methods[4].method_id = DFM_CONTROL_METHOD_GET_STATUS;
    methods[4].implementation = dfm_control_get_status;
    if (state.runtime->service_publish(
            state.runtime->context, state.module_id, &descriptor, methods,
            5U) == AGE_OK)
        state.service_ready = 1U;
}

static void dfm_cleanup(void)
{
    if (state.surface && state.ext && state.ext->surface_hide &&
        state.runtime)
        (void)state.ext->surface_hide(state.runtime->context, state.surface);
    state.surface = AGE_OBJECT_HANDLE_INVALID;
    state.surface_pixels = 0;
    state.surface_size = 0U;
    state.service_ready = 0U;
    state.runtime = 0;
    state.memory = 0;
    state.process = 0;
    state.ext = 0;
    state.esp_thread = 0U;
    state.aim_thread = 0U;
    state.actor_count = 0U;
}

static age_status_t dfm_start(const struct age_xox_runtime *runtime,
                              age_module_id_t module_id)
{
    const struct age_uuid memory_uuid = AGE_MEMORY_INTERFACE_UUID_INIT;
    const struct age_uuid process_uuid = AGE_PROCESS_INTERFACE_UUID_INIT;
    const struct age_uuid ext_uuid = AGE_EXT_INTERFACE_UUID_INIT;
    const void *interface = 0;
    age_status_t status;
    size_t required = offsetof(struct age_xox_runtime, query_interface) +
                      sizeof(runtime->query_interface);

    if (!runtime || runtime->abi_version != AGE_XOX_ABI_VERSION ||
        runtime->struct_size < required || !module_id ||
        !runtime->query_interface || !runtime->heartbeat)
        return AGE_EINVAL;
    dfm_zero(&state, sizeof(state));
    state.runtime = runtime;
    state.module_id = module_id;
    state.screen_width = 1280;
    state.screen_height = 720;
    state.pid = (uint32_t)DFM_TARGET_PID;
    state.module_base = (uint64_t)DFM_MODULE_BASE;
    state.sim_enabled = (state.pid && state.module_base) ? 0U : 1U;
    state.local_team = DFM_LOCAL_TEAM;
    state.fov_limit = 12.0f;
    state.max_distance = 300.0f;
    state.touch_scale = 1.0f;
    state.max_yaw_step = 3.0f;
    state.max_pitch_step = 3.0f;
    state.aim_enabled = 1U;
    state.touch_seed = 0x123456789abcdef0ULL;

    status = runtime->query_interface(runtime->context, &memory_uuid,
                                      AGE_MEMORY_INTERFACE_VERSION, &interface);
    if (status != AGE_OK || !interface)
        return status == AGE_OK ? AGE_ENOTSUP : status;
    state.memory = interface;
    if (state.memory->struct_size != sizeof(*state.memory) ||
        !state.memory->snapshot_begin || !state.memory->snapshot_end ||
        !state.memory->task_open || !state.memory->task_read ||
        !state.memory->handle_close)
        return AGE_EVERSION;

    interface = 0;
    status = runtime->query_interface(runtime->context, &process_uuid,
                                      AGE_PROCESS_INTERFACE_VERSION,
                                      &interface);
    if (status == AGE_OK && interface) {
        state.process = interface;
        if (state.process->struct_size != sizeof(*state.process) ||
            !state.process->thread_create ||
            !state.process->thread_sleep ||
            !state.process->thread_exit)
            return AGE_EVERSION;
    }

    interface = 0;
    status = runtime->query_interface(runtime->context, &ext_uuid,
                                      AGE_EXT_INTERFACE_VERSION, &interface);
    if (status == AGE_OK && interface) {
        state.ext = interface;
        if (state.ext->struct_size < sizeof(*state.ext))
            return AGE_EVERSION;
    } else {
        state.ext = 0;
    }
    dfm_publish_service();
    if (state.process) {
        status = state.process->thread_create(
            runtime->context, (uintptr_t)&dfm_esp_thread, 1U, 5U,
            &state.esp_thread);
        if (status != AGE_OK)
            ++state.errors;
        status = state.process->thread_create(
            runtime->context, (uintptr_t)&dfm_aim_thread, 2U, 7U,
            &state.aim_thread);
        if (status != AGE_OK)
            ++state.errors;
    }
    return runtime->heartbeat(runtime->context, module_id);
}

age_status_t dfm_entry(const struct age_xox_runtime *runtime,
                       age_module_id_t module_id, uint32_t event,
                       const void *payload, size_t payload_size)
{
    (void)payload;
    (void)payload_size;
    if (!runtime)
        return AGE_EINVAL;
    if (event == AGE_XOX_PROBE)
        return AGE_OK;
    if (event == AGE_XOX_START)
        return dfm_start(runtime, module_id);
    if (event == AGE_XOX_INIT)
        return AGE_OK;
    if (event == AGE_XOX_TICK) {
        if (state.runtime)
            dfm_heartbeat();
        return AGE_OK;
    }
    if (event == AGE_XOX_QUIESCE || event == AGE_XOX_STOP ||
        event == AGE_XOX_FINI) {
        dfm_cleanup();
        return AGE_OK;
    }
    return AGE_OK;
}
