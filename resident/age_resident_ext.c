#include "age/resident.h"
#include "age/ext_ops.h"

/*
 * Bring-up backend for the generic AGE capability-extension interface.
 *
 * The display backend is a software surface owned by the resident arena:
 * the module renders pixels into the mapped buffer and commit moves the
 * frame counter.  A board port replaces surface_create/commit with the
 * display-plane driver without changing the XOX ABI.
 *
 * The input backend records touch events in a bounded resident ring.  The
 * board port replaces input_touch with the kernel input path (see
 * docs/ext-ops.md).  Ownership is enforced on every operation and
 * revoked when the module is released.
 */

#define AGE_EXT_DISPLAY_WIDTH 1280U
#define AGE_EXT_DISPLAY_HEIGHT 720U
#define AGE_EXT_DISPLAY_REFRESH_HZ 60U
#define AGE_EXT_MAX_SURFACES 2U
#define AGE_EXT_MAX_TOUCH_EVENTS 64U
#define AGE_EXT_MAX_TOUCH_SLOTS 16U
#define AGE_EXT_SURFACE_HANDLE_BASE 0x4446494dULL

struct age_resident_ext_surface {
    bool in_use;
    bool hidden;
    age_module_id_t owner;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    size_t size;
    uint8_t *pixels;
    uint64_t frames;
    uint32_t last_damage;
};

struct age_resident_ext_state {
    struct age_resident_ext_surface surfaces[AGE_EXT_MAX_SURFACES];
    struct age_ext_touch_event touch[AGE_EXT_MAX_TOUCH_EVENTS];
    uint32_t touch_head;
    uint32_t touch_count;
    uint64_t touch_total;
    uint64_t touch_rejected;
    uint64_t gyro_total;
    int32_t gyro_x;
    int32_t gyro_y;
    int32_t gyro_z;
    uint32_t releases;
};

static void age_resident_ext_zero(void *address, size_t size)
{
    uint8_t *bytes = address;

    while (size--)
        *bytes++ = 0;
}

static struct age_resident_ext_state age_resident_ext;
static void age_resident_hook_reset(void);

void age_resident_ext_init(void)
{
    age_resident_ext_zero(&age_resident_ext, sizeof(age_resident_ext));
    age_resident_hook_reset();
}

static uint32_t age_resident_ext_handle_index(
    age_object_handle_t handle, bool *valid)
{
    uint64_t index = handle - AGE_EXT_SURFACE_HANDLE_BASE;

    *valid = false;
    if (handle < AGE_EXT_SURFACE_HANDLE_BASE ||
        index >= AGE_EXT_MAX_SURFACES)
        return 0U;
    *valid = true;
    return (uint32_t)index;
}

uint64_t age_resident_ext_now_ns(void *context)
{
    struct age_resident *resident = context;

    return age_resident_now(resident);
}

#define AGE_EXT_BATCH_MAX 256U

age_status_t age_resident_ext_task_read_batch(
    void *context, age_module_id_t owner, age_object_handle_t snapshot,
    age_object_handle_t task, struct age_ext_read_item *items,
    uint32_t count, uint32_t *completed_out)
{
    struct age_resident *resident = context;
    struct age_trace_read_range ranges[AGE_EXT_BATCH_MAX];
    uint32_t index;
    uint32_t done = 0U;
    bool invalid = false;
    age_status_t status;

    if (!resident || !resident->api || !items || !count ||
        count > AGE_EXT_BATCH_MAX)
        return AGE_EINVAL;
    if (completed_out)
        *completed_out = 0U;
    age_resident_ext_zero(ranges, sizeof(ranges));
    for (index = 0U; index < count; ++index) {
        items[index].completed = 0U;
        items[index].status = AGE_EINVAL;
        if (items[index].flags ||
            (items[index].size && !items[index].destination)) {
            invalid = true;
            continue;
        }
        ranges[index].virtual_address = items[index].virtual_address;
        ranges[index].buffer = items[index].destination;
        ranges[index].size = items[index].size;
    }
    /*
     * Process every item in one call so the page-table descriptor cache is
     * shared across the whole batch.  Invalid items keep EINVAL above.
     */
    status = age_api_task_read_batch(resident->api, owner, snapshot, task,
                                       ranges, count, &done);
    done = 0U;
    for (index = 0U; index < count; ++index) {
        if (items[index].flags ||
            (items[index].size && !items[index].destination))
            continue;
        items[index].completed = (uint32_t)ranges[index].completed;
        items[index].status = ranges[index].status;
        if (items[index].status == AGE_OK)
            ++done;
    }
    if (invalid && status == AGE_OK)
        status = AGE_EINVAL;
    if (completed_out)
        *completed_out = done;
    return status;
}

static bool age_resident_ext_string_terminated(const char *string,
                                                 size_t capacity)
{
    size_t index;

    if (!string || !capacity)
        return false;
    for (index = 0U; index < capacity; ++index) {
        if (!string[index])
            return true;
    }
    return false;
}

age_status_t age_resident_ext_budget_remaining_ns(void *context,
                                                    uint64_t *remaining_out)
{
    struct age_resident *resident = context;
    struct age_resident_execution *execution;
    uint64_t now;

    if (!resident || !remaining_out)
        return AGE_EINVAL;
    execution = __atomic_load_n(&age_resident_current_execution,
                                __ATOMIC_RELAXED);
    if (!execution)
        return AGE_ESTATE;
    now = age_resident_now(resident);
    *remaining_out = execution->deadline_ns > now
                         ? execution->deadline_ns - now
                         : 0U;
    return AGE_OK;
}

age_status_t age_resident_ext_task_find(
    void *context, age_module_id_t owner, age_object_handle_t snapshot,
    const struct age_ext_task_find_request *request,
    struct age_ext_task_info *info_out)
{
    struct age_resident *resident = context;
    struct age_kernel_task_filter filter;
    struct age_model_task_query_info info;
    uint32_t flags;
    age_status_t status;

    if (!resident || !resident->api || !request || !info_out)
        return AGE_EINVAL;
    if (request->abi_version != AGE_EXT_INTERFACE_VERSION ||
        request->struct_size < sizeof(*request))
        return AGE_EVERSION;
    if (!request->flags ||
        (request->flags & ~(AGE_EXT_TASK_FIND_COMM | AGE_EXT_TASK_FIND_CMDLINE |
                            AGE_EXT_TASK_FIND_UID | AGE_EXT_TASK_FIND_PID |
                            AGE_EXT_TASK_FIND_TGID)))
        return AGE_EINVAL;
    if ((request->flags & AGE_EXT_TASK_FIND_COMM) &&
        (!age_resident_ext_string_terminated(request->comm,
                                               sizeof(request->comm)) ||
         !request->comm[0]))
        return AGE_EINVAL;
    if ((request->flags & AGE_EXT_TASK_FIND_CMDLINE) &&
        (!age_resident_ext_string_terminated(request->cmdline,
                                               sizeof(request->cmdline)) ||
         !request->cmdline[0]))
        return AGE_EINVAL;
    age_resident_ext_zero(&filter, sizeof(filter));
    flags = 0U;
    if (request->flags & AGE_EXT_TASK_FIND_COMM) {
        flags |= AGE_KERNEL_TASK_FILTER_COMM;
        filter.comm = request->comm;
    }
    if (request->flags & AGE_EXT_TASK_FIND_CMDLINE) {
        flags |= AGE_KERNEL_TASK_FILTER_CMDLINE;
        filter.cmdline = request->cmdline;
    }
    if (request->flags & AGE_EXT_TASK_FIND_UID) {
        flags |= AGE_KERNEL_TASK_FILTER_UID;
        filter.uid = request->uid;
    }
    if (request->flags & AGE_EXT_TASK_FIND_PID) {
        flags |= AGE_KERNEL_TASK_FILTER_PID;
        filter.pid = request->pid;
    }
    if (request->flags & AGE_EXT_TASK_FIND_TGID) {
        flags |= AGE_KERNEL_TASK_FILTER_TGID;
        filter.tgid = request->tgid;
    }
    filter.flags = flags;
    status = age_api_task_find(resident->api, owner, snapshot, &filter,
                                 &info);
    if (status != AGE_OK)
        return status;
    age_resident_ext_zero(info_out, sizeof(*info_out));
    info_out->abi_version = AGE_EXT_INTERFACE_VERSION;
    info_out->struct_size = sizeof(*info_out);
    info_out->pid = info.pid;
    info_out->tgid = info.tgid;
    info_out->uid = info.uid;
    info_out->state = info.state;
    info_out->start_boottime = info.start_boottime;
    {
        size_t index;

        for (index = 0U;
             index < sizeof(info_out->comm) && index < sizeof(info.comm);
             ++index) {
            info_out->comm[index] = info.comm[index];
            if (!info.comm[index])
                break;
        }
    }
    return AGE_OK;
}

age_status_t age_resident_ext_task_module_find(
    void *context, age_module_id_t owner, age_object_handle_t snapshot,
    age_object_handle_t task, const char *name,
    struct age_ext_module_map_info *info_out)
{
    struct age_resident *resident = context;
    struct age_model_module_map info;
    age_status_t status;

    if (!resident || !resident->api || !name || !info_out)
        return AGE_EINVAL;
    if (!age_resident_ext_string_terminated(name,
                                             AGE_EXT_MODULE_NAME_MAX) ||
        !name[0])
        return AGE_EINVAL;
    status = age_api_task_module_find(resident->api, owner, snapshot, task,
                                        name, &info);
    if (status != AGE_OK)
        return status;
    age_resident_ext_zero(info_out, sizeof(*info_out));
    info_out->abi_version = AGE_EXT_INTERFACE_VERSION;
    info_out->struct_size = sizeof(*info_out);
    info_out->base = info.base;
    info_out->end = info.end;
    info_out->text_base = info.text_base;
    info_out->text_end = info.text_end;
    info_out->data_base = info.data_base;
    info_out->data_end = info.data_end;
    info_out->inode = info.inode;
    info_out->device = info.device;
    info_out->flags = info.flags;
    return AGE_OK;
}

age_status_t age_resident_ext_thread_env(
    void *context, age_module_id_t owner, age_object_handle_t snapshot,
    age_object_handle_t task, const struct age_ext_thread_env_request *request,
    struct age_ext_thread_env *env_out)
{
    struct age_resident *resident = context;
    struct age_model_thread_env env;
    const char *comm = NULL;
    uint32_t tid = 0U;
    age_status_t status;

    if (!resident || !resident->api || !request || !env_out)
        return AGE_EINVAL;
    if (request->abi_version != AGE_EXT_INTERFACE_VERSION ||
        request->struct_size < sizeof(*request))
        return AGE_EVERSION;
    if (!(request->flags & (AGE_EXT_THREAD_ENV_TID | AGE_EXT_THREAD_ENV_COMM)) ||
        (request->flags & ~(AGE_EXT_THREAD_ENV_TID | AGE_EXT_THREAD_ENV_COMM)))
        return AGE_EINVAL;
    if (request->flags & AGE_EXT_THREAD_ENV_TID) {
        tid = request->tid;
        if (!tid)
            return AGE_EINVAL;
    }
    if (request->flags & AGE_EXT_THREAD_ENV_COMM) {
        if (!age_resident_ext_string_terminated(request->comm,
                                                sizeof(request->comm)) ||
            !request->comm[0])
            return AGE_EINVAL;
        comm = request->comm;
    }
    status = age_api_thread_env(resident->api, owner, snapshot, task, tid,
                                  comm, &env);
    if (status != AGE_OK)
        return status;
    age_resident_ext_zero(env_out, sizeof(*env_out));
    env_out->abi_version = AGE_EXT_INTERFACE_VERSION;
    env_out->struct_size = sizeof(*env_out);
    env_out->tid = env.tid;
    env_out->tgid = env.tgid;
    env_out->state = env.state;
    env_out->start_boottime = env.start_boottime;
    env_out->tpidr_el0 = env.tpidr_el0;
    env_out->apga_lo = env.apga_lo;
    env_out->apga_hi = env.apga_hi;
    env_out->user_stack_start = env.user_stack_start;
    env_out->user_stack_end = env.user_stack_end;
    env_out->user_sp = env.user_sp;
    env_out->user_pc = env.user_pc;
    env_out->kernel_stack_base = env.kernel_stack_base;
    env_out->kernel_stack_size = env.kernel_stack_size;
    env_out->task_va = env.task_va;
    {
        size_t index;

        for (index = 0U;
             index < sizeof(env_out->comm) && index < sizeof(env.comm);
             ++index) {
            env_out->comm[index] = env.comm[index];
            if (!env.comm[index])
                break;
        }
    }
    return AGE_OK;
}

/* ── Hook registry ─────────────────────────────────────────────────────── */

#define AGE_EXT_MAX_HOOKS 16U
#define AGE_EXT_HOOK_EVENT_CAPACITY 8U
#define AGE_EXT_HOOK_HANDLE_BASE 0x484f4f4bULL

struct age_resident_hook_slot {
    bool in_use;
    age_module_id_t owner;
    uint32_t scope;
    uint32_t flags;
    uint32_t state;
    uint32_t error_count;
    uint64_t target;
    uint64_t original;
    uint64_t replacement;
    uint64_t context;
    uint64_t installs;
    uint64_t removals;
    uint64_t mismatches;
    uint64_t last_timestamp_ns;
    struct age_ext_hook_event events[AGE_EXT_HOOK_EVENT_CAPACITY];
    uint32_t event_head;
    uint32_t event_count;
    uint64_t next_sequence;
};

struct age_resident_hook_state {
    struct age_resident_hook_slot slots[AGE_EXT_MAX_HOOKS];
    uint64_t events;
};

static struct age_resident_hook_state age_resident_hooks;

static void age_resident_hook_reset(void)
{
    age_resident_ext_zero(&age_resident_hooks,
                          sizeof(age_resident_hooks));
}

static void age_resident_hook_record(struct age_resident_hook_slot *slot,
                                       uint32_t type, uint64_t value,
                                       uint64_t expected)
{
    struct age_ext_hook_event *event;
    uint32_t index;

    if (slot->event_count < AGE_EXT_HOOK_EVENT_CAPACITY) {
        index = (slot->event_head + slot->event_count) %
                AGE_EXT_HOOK_EVENT_CAPACITY;
        ++slot->event_count;
    } else {
        index = slot->event_head;
        slot->event_head = (slot->event_head + 1U) %
                           AGE_EXT_HOOK_EVENT_CAPACITY;
    }
    event = &slot->events[index];
    age_resident_ext_zero(event, sizeof(*event));
    event->sequence = ++slot->next_sequence;
    event->hook = AGE_EXT_HOOK_HANDLE_BASE +
                  (uint64_t)(slot - age_resident_hooks.slots);
    event->type = type;
    event->value = value;
    event->expected = expected;
    event->timestamp_ns = slot->last_timestamp_ns;
    ++age_resident_hooks.events;
}

static struct age_resident_hook_slot *age_resident_hook_get(
    struct age_resident *resident, age_module_id_t owner,
    age_object_handle_t handle)
{
    uint64_t index = handle - AGE_EXT_HOOK_HANDLE_BASE;

    (void)resident;
    if (handle < AGE_EXT_HOOK_HANDLE_BASE || index >= AGE_EXT_MAX_HOOKS)
        return NULL;
    if (!age_resident_hooks.slots[index].in_use ||
        age_resident_hooks.slots[index].owner != owner)
        return NULL;
    return &age_resident_hooks.slots[index];
}

static age_status_t age_resident_ext_kernel_read(struct age_resident *resident,
                                                   uint64_t va, void *buffer,
                                                   size_t size)
{
    uint64_t physical;
    age_status_t status;

    if (!resident || !resident->kernel_profile_loaded)
        return AGE_ESTATE;
    status = age_kernel_profile_va_to_pa(&resident->kernel_profile, va,
                                           &physical);
    if (status != AGE_OK)
        return status;
    if (resident->trace_initialized)
        return age_trace_phys_read(&resident->trace, NULL, physical, buffer,
                                     size);
    return age_resident_phys_read(resident, physical, buffer, size);
}

static age_status_t age_resident_ext_kernel_write(
    struct age_resident *resident, uint64_t va, const void *buffer,
    size_t size)
{
    uint64_t physical;
    age_status_t status;

    if (!resident || !resident->kernel_profile_loaded)
        return AGE_ESTATE;
    status = age_kernel_profile_va_to_pa(&resident->kernel_profile, va,
                                           &physical);
    if (status != AGE_OK)
        return status;
    if (resident->trace_initialized)
        return age_trace_phys_write(&resident->trace, NULL, physical, buffer,
                                      size);
    return age_resident_phys_write(resident, physical, buffer, size);
}

age_status_t age_resident_ext_ksym_lookup(
    void *context, age_module_id_t owner, age_object_handle_t snapshot,
    const char *name, uint64_t *address_out)
{
    (void)context;
    (void)owner;
    (void)snapshot;
    (void)name;
    if (!name || !name[0] || !address_out)
        return AGE_EINVAL;
    *address_out = 0U;
    /* Symbol resolution needs a kallsyms provider; the bring-up profile has
     * no kallsyms offsets.  A board port can replace this callback. */
    return AGE_ENOTSUP;
}

age_status_t age_resident_ext_stub_alloc(
    void *context, age_module_id_t owner, size_t size,
    uint64_t *kernel_va_out)
{
    (void)context;
    (void)owner;
    if (!size || !kernel_va_out)
        return AGE_EINVAL;
    *kernel_va_out = 0U;
    /* Executable kernel stubs need AGE-reserved pages mapped into the Linux
     * direct map; the bring-up resident has no such mapping yet. */
    return AGE_ENOTSUP;
}

age_status_t age_resident_ext_hook_install(
    void *context, age_module_id_t owner,
    const struct age_ext_hook_install_request *request,
    age_object_handle_t *handle_out)
{
    struct age_resident *resident = context;
    struct age_resident_hook_slot *slot = NULL;
    uint64_t original = 0U;
    uint32_t index;
    age_status_t status;

    if (!resident || !request || !handle_out)
        return AGE_EINVAL;
    if (request->abi_version != AGE_EXT_INTERFACE_VERSION ||
        request->struct_size < sizeof(*request))
        return AGE_EVERSION;
    if (request->scope != AGE_EXT_HOOK_LINUX_KERNEL)
        return AGE_ENOTSUP;
    if (request->flags & ~(AGE_EXT_HOOK_FUNCTION_POINTER |
                           AGE_EXT_HOOK_TEXT_ENTRY |
                           AGE_EXT_HOOK_VERIFY_ONLY))
        return AGE_EINVAL;
    if (request->flags & AGE_EXT_HOOK_TEXT_ENTRY)
        return AGE_ENOTSUP;
    if (!request->target || (request->target & 7U))
        return AGE_EINVAL;
    if (!(request->flags & (AGE_EXT_HOOK_FUNCTION_POINTER |
                            AGE_EXT_HOOK_VERIFY_ONLY)))
        return AGE_EINVAL;
    if (!(request->flags & AGE_EXT_HOOK_VERIFY_ONLY) &&
        !request->replacement)
        return AGE_EINVAL;
    if (!resident->kernel_profile_loaded)
        return AGE_ESTATE;
    for (index = 0U; index < AGE_EXT_MAX_HOOKS; ++index) {
        struct age_resident_hook_slot *candidate =
            &age_resident_hooks.slots[index];

        if (candidate->in_use &&
            candidate->state == AGE_EXT_HOOK_STATE_ARMED &&
            candidate->target == request->target)
            return AGE_EBUSY;
        if (!candidate->in_use && !slot)
            slot = candidate;
    }
    if (!slot)
        return AGE_ENOSPC;
    status = age_resident_ext_kernel_read(resident, request->target, &original,
                                            sizeof(original));
    if (status != AGE_OK)
        return status;
    if (!(request->flags & AGE_EXT_HOOK_VERIFY_ONLY)) {
        status = age_resident_ext_kernel_write(
            resident, request->target, &request->replacement,
            sizeof(request->replacement));
        if (status != AGE_OK)
            return status;
    }
    age_resident_ext_zero(slot, sizeof(*slot));
    slot->in_use = true;
    slot->owner = owner;
    slot->scope = request->scope;
    slot->flags = request->flags;
    slot->state = AGE_EXT_HOOK_STATE_ARMED;
    slot->target = request->target;
    slot->original = original;
    slot->replacement = request->replacement;
    slot->context = request->context;
    slot->installs = 1U;
    slot->last_timestamp_ns = age_resident_now(resident);
    age_resident_hook_record(slot, AGE_EXT_HOOK_EVENT_INSTALLED,
                               slot->replacement, original);
    *handle_out = AGE_EXT_HOOK_HANDLE_BASE +
                  (uint64_t)(slot - age_resident_hooks.slots);
    return AGE_OK;
}

age_status_t age_resident_ext_hook_verify(
    void *context, age_module_id_t owner, age_object_handle_t handle,
    struct age_ext_hook_status *status_out)
{
    struct age_resident *resident = context;
    struct age_resident_hook_slot *slot = age_resident_hook_get(
        resident, owner, handle);
    uint64_t current = 0U;
    uint64_t expected;
    age_status_t status;

    if (!resident || !status_out)
        return AGE_EINVAL;
    if (!slot)
        return AGE_ESTALE;
    age_resident_ext_zero(status_out, sizeof(*status_out));
    status_out->abi_version = AGE_EXT_INTERFACE_VERSION;
    status_out->struct_size = sizeof(*status_out);
    status_out->scope = slot->scope;
    status_out->state = slot->state;
    status_out->backend = AGE_EXT_HOOK_FUNCTION_POINTER;
    status_out->error_count = slot->error_count;
    status_out->handle = handle;
    status_out->target = slot->target;
    status_out->original = slot->original;
    status_out->replacement = slot->replacement;
    status_out->installs = slot->installs;
    status_out->removals = slot->removals;
    status_out->mismatches = slot->mismatches;
    status_out->last_timestamp_ns = slot->last_timestamp_ns;
    if (slot->state == AGE_EXT_HOOK_STATE_REMOVED)
        return AGE_OK;
    status = age_resident_ext_kernel_read(resident, slot->target, &current,
                                            sizeof(current));
    if (status != AGE_OK)
        return status;
    expected = (slot->flags & AGE_EXT_HOOK_VERIFY_ONLY)
                   ? slot->original
                   : slot->replacement;
    if (current != expected) {
        slot->state = AGE_EXT_HOOK_STATE_MISMATCH;
        ++slot->error_count;
        ++slot->mismatches;
        slot->last_timestamp_ns = age_resident_now(resident);
        age_resident_hook_record(slot, AGE_EXT_HOOK_EVENT_MISMATCH, current,
                                   expected);
        status_out->state = slot->state;
        status_out->error_count = slot->error_count;
        status_out->mismatches = slot->mismatches;
        status_out->last_timestamp_ns = slot->last_timestamp_ns;
    } else if (slot->state == AGE_EXT_HOOK_STATE_MISMATCH) {
        slot->state = AGE_EXT_HOOK_STATE_ARMED;
        status_out->state = slot->state;
    }
    return AGE_OK;
}

age_status_t age_resident_ext_hook_remove(
    void *context, age_module_id_t owner, age_object_handle_t handle,
    uint32_t confirm_clear)
{
    struct age_resident *resident = context;
    struct age_resident_hook_slot *slot = age_resident_hook_get(
        resident, owner, handle);
    uint64_t current = 0U;
    age_status_t status;

    if (!resident)
        return AGE_EINVAL;
    if (!slot)
        return AGE_ESTALE;
    if (!confirm_clear)
        return AGE_EINVAL;
    if (slot->state == AGE_EXT_HOOK_STATE_REMOVED)
        return AGE_OK;
    if (!(slot->flags & AGE_EXT_HOOK_VERIFY_ONLY)) {
        status = age_resident_ext_kernel_read(resident, slot->target, &current,
                                                sizeof(current));
        if (status != AGE_OK)
            return status;
        if (current != slot->replacement) {
            slot->state = AGE_EXT_HOOK_STATE_MISMATCH;
            ++slot->error_count;
            ++slot->mismatches;
            slot->last_timestamp_ns = age_resident_now(resident);
            age_resident_hook_record(slot, AGE_EXT_HOOK_EVENT_MISMATCH,
                                       current, slot->replacement);
            return AGE_ESTALE;
        }
        status = age_resident_ext_kernel_write(
            resident, slot->target, &slot->original, sizeof(slot->original));
        if (status != AGE_OK)
            return status;
    }
    slot->state = AGE_EXT_HOOK_STATE_REMOVED;
    ++slot->removals;
    slot->last_timestamp_ns = age_resident_now(resident);
    age_resident_hook_record(slot, AGE_EXT_HOOK_EVENT_REMOVED, slot->original,
                               slot->replacement);
    return AGE_OK;
}

age_status_t age_resident_ext_hook_event_poll(
    void *context, age_module_id_t owner, age_object_handle_t handle,
    struct age_ext_hook_event *events, uint32_t capacity,
    uint32_t *count_out)
{
    struct age_resident *resident = context;
    struct age_resident_hook_slot *slot = age_resident_hook_get(
        resident, owner, handle);

    if (!resident || (!events && capacity) || !count_out)
        return AGE_EINVAL;
    if (!slot)
        return AGE_ESTALE;
    *count_out = 0U;
    while (slot->event_count && *count_out < capacity) {
        events[*count_out] = slot->events[slot->event_head];
        slot->event_head = (slot->event_head + 1U) %
                           AGE_EXT_HOOK_EVENT_CAPACITY;
        --slot->event_count;
        ++*count_out;
    }
    return AGE_OK;
}

void age_resident_ext_hook_release_owner(void *context,
                                           age_module_id_t owner)
{
    struct age_resident *resident = context;
    uint32_t index;

    for (index = 0U; index < AGE_EXT_MAX_HOOKS; ++index) {
        struct age_resident_hook_slot *slot =
            &age_resident_hooks.slots[index];

        if (!slot->in_use || slot->owner != owner)
            continue;
        if (slot->state == AGE_EXT_HOOK_STATE_ARMED &&
            !(slot->flags & AGE_EXT_HOOK_VERIFY_ONLY) &&
            resident && resident->kernel_profile_loaded) {
            uint64_t current = 0U;

            if (age_resident_ext_kernel_read(resident, slot->target, &current,
                                               sizeof(current)) == AGE_OK &&
                current == slot->replacement)
                (void)age_resident_ext_kernel_write(
                    resident, slot->target, &slot->original,
                    sizeof(slot->original));
        }
        age_resident_ext_zero(slot, sizeof(*slot));
    }
}

age_status_t age_resident_ext_display_info(
    void *context, struct age_ext_display_info *info_out)
{
    (void)context;
    if (!info_out)
        return AGE_EINVAL;
    age_resident_ext_zero(info_out, sizeof(*info_out));
    info_out->width = AGE_EXT_DISPLAY_WIDTH;
    info_out->height = AGE_EXT_DISPLAY_HEIGHT;
    info_out->stride = AGE_EXT_DISPLAY_WIDTH * 4U;
    info_out->format = AGE_EXT_FORMAT_ARGB8888;
    info_out->orientation = 0U;
    info_out->refresh_hz = AGE_EXT_DISPLAY_REFRESH_HZ;
    return AGE_OK;
}

age_status_t age_resident_ext_surface_create(
    void *context, age_module_id_t owner, uint32_t width, uint32_t height,
    uint32_t format, age_object_handle_t *surface_out, void **mapping_out,
    size_t *size_out)
{
    struct age_resident *resident = context;
    struct age_resident_ext_surface *surface = NULL;
    uint64_t bytes;
    size_t rounded;
    uint8_t *pixels;
    uint32_t index;

    if (!resident || !resident->arena.size || !owner ||
        !surface_out || !mapping_out || !size_out)
        return AGE_EINVAL;
    if (!width || !height || width > AGE_EXT_DISPLAY_WIDTH ||
        height > AGE_EXT_DISPLAY_HEIGHT ||
        format != AGE_EXT_FORMAT_ARGB8888)
        return AGE_EINVAL;
    bytes = (uint64_t)width * height * 4U;
    if (bytes > (uint64_t)AGE_EXT_DISPLAY_WIDTH *
                    AGE_EXT_DISPLAY_HEIGHT * 4U)
        return AGE_EINVAL;
    rounded = (size_t)((bytes + AGE_PAGE_SIZE - 1U) &
                       ~((uint64_t)AGE_PAGE_SIZE - 1U));
    for (index = 0; index < AGE_EXT_MAX_SURFACES; ++index) {
        if (!age_resident_ext.surfaces[index].in_use) {
            surface = &age_resident_ext.surfaces[index];
            break;
        }
    }
    if (!surface)
        return AGE_ENOSPC;
    pixels = age_arena_alloc(&resident->arena, rounded, AGE_PAGE_SIZE);
    if (!pixels)
        return AGE_ENOMEM;
    age_resident_ext_zero(pixels, rounded);
    age_resident_ext_zero(surface, sizeof(*surface));
    surface->in_use = true;
    surface->owner = owner;
    surface->width = width;
    surface->height = height;
    surface->format = format;
    surface->size = rounded;
    surface->pixels = pixels;
    *surface_out = AGE_EXT_SURFACE_HANDLE_BASE + index;
    *mapping_out = pixels;
    *size_out = rounded;
    return AGE_OK;
}

age_status_t age_resident_ext_surface_commit(
    void *context, age_module_id_t owner, age_object_handle_t surface_handle,
    const struct age_ext_rect *damage, uint32_t count)
{
    struct age_resident_ext_surface *surface;
    bool valid = false;
    uint32_t index;
    uint8_t *pixels;
    uint32_t i;

    (void)context;
    index = age_resident_ext_handle_index(surface_handle, &valid);
    if (!valid)
        return AGE_EINVAL;
    surface = &age_resident_ext.surfaces[index];
    if (!surface->in_use || surface->owner != owner)
        return AGE_ESTALE;
    if (surface->hidden)
        return AGE_ESTATE;
    if (damage && count) {
        for (i = 0; i < count; ++i) {
            int64_t x = damage[i].x;
            int64_t y = damage[i].y;
            int64_t w = damage[i].width;
            int64_t h = damage[i].height;

            if (x < 0 || y < 0 || w <= 0 || h <= 0 ||
                x + w > (int64_t)surface->width ||
                y + h > (int64_t)surface->height)
                return AGE_EINVAL;
        }
    }
    /* Bring-up backend: the module owns the mapped pixels; commit only
     * validates the frame and counts it.  A board backend flushes here. */
    pixels = surface->pixels;
    (void)pixels;
    surface->last_damage = count;
    ++surface->frames;
    return AGE_OK;
}

age_status_t age_resident_ext_surface_hide(
    void *context, age_module_id_t owner, age_object_handle_t surface_handle)
{
    struct age_resident_ext_surface *surface;
    bool valid = false;
    uint32_t index;

    (void)context;
    index = age_resident_ext_handle_index(surface_handle, &valid);
    if (!valid)
        return AGE_EINVAL;
    surface = &age_resident_ext.surfaces[index];
    if (!surface->in_use || surface->owner != owner)
        return AGE_ESTALE;
    surface->hidden = true;
    return AGE_OK;
}

age_status_t age_resident_ext_input_touch(
    void *context, age_module_id_t owner,
    const struct age_ext_touch_event *event)
{
    uint32_t slot;

    (void)context;
    if (!owner || !event)
        return AGE_EINVAL;
    if (event->slot < 0 || event->slot >= (int32_t)AGE_EXT_MAX_TOUCH_SLOTS ||
        event->screen_width <= 0 || event->screen_height <= 0 ||
        event->x < 0 || event->y < 0 ||
        event->x >= event->screen_width ||
        event->y >= event->screen_height ||
        event->action > AGE_EXT_TOUCH_UP) {
        ++age_resident_ext.touch_rejected;
        return AGE_EINVAL;
    }
    slot = (age_resident_ext.touch_head + age_resident_ext.touch_count) %
           AGE_EXT_MAX_TOUCH_EVENTS;
    if (age_resident_ext.touch_count < AGE_EXT_MAX_TOUCH_EVENTS)
        ++age_resident_ext.touch_count;
    else
        age_resident_ext.touch_head =
            (age_resident_ext.touch_head + 1U) % AGE_EXT_MAX_TOUCH_EVENTS;
    age_resident_ext.touch[slot] = *event;
    ++age_resident_ext.touch_total;
    return AGE_OK;
}

age_status_t age_resident_ext_input_gyro(
    void *context, age_module_id_t owner, int32_t x, int32_t y, int32_t z,
    uint32_t enable)
{
    (void)context;
    if (!owner || enable > 1U)
        return AGE_EINVAL;
    if (enable) {
        age_resident_ext.gyro_x += x;
        age_resident_ext.gyro_y += y;
        age_resident_ext.gyro_z += z;
        ++age_resident_ext.gyro_total;
    }
    return AGE_OK;
}

void age_resident_ext_release_owner(void *context, age_module_id_t owner)
{
    struct age_resident *resident = context;
    uint32_t index;

    (void)resident;
    for (index = 0; index < AGE_EXT_MAX_SURFACES; ++index) {
        struct age_resident_ext_surface *surface =
            &age_resident_ext.surfaces[index];

        if (surface->in_use && surface->owner == owner) {
            if (resident && resident->arena.size && surface->pixels &&
                surface->size)
                (void)age_arena_free(&resident->arena, surface->pixels);
            age_resident_ext_zero(surface, sizeof(*surface));
        }
    }
    ++age_resident_ext.releases;
    age_resident_ext_hook_release_owner(context, owner);
}
