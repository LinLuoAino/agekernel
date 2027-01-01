#include "age/display.h"

/*
 * SM8750 (sun) SDE topology, transcribed from the vendor display devicetree
 * (sun-sde-common.dtsi, mdp_phys = 0x0ae00000, sde-off = 0x1000).  Register
 * programming is intentionally not implemented here: this module only
 * describes the topology, plans overlay placement against an occupancy
 * snapshot, and manages display buffers through injectable allocator / IOMMU
 * callbacks so the logic can be exercised on host and under QEMU.
 */

static const struct age_sde_platform age_sde_sm8750 = {
    .abi_version = AGE_DISPLAY_ABI_VERSION,
    .struct_size = sizeof(struct age_sde_platform),
    .mdp_phys = 0x0AE00000ULL,
    .mdp_size = 0x93800ULL,
    .sde_off = 0x1000U,
    .sde_len = 0x488U,
    .mixer_linewidth = 2560U,
    .max_blend_stages = 11U,
    .ctl_count = 6U,
    .mixer_count = 8U,
    .sspp_count = 10U,
    .intf_count = 4U,
    .ctl = {
        {0x16000U, 0x1000U, 1U, 0U},
        {0x17000U, 0x1000U, 0U, 0U},
        {0x18000U, 0x1000U, 0U, 0U},
        {0x19000U, 0x1000U, 0U, 0U},
        {0x1A000U, 0x1000U, 0U, 0U},
        {0x1B000U, 0x1000U, 0U, 0U},
    },
    .mixer = {
        {0x45000U, 0x400U, 1U, 1U},
        {0x46000U, 0x400U, 0U, 1U},
        {0x47000U, 0x400U, 3U, 0U},
        {0x48000U, 0x400U, 2U, 0U},
        {0x49000U, 0x400U, 5U, 0U},
        {0x4A000U, 0x400U, 4U, 0U},
        {0x4B000U, 0x400U, 7U, 0U},
        {0x4C000U, 0x400U, 6U, 0U},
    },
    .sspp = {
        {0x5000U, 0x344U, 0U, AGE_SDE_SSPP_VIG, 1U, {0U, 0U, 0U}},
        {0x7000U, 0x344U, 4U, AGE_SDE_SSPP_VIG, 1U, {0U, 0U, 0U}},
        {0x9000U, 0x344U, 8U, AGE_SDE_SSPP_VIG, 1U, {0U, 0U, 0U}},
        {0xB000U, 0x344U, 12U, AGE_SDE_SSPP_VIG, 1U, {0U, 0U, 0U}},
        {0x25000U, 0x344U, 1U, AGE_SDE_SSPP_DMA, 1U, {0U, 0U, 0U}},
        {0x27000U, 0x344U, 5U, AGE_SDE_SSPP_DMA, 1U, {0U, 0U, 0U}},
        {0x29000U, 0x344U, 9U, AGE_SDE_SSPP_DMA, 1U, {0U, 0U, 0U}},
        {0x2B000U, 0x344U, 13U, AGE_SDE_SSPP_DMA, 1U, {0U, 0U, 0U}},
        {0x2D000U, 0x344U, 14U, AGE_SDE_SSPP_DMA, 1U, {0U, 0U, 0U}},
        {0x2F000U, 0x344U, 15U, AGE_SDE_SSPP_DMA, 1U, {0U, 0U, 0U}},
    },
    .intf = {
        {0x35000U, 0x4BCU, 0U, 0U},
        {0x36000U, 0x4BCU, 1U, 0U},
        {0x37000U, 0x4BCU, 1U, 0U},
        {0x38000U, 0x4BCU, 0U, 0U},
    },
    .blend_op_off = {
        0x40U, 0x70U, 0xA0U, 0xD0U, 0x100U, 0x130U,
        0x160U, 0x190U, 0x1C0U, 0x1F0U, 0x220U,
    },
};

const struct age_sde_platform *age_sde_platform_sm8750(void)
{
    return &age_sde_sm8750;
}

age_status_t age_sde_platform_validate(const struct age_sde_platform *platform)
{
    uint32_t index;

    if (!platform || platform->abi_version != AGE_DISPLAY_ABI_VERSION ||
        platform->struct_size < sizeof(*platform) ||
        !platform->mdp_phys || !platform->mdp_size ||
        platform->sde_off + platform->sde_len > platform->mdp_size ||
        !platform->mixer_linewidth || !platform->max_blend_stages ||
        platform->max_blend_stages > AGE_SDE_MAX_STAGES ||
        !platform->ctl_count || platform->ctl_count > AGE_SDE_MAX_CTLS ||
        !platform->mixer_count || platform->mixer_count > AGE_SDE_MAX_MIXERS ||
        !platform->sspp_count ||
        platform->sspp_count > AGE_SDE_MAX_SSPPS ||
        !platform->intf_count || platform->intf_count > AGE_SDE_MAX_INTFS)
        return AGE_EINVAL;
    for (index = 0U; index < platform->ctl_count; ++index) {
        if (!platform->ctl[index].offset || !platform->ctl[index].size ||
            (platform->ctl[index].offset & 3U))
            return AGE_EINVAL;
    }
    for (index = 0U; index < platform->mixer_count; ++index) {
        const struct age_sde_mixer_desc *mixer = &platform->mixer[index];

        if (!mixer->offset || !mixer->size || (mixer->offset & 3U) ||
            mixer->pair >= platform->mixer_count ||
            mixer->pair == index ||
            platform->mixer[mixer->pair].pair != index)
            return AGE_EINVAL;
    }
    for (index = 0U; index < platform->sspp_count; ++index) {
        const struct age_sde_sspp_desc *sspp = &platform->sspp[index];

        if (!sspp->offset || !sspp->size || (sspp->offset & 3U) ||
            (sspp->type != AGE_SDE_SSPP_VIG &&
             sspp->type != AGE_SDE_SSPP_DMA))
            return AGE_EINVAL;
    }
    for (index = 0U; index < platform->intf_count; ++index) {
        if (!platform->intf[index].offset || !platform->intf[index].size ||
            (platform->intf[index].offset & 3U))
            return AGE_EINVAL;
    }
    for (index = 0U; index < platform->max_blend_stages; ++index) {
        if (!platform->blend_op_off[index])
            return AGE_EINVAL;
    }
    return AGE_OK;
}

#define AGE_SDE_CTL_PIPE_ACTIVE 0x12CU
#define AGE_SDE_CTL_LAYER_ACTIVE 0x130U
#define AGE_SDE_LM_BLEND_SRC_SEL_V1 0x04U
#define AGE_SDE_LM_SRC_SEL_RESET 0x0000C0C0U

static uint32_t age_sde_sspp_active_bit(const struct age_sde_platform *platform,
                                          uint32_t index)
{
    uint32_t type_index = 0U;
    uint32_t scan;

    for (scan = 0U; scan < index; ++scan) {
        if (platform->sspp[scan].type == platform->sspp[index].type)
            ++type_index;
    }
    if (platform->sspp[index].type == AGE_SDE_SSPP_VIG)
        return 16U + type_index;
    return type_index;
}

age_status_t age_sde_probe(
    const struct age_sde_platform *platform,
    const struct age_sde_reg_ops *regs,
    struct age_sde_probe_result *result_out)
{
    struct age_sde_probe_result result;
    uint32_t index;
    uint32_t stage;
    age_status_t status;

    if (age_sde_platform_validate(platform) != AGE_OK || !regs ||
        !regs->read32 || !result_out)
        return AGE_EINVAL;
    result = (struct age_sde_probe_result){0};
    for (index = 0U; index < platform->ctl_count; ++index) {
        uint32_t value = 0U;

        status = regs->read32(regs->context,
                                platform->mdp_phys +
                                    platform->ctl[index].offset +
                                    AGE_SDE_CTL_LAYER_ACTIVE,
                                &value);
        if (status != AGE_OK)
            return status;
        result.active_lms |= value &
            ((1U << platform->mixer_count) - 1U);
        if (value)
            result.occupancy.ctl_mask |= 1U << index;
        status = regs->read32(regs->context,
                                platform->mdp_phys +
                                    platform->ctl[index].offset +
                                    AGE_SDE_CTL_PIPE_ACTIVE,
                                &value);
        if (status != AGE_OK)
            return status;
        result.active_pipes |= value;
    }
    result.occupancy.mixer_mask =
        result.active_lms & ((1U << platform->mixer_count) - 1U);
    for (index = 0U; index < platform->sspp_count; ++index) {
        if (result.active_pipes &
            (1U << age_sde_sspp_active_bit(platform, index)))
            result.occupancy.sspp_mask |= 1U << index;
    }
    for (index = 0U; index < platform->mixer_count; ++index) {
        for (stage = 0U; stage < platform->max_blend_stages; ++stage) {
            uint32_t value = AGE_SDE_LM_SRC_SEL_RESET;
            uint64_t address = platform->mdp_phys +
                               platform->mixer[index].offset +
                               AGE_SDE_LM_BLEND_SRC_SEL_V1 +
                               platform->blend_op_off[stage];

            status = regs->read32(regs->context, address, &value);
            if (status != AGE_OK)
                return status;
            if (value != AGE_SDE_LM_SRC_SEL_RESET && value != 0U)
                result.occupancy.stage_mask[index] |= 1U << stage;
        }
    }
    *result_out = result;
    return AGE_OK;
}

static bool age_sde_bit_used(uint32_t mask, uint32_t index)
{
    return (mask & (1U << index)) != 0U;
}

static uint32_t age_sde_find_free_ctl(const struct age_sde_platform *platform,
                                        const struct age_sde_occupancy *state)
{
    uint32_t index;

    for (index = 0U; index < platform->ctl_count; ++index) {
        if (!age_sde_bit_used(state->ctl_mask, index))
            return index;
    }
    return UINT32_MAX;
}

static uint32_t age_sde_find_free_sspp(const struct age_sde_platform *platform,
                                         const struct age_sde_occupancy *state,
                                         uint32_t start)
{
    uint32_t index;

    for (index = start; index < platform->sspp_count; ++index) {
        if (platform->sspp[index].type != AGE_SDE_SSPP_VIG)
            continue;
        if (!age_sde_bit_used(state->sspp_mask, index))
            return index;
    }
    return UINT32_MAX;
}

static age_status_t age_sde_find_free_stage(
    const struct age_sde_platform *platform,
    const struct age_sde_occupancy *state,
    uint32_t mixer_index,
    uint32_t *stage_out)
{
    uint32_t stage;

    if (mixer_index >= platform->mixer_count)
        return AGE_EINVAL;
    for (stage = 0U; stage < platform->max_blend_stages; ++stage) {
        if (!age_sde_bit_used(state->stage_mask[mixer_index], stage)) {
            *stage_out = stage;
            return AGE_OK;
        }
    }
    return AGE_ENOSPC;
}

age_status_t age_sde_plan_overlay(
    const struct age_sde_platform *platform,
    const struct age_sde_occupancy *occupancy,
    uint32_t width, uint32_t height,
    struct age_sde_plan *plan_out)
{
    struct age_sde_plan plan;
    uint32_t index;
    uint32_t mixer0 = UINT32_MAX;
    uint32_t mixer1 = UINT32_MAX;
    uint32_t sspp0 = UINT32_MAX;
    uint32_t sspp1 = UINT32_MAX;
    uint32_t stage0;
    uint32_t stage1;
    uint32_t ctl;
    bool dual;

    if (age_sde_platform_validate(platform) != AGE_OK || !occupancy ||
        !plan_out || !width || !height)
        return AGE_EINVAL;
    if (occupancy->ctl_mask & ~((1U << platform->ctl_count) - 1U) ||
        occupancy->mixer_mask & ~((1U << platform->mixer_count) - 1U) ||
        occupancy->sspp_mask & ~((1U << platform->sspp_count) - 1U))
        return AGE_EINVAL;
    for (index = 0U; index < platform->mixer_count; ++index) {
        if (occupancy->stage_mask[index] &
            ~((1U << platform->max_blend_stages) - 1U))
            return AGE_EINVAL;
    }
    if (width > platform->mixer_linewidth * AGE_SDE_MAX_SPLIT_MIXERS)
        return AGE_ENOSPC;
    dual = width > platform->mixer_linewidth;
    if (dual) {
        for (index = 0U; index < platform->mixer_count; ++index) {
            uint32_t pair = platform->mixer[index].pair;

            if (index > pair)
                continue;
            if (!age_sde_bit_used(occupancy->mixer_mask, index) &&
                !age_sde_bit_used(occupancy->mixer_mask, pair)) {
                mixer0 = index;
                mixer1 = pair;
                break;
            }
        }
        if (mixer0 == UINT32_MAX)
            return AGE_ENOSPC;
    } else {
        for (index = 0U; index < platform->mixer_count; ++index) {
            if (!age_sde_bit_used(occupancy->mixer_mask, index)) {
                mixer0 = index;
                break;
            }
        }
        if (mixer0 == UINT32_MAX)
            return AGE_ENOSPC;
    }
    if (age_sde_find_free_stage(platform, occupancy, mixer0, &stage0) !=
        AGE_OK)
        return AGE_ENOSPC;
    stage1 = stage0;
    if (dual &&
        age_sde_find_free_stage(platform, occupancy, mixer1, &stage1) !=
            AGE_OK)
        return AGE_ENOSPC;
    sspp0 = age_sde_find_free_sspp(platform, occupancy, 0U);
    if (sspp0 == UINT32_MAX)
        return AGE_ENOSPC;
    if (dual) {
        sspp1 = age_sde_find_free_sspp(platform, occupancy, sspp0 + 1U);
        if (sspp1 == UINT32_MAX)
            return AGE_ENOSPC;
    }
    ctl = age_sde_find_free_ctl(platform, occupancy);
    if (ctl == UINT32_MAX)
        return AGE_ENOSPC;

    plan = (struct age_sde_plan){0};
    plan.mixer[0] = mixer0;
    plan.stage[0] = stage0;
    plan.sspp[0] = sspp0;
    plan.ctl = ctl;
    plan.width = width;
    plan.height = height;
    plan.flags = AGE_SDE_PLAN_USES_VIG;
    if (dual) {
        plan.mixer[1] = mixer1;
        plan.stage[1] = stage1;
        plan.sspp[1] = sspp1;
        plan.mixer_count = 2U;
        plan.split_x = platform->mixer_linewidth;
        plan.flags |= AGE_SDE_PLAN_DUAL_MIXER;
    } else {
        plan.mixer_count = 1U;
        plan.split_x = width;
    }
    *plan_out = plan;
    return AGE_OK;
}

uint32_t age_display_stride(uint32_t width, uint32_t format,
                              uint32_t alignment)
{
    uint64_t bytes;
    uint64_t mask;

    if (!width || format != AGE_DISPLAY_FORMAT_ARGB8888)
        return 0U;
    if (!alignment)
        alignment = 64U;
    if (alignment < 4U)
        alignment = 4U;
    bytes = (uint64_t)width * 4U;
    mask = alignment - 1U;
    if (bytes > UINT32_MAX - mask)
        return 0U;
    return (uint32_t)((bytes + mask) & ~mask);
}

age_status_t age_display_mode_init(struct age_display_mode *mode,
                                     uint32_t width, uint32_t height,
                                     uint32_t refresh_hz, uint32_t rotation,
                                     uint32_t format)
{
    uint32_t stride;

    if (!mode || !width || !height || !refresh_hz || refresh_hz > 240U ||
        rotation > AGE_DISPLAY_ROTATION_270 ||
        format != AGE_DISPLAY_FORMAT_ARGB8888)
        return AGE_EINVAL;
    stride = age_display_stride(width, format, 64U);
    if (!stride)
        return AGE_EINVAL;
    *mode = (struct age_display_mode){0};
    mode->width = width;
    mode->height = height;
    mode->stride = stride;
    mode->refresh_hz = refresh_hz;
    mode->rotation = rotation;
    mode->format = format;
    return AGE_OK;
}

static struct age_display_buffer *age_display_pool_buffer(
    struct age_display_pool *pool, age_module_id_t owner,
    age_object_handle_t handle)
{
    uint64_t index;

    if (!pool || !owner || handle < AGE_DISPLAY_HANDLE_BASE)
        return NULL;
    index = handle - AGE_DISPLAY_HANDLE_BASE;
    if (index >= AGE_DISPLAY_MAX_BUFFERS)
        return NULL;
    if (!pool->buffers[index].in_use ||
        pool->buffers[index].owner != owner)
        return NULL;
    return &pool->buffers[index];
}

age_status_t age_display_pool_init(struct age_display_pool *pool,
                                     const struct age_display_buffer_ops *ops)
{
    if (!pool || !ops || !ops->alloc || !ops->free || !ops->map ||
        !ops->unmap)
        return AGE_EINVAL;
    *pool = (struct age_display_pool){0};
    pool->ops = *ops;
    return AGE_OK;
}

age_status_t age_display_pool_alloc(
    struct age_display_pool *pool, age_module_id_t owner, uint32_t width,
    uint32_t height, uint32_t format, age_object_handle_t *handle_out,
    void **mapping_out, uint32_t *iova_out, uint32_t *stride_out,
    size_t *size_out)
{
    uint32_t stride;
    uint64_t size;
    uint32_t index;
    struct age_display_buffer *buffer = NULL;
    void *mapping = NULL;
    uint32_t iova = 0U;
    age_status_t status;

    if (!pool || !owner || !handle_out || !mapping_out || !iova_out ||
        !stride_out || !size_out || !width || !height ||
        format != AGE_DISPLAY_FORMAT_ARGB8888)
        return AGE_EINVAL;
    stride = age_display_stride(width, format, 64U);
    if (!stride)
        return AGE_EINVAL;
    size = (uint64_t)stride * height;
    if (size > SIZE_MAX)
        return AGE_EINVAL;
    for (index = 0U; index < AGE_DISPLAY_MAX_BUFFERS; ++index) {
        if (!pool->buffers[index].in_use) {
            buffer = &pool->buffers[index];
            break;
        }
    }
    if (!buffer)
        return AGE_ENOSPC;
    status = pool->ops.alloc(pool->ops.context, (size_t)size, 4096U,
                               &mapping);
    if (status != AGE_OK || !mapping)
        return status == AGE_OK ? AGE_ENOMEM : status;
    status = pool->ops.map(pool->ops.context, mapping, (size_t)size, &iova);
    if (status != AGE_OK || !iova) {
        ++pool->map_failures;
        pool->ops.free(pool->ops.context, mapping, (size_t)size);
        return status == AGE_OK ? AGE_ENOMEM : status;
    }
    *buffer = (struct age_display_buffer){0};
    buffer->in_use = true;
    buffer->mapped = true;
    buffer->owner = owner;
    buffer->width = width;
    buffer->height = height;
    buffer->stride = stride;
    buffer->format = format;
    buffer->iova = iova;
    buffer->size = size;
    buffer->mapping = mapping;
    ++pool->allocations;
    *handle_out = AGE_DISPLAY_HANDLE_BASE + index;
    *mapping_out = mapping;
    *iova_out = iova;
    *stride_out = stride;
    *size_out = (size_t)size;
    return AGE_OK;
}

age_status_t age_display_pool_release(struct age_display_pool *pool,
                                        age_module_id_t owner,
                                        age_object_handle_t handle)
{
    struct age_display_buffer *buffer = age_display_pool_buffer(
        pool, owner, handle);
    size_t size;

    if (!buffer)
        return AGE_ESTALE;
    size = (size_t)buffer->size;
    if (buffer->mapped && buffer->iova)
        pool->ops.unmap(pool->ops.context, buffer->iova, size);
    if (buffer->mapping)
        pool->ops.free(pool->ops.context, buffer->mapping, size);
    *buffer = (struct age_display_buffer){0};
    ++pool->frees;
    return AGE_OK;
}

age_status_t age_display_pool_release_owner(struct age_display_pool *pool,
                                              age_module_id_t owner)
{
    uint32_t index;
    uint32_t released = 0U;

    if (!pool || !owner)
        return AGE_EINVAL;
    for (index = 0U; index < AGE_DISPLAY_MAX_BUFFERS; ++index) {
        struct age_display_buffer *buffer = &pool->buffers[index];

        if (!buffer->in_use || buffer->owner != owner)
            continue;
        (void)age_display_pool_release(
            pool, owner, AGE_DISPLAY_HANDLE_BASE + index);
        ++released;
    }
    pool->owner_releases += released;
    return AGE_OK;
}

age_status_t age_display_pool_query(const struct age_display_pool *pool,
                                      age_module_id_t owner,
                                      age_object_handle_t handle,
                                      struct age_display_buffer_info *info_out)
{
    uint64_t index;
    const struct age_display_buffer *buffer;

    if (!pool || !owner || !info_out || handle < AGE_DISPLAY_HANDLE_BASE)
        return AGE_EINVAL;
    index = handle - AGE_DISPLAY_HANDLE_BASE;
    if (index >= AGE_DISPLAY_MAX_BUFFERS)
        return AGE_EINVAL;
    buffer = &pool->buffers[index];
    if (!buffer->in_use || buffer->owner != owner)
        return AGE_ESTALE;
    *info_out = (struct age_display_buffer_info){0};
    info_out->owner = buffer->owner;
    info_out->width = buffer->width;
    info_out->height = buffer->height;
    info_out->stride = buffer->stride;
    info_out->format = buffer->format;
    info_out->iova = buffer->iova;
    info_out->size = buffer->size;
    info_out->mapping = buffer->mapping;
    return AGE_OK;
}
