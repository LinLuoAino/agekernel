#ifndef AGE_XOX_SDE_RENDER_API_H
#define AGE_XOX_SDE_RENDER_API_H

#include "age/types.h"

/*
 * Service UUID for SM8750 SDE Direct Hardware Rendering & RM Interception ("sde_render").
 * UUID: a6e4c100-5344-4501-0000-000000000001
 */
#define SDE_RENDER_UUID_INIT \
    { { 0xa6, 0xe4, 0xc1, 0x00, 0x53, 0x44, 0x45, 0x01, \
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 } }

#define SDE_RENDER_VERSION      0x00010000U
#define SDE_MAX_SCAN_BLKS       64U
#define SDE_MAX_REG_WRITES      24U
#define SDE_MAX_OVERLAYS        4U
#define SDE_AUTO_SELECT         0xFFFFFFFFU

enum sde_render_method_id {
    SDE_METHOD_INFO         = 1U,
    SDE_METHOD_SCAN_RM      = 2U,
    SDE_METHOD_PIN_BLK      = 3U,
    SDE_METHOD_UNPIN_BLK    = 4U,
    SDE_METHOD_COMPOSE_PLAN = 5U,
    SDE_METHOD_MMIO_READ    = 6U,
    SDE_METHOD_MMIO_WRITE   = 7U, /* Reserved. Always returns AGE_EPERM. */
    SDE_METHOD_DRAW_RECT    = 8U,
    SDE_METHOD_CLEAR_RECT   = 9U,
    SDE_METHOD_DRAW_BATCH   = 10U,
    SDE_METHOD_PROBE_HW     = 11U,
    SDE_METHOD_STATS        = 12U,
    SDE_METHOD_RESUME       = 13U,
};

#define SDE_DRAW_FLAG_KEEP_ALIVE    (1U << 0) /* Re-apply on AGE_XOX_TICK if DRM overwrites stage */
#define SDE_DRAW_FLAG_AUTO_LM       (1U << 1) /* Auto-select LM0/LM1 by x vs SM8750_LM_SPLIT_X */

struct sde_info_resp {
    uint32_t abi_version;
    uint32_t panel_width;
    uint32_t panel_height;
    uint32_t sspp_count;
    uint32_t lm_count;
    uint32_t ctl_count;
    uint64_t mdp_phys_base;
    uint64_t sde_top_phys;
    uint64_t attached_rm_va;
    uint64_t swapper_pgd_pa;
    uint32_t pinned_count;
    uint32_t pinned_blk_type;
    uint32_t pinned_blk_id;
    uint32_t direct_mmio_ready;
};

struct sde_scan_rm_req {
    uint64_t swapper_pgd_pa;
    uint64_t sde_rm_va;        /* Direct VA of struct sde_rm (optional) */
    uint64_t sde_kms_va;       /* Direct VA of struct sde_kms (optional) */
    uint64_t sde_dbg_base_va;  /* VA of msm_drm!sde_dbg_base for auto-discovery */
    uint32_t filter_type_mask; /* Bitmask of (1u << sde_hw_blk_type), 0 = all */
    uint32_t reserved;
};

struct sde_rm_blk_entry {
    uint32_t type;
    uint32_t id;
    uint32_t enc_id;
    uint32_t seq;
    uint64_t blk_va;
    uint64_t blk_pa;
    uint64_t hw_va;
    uint64_t rsvp_va;
};

struct sde_scan_rm_resp {
    uint64_t sde_rm_va;
    uint64_t drm_dev_va;
    uint64_t hw_mdp_va;
    uint32_t total_blks;
    uint32_t free_sspp_count;
    uint32_t busy_sspp_count;
    uint32_t returned_count;
    struct sde_rm_blk_entry blks[SDE_MAX_SCAN_BLKS];
};

struct sde_pin_req {
    uint32_t blk_type;         /* e.g. SDE_BLK_SSPP (1) */
    uint32_t blk_id;           /* 0 = auto-pick first free block of blk_type */
    uint64_t sentinel_rsvp_va; /* Linux-readable valid struct sde_rm_rsvp VA */
};

struct sde_pin_resp {
    uint32_t blk_type;
    uint32_t blk_id;
    uint64_t blk_va;
    uint64_t blk_pa;
    uint64_t old_rsvp_va;
    uint64_t new_rsvp_va;
};

struct sde_compose_req {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t argb8888;         /* Color for solid-fill (fb_iova == 0) or const alpha */
    uint32_t stride_bytes;     /* Row pitch for framebuffer mode (fb_iova != 0) */
    uint64_t fb_iova;          /* 0 = hardware SOLID_FILL; non-zero = ARGB8888 IOVA */
    uint32_t sspp_index;       /* 0..3 = VIG0..3, 4..9 = DMA0..5 (default 9 = DMA5) */
    uint32_t lm_index;         /* 0..7 (default 0 = primary left LM0) */
    uint32_t ctl_index;        /* 0..5 (default 0 = primary CTL0) */
    uint32_t blend_stage;      /* 0..10 (default 10 = topmost overlay stage) */
};

struct sde_reg_write {
    uint64_t phys_addr;
    uint32_t offset;
    uint32_t value;
    char     tag[24];
};

struct sde_compose_resp {
    uint32_t write_count;
    uint32_t mode;             /* 1 = solid_fill, 2 = argb8888_fb */
    uint64_t sspp_base_phys;
    uint64_t lm_base_phys;
    uint64_t ctl_base_phys;
    struct sde_reg_write writes[SDE_MAX_REG_WRITES];
};

struct sde_mmio_req {
    uint32_t offset;           /* Offset from SM8750_MDSS_PHYS_BASE (4-byte aligned) */
    uint32_t value;            /* Retained for ABI compatibility. Ignored on read. */
};

struct sde_mmio_resp {
    uint64_t phys_addr;
    uint32_t offset;
    uint32_t value;
};

struct sde_draw_req {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t argb8888;         /* ARGB8888 color (alpha controls LM_BLENDn_CONST_ALPHA_V1) */
    uint32_t stride_bytes;     /* Row pitch for framebuffer mode (fb_iova != 0) */
    uint64_t fb_iova;          /* 0 = hardware SOLID_FILL; non-zero = ARGB8888 IOVA */
    uint32_t sspp_index;       /* 0..3 = VIG0..3, 4..9 = DMA0..5 (>=10 defaults to 9 = DMA5) */
    uint32_t lm_index;         /* 0..7 (ignored if SDE_DRAW_FLAG_AUTO_LM is set) */
    uint32_t ctl_index;        /* 0..5 (default 0 = primary CTL0) */
    uint32_t blend_stage;      /* 0..10 (default 10 = topmost overlay stage) */
    uint32_t flags;            /* SDE_DRAW_FLAG_* */
    uint32_t reserved;
};

struct sde_draw_resp {
    uint32_t applied_writes;
    uint32_t sspp_index;
    uint32_t lm_index;
    uint32_t ctl_index;
    uint32_t blend_stage;
    uint32_t local_x;
    uint32_t fg_src_sel;
    uint32_t ctl_pipe_active;
    uint32_t ctl_fetch_active;
    uint32_t ctl_flush_mask;
    uint32_t keep_alive;
    uint32_t refresh_count;
};

struct sde_batch_rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t argb8888;         /* ARGB8888 solid-fill color + const alpha */
    uint32_t sspp_index;       /* 0..9 or SDE_AUTO_SELECT (picks idle DMA5..DMA2) */
    uint32_t blend_stage;      /* 0..10 or SDE_AUTO_SELECT (picks idle stage 10..0) */
    uint32_t reserved;
};

struct sde_batch_req {
    uint32_t ctl_index;        /* 0..5 (default 0 = primary CTL0) */
    uint32_t flags;            /* SDE_DRAW_FLAG_KEEP_ALIVE */
    uint32_t rect_count;       /* 1..SDE_MAX_OVERLAYS (rects crossing x=952 auto-split) */
    uint32_t reserved;
    struct sde_batch_rect rects[SDE_MAX_OVERLAYS];
};

struct sde_batch_slot_info {
    uint32_t sspp_index;
    uint32_t lm_index;
    uint32_t blend_stage;
    uint32_t local_x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t fg_src_sel;
};

struct sde_batch_resp {
    uint32_t slot_count;
    uint32_t applied_writes;
    uint32_t ctl_index;
    uint32_t ctl_pipe_active;
    uint32_t ctl_fetch_active;
    uint32_t ctl_flush_mask;
    uint32_t keep_alive;
    uint32_t refresh_count;
    struct sde_batch_slot_info slots[SDE_MAX_OVERLAYS];
};

struct sde_probe_hw_req {
    uint32_t ctl_index;        /* 0..5 (default 0) */
    uint32_t reserved;
};

struct sde_probe_hw_resp {
    uint32_t mdss_hw_rev;
    uint32_t sde_top_hw_rev;
    uint32_t ctl_index;
    uint32_t ctl_fetch_active;
    uint32_t ctl_pipe_active;
    uint32_t ctl_lm_active;
    uint32_t lm0_out_size;
    uint32_t lm1_out_size;
    uint32_t lm0_stage_sel[11];
    uint32_t lm1_stage_sel[11];
    uint32_t active_overlay_count;
    uint32_t refresh_count;
};

struct sde_stats_req {
    uint32_t reset;            /* Non-zero to reset counters after reading */
    uint32_t reserved;
};

struct sde_stats_resp {
    uint32_t vsync_frames;
    uint32_t pre_repairs;
    uint32_t flush_repairs;
    uint32_t sspp_repairs;
    uint32_t vsync_dirty_latches;
    uint32_t vsync_gap_crossings;
    uint32_t yield_count;
    uint32_t max_gap_us;
    uint32_t last_frame;
    uint32_t last_line;
    uint32_t last_flush;
    uint32_t last_dirty_reason;
};

struct sde_resume_resp {
    uint32_t resumed_kind;     /* 0 = already active, 1 = draw_rect, 2 = draw_batch */
    uint32_t slot_count;       /* Active overlay slots after resume */
    uint32_t keep_alive;       /* Keep-alive state after resume */
    uint32_t reserved;
};

#endif
