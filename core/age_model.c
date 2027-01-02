#include "age/model.h"

#define AGE_MODEL_DEFAULT_OBJECTS 256U
#define AGE_MODEL_DEFAULT_MODULE_WALK 4096U
#define AGE_MAPLE_NODE_MASK 0xffULL
#define AGE_MAPLE_ROOT_NODE 0x02ULL
#define AGE_MAPLE_TYPE_SHIFT 3U
#define AGE_MAPLE_TYPE_MASK 0x0fU
#define AGE_MAPLE_LEAF_64 1U
#define AGE_MAPLE_RANGE_64 2U
#define AGE_MAPLE_ARANGE_64 3U
#define AGE_MAPLE_RANGE_SLOTS 32U
#define AGE_MAPLE_ARANGE_SLOTS 21U
#define AGE_MAPLE_RANGE_SLOT_OFFSET 256U
#define AGE_MAPLE_ARANGE_SLOT_OFFSET 168U
#define AGE_MAPLE_META_OFFSET 504U
#define AGE_MAPLE_RESERVED_RANGE 4096U

struct age_model_maple_frame {
    uint64_t encoded;
    uint64_t node;
    uint32_t slot_offset;
    uint16_t index;
    uint16_t count;
    uint8_t leaf;
    uint8_t reserved[7];
};

struct age_model_task_object {
    struct age_kernel_process process;
    uint64_t trace_epoch;
    char comm[AGE_MODEL_COMM_SIZE];
};

struct age_model_mm_object {
    age_object_handle_t task;
    uint64_t mm_va;
    uint64_t root_physical;
    uint64_t trace_epoch;
};

struct age_model_vma_object {
    age_object_handle_t mm;
    uint64_t vma_va;
    uint64_t start;
    uint64_t end;
    uint64_t trace_epoch;
};

struct age_model_region_cursor_object {
    age_object_handle_t mm;
    uint64_t mm_va;
    uint64_t maple_root;
    uint64_t trace_epoch;
    uint64_t direct_vma;
    uint64_t pending_vma;
    uint32_t depth;
    uint8_t direct_pending;
    uint8_t finished;
    uint8_t reserved[2];
    struct age_model_maple_frame frames[AGE_MODEL_MAX_MAPLE_DEPTH];
};

struct age_model_module_object {
    uint64_t module_va;
    uint64_t trace_epoch;
    struct age_module_info info;
};

struct age_model_module_cursor_object {
    uint64_t head_va;
    uint64_t first_node;
    uint64_t next_node;
    uint64_t trace_epoch;
    uint32_t walked;
};

struct age_model_object {
    age_module_id_t owner;
    uint64_t trace_epoch;
    uint32_t generation;
    uint16_t type;
    uint16_t in_use;
    union {
        struct age_model_task_object task;
        struct age_model_mm_object mm;
        struct age_model_vma_object vma;
        struct age_model_region_cursor_object region_cursor;
        struct age_model_module_object module;
        struct age_model_module_cursor_object module_cursor;
    } value;
};

struct age_model {
    struct age_trace *trace;
    struct age_model_allocator allocator;
    struct age_model_object *objects;
    uint32_t object_capacity;
    uint32_t max_module_walk;
    uint32_t next_generation;
};

struct age_model_reader {
    struct age_model *model;
    const struct age_trace_snapshot *snapshot;
};

struct age_model_snapshot_scope {
    struct age_trace_snapshot local;
    const struct age_trace_snapshot *snapshot;
    uint8_t local_active;
};

static age_status_t age_model_read_file_path(
    struct age_model *model,
    const struct age_trace_snapshot *snapshot,
    uint64_t file_va,
    char *path,
    size_t capacity);

static void age_model_zero(void *address, size_t size)
{
    uint8_t *bytes = address;

    while (size--)
        *bytes++ = 0U;
}

static void age_model_copy(void *destination, const void *source, size_t size)
{
    uint8_t *out = destination;
    const uint8_t *in = source;

    while (size--)
        *out++ = *in++;
}

static bool age_model_add(uint64_t left, uint64_t right,
                            uint64_t *result)
{
    if (!result || left > UINT64_MAX - right)
        return false;
    *result = left + right;
    return true;
}

static age_status_t age_model_snapshot_acquire(
    struct age_model *model,
    const struct age_trace_snapshot *snapshot,
    struct age_model_snapshot_scope *scope)
{
    if (!model || !model->trace || !scope)
        return AGE_EINVAL;
    age_model_zero(scope, sizeof(*scope));
    if (snapshot) {
        scope->snapshot = snapshot;
        return AGE_OK;
    }
    {
        age_status_t status = age_trace_snapshot_begin(
            model->trace, &scope->local);

        if (status != AGE_OK)
            return status;
    }
    scope->snapshot = &scope->local;
    scope->local_active = 1U;
    return AGE_OK;
}

static age_status_t age_model_snapshot_release(
    struct age_model *model,
    struct age_model_snapshot_scope *scope,
    age_status_t status)
{
    age_status_t end_status;

    if (!scope || !scope->local_active)
        return status;
    end_status = age_trace_snapshot_end(model->trace, &scope->local);
    scope->local_active = 0U;
    return status == AGE_OK ? end_status : status;
}

static age_status_t age_model_read_physical(void *context,
                                                uint64_t physical,
                                                void *buffer,
                                                size_t size)
{
    const struct age_model_reader *reader = context;

    if (!reader || !reader->model)
        return AGE_EINVAL;
    return age_trace_phys_read(reader->model->trace, reader->snapshot,
                                 physical, buffer, size);
}

static age_status_t age_model_read_kernel(
    struct age_model *model,
    const struct age_trace_snapshot *snapshot,
    uint64_t virtual_address,
    void *buffer,
    size_t size)
{
    uint64_t physical;

    if (!model || (!buffer && size) ||
        (size && virtual_address > UINT64_MAX - (size - 1U)))
        return AGE_EINVAL;
    if (!size)
        return AGE_OK;
    if (age_kernel_profile_va_to_pa(&model->trace->profile, virtual_address,
                                      &physical) == AGE_OK)
        return age_trace_phys_read(model->trace, snapshot, physical, buffer,
                                     size);
    return age_trace_read_virtual(model->trace, snapshot, 0U,
                                    virtual_address, buffer, size);
}

static age_status_t age_model_read_field(
    struct age_model *model,
    const struct age_trace_snapshot *snapshot,
    uint64_t base,
    uint32_t offset,
    void *buffer,
    size_t size)
{
    uint64_t address;

    if (!age_model_add(base, offset, &address))
        return AGE_ECORRUPT;
    return age_model_read_kernel(model, snapshot, address, buffer, size);
}

static uint32_t age_model_next_generation(struct age_model *model)
{
    model->next_generation = (model->next_generation + 1U) & 0x7fffffffU;
    if (!model->next_generation)
        model->next_generation = 1U;
    return model->next_generation;
}

static age_object_handle_t age_model_handle(uint32_t index,
                                                uint32_t generation)
{
    return ((uint64_t)generation << 32) | ((uint64_t)index + 1U);
}

static struct age_model_object *age_model_object_allocate(
    struct age_model *model,
    age_module_id_t owner,
    uint16_t type,
    age_object_handle_t *handle_out)
{
    uint32_t index;

    if (!model || !owner || !type || !handle_out)
        return NULL;
    for (index = 0; index < model->object_capacity; ++index) {
        struct age_model_object *object = &model->objects[index];

        if (object->in_use)
            continue;
        age_model_zero(object, sizeof(*object));
        object->owner = owner;
        object->type = type;
        object->in_use = 1U;
        object->generation = age_model_next_generation(model);
        object->trace_epoch = model->trace->epoch;
        *handle_out = age_model_handle(index, object->generation);
        return object;
    }
    return NULL;
}

static struct age_model_object *age_model_object_get(
    struct age_model *model,
    age_module_id_t owner,
    age_object_handle_t handle,
    uint16_t type)
{
    uint32_t index;
    uint32_t generation;
    struct age_model_object *object;

    if (!model || !owner || !handle)
        return NULL;
    index = (uint32_t)handle;
    generation = (uint32_t)(handle >> 32);
    if (!index || index > model->object_capacity || !generation)
        return NULL;
    object = &model->objects[index - 1U];
    if (!object->in_use || object->owner != owner ||
        object->generation != generation || (type && object->type != type))
        return NULL;
    return object;
}

static void age_model_object_release(struct age_model_object *object)
{
    if (object)
        age_model_zero(object, sizeof(*object));
}

static age_status_t age_model_object_current(
    const struct age_model *model,
    const struct age_model_object *object)
{
    if (!model || !object)
        return AGE_EINVAL;
    return object->trace_epoch == model->trace->epoch ? AGE_OK
                                                      : AGE_ESTALE;
}

static size_t age_model_string_length(const char *string, size_t maximum)
{
    size_t length = 0U;

    if (!string)
        return 0U;
    while (length < maximum && string[length])
        ++length;
    return length;
}

static bool age_model_string_equal(const char *left, const char *right,
                                     size_t maximum)
{
    size_t index;

    if (!left || !right)
        return false;
    for (index = 0; index < maximum; ++index) {
        if (left[index] != right[index])
            return false;
        if (!left[index])
            return true;
    }
    return false;
}

void age_model_default_config(struct age_model_config *config)
{
    if (!config)
        return;
    age_model_zero(config, sizeof(*config));
    config->abi_version = AGE_MODEL_ABI_VERSION;
    config->struct_size = sizeof(*config);
    config->max_objects = AGE_MODEL_DEFAULT_OBJECTS;
    config->max_module_walk = AGE_MODEL_DEFAULT_MODULE_WALK;
}

age_status_t age_model_create(
    struct age_trace *trace,
    const struct age_model_allocator *allocator,
    const struct age_model_config *config,
    struct age_model **model_out)
{
    struct age_model_config default_config;
    struct age_model *model;
    size_t object_bytes;

    if (!trace || !allocator || !allocator->alloc || !allocator->free ||
        !model_out)
        return AGE_EINVAL;
    if (!config) {
        age_model_default_config(&default_config);
        config = &default_config;
    }
    if (config->abi_version != AGE_MODEL_ABI_VERSION ||
        config->struct_size < sizeof(*config) || !config->max_objects ||
        !config->max_module_walk ||
        config->max_objects > UINT32_MAX / sizeof(struct age_model_object))
        return AGE_EINVAL;
    object_bytes = (size_t)config->max_objects *
                   sizeof(struct age_model_object);
    model = allocator->alloc(allocator->context, sizeof(*model),
                             sizeof(void *));
    if (!model)
        return AGE_ENOMEM;
    age_model_zero(model, sizeof(*model));
    model->objects = allocator->alloc(allocator->context, object_bytes,
                                      sizeof(void *));
    if (!model->objects) {
        allocator->free(allocator->context, model, sizeof(*model));
        return AGE_ENOMEM;
    }
    age_model_zero(model->objects, object_bytes);
    model->trace = trace;
    model->allocator = *allocator;
    model->object_capacity = config->max_objects;
    model->max_module_walk = config->max_module_walk;
    *model_out = model;
    return AGE_OK;
}

void age_model_destroy(struct age_model *model)
{
    struct age_model_allocator allocator;
    size_t object_bytes;

    if (!model)
        return;
    object_bytes = (size_t)model->object_capacity *
                   sizeof(struct age_model_object);
    allocator = model->allocator;
    age_model_zero(model->objects, object_bytes);
    allocator.free(allocator.context, model->objects, object_bytes);
    age_model_zero(model, sizeof(*model));
    allocator.free(allocator.context, model, sizeof(*model));
}

static void age_model_task_info_fill(
    age_object_handle_t handle,
    const struct age_model_task_object *task,
    struct age_task_info *info)
{
    age_model_zero(info, sizeof(*info));
    info->abi_version = AGE_MODEL_ABI_VERSION;
    info->struct_size = sizeof(*info);
    info->task = handle;
    info->pid = task->process.pid;
    info->tgid = task->process.tgid;
    info->start_boottime = task->process.start_boottime;
    age_model_copy(info->comm, task->comm, sizeof(info->comm));
}

age_status_t age_model_task_open(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    const struct age_task_selector *selector,
    age_object_handle_t *task_out,
    struct age_task_info *info_out)
{
    struct age_model_snapshot_scope scope;
    struct age_model_reader reader;
    struct age_kernel_process process;
    struct age_model_object *object;
    age_object_handle_t handle;
    age_status_t status;

    if (!model || !owner || !selector || !task_out ||
        selector->abi_version != AGE_TASK_ABI_VERSION ||
        selector->struct_size < sizeof(*selector) || !selector->pid ||
        (selector->flags & ~AGE_TASK_REQUIRE_START_TIME) ||
        ((selector->flags & AGE_TASK_REQUIRE_START_TIME) &&
         !selector->start_time))
        return AGE_EINVAL;
    if ((selector->flags & AGE_TASK_REQUIRE_START_TIME) &&
        (!model->trace->profile.clock_hz ||
         !model->trace->profile.offsets.task_start_boottime))
        return AGE_ENOTSUP;
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    reader.model = model;
    reader.snapshot = scope.snapshot;
    status = age_kernel_find_process(
        &model->trace->profile, age_model_read_physical, &reader,
        selector->pid,
        (selector->flags & AGE_TASK_REQUIRE_START_TIME)
            ? selector->start_time
            : 0U,
        &process);
    if (status != AGE_OK)
        return age_model_snapshot_release(model, &scope, status);
    object = age_model_object_allocate(model, owner,
                                         AGE_MODEL_OBJECT_TASK, &handle);
    if (!object)
        return age_model_snapshot_release(model, &scope, AGE_ENOSPC);
    object->value.task.process = process;
    object->value.task.trace_epoch = model->trace->epoch;
    if (model->trace->profile.offsets.task_comm) {
        status = age_model_read_field(
            model, scope.snapshot, process.task_va,
            model->trace->profile.offsets.task_comm,
            object->value.task.comm, sizeof(object->value.task.comm) - 1U);
        if (status != AGE_OK) {
            age_model_object_release(object);
            return age_model_snapshot_release(model, &scope, status);
        }
    }
    *task_out = handle;
    if (info_out)
        age_model_task_info_fill(handle, &object->value.task, info_out);
    return age_model_snapshot_release(model, &scope, AGE_OK);
}

age_status_t age_model_task_info(
    struct age_model *model,
    age_module_id_t owner,
    age_object_handle_t task,
    struct age_task_info *info_out)
{
    struct age_model_object *object = age_model_object_get(
        model, owner, task, AGE_MODEL_OBJECT_TASK);
    age_status_t status;

    if (!object || !info_out)
        return AGE_EINVAL;
    status = age_model_object_current(model, object);
    if (status != AGE_OK)
        return status;
    age_model_task_info_fill(task, &object->value.task, info_out);
    return AGE_OK;
}

age_status_t age_model_mm_open(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t task,
    age_object_handle_t *mm_out,
    struct age_mm_info *info_out)
{
    struct age_model_snapshot_scope scope;
    struct age_model_object *task_object = age_model_object_get(
        model, owner, task, AGE_MODEL_OBJECT_TASK);
    struct age_model_object *mm_object;
    age_object_handle_t handle;
    age_status_t status;

    if (!task_object || !mm_out)
        return AGE_EINVAL;
    status = age_model_object_current(model, task_object);
    if (status != AGE_OK)
        return status;
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    mm_object = age_model_object_allocate(model, owner,
                                            AGE_MODEL_OBJECT_MM, &handle);
    if (!mm_object)
        return age_model_snapshot_release(model, &scope, AGE_ENOSPC);
    mm_object->value.mm.task = task;
    mm_object->value.mm.mm_va = task_object->value.task.process.mm_va;
    mm_object->value.mm.root_physical =
        task_object->value.task.process.pgd_pa;
    mm_object->value.mm.trace_epoch = model->trace->epoch;
    *mm_out = handle;
    if (info_out) {
        age_model_zero(info_out, sizeof(*info_out));
        info_out->abi_version = AGE_MODEL_ABI_VERSION;
        info_out->struct_size = sizeof(*info_out);
        info_out->mm = handle;
        info_out->task = task;
        info_out->trace_epoch = model->trace->epoch;
    }
    return age_model_snapshot_release(model, &scope, AGE_OK);
}

static age_status_t age_model_task_memory(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t task,
    uint64_t virtual_address,
    void *buffer,
    size_t size,
    bool write)
{
    struct age_model_snapshot_scope scope;
    struct age_model_object *object = age_model_object_get(
        model, owner, task, AGE_MODEL_OBJECT_TASK);
    age_status_t status;

    if (!object || (!buffer && size))
        return AGE_EINVAL;
    status = age_model_object_current(model, object);
    if (status != AGE_OK)
        return status;
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    if (write) {
        status = age_trace_write_virtual(
            model->trace, scope.snapshot,
            object->value.task.process.pgd_pa, virtual_address, buffer, size);
    } else {
        status = age_trace_read_virtual(
            model->trace, scope.snapshot,
            object->value.task.process.pgd_pa, virtual_address, buffer, size);
    }
    return age_model_snapshot_release(model, &scope, status);
}

age_status_t age_model_task_read(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t task,
    uint64_t virtual_address,
    void *buffer,
    size_t size)
{
    return age_model_task_memory(model, owner, snapshot, task,
                                   virtual_address, buffer, size, false);
}

age_status_t age_model_task_write(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t task,
    uint64_t virtual_address,
    const void *buffer,
    size_t size)
{
    return age_model_task_memory(model, owner, snapshot, task,
                                   virtual_address, (void *)buffer, size, true);
}

age_status_t age_model_vaddr_to_paddr(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t task,
    uint64_t virtual_address,
    struct age_page_mapping *mapping_out)
{
    struct age_model_snapshot_scope scope;
    struct age_model_object *object = age_model_object_get(
        model, owner, task, AGE_MODEL_OBJECT_TASK);
    struct age_arm64_translation translation;
    age_status_t status;

    if (!object || !mapping_out)
        return AGE_EINVAL;
    status = age_model_object_current(model, object);
    if (status != AGE_OK)
        return status;
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    status = age_trace_translate(model->trace, scope.snapshot,
                                   object->value.task.process.pgd_pa,
                                   virtual_address, &translation);
    if (status == AGE_OK) {
        mapping_out->virtual_address = virtual_address;
        mapping_out->physical_address = translation.physical;
        mapping_out->page_size = translation.page_size;
        mapping_out->descriptor = translation.descriptor;
        mapping_out->level = translation.level;
        mapping_out->access = translation.access;
    }
    return age_model_snapshot_release(model, &scope, status);
}

static age_status_t age_model_maple_frame(
    struct age_model *model,
    const struct age_trace_snapshot *snapshot,
    uint64_t encoded,
    struct age_model_maple_frame *frame)
{
    uint32_t type = (uint32_t)((encoded >> AGE_MAPLE_TYPE_SHIFT) &
                               AGE_MAPLE_TYPE_MASK);
    uint8_t end;

    if (!frame || !(encoded & AGE_MAPLE_ROOT_NODE))
        return AGE_ECORRUPT;
    age_model_zero(frame, sizeof(*frame));
    frame->encoded = encoded;
    frame->node = encoded & ~AGE_MAPLE_NODE_MASK;
    if (!frame->node)
        return AGE_ECORRUPT;
    if (type == AGE_MAPLE_LEAF_64 || type == AGE_MAPLE_RANGE_64) {
        frame->slot_offset = AGE_MAPLE_RANGE_SLOT_OFFSET;
        frame->count = AGE_MAPLE_RANGE_SLOTS;
        frame->leaf = type == AGE_MAPLE_LEAF_64;
    } else if (type == AGE_MAPLE_ARANGE_64) {
        frame->slot_offset = AGE_MAPLE_ARANGE_SLOT_OFFSET;
        frame->count = AGE_MAPLE_ARANGE_SLOTS;
    } else {
        return AGE_ENOTSUP;
    }
    if (age_model_read_field(model, snapshot, frame->node,
                               AGE_MAPLE_META_OFFSET, &end,
                               sizeof(end)) != AGE_OK)
        return AGE_ECORRUPT;
    if (end >= frame->count)
        return AGE_ECORRUPT;
    frame->count = (uint16_t)end + 1U;
    return AGE_OK;
}

static age_status_t age_model_maple_next(
    struct age_model *model,
    const struct age_trace_snapshot *snapshot,
    struct age_model_region_cursor_object *cursor,
    uint64_t *vma_out)
{
    if (cursor->direct_pending) {
        cursor->direct_pending = 0U;
        *vma_out = cursor->direct_vma;
        return AGE_OK;
    }
    while (cursor->depth) {
        struct age_model_maple_frame *frame =
            &cursor->frames[cursor->depth - 1U];
        uint64_t entry;
        uint64_t slot_address;
        age_status_t status;

        if (frame->index >= frame->count) {
            --cursor->depth;
            continue;
        }
        if (!age_model_add(frame->node, frame->slot_offset,
                             &slot_address) ||
            !age_model_add(slot_address,
                             (uint64_t)frame->index * sizeof(uint64_t),
                             &slot_address))
            return AGE_ECORRUPT;
        ++frame->index;
        status = age_model_read_kernel(model, snapshot, slot_address,
                                         &entry, sizeof(entry));
        if (status != AGE_OK)
            return status;
        if (!entry)
            continue;
        if (frame->leaf) {
            if (entry < AGE_MAPLE_RESERVED_RANGE || (entry & 7U))
                continue;
            *vma_out = entry;
            return AGE_OK;
        }
        if (cursor->depth >= AGE_MODEL_MAX_MAPLE_DEPTH)
            return AGE_ENOSPC;
        status = age_model_maple_frame(
            model, snapshot, entry, &cursor->frames[cursor->depth]);
        if (status != AGE_OK)
            return status;
        ++cursor->depth;
    }
    cursor->finished = 1U;
    return AGE_ENOENT;
}

static age_status_t age_model_maple_root(
    struct age_model *model,
    const struct age_trace_snapshot *snapshot,
    uint64_t mm_va,
    uint64_t *root_out)
{
    uint64_t tree_va;
    uint64_t root_va;

    if (!age_model_add(mm_va, model->trace->profile.offsets.mm_mt,
                         &tree_va) ||
        !age_model_add(tree_va,
                         model->trace->profile.offsets.mm_mt_root,
                         &root_va))
        return AGE_ECORRUPT;
    return age_model_read_kernel(model, snapshot, root_va, root_out,
                                   sizeof(*root_out));
}

age_status_t age_model_regions_begin(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t mm,
    age_object_handle_t *cursor_out)
{
    struct age_model_snapshot_scope scope;
    struct age_model_object *mm_object = age_model_object_get(
        model, owner, mm, AGE_MODEL_OBJECT_MM);
    struct age_model_object *cursor_object;
    age_object_handle_t handle;
    uint64_t root;
    age_status_t status;

    if (!mm_object || !cursor_out)
        return AGE_EINVAL;
    if (!(model->trace->profile.flags &
          AGE_KERNEL_PROFILE_HAS_VMA_MODEL))
        return AGE_ENOTSUP;
    status = age_model_object_current(model, mm_object);
    if (status != AGE_OK)
        return status;
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    status = age_model_maple_root(model, scope.snapshot,
                                    mm_object->value.mm.mm_va, &root);
    if (status != AGE_OK)
        return age_model_snapshot_release(model, &scope, status);
    cursor_object = age_model_object_allocate(
        model, owner, AGE_MODEL_OBJECT_REGION_CURSOR, &handle);
    if (!cursor_object)
        return age_model_snapshot_release(model, &scope, AGE_ENOSPC);
    cursor_object->value.region_cursor.mm = mm;
    cursor_object->value.region_cursor.mm_va = mm_object->value.mm.mm_va;
    cursor_object->value.region_cursor.maple_root = root;
    cursor_object->value.region_cursor.trace_epoch = model->trace->epoch;
    if (!root) {
        cursor_object->value.region_cursor.finished = 1U;
    } else if (!(root & AGE_MAPLE_ROOT_NODE)) {
        if (root < AGE_MAPLE_RESERVED_RANGE || (root & 7U)) {
            age_model_object_release(cursor_object);
            return age_model_snapshot_release(model, &scope,
                                                AGE_ECORRUPT);
        }
        cursor_object->value.region_cursor.direct_vma = root;
        cursor_object->value.region_cursor.direct_pending = 1U;
    } else {
        status = age_model_maple_frame(
            model, scope.snapshot, root,
            &cursor_object->value.region_cursor.frames[0]);
        if (status != AGE_OK) {
            age_model_object_release(cursor_object);
            return age_model_snapshot_release(model, &scope, status);
        }
        cursor_object->value.region_cursor.depth = 1U;
    }
    *cursor_out = handle;
    return age_model_snapshot_release(model, &scope, AGE_OK);
}

static age_status_t age_model_file_identity(
    struct age_model *model,
    const struct age_trace_snapshot *snapshot,
    uint64_t file_va,
    struct age_file_identity *identity)
{
    const struct age_kernel_offsets *offsets =
        &model->trace->profile.offsets;
    uint64_t inode_va;
    uint64_t super_va;
    age_status_t status;

    age_model_zero(identity, sizeof(*identity));
    if (!file_va || !offsets->file_f_inode || !offsets->inode_i_ino)
        return AGE_OK;
    status = age_model_read_field(model, snapshot, file_va,
                                    offsets->file_f_inode, &inode_va,
                                    sizeof(inode_va));
    if (status != AGE_OK || !inode_va)
        return status == AGE_OK ? AGE_ECORRUPT : status;
    status = age_model_read_field(model, snapshot, inode_va,
                                    offsets->inode_i_ino, &identity->inode,
                                    sizeof(identity->inode));
    if (status != AGE_OK)
        return status;
    if (offsets->inode_i_generation) {
        uint32_t generation;

        status = age_model_read_field(
            model, snapshot, inode_va, offsets->inode_i_generation,
            &generation, sizeof(generation));
        if (status != AGE_OK)
            return status;
        identity->generation = generation;
    }
    if (offsets->inode_i_sb && offsets->super_block_s_dev) {
        status = age_model_read_field(model, snapshot, inode_va,
                                        offsets->inode_i_sb, &super_va,
                                        sizeof(super_va));
        if (status != AGE_OK || !super_va)
            return status == AGE_OK ? AGE_ECORRUPT : status;
        status = age_model_read_field(
            model, snapshot, super_va, offsets->super_block_s_dev,
            &identity->device, sizeof(identity->device));
        if (status != AGE_OK)
            return status;
    }
    identity->valid = 1U;
    return AGE_OK;
}

static age_status_t age_model_region_read(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t mm,
    uint64_t vma_va,
    struct age_memory_region *region)
{
    const struct age_kernel_offsets *offsets =
        &model->trace->profile.offsets;
    struct age_model_object *vma_object;
    age_object_handle_t handle;
    uint64_t file_va = 0U;
    age_status_t status;

    vma_object = age_model_object_allocate(model, owner,
                                             AGE_MODEL_OBJECT_VMA, &handle);
    if (!vma_object)
        return AGE_ENOSPC;
    age_model_zero(region, sizeof(*region));
    status = age_model_read_field(model, snapshot, vma_va,
                                    offsets->vma_vm_start, &region->start,
                                    sizeof(region->start));
    if (status == AGE_OK)
        status = age_model_read_field(model, snapshot, vma_va,
                                        offsets->vma_vm_end, &region->end,
                                        sizeof(region->end));
    if (status == AGE_OK)
        status = age_model_read_field(model, snapshot, vma_va,
                                        offsets->vma_vm_flags, &region->flags,
                                        sizeof(region->flags));
    if (status == AGE_OK && offsets->vma_vm_file)
        status = age_model_read_field(model, snapshot, vma_va,
                                        offsets->vma_vm_file, &file_va,
                                        sizeof(file_va));
    if (status == AGE_OK)
        status = age_model_file_identity(model, snapshot, file_va,
                                           &region->file);
    if (status == AGE_OK && file_va &&
        (model->trace->profile.flags & AGE_KERNEL_PROFILE_HAS_VMA_PATH))
        (void)age_model_read_file_path(model, snapshot, file_va,
                                         region->name, sizeof(region->name));
    if (status != AGE_OK || region->start >= region->end) {
        age_model_object_release(vma_object);
        return status == AGE_OK ? AGE_ECORRUPT : status;
    }
    vma_object->value.vma.mm = mm;
    vma_object->value.vma.vma_va = vma_va;
    vma_object->value.vma.start = region->start;
    vma_object->value.vma.end = region->end;
    vma_object->value.vma.trace_epoch = model->trace->epoch;
    region->vma = handle;
    return AGE_OK;
}

age_status_t age_model_regions_next(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t cursor,
    struct age_memory_region *regions,
    uint32_t capacity,
    uint32_t *count_out)
{
    struct age_model_snapshot_scope scope;
    struct age_model_object *object = age_model_object_get(
        model, owner, cursor, AGE_MODEL_OBJECT_REGION_CURSOR);
    uint32_t count = 0U;
    uint64_t current_root;
    age_status_t status;

    if (!object || (!regions && capacity) || !capacity || !count_out)
        return AGE_EINVAL;
    *count_out = 0U;
    status = age_model_object_current(model, object);
    if (status != AGE_OK)
        return status;
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    while (count < capacity && !object->value.region_cursor.finished) {
        uint64_t vma_va = object->value.region_cursor.pending_vma;

        if (!vma_va) {
            status = age_model_maple_next(
                model, scope.snapshot, &object->value.region_cursor, &vma_va);
            if (status == AGE_ENOENT)
                break;
            if (status != AGE_OK)
                return age_model_snapshot_release(model, &scope, status);
            object->value.region_cursor.pending_vma = vma_va;
        }
        status = age_model_region_read(
            model, owner, scope.snapshot, object->value.region_cursor.mm,
            vma_va, &regions[count]);
        if (status != AGE_OK)
            return age_model_snapshot_release(model, &scope, status);
        object->value.region_cursor.pending_vma = 0U;
        ++count;
    }
    status = age_model_maple_root(
        model, scope.snapshot, object->value.region_cursor.mm_va,
        &current_root);
    if (status == AGE_OK &&
        current_root != object->value.region_cursor.maple_root)
        status = AGE_ESTALE;
    *count_out = count;
    return age_model_snapshot_release(model, &scope, status);
}

static age_status_t age_model_module_head(
    struct age_model *model,
    const struct age_trace_snapshot *snapshot,
    uint64_t *next_out)
{
    return age_model_read_kernel(
        model, snapshot, model->trace->profile.modules_head_va, next_out,
        sizeof(*next_out));
}

age_status_t age_model_modules_begin(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t *cursor_out)
{
    struct age_model_snapshot_scope scope;
    struct age_model_object *object;
    age_object_handle_t handle;
    uint64_t first;
    age_status_t status;

    if (!model || !owner || !cursor_out)
        return AGE_EINVAL;
    if (!(model->trace->profile.flags &
          AGE_KERNEL_PROFILE_HAS_MODULE_MODEL))
        return AGE_ENOTSUP;
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    status = age_model_module_head(model, scope.snapshot, &first);
    if (status != AGE_OK)
        return age_model_snapshot_release(model, &scope, status);
    object = age_model_object_allocate(
        model, owner, AGE_MODEL_OBJECT_MODULE_CURSOR, &handle);
    if (!object)
        return age_model_snapshot_release(model, &scope, AGE_ENOSPC);
    object->value.module_cursor.head_va =
        model->trace->profile.modules_head_va;
    object->value.module_cursor.first_node = first;
    object->value.module_cursor.next_node = first;
    object->value.module_cursor.trace_epoch = model->trace->epoch;
    *cursor_out = handle;
    return age_model_snapshot_release(model, &scope, AGE_OK);
}

static age_status_t age_model_module_read(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    uint64_t list_node,
    struct age_module_info *info)
{
    const struct age_kernel_offsets *offsets =
        &model->trace->profile.offsets;
    struct age_model_object *object;
    age_object_handle_t handle;
    uint64_t module_va;
    size_t name_size;
    age_status_t status;

    if (list_node < offsets->module_list)
        return AGE_ECORRUPT;
    module_va = list_node - offsets->module_list;
    object = age_model_object_allocate(model, owner,
                                         AGE_MODEL_OBJECT_MODULE, &handle);
    if (!object)
        return AGE_ENOSPC;
    age_model_zero(info, sizeof(*info));
    name_size = offsets->module_name_size;
    if (name_size >= sizeof(info->name))
        name_size = sizeof(info->name) - 1U;
    status = age_model_read_field(model, snapshot, module_va,
                                    offsets->module_name, info->name,
                                    name_size);
    if (status == AGE_OK && offsets->module_state)
        status = age_model_read_field(model, snapshot, module_va,
                                        offsets->module_state, &info->state,
                                        sizeof(info->state));
    if (status == AGE_OK && offsets->module_text_base)
        status = age_model_read_field(
            model, snapshot, module_va, offsets->module_text_base,
            &info->text_base, sizeof(info->text_base));
    if (status == AGE_OK && offsets->module_text_size)
        status = age_model_read_field(
            model, snapshot, module_va, offsets->module_text_size,
            &info->text_size, sizeof(info->text_size));
    if (status == AGE_OK && offsets->module_data_base)
        status = age_model_read_field(
            model, snapshot, module_va, offsets->module_data_base,
            &info->data_base, sizeof(info->data_base));
    if (status == AGE_OK && offsets->module_data_size)
        status = age_model_read_field(
            model, snapshot, module_va, offsets->module_data_size,
            &info->data_size, sizeof(info->data_size));
    if (status != AGE_OK || !age_model_string_length(info->name,
                                                          sizeof(info->name))) {
        age_model_object_release(object);
        return status == AGE_OK ? AGE_ECORRUPT : status;
    }
    info->module = handle;
    object->value.module.module_va = module_va;
    object->value.module.trace_epoch = model->trace->epoch;
    object->value.module.info = *info;
    return AGE_OK;
}

age_status_t age_model_modules_next(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t cursor,
    struct age_module_info *modules,
    uint32_t capacity,
    uint32_t *count_out)
{
    struct age_model_snapshot_scope scope;
    struct age_model_object *object = age_model_object_get(
        model, owner, cursor, AGE_MODEL_OBJECT_MODULE_CURSOR);
    uint32_t count = 0U;
    age_status_t status;

    if (!object || (!modules && capacity) || !capacity || !count_out)
        return AGE_EINVAL;
    *count_out = 0U;
    status = age_model_object_current(model, object);
    if (status != AGE_OK)
        return status;
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    while (count < capacity &&
           object->value.module_cursor.next_node !=
               object->value.module_cursor.head_va) {
        uint64_t node = object->value.module_cursor.next_node;
        uint64_t next;

        if (!node || object->value.module_cursor.walked >=
                         model->max_module_walk) {
            status = AGE_ECORRUPT;
            break;
        }
        status = age_model_read_kernel(model, scope.snapshot, node, &next,
                                         sizeof(next));
        if (status != AGE_OK)
            break;
        status = age_model_module_read(model, owner, scope.snapshot, node,
                                         &modules[count]);
        if (status != AGE_OK)
            break;
        object->value.module_cursor.next_node = next;
        ++object->value.module_cursor.walked;
        ++count;
    }
    *count_out = count;
    return age_model_snapshot_release(model, &scope, status);
}

age_status_t age_model_module_find(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    const char *name,
    age_object_handle_t *module_out,
    struct age_module_info *info_out)
{
    age_object_handle_t cursor;
    age_status_t status;

    if (!name || !age_model_string_length(name,
                                             AGE_MODEL_MODULE_NAME_SIZE) ||
        !module_out)
        return AGE_EINVAL;
    *module_out = AGE_OBJECT_HANDLE_INVALID;
    status = age_model_modules_begin(model, owner, snapshot, &cursor);
    if (status != AGE_OK)
        return status;
    for (;;) {
        struct age_module_info info;
        uint32_t count;

        status = age_model_modules_next(model, owner, snapshot, cursor,
                                          &info, 1U, &count);
        if (status != AGE_OK || !count)
            break;
        if (age_model_string_equal(info.name, name,
                                     AGE_MODEL_MODULE_NAME_SIZE)) {
            *module_out = info.module;
            if (info_out)
                *info_out = info;
            status = AGE_OK;
            break;
        }
        (void)age_model_handle_close(model, owner, info.module);
    }
    (void)age_model_handle_close(model, owner, cursor);
    return status == AGE_OK && !*module_out ? AGE_ENOENT : status;
}

age_status_t age_model_handle_close(
    struct age_model *model,
    age_module_id_t owner,
    age_object_handle_t handle)
{
    struct age_model_object *object = age_model_object_get(
        model, owner, handle, 0U);

    if (!object)
        return AGE_EINVAL;
    age_model_object_release(object);
    return AGE_OK;
}

void age_model_release_owner(struct age_model *model,
                               age_module_id_t owner)
{
    uint32_t index;

    if (!model || !owner)
        return;
    for (index = 0; index < model->object_capacity; ++index) {
        if (model->objects[index].in_use &&
            model->objects[index].owner == owner)
            age_model_object_release(&model->objects[index]);
    }
}

/* ── Extended task query helpers (capability extension) ─────────────── */

static bool age_model_path_matches(const char *path, const char *name)
{
    size_t path_len;
    size_t name_len;

    if (!path || !name || !name[0])
        return false;
    path_len = 0U;
    while (path[path_len])
        ++path_len;
    name_len = 0U;
    while (name[name_len])
        ++name_len;
    if (name_len > path_len)
        return false;
    if (path_len == name_len)
        return true;
    if (path[path_len - name_len - 1U] != '/')
        return false;
    {
        size_t index;

        for (index = 0U; index < name_len; ++index) {
            if (path[path_len - name_len + index] != name[index])
                return false;
        }
    }
    return true;
}

static age_status_t age_model_read_file_path(
    struct age_model *model,
    const struct age_trace_snapshot *snapshot,
    uint64_t file_va,
    char *path,
    size_t capacity)
{
    const struct age_kernel_ext_offsets *ext =
        &model->trace->profile.ext;
    uint64_t dentry_va;
    uint64_t name_va;
    uint64_t address;
    uint64_t field_va;
    size_t length = 0U;
    age_status_t status;

    if (!file_va || !path || !capacity)
        return AGE_EINVAL;
    if (!(model->trace->profile.flags &
          AGE_KERNEL_PROFILE_HAS_VMA_PATH) ||
        !ext->file_f_path || !ext->path_dentry || !ext->dentry_name ||
        !ext->qstr_name)
        return AGE_ENOTSUP;
    address = file_va;
    if (!age_model_add(address, ext->file_f_path, &address) ||
        !age_model_add(address, ext->path_dentry, &field_va))
        return AGE_ECORRUPT;
    status = age_model_read_kernel(model, snapshot, field_va, &dentry_va,
                                     sizeof(dentry_va));
    if (status != AGE_OK || !dentry_va)
        return status == AGE_OK ? AGE_ENOENT : status;
    if (!age_model_add(dentry_va, ext->dentry_name, &address) ||
        !age_model_add(address, ext->qstr_name, &field_va))
        return AGE_ECORRUPT;
    status = age_model_read_kernel(model, snapshot, field_va, &name_va,
                                     sizeof(name_va));
    if (status != AGE_OK || !name_va)
        return status == AGE_OK ? AGE_ENOENT : status;
    while (length + 1U < capacity) {
        char character;

        status = age_model_read_kernel(model, snapshot,
                                         name_va + length, &character, 1U);
        if (status != AGE_OK)
            return status;
        path[length++] = character;
        if (!character)
            return AGE_OK;
    }
    path[capacity - 1U] = '\0';
    return AGE_OK;
}

age_status_t age_model_task_find(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    const struct age_kernel_task_filter *filter,
    struct age_model_task_query_info *info_out)
{
    struct age_model_snapshot_scope scope;
    struct age_model_reader reader;
    struct age_kernel_process process;
    age_status_t status;

    (void)owner;
    if (!model || !filter || !info_out)
        return AGE_EINVAL;
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    reader.model = model;
    reader.snapshot = scope.snapshot;
    status = age_kernel_find_task(&model->trace->profile,
                                    age_model_read_physical, &reader,
                                    filter, &process);
    if (status == AGE_OK) {
        const struct age_kernel_offsets *offsets =
            &model->trace->profile.offsets;
        const struct age_kernel_ext_offsets *ext =
            &model->trace->profile.ext;
        uint8_t comm[16];
        uint64_t field_va;

        age_model_zero(info_out, sizeof(*info_out));
        info_out->pid = process.pid;
        info_out->tgid = process.tgid;
        info_out->start_boottime = process.start_boottime;
        if (offsets->task_comm) {
            status = age_model_read_field(model, scope.snapshot, process.task_va,
                                            offsets->task_comm, comm,
                                            sizeof(comm));
            if (status != AGE_OK)
                goto out;
            {
                size_t index;

                for (index = 0U;
                     index < sizeof(comm) && index + 1U < sizeof(info_out->comm);
                     ++index) {
                    info_out->comm[index] = (char)comm[index];
                    if (!comm[index])
                        break;
                }
            }
        }
        if ((model->trace->profile.flags & AGE_KERNEL_PROFILE_HAS_CRED) &&
            ext->task_cred && ext->cred_uid) {
            uint64_t cred_va = 0;
            uint32_t uid = 0U;

            status = age_model_read_field(model, scope.snapshot, process.task_va,
                                            ext->task_cred, &cred_va,
                                            sizeof(cred_va));
            if (status == AGE_OK && cred_va &&
                age_model_add(cred_va, ext->cred_uid, &field_va))
                status = age_model_read_field(model, scope.snapshot, cred_va,
                                                ext->cred_uid, &uid,
                                                sizeof(uid));
            if (status == AGE_OK)
                info_out->uid = uid;
        }
        if ((model->trace->profile.flags & AGE_KERNEL_PROFILE_HAS_THREAD_ENV) &&
            ext->task_state) {
            uint32_t state = 0U;

            status = age_model_read_field(model, scope.snapshot, process.task_va,
                                            ext->task_state, &state,
                                            sizeof(state));
            if (status == AGE_OK)
                info_out->state = state;
        }
        status = status == AGE_OK ? AGE_OK : status;
    }
out:
    return age_model_snapshot_release(model, &scope, status);
}

age_status_t age_model_task_read_batch(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t task,
    struct age_trace_read_range *ranges,
    uint32_t count,
    uint32_t *completed_out)
{
    struct age_model_snapshot_scope scope;
    struct age_model_object *object = age_model_object_get(
        model, owner, task, AGE_MODEL_OBJECT_TASK);
    age_status_t status;

    if (!object || (!ranges && count))
        return AGE_EINVAL;
    status = age_model_object_current(model, object);
    if (status != AGE_OK)
        return status;
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    status = age_trace_read_virtual_batch(
        model->trace, scope.snapshot, object->value.task.process.pgd_pa,
        ranges, count, completed_out);
    return age_model_snapshot_release(model, &scope, status);
}

static age_status_t age_model_stack_range(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t task,
    uint64_t start_stack,
    uint64_t *start_out,
    uint64_t *end_out)
{
    age_object_handle_t mm;
    age_object_handle_t cursor;
    age_status_t status;

    *start_out = 0U;
    *end_out = 0U;
    status = age_model_mm_open(model, owner, snapshot, task, &mm, NULL);
    if (status != AGE_OK)
        return status;
    status = age_model_regions_begin(model, owner, snapshot, mm, &cursor);
    if (status == AGE_OK) {
        for (;;) {
            struct age_memory_region region;
            uint32_t count = 0U;

            status = age_model_regions_next(model, owner, snapshot, cursor,
                                              &region, 1U, &count);
            if (status != AGE_OK || !count)
                break;
            if ((region.flags & 0x100ULL) /* VM_GROWSDOWN */ &&
                start_stack >= region.start && start_stack <= region.end) {
                *start_out = region.start;
                *end_out = region.end;
                (void)age_model_handle_close(model, owner, region.vma);
                break;
            }
            (void)age_model_handle_close(model, owner, region.vma);
        }
        if (!*start_out && start_stack) {
            *start_out = start_stack & ~0xfffULL;
            *end_out = *start_out + 0x1000ULL;
        }
        (void)age_model_handle_close(model, owner, cursor);
    }
    (void)age_model_handle_close(model, owner, mm);
    return AGE_OK;
}

age_status_t age_model_task_module_find(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t task,
    const char *name,
    struct age_model_module_map *info_out)
{
    struct age_model_snapshot_scope scope;
    struct age_model_object *object = age_model_object_get(
        model, owner, task, AGE_MODEL_OBJECT_TASK);
    age_object_handle_t mm;
    age_object_handle_t cursor;
    age_status_t status;
    bool found = false;

    if (!object || !name || !name[0] || !info_out)
        return AGE_EINVAL;
    if (!(model->trace->profile.flags & AGE_KERNEL_PROFILE_HAS_VMA_PATH))
        return AGE_ENOTSUP;
    status = age_model_object_current(model, object);
    if (status != AGE_OK)
        return status;
    age_model_zero(info_out, sizeof(*info_out));
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    status = age_model_mm_open(model, owner, scope.snapshot, task, &mm, NULL);
    if (status != AGE_OK)
        return age_model_snapshot_release(model, &scope, status);
    status = age_model_regions_begin(model, owner, scope.snapshot, mm, &cursor);
    if (status != AGE_OK) {
        (void)age_model_handle_close(model, owner, mm);
        return age_model_snapshot_release(model, &scope, status);
    }
    for (;;) {
        struct age_memory_region region;
        uint32_t count = 0U;

        status = age_model_regions_next(model, owner, scope.snapshot, cursor,
                                          &region, 1U, &count);
        if (status != AGE_OK || !count)
            break;
        if (region.name[0] && age_model_path_matches(region.name, name)) {
            if (!found || region.start < info_out->base)
                info_out->base = region.start;
            if (!found || region.end > info_out->end)
                info_out->end = region.end;
            if (region.flags & 0x4ULL /* VM_EXEC */) {
                if (!info_out->text_end || region.start < info_out->text_base)
                    info_out->text_base = region.start;
                if (region.end > info_out->text_end)
                    info_out->text_end = region.end;
            } else {
                if (!info_out->data_end || region.start < info_out->data_base)
                    info_out->data_base = region.start;
                if (region.end > info_out->data_end)
                    info_out->data_end = region.end;
            }
            if (region.file.valid) {
                info_out->inode = region.file.inode;
                info_out->device = region.file.device;
            }
            info_out->flags = region.flags;
            found = true;
        }
        (void)age_model_handle_close(model, owner, region.vma);
        if (status != AGE_OK)
            break;
    }
    (void)age_model_handle_close(model, owner, cursor);
    (void)age_model_handle_close(model, owner, mm);
    if (status == AGE_OK && !found)
        status = AGE_ENOENT;
    return age_model_snapshot_release(model, &scope, status);
}

age_status_t age_model_thread_env(
    struct age_model *model,
    age_module_id_t owner,
    const struct age_trace_snapshot *snapshot,
    age_object_handle_t task,
    uint32_t tid,
    const char *comm,
    struct age_model_thread_env *env_out)
{
    struct age_model_snapshot_scope scope;
    struct age_model_object *object = age_model_object_get(
        model, owner, task, AGE_MODEL_OBJECT_TASK);
    struct age_kernel_process process;
    const struct age_kernel_offsets *offsets =
        &model->trace->profile.offsets;
    const struct age_kernel_ext_offsets *ext =
        &model->trace->profile.ext;
    age_status_t status;

    if (!object || !env_out || (!tid && !comm))
        return AGE_EINVAL;
    if (!(model->trace->profile.flags & AGE_KERNEL_PROFILE_HAS_THREAD_ENV))
        return AGE_ENOTSUP;
    status = age_model_object_current(model, object);
    if (status != AGE_OK)
        return status;
    age_model_zero(env_out, sizeof(*env_out));
    if (!comm && tid == object->value.task.process.pid) {
        process = object->value.task.process;
    } else {
        age_model_zero(&process, sizeof(process));
    }
    status = age_model_snapshot_acquire(model, snapshot, &scope);
    if (status != AGE_OK)
        return status;
    if (!process.pid) {
        struct age_kernel_task_filter filter;
        struct age_model_reader reader;

        age_model_zero(&filter, sizeof(filter));
        filter.flags = 0U;
        if (tid) {
            filter.flags |= AGE_KERNEL_TASK_FILTER_PID;
            filter.pid = tid;
        }
        if (comm) {
            filter.flags |= AGE_KERNEL_TASK_FILTER_COMM;
            filter.comm = comm;
        }
        if (offsets->task_tgid) {
            filter.flags |= AGE_KERNEL_TASK_FILTER_TGID;
            filter.tgid = object->value.task.process.tgid
                              ? object->value.task.process.tgid
                              : object->value.task.process.pid;
        }
        reader.model = model;
        reader.snapshot = scope.snapshot;
        status = age_kernel_find_task(&model->trace->profile,
                                        age_model_read_physical, &reader,
                                        &filter, &process);
        if (status != AGE_OK)
            return age_model_snapshot_release(model, &scope, status);
    }
    env_out->tid = process.pid;
    env_out->tgid = process.tgid;
    env_out->start_boottime = process.start_boottime;
    env_out->task_va = process.task_va;
    if (offsets->task_comm) {
        uint8_t comm_bytes[16];
        size_t index;

        status = age_model_read_field(model, scope.snapshot, process.task_va,
                                        offsets->task_comm, comm_bytes,
                                        sizeof(comm_bytes));
        if (status != AGE_OK)
            return age_model_snapshot_release(model, &scope, status);
        for (index = 0U;
             index < sizeof(comm_bytes) && index + 1U < sizeof(env_out->comm);
             ++index) {
            env_out->comm[index] = (char)comm_bytes[index];
            if (!comm_bytes[index])
                break;
        }
    }
    if (ext->task_state) {
        uint32_t state = 0U;

        status = age_model_read_field(model, scope.snapshot, process.task_va,
                                        ext->task_state, &state,
                                        sizeof(state));
        if (status == AGE_OK)
            env_out->state = state;
    }
    {
        uint64_t thread_va;
        uint64_t field_va;
        uint64_t tp_value = 0U;
        uint64_t apga[2] = {0U, 0U};
        uint64_t stack_base = 0U;
        uint64_t kernel_stack_size;
        uint64_t start_stack = 0U;

        if (!age_model_add(process.task_va, ext->task_thread, &thread_va))
            return age_model_snapshot_release(model, &scope, AGE_ECORRUPT);
        if (!age_model_add(thread_va, ext->thread_tp_value, &field_va))
            return age_model_snapshot_release(model, &scope, AGE_ECORRUPT);
        status = age_model_read_kernel(model, scope.snapshot, field_va,
                                         &tp_value, sizeof(tp_value));
        if (status != AGE_OK)
            return age_model_snapshot_release(model, &scope, status);
        if (!age_model_add(thread_va, ext->thread_apga, &field_va))
            return age_model_snapshot_release(model, &scope, AGE_ECORRUPT);
        status = age_model_read_kernel(model, scope.snapshot, field_va,
                                         apga, sizeof(apga));
        if (status != AGE_OK)
            return age_model_snapshot_release(model, &scope, status);
        if (!age_model_add(process.task_va, ext->task_stack, &field_va))
            return age_model_snapshot_release(model, &scope, AGE_ECORRUPT);
        status = age_model_read_kernel(model, scope.snapshot, field_va,
                                         &stack_base, sizeof(stack_base));
        if (status != AGE_OK)
            return age_model_snapshot_release(model, &scope, status);
        env_out->tpidr_el0 = tp_value;
        env_out->apga_lo = apga[0];
        env_out->apga_hi = apga[1];
        env_out->kernel_stack_base = stack_base;
        kernel_stack_size = model->trace->profile.kernel_stack_size
                                ? model->trace->profile.kernel_stack_size
                                : AGE_KERNEL_DEFAULT_STACK_SIZE;
        env_out->kernel_stack_size = kernel_stack_size;
        if (stack_base && kernel_stack_size > 272U) {
            uint64_t pt_regs = stack_base + kernel_stack_size - 272U;

            status = age_model_read_kernel(
                model, scope.snapshot, pt_regs + 256U, &env_out->user_sp,
                sizeof(env_out->user_sp));
            if (status == AGE_OK)
                status = age_model_read_kernel(
                    model, scope.snapshot, pt_regs + 264U, &env_out->user_pc,
                    sizeof(env_out->user_pc));
            if (status != AGE_OK)
                return age_model_snapshot_release(model, &scope, status);
        }
        if (ext->mm_start_stack && process.mm_va) {
            status = age_model_read_field(
                model, scope.snapshot, process.mm_va, ext->mm_start_stack,
                &start_stack, sizeof(start_stack));
            if (status == AGE_OK && start_stack)
                (void)age_model_stack_range(model, owner, scope.snapshot, task,
                                              start_stack,
                                              &env_out->user_stack_start,
                                              &env_out->user_stack_end);
        }
    }
    return age_model_snapshot_release(model, &scope, AGE_OK);
}
