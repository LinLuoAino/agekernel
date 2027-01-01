#ifndef AGE_DISPLAY_H
#define AGE_DISPLAY_H

/*
 * Platform description and testable planning helpers for the AGE SM8750 SDE
 * display backend.  This header deliberately contains no register
 * programming: it describes the hardware topology, plans a safe overlay
 * placement against an occupancy snapshot, and provides the display buffer
 * pool with injectable allocator/IOMMU callbacks.  A board backend fills the
 * occupancy snapshot from read-only SDE registers and performs the writes.
 */

#include "age/types.h"
#include "age/model.h"

#define AGE_DISPLAY_ABI_VERSION ((1U << 16) | 0U)

#define AGE_SDE_MAX_CTLS 6U
#define AGE_SDE_MAX_MIXERS 8U
#define AGE_SDE_MAX_SSPPS 10U
#define AGE_SDE_MAX_INTFS 4U
#define AGE_SDE_MAX_STAGES 11U
#define AGE_SDE_MAX_SPLIT_MIXERS 2U
#define AGE_DISPLAY_MAX_BUFFERS 4U
#define AGE_DISPLAY_HANDLE_BASE 0x44495350ULL /* "DISP" */

enum age_display_rotation {
    AGE_DISPLAY_ROTATION_0 = 0,
    AGE_DISPLAY_ROTATION_90 = 1,
    AGE_DISPLAY_ROTATION_180 = 2,
    AGE_DISPLAY_ROTATION_270 = 3,
};

enum age_display_format {
    AGE_DISPLAY_FORMAT_ARGB8888 = 1,
};

enum age_sde_sspp_type {
    AGE_SDE_SSPP_VIG = 1,
    AGE_SDE_SSPP_DMA = 2,
};

enum age_sde_plan_flag {
    AGE_SDE_PLAN_DUAL_MIXER = 1U << 0,
    AGE_SDE_PLAN_USES_VIG = 1U << 1,
};

struct age_sde_ctl_desc {
    uint32_t offset;
    uint32_t size;
    uint32_t display_pref;      /* 1 = primary, 0 = none */
    uint32_t reserved;
};

struct age_sde_mixer_desc {
    uint32_t offset;
    uint32_t size;
    uint32_t pair;              /* partner mixer index, 0-based */
    uint32_t display_pref;
};

struct age_sde_sspp_desc {
    uint32_t offset;
    uint32_t size;
    uint32_t xin_id;
    uint32_t type;              /* AGE_SDE_SSPP_VIG / _DMA */
    uint32_t exclusive_rect;
    uint32_t reserved[3];
};

struct age_sde_intf_desc {
    uint32_t offset;
    uint32_t size;
    uint32_t type;              /* 0 = dp, 1 = dsi */
    uint32_t reserved;
};

struct age_sde_platform {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t mdp_phys;
    uint64_t mdp_size;
    uint32_t sde_off;
    uint32_t sde_len;
    uint32_t mixer_linewidth;
    uint32_t max_blend_stages;
    uint32_t ctl_count;
    uint32_t mixer_count;
    uint32_t sspp_count;
    uint32_t intf_count;
    struct age_sde_ctl_desc ctl[AGE_SDE_MAX_CTLS];
    struct age_sde_mixer_desc mixer[AGE_SDE_MAX_MIXERS];
    struct age_sde_sspp_desc sspp[AGE_SDE_MAX_SSPPS];
    struct age_sde_intf_desc intf[AGE_SDE_MAX_INTFS];
    uint32_t blend_op_off[AGE_SDE_MAX_STAGES];
};

const struct age_sde_platform *age_sde_platform_sm8750(void);
age_status_t age_sde_platform_validate(const struct age_sde_platform *platform);

/* Occupancy snapshot supplied by a read-only display_probe implementation. */
struct age_sde_occupancy {
    uint32_t ctl_mask;
    uint32_t mixer_mask;
    uint32_t sspp_mask;
    uint32_t stage_mask[AGE_SDE_MAX_MIXERS];
};

struct age_sde_reg_ops {
    void *context;
    age_status_t (*read32)(void *context, uint64_t address,
                           uint32_t *value_out);
};

struct age_sde_probe_result {
    struct age_sde_occupancy occupancy;
    uint32_t active_lms;
    uint32_t active_pipes;
};

age_status_t age_sde_probe(
    const struct age_sde_platform *platform,
    const struct age_sde_reg_ops *regs,
    struct age_sde_probe_result *result_out);

struct age_sde_plan {
    uint32_t mixer[AGE_SDE_MAX_SPLIT_MIXERS];
    uint32_t stage[AGE_SDE_MAX_SPLIT_MIXERS];
    uint32_t sspp[AGE_SDE_MAX_SPLIT_MIXERS];
    uint32_t mixer_count;
    uint32_t ctl;
    uint32_t width;
    uint32_t height;
    uint32_t split_x;           /* left mixer width; right is width - split_x */
    uint32_t flags;
};

age_status_t age_sde_plan_overlay(
    const struct age_sde_platform *platform,
    const struct age_sde_occupancy *occupancy,
    uint32_t width, uint32_t height,
    struct age_sde_plan *plan_out);

struct age_display_mode {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t refresh_hz;
    uint32_t rotation;
    uint32_t format;
    uint32_t reserved[2];
};

uint32_t age_display_stride(uint32_t width, uint32_t format,
                              uint32_t alignment);
age_status_t age_display_mode_init(struct age_display_mode *mode,
                                     uint32_t width, uint32_t height,
                                     uint32_t refresh_hz, uint32_t rotation,
                                     uint32_t format);

struct age_display_buffer_ops {
    void *context;
    age_status_t (*alloc)(void *context, size_t size, size_t alignment,
                          void **address_out);
    void (*free)(void *context, void *address, size_t size);
    age_status_t (*map)(void *context, void *address, size_t size,
                        uint32_t *iova_out);
    void (*unmap)(void *context, uint32_t iova, size_t size);
};

struct age_display_buffer {
    bool in_use;
    bool mapped;
    age_module_id_t owner;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t iova;
    uint64_t size;
    void *mapping;
};

struct age_display_buffer_info {
    age_module_id_t owner;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t iova;
    uint64_t size;
    void *mapping;
};

struct age_display_pool {
    struct age_display_buffer_ops ops;
    struct age_display_buffer buffers[AGE_DISPLAY_MAX_BUFFERS];
    uint64_t allocations;
    uint64_t frees;
    uint64_t map_failures;
    uint64_t owner_releases;
};

age_status_t age_display_pool_init(struct age_display_pool *pool,
                                     const struct age_display_buffer_ops *ops);
age_status_t age_display_pool_alloc(
    struct age_display_pool *pool, age_module_id_t owner, uint32_t width,
    uint32_t height, uint32_t format, age_object_handle_t *handle_out,
    void **mapping_out, uint32_t *iova_out, uint32_t *stride_out,
    size_t *size_out);
age_status_t age_display_pool_release(struct age_display_pool *pool,
                                        age_module_id_t owner,
                                        age_object_handle_t handle);
age_status_t age_display_pool_release_owner(struct age_display_pool *pool,
                                              age_module_id_t owner);
age_status_t age_display_pool_query(const struct age_display_pool *pool,
                                      age_module_id_t owner,
                                      age_object_handle_t handle,
                                      struct age_display_buffer_info *info_out);

#endif
