/*
 * XOX SM8750 Snapdragon Display Engine (SDE) Direct Rendering & RM Interception
 * Service ("sde_render").
 *
 * Runs in AGE EL1 independently of Linux:
 *   1. Auto-discovers the live `struct sde_rm` inside `msm_drm` by walking
 *      `swapper_pg_dir` via `runtime->translate` + `runtime->phys_read`:
 *        sde_dbg_base(+0x30) -> dev(+0x98 driver_data) -> drm_dev/priv ->
 *        sde_kms(+0x878) -> struct sde_rm (verified via sde_kms->rm_init == 1).
 *   2. Enumerates live SDE hardware blocks (SSPP VIG/DMA, LM, CTL, INTF, DSPP,
 *      PINGPONG, DSC) and their active `sde_rm_rsvp` reservations.
 *   3. Reserves / pins an idle SSPP (or chosen block) directly in `sde_rm` so
 *      Linux DRM's Resource Manager skips it during atomic commits without
 *      touching code pages (zero KCFI risk), with full clean UNPIN & automatic
 *      rollback on module STOP/FINI.
 *   4. Computes exact verified SM8750 (DPU 11.x) SSPP + LM + CTL hardware
 *      register write sequences for both SOLID_FILL and ARGB8888 IOVA overlay
 *      rendering (ready for direct MMIO programming when AGE maps 0x0AE00000).
 */
#include "age/xox_format.h"
#include "sm8750_sde_regs.h"
#include "sde_render_api.h"

#define LINUX_DEV_OFF_DRIVER_DATA   0x098U
#define LINUX_DRM_DEV_OFF_PRIVATE   0x038U
#define MSM_PRIV_OFF_KMS            0x008U
#define SDE_DBG_BASE_OFF_DEV        0x030U
#define SDE_SCAN_LIST_GUARD         64U
#define SDE_KEEPALIVE_BURST_NS      40000000ULL  /* 40 ms minimum burst before yielding for IPC */
#define SDE_KEEPALIVE_MAX_BURST_NS  160000000ULL /* 160 ms hard cap (far below 2s watchdog) */
#define SDE_KEEPALIVE_SAFE_LINE_MIN 80U          /* Early active scanout: >=2.8 ms before VSYNC */
#define SDE_KEEPALIVE_SAFE_LINE_MAX 1500U
#define SDE_KEEPALIVE_WAIT_KEY      0x5344454BULL /* "SDEK" */

#define SDE_DIRTY_CTL_ACTIVE        (1U << 0)
#define SDE_DIRTY_LM_FG_SEL         (1U << 1)
#define SDE_DIRTY_LM_OP             (1U << 2)
#define SDE_DIRTY_LM_ALPHA          (1U << 3)
#define SDE_DIRTY_SSPP              (1U << 4)
#define SDE_DIRTY_SUSPEND           (1U << 5)
#define SDE_SUSPEND_IDLE_NS         2000000ULL   /* 2 ms with 0 Linux pipes -> display turning off */

static const uint32_t g_sm8750_sspp_offs[SM8750_SSPP_COUNT] = {
    SM8750_SSPP_VIG0_OFF, SM8750_SSPP_VIG1_OFF,
    SM8750_SSPP_VIG2_OFF, SM8750_SSPP_VIG3_OFF,
    SM8750_SSPP_DMA0_OFF, SM8750_SSPP_DMA1_OFF,
    SM8750_SSPP_DMA2_OFF, SM8750_SSPP_DMA3_OFF,
    SM8750_SSPP_DMA4_OFF, SM8750_SSPP_DMA5_OFF,
};

/* CTL_FLUSH bit positions verified against tb322fc msm_drm.ko (.rodata+0xac34 / 0xac70) */
static const uint32_t g_sm8750_sspp_flush_bits[SM8750_SSPP_COUNT] = {
    0U, 1U, 2U, 18U,               /* VIG0..3 */
    11U, 12U, 24U, 25U, 13U, 14U,  /* DMA0..5 */
};

static const uint32_t g_sm8750_lm_flush_bits[SM8750_LM_COUNT] = {
    6U, 7U, 8U, 9U, 10U, 20U, 21U, 27U,
};

/* CTL_FETCH_PIPE_ACTIVE (+0xFC) and CTL_PIPE_ACTIVE (+0x12C) bit positions (.rodata+0xa9e4) */
static const uint32_t g_sm8750_sspp_active_bits[SM8750_SSPP_COUNT] = {
    16U, 17U, 18U, 19U,            /* VIG0..3 */
    0U, 1U, 2U, 3U, 4U, 5U,        /* DMA0..5 */
};

/* DPU 11.x LM_BLENDn_FG_SRC_SEL_V1 (+stage_off+0x04) slot-0 pipe code (sde_hw_lm_setup_blendstage) */
static const uint32_t g_sm8750_sspp_fg_code[SM8750_SSPP_COUNT] = {
    0x40U, 0x41U, 0x42U, 0x43U,    /* VIG0..3 rect0 */
    0x00U, 0x01U, 0x02U, 0x03U, 0x04U, 0x05U, /* DMA0..5 rect0 */
};

/* Candidate idle-SSPP preference order for auto allocation (high DMA first) */
static const uint32_t g_sm8750_auto_sspp_order[SM8750_SSPP_COUNT] = {
    9U, 8U, 7U, 6U, 5U, 4U, 3U, 2U, 1U, 0U,
};

struct sde_overlay_state {
    uint8_t  active;
    uint8_t  saved_lm_valid;
    uint8_t  saved_clk_valid;
    uint8_t  pad;
    uint32_t local_x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t argb8888;
    uint32_t stride_bytes;
    uint64_t fb_iova;
    uint32_t sspp_index;
    uint32_t lm_index;
    uint32_t ctl_index;
    uint32_t blend_stage;
    uint32_t saved_blend_op;
    uint32_t saved_const_alpha;
    uint32_t saved_clk_ctrl;
};

struct sde_pin_record {
    uint8_t  active;
    uint8_t  pad[3];
    uint32_t blk_type;
    uint32_t blk_id;
    uint32_t reserved;
    uint64_t blk_va;
    uint64_t rsvp_field_pa;
    uint64_t old_rsvp_va;
    uint64_t new_rsvp_va;
};

enum sde_saved_req_kind {
    SDE_SAVED_NONE  = 0U,
    SDE_SAVED_RECT  = 1U,
    SDE_SAVED_BATCH = 2U,
};

struct sde_render_state {
    const struct age_xox_runtime *runtime;
    const struct age_mmio_ops_v1 *mmio;
    const struct age_process_ops_v1 *proc;
    age_module_id_t module_id;
    age_thread_id_t keepalive_tid;
    uint32_t shutting_down;
    uint32_t pad0;
    uint64_t swapper_pgd_pa;
    uint64_t sde_rm_va;
    uint64_t sde_kms_va;
    uint64_t drm_dev_va;
    uint32_t direct_mmio_ready;
    struct sde_pin_record pin;
    uint32_t overlay_count;
    uint32_t overlay_ctl_index;
    uint32_t overlay_keep_alive;
    uint32_t overlay_refresh_count;
    uint32_t pending_flush;
    uint32_t pending_flush_frame;
    uint32_t flushed_frame_valid;
    uint32_t flushed_frame;
    uint32_t prev_frame_valid;
    uint32_t prev_frame;
    uint32_t prev_flush;
    uint32_t prev_dirty;
    uint32_t yield_frame_valid;
    uint32_t yield_frame;
    uint64_t yield_tick;
    uint32_t intf_seen_enabled;
    uint32_t linux_idle_count;
    uint64_t linux_idle_start_tick;
    uint32_t saved_req_kind;
    uint32_t parked_for_resume;
    struct sde_draw_req saved_draw_req;
    struct sde_batch_req saved_batch_req;
    struct sde_stats_resp stats;
    struct sde_overlay_state overlays[SDE_MAX_OVERLAYS];
};

static struct sde_render_state g_sde;

static void sde_zero(void *dst, size_t n)
{
    uint8_t *p = dst;
    while (n--)
        *p++ = 0;
}

static void sde_copy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    while (n--)
        *d++ = *s++;
}

static void sde_strcpy_trunc(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (!cap)
        return;
    while (src[i] && i + 1U < cap) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

/*
 * Native ARM64 3-level (39-bit VA, 4 KiB granule) TTBR1 page-table walker.
 * Handles the full TTBR1 range 0xffffff8000000000..0xffffffffffffffff
 * (including linear-map kmalloc pointers whose bit 38 == 0), supporting
 * L1 1 GiB blocks, L2 2 MiB blocks, and L3 4 KiB pages.
 */
static age_status_t kva_to_pa(uint64_t pgd_pa, uint64_t va, uint64_t *pa_out)
{
    uint64_t table = pgd_pa & 0x0000fffffffff000ULL;
    uint32_t level;

    if (!g_sde.runtime || !g_sde.runtime->phys_read || !table || !pa_out)
        return AGE_EINVAL;
    if ((va >> 39) != 0x1ffffffULL)
        return AGE_EINVAL;

    for (level = 0; level < 3U; ++level) {
        uint32_t shift = 30U - level * 9U;
        uint32_t idx = (uint32_t)((va >> shift) & 0x1ffULL);
        uint64_t desc = 0;
        age_status_t st;

        st = g_sde.runtime->phys_read(g_sde.runtime->context,
                                      table + (uint64_t)idx * 8ULL,
                                      &desc, sizeof(desc));
        if (st != AGE_OK)
            return st;
        if (!(desc & 1ULL))
            return AGE_ENOENT;
        if (level < 2U && !(desc & 2ULL)) {
            /* Block descriptor: 1 GiB (level 0) or 2 MiB (level 1) */
            uint64_t mask = (1ULL << shift) - 1ULL;
            uint64_t base = desc & 0x0000fffffffff000ULL & ~mask;
            *pa_out = base | (va & mask);
            return AGE_OK;
        }
        if (level == 2U) {
            if (!(desc & 2ULL))
                return AGE_ECORRUPT;
            *pa_out = (desc & 0x0000fffffffff000ULL) | (va & 0xfffULL);
            return AGE_OK;
        }
        table = desc & 0x0000fffffffff000ULL;
        if (!table)
            return AGE_ECORRUPT;
    }
    return AGE_ENOENT;
}

static age_status_t kread(uint64_t pgd_pa, uint64_t va, void *buf, size_t len)
{
    uint8_t *out = buf;
    size_t done = 0;

    if (!g_sde.runtime || !g_sde.runtime->phys_read)
        return AGE_ENOTSUP;
    while (done < len) {
        uint64_t cur_va = va + done;
        uint64_t pa = 0;
        size_t chunk = 4096U - (size_t)(cur_va & 0xfffULL);
        age_status_t st;

        if (chunk > len - done)
            chunk = len - done;
        st = kva_to_pa(pgd_pa, cur_va, &pa);
        if (st != AGE_OK)
            return st;
        st = g_sde.runtime->phys_read(g_sde.runtime->context, pa, out + done, chunk);
        if (st != AGE_OK)
            return st;
        done += chunk;
    }
    return AGE_OK;
}

static age_status_t kread64(uint64_t pgd_pa, uint64_t va, uint64_t *out)
{
    return kread(pgd_pa, va, out, sizeof(*out));
}

static age_status_t kread32(uint64_t pgd_pa, uint64_t va, uint32_t *out)
{
    return kread(pgd_pa, va, out, sizeof(*out));
}

static bool is_kernel_ptr(uint64_t va)
{
    return va >= 0xffffff8000000000ULL && (va & 7ULL) == 0ULL;
}

/* Validate candidate sde_kms pointer and extract its embedded struct sde_rm VA */
static bool validate_sde_kms(uint64_t pgd_pa, uint64_t kms_va,
                             uint64_t *rm_va_out, uint64_t *drm_dev_out)
{
    uint64_t kms_dev = 0;
    uint64_t rm_dev = 0;
    uint64_t hw_mdp = 0;
    uint8_t rm_init = 0;
    uint64_t rm_va;

    if (!is_kernel_ptr(kms_va))
        return false;
    if (kread64(pgd_pa, kms_va + SDE_KMS_OFF_DEV, &kms_dev) != AGE_OK)
        return false;
    if (!is_kernel_ptr(kms_dev))
        return false;
    if (kread(pgd_pa, kms_va + SDE_KMS_OFF_RM_INIT, &rm_init, 1U) != AGE_OK || rm_init != 1U)
        return false;
    rm_va = kms_va + SDE_KMS_OFF_RM;
    if (kread64(pgd_pa, rm_va + SDE_RM_OFF_DEV, &rm_dev) != AGE_OK)
        return false;
    if (rm_dev != kms_dev)
        return false;
    if (kread64(pgd_pa, rm_va + SDE_RM_OFF_HW_MDP, &hw_mdp) != AGE_OK || !is_kernel_ptr(hw_mdp))
        return false;
    *rm_va_out = rm_va;
    if (drm_dev_out)
        *drm_dev_out = kms_dev;
    return true;
}

/* Auto-discover sde_rm starting from msm_drm!sde_dbg_base */
static age_status_t discover_sde_rm(uint64_t pgd_pa, uint64_t dbg_base_va,
                                    uint64_t *kms_out, uint64_t *rm_out,
                                    uint64_t *drm_dev_out)
{
    uint64_t dev_va = 0;
    uint64_t drvdata = 0;
    uint64_t cand_kms = 0;
    uint64_t cand_priv = 0;

    if (!is_kernel_ptr(dbg_base_va))
        return AGE_EINVAL;
    if (kread64(pgd_pa, dbg_base_va + SDE_DBG_BASE_OFF_DEV, &dev_va) != AGE_OK ||
        !is_kernel_ptr(dev_va))
        return AGE_ENOENT;
    if (kread64(pgd_pa, dev_va + LINUX_DEV_OFF_DRIVER_DATA, &drvdata) != AGE_OK ||
        !is_kernel_ptr(drvdata))
        return AGE_ENOENT;

    /* Path A: drvdata == struct drm_device * -> dev_private(+0x38) -> kms(+0x08) */
    if (kread64(pgd_pa, drvdata + LINUX_DRM_DEV_OFF_PRIVATE, &cand_priv) == AGE_OK &&
        is_kernel_ptr(cand_priv) &&
        kread64(pgd_pa, cand_priv + MSM_PRIV_OFF_KMS, &cand_kms) == AGE_OK &&
        validate_sde_kms(pgd_pa, cand_kms, rm_out, drm_dev_out)) {
        if (kms_out)
            *kms_out = cand_kms;
        return AGE_OK;
    }

    /* Path B: drvdata == struct msm_drm_private * -> kms(+0x08) */
    if (kread64(pgd_pa, drvdata + MSM_PRIV_OFF_KMS, &cand_kms) == AGE_OK &&
        validate_sde_kms(pgd_pa, cand_kms, rm_out, drm_dev_out)) {
        if (kms_out)
            *kms_out = cand_kms;
        return AGE_OK;
    }

    /* Path C: drvdata == struct sde_kms * directly */
    if (validate_sde_kms(pgd_pa, drvdata, rm_out, drm_dev_out)) {
        if (kms_out)
            *kms_out = drvdata;
        return AGE_OK;
    }
    return AGE_ENOENT;
}

static void sde_init_mmio(const struct age_xox_runtime *runtime)
{
    static const struct age_uuid mmio_uuid = AGE_MMIO_INTERFACE_UUID_INIT;
    static const struct age_uuid proc_uuid = AGE_PROCESS_INTERFACE_UUID_INIT;
    const void *iface = NULL;
    const struct age_mmio_ops_v1 *mmio;
    const struct age_process_ops_v1 *proc;
    size_t map_size = (SM8750_MDSS_PHYS_SIZE + 0xfffU) & ~0xfffU;
    age_status_t st;

    g_sde.mmio = NULL;
    g_sde.proc = NULL;
    g_sde.direct_mmio_ready = 0U;
    if (!runtime || !runtime->query_interface ||
        runtime->struct_size < AGE_XOX_RUNTIME_V4_11_SIZE)
        return;

    st = runtime->query_interface(runtime->context, &proc_uuid,
                                  AGE_PROCESS_INTERFACE_VERSION, &iface);
    if (st == AGE_OK && iface) {
        proc = iface;
        if (proc->abi_version == AGE_PROCESS_INTERFACE_VERSION &&
            proc->struct_size >= sizeof(*proc) &&
            proc->thread_create && proc->thread_sleep &&
            proc->thread_park && proc->thread_unpark &&
            proc->thread_exit) {
            g_sde.proc = proc;
        }
    }

    iface = NULL;
    st = runtime->query_interface(runtime->context, &mmio_uuid,
                                  AGE_MMIO_INTERFACE_VERSION, &iface);
    if (st != AGE_OK || !iface)
        return;
    mmio = iface;
    if (mmio->abi_version != AGE_MMIO_INTERFACE_VERSION ||
        mmio->struct_size < sizeof(*mmio) ||
        !mmio->mmio_map || !mmio->mmio_read32 || !mmio->mmio_write32)
        return;
    st = mmio->mmio_map(runtime->context, SM8750_MDSS_PHYS_BASE, map_size);
    if (st != AGE_OK)
        return;
    g_sde.mmio = mmio;
    g_sde.direct_mmio_ready = 1U;
}

static age_status_t sde_unpin_internal(void)
{
    age_status_t st;

    if (!g_sde.pin.active)
        return AGE_OK;
    if (!g_sde.runtime || !g_sde.runtime->phys_write)
        return AGE_ENOTSUP;
    st = g_sde.runtime->phys_write(g_sde.runtime->context,
                                   g_sde.pin.rsvp_field_pa,
                                   &g_sde.pin.old_rsvp_va,
                                   sizeof(g_sde.pin.old_rsvp_va));
    if (st == AGE_OK) {
#if defined(__aarch64__)
        __asm__ volatile("dsb ish" : : : "memory");
#endif
        sde_zero(&g_sde.pin, sizeof(g_sde.pin));
    }
    return st;
}

static bool sde_caller_is_trusted(const struct age_call_context *call)
{
    if (!call)
        return false;
    if (call->caller_module == 1ULL || call->caller_module == g_sde.module_id)
        return true;
#if defined(__aarch64__)
    /* On live AGE resident, module 2 is age.linux.gateway (IPC control plane) */
    if (call->caller_module == 2ULL && g_sde.module_id > 2ULL)
        return true;
#endif
    return false;
}

static age_status_t sde_svc_info(
    struct age_call_context *call, void *ctx,
    const void *req, size_t req_size,
    void *resp, size_t *resp_size)
{
    struct sde_info_resp out;
    (void)call; (void)ctx; (void)req; (void)req_size;

    if (!resp || !resp_size || *resp_size < sizeof(out))
        return AGE_ENOSPC;
    sde_zero(&out, sizeof(out));
    out.abi_version       = SDE_RENDER_VERSION;
    out.panel_width       = SM8750_PANEL_WIDTH;
    out.panel_height      = SM8750_PANEL_HEIGHT;
    out.sspp_count        = SM8750_SSPP_COUNT;
    out.lm_count          = SM8750_LM_COUNT;
    out.ctl_count         = SM8750_CTL_COUNT;
    out.mdp_phys_base     = SM8750_MDSS_PHYS_BASE;
    out.sde_top_phys      = SM8750_SDE_TOP_PHYS;
    out.attached_rm_va    = g_sde.sde_rm_va;
    out.swapper_pgd_pa    = g_sde.swapper_pgd_pa;
    out.pinned_count      = g_sde.pin.active ? 1U : 0U;
    out.pinned_blk_type   = g_sde.pin.blk_type;
    out.pinned_blk_id     = g_sde.pin.blk_id;
    out.direct_mmio_ready = g_sde.direct_mmio_ready;
    sde_copy(resp, &out, sizeof(out));
    *resp_size = sizeof(out);
    return AGE_OK;
}

static age_status_t sde_svc_scan_rm(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    struct sde_scan_rm_req req;
    struct sde_scan_rm_resp resp;
    uint64_t rm_va = 0;
    uint64_t kms_va = 0;
    uint64_t drm_dev = 0;
    uint64_t hw_mdp = 0;
    uint32_t type;
    age_status_t st;

    (void)ctx;
    if (!sde_caller_is_trusted(call))
        return AGE_EPERM;
    if (!req_buf || req_size < sizeof(req))
        return AGE_EINVAL;
    if (!resp_buf || !resp_size || *resp_size < sizeof(resp))
        return AGE_ENOSPC;
    sde_copy(&req, req_buf, sizeof(req));
    if (!req.swapper_pgd_pa)
        return AGE_EINVAL;

    if (req.sde_rm_va) {
        rm_va = req.sde_rm_va;
        (void)kread64(req.swapper_pgd_pa, rm_va + SDE_RM_OFF_DEV, &drm_dev);
    } else if (req.sde_kms_va) {
        if (!validate_sde_kms(req.swapper_pgd_pa, req.sde_kms_va, &rm_va, &drm_dev))
            return AGE_ENOENT;
        kms_va = req.sde_kms_va;
    } else if (req.sde_dbg_base_va) {
        st = discover_sde_rm(req.swapper_pgd_pa, req.sde_dbg_base_va,
                             &kms_va, &rm_va, &drm_dev);
        if (st != AGE_OK)
            return st;
    } else {
        return AGE_EINVAL;
    }

    if (kread64(req.swapper_pgd_pa, rm_va + SDE_RM_OFF_HW_MDP, &hw_mdp) != AGE_OK)
        return AGE_ENOENT;

    g_sde.swapper_pgd_pa = req.swapper_pgd_pa;
    g_sde.sde_rm_va      = rm_va;
    g_sde.sde_kms_va     = kms_va;
    g_sde.drm_dev_va     = drm_dev;

    sde_zero(&resp, sizeof(resp));
    resp.sde_rm_va  = rm_va;
    resp.drm_dev_va = drm_dev;
    resp.hw_mdp_va  = hw_mdp;

    for (type = 0; type < SDE_RM_HW_BLK_TYPE_MAX; ++type) {
        uint64_t head_va = rm_va + SDE_RM_OFF_HW_BLKS + (uint64_t)type * 16ULL;
        uint64_t node_va = 0;
        uint32_t guard;

        if (kread64(req.swapper_pgd_pa, head_va, &node_va) != AGE_OK)
            continue;
        for (guard = 0; guard < SDE_SCAN_LIST_GUARD && node_va && node_va != head_va; ++guard) {
            uint64_t next_va = 0;
            uint64_t rsvp_va = 0;
            uint64_t hw_va = 0;
            uint64_t blk_pa = 0;
            uint32_t btype = 0;
            uint32_t bid = 0;
            uint32_t enc_id = 0;
            uint32_t seq = 0;

            if (!is_kernel_ptr(node_va))
                break;
            if (kread64(req.swapper_pgd_pa, node_va + SDE_RM_BLK_OFF_LIST, &next_va) != AGE_OK)
                break;
            (void)kread64(req.swapper_pgd_pa, node_va + SDE_RM_BLK_OFF_RSVP, &rsvp_va);
            (void)kread32(req.swapper_pgd_pa, node_va + SDE_RM_BLK_OFF_TYPE, &btype);
            (void)kread32(req.swapper_pgd_pa, node_va + SDE_RM_BLK_OFF_ID, &bid);
            (void)kread64(req.swapper_pgd_pa, node_va + SDE_RM_BLK_OFF_HW, &hw_va);
            (void)kva_to_pa(req.swapper_pgd_pa, node_va, &blk_pa);

            if (is_kernel_ptr(rsvp_va)) {
                (void)kread32(req.swapper_pgd_pa, rsvp_va + SDE_RM_RSVP_OFF_ENC_ID, &enc_id);
                (void)kread32(req.swapper_pgd_pa, rsvp_va + SDE_RM_RSVP_OFF_SEQ, &seq);
            }

            resp.total_blks++;
            if (type == SDE_BLK_LM || type == SDE_BLK_CTL) {
                if (rsvp_va)
                    resp.busy_sspp_count++;
                else
                    resp.free_sspp_count++;
            }

            if ((req.filter_type_mask == 0U || (req.filter_type_mask & (1U << type))) &&
                resp.returned_count < SDE_MAX_SCAN_BLKS) {
                struct sde_rm_blk_entry *e = &resp.blks[resp.returned_count++];
                e->type    = btype;
                e->id      = bid;
                e->enc_id  = enc_id;
                e->seq     = seq;
                e->blk_va  = node_va;
                e->blk_pa  = blk_pa;
                e->hw_va   = hw_va;
                e->rsvp_va = rsvp_va;
            }
            node_va = next_va;
        }
    }

    sde_copy(resp_buf, &resp, sizeof(resp));
    *resp_size = sizeof(resp);
    return AGE_OK;
}

static age_status_t sde_svc_pin_blk(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    struct sde_pin_req req;
    struct sde_pin_resp resp;
    uint64_t head_va;
    uint64_t node_va = 0;
    uint32_t guard;

    (void)ctx;
    if (!sde_caller_is_trusted(call))
        return AGE_EPERM;
    if (!g_sde.sde_rm_va || !g_sde.swapper_pgd_pa)
        return AGE_ESTATE;
    if (g_sde.pin.active)
        return AGE_EBUSY;
    if (!req_buf || req_size < sizeof(req))
        return AGE_EINVAL;
    if (!resp_buf || !resp_size || *resp_size < sizeof(resp))
        return AGE_ENOSPC;

    sde_copy(&req, req_buf, sizeof(req));
    if (req.blk_type >= SDE_RM_HW_BLK_TYPE_MAX || !is_kernel_ptr(req.sentinel_rsvp_va))
        return AGE_EINVAL;

    /* Ensure sentinel_rsvp_va is actually mapped in Linux TTBR1 so RM won't fault */
    {
        uint64_t test_pa = 0;
        if (kva_to_pa(g_sde.swapper_pgd_pa, req.sentinel_rsvp_va, &test_pa) != AGE_OK)
            return AGE_EINVAL;
    }

    head_va = g_sde.sde_rm_va + SDE_RM_OFF_HW_BLKS + (uint64_t)req.blk_type * 16ULL;
    if (kread64(g_sde.swapper_pgd_pa, head_va, &node_va) != AGE_OK)
        return AGE_ENOENT;

    for (guard = 0; guard < SDE_SCAN_LIST_GUARD && node_va && node_va != head_va; ++guard) {
        uint64_t next_va = 0;
        uint64_t rsvp_va = 0;
        uint32_t bid = 0;

        if (!is_kernel_ptr(node_va))
            break;
        if (kread64(g_sde.swapper_pgd_pa, node_va + SDE_RM_BLK_OFF_LIST, &next_va) != AGE_OK)
            break;
        (void)kread64(g_sde.swapper_pgd_pa, node_va + SDE_RM_BLK_OFF_RSVP, &rsvp_va);
        (void)kread32(g_sde.swapper_pgd_pa, node_va + SDE_RM_BLK_OFF_ID, &bid);

        if ((req.blk_id == 0U && rsvp_va == 0ULL) || (req.blk_id != 0U && bid == req.blk_id)) {
            uint64_t rsvp_field_pa = 0;
            uint64_t blk_pa = 0;
            age_status_t st;

            if (rsvp_va != 0ULL)
                return AGE_EBUSY;
            st = kva_to_pa(g_sde.swapper_pgd_pa, node_va + SDE_RM_BLK_OFF_RSVP, &rsvp_field_pa);
            if (st != AGE_OK)
                return st;
            (void)kva_to_pa(g_sde.swapper_pgd_pa, node_va, &blk_pa);

            /* Pin hardware block in sde_rm by installing sentinel rsvp pointer */
            st = g_sde.runtime->phys_write(g_sde.runtime->context, rsvp_field_pa,
                                           &req.sentinel_rsvp_va, sizeof(req.sentinel_rsvp_va));
            if (st != AGE_OK)
                return st;
#if defined(__aarch64__)
            __asm__ volatile("dsb ish" : : : "memory");
#endif

            g_sde.pin.active        = 1U;
            g_sde.pin.blk_type      = req.blk_type;
            g_sde.pin.blk_id        = bid;
            g_sde.pin.blk_va        = node_va;
            g_sde.pin.rsvp_field_pa = rsvp_field_pa;
            g_sde.pin.old_rsvp_va   = rsvp_va;
            g_sde.pin.new_rsvp_va   = req.sentinel_rsvp_va;

            sde_zero(&resp, sizeof(resp));
            resp.blk_type    = req.blk_type;
            resp.blk_id      = bid;
            resp.blk_va      = node_va;
            resp.blk_pa      = blk_pa;
            resp.old_rsvp_va = rsvp_va;
            resp.new_rsvp_va = req.sentinel_rsvp_va;
            sde_copy(resp_buf, &resp, sizeof(resp));
            *resp_size = sizeof(resp);
            return AGE_OK;
        }
        node_va = next_va;
    }
    return AGE_ENOENT;
}

static age_status_t sde_svc_unpin_blk(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    age_status_t st;
    (void)ctx; (void)req_buf; (void)req_size; (void)resp_buf;
    if (!sde_caller_is_trusted(call))
        return AGE_EPERM;
    st = sde_unpin_internal();
    if (resp_size)
        *resp_size = 0;
    return st;
}

static void push_reg(struct sde_compose_resp *r, uint64_t base, uint32_t off,
                     uint32_t val, const char *tag)
{
    struct sde_reg_write *w;
    if (r->write_count >= SDE_MAX_REG_WRITES)
        return;
    w = &r->writes[r->write_count++];
    w->phys_addr = base + off;
    w->offset    = off;
    w->value     = val;
    sde_strcpy_trunc(w->tag, sizeof(w->tag), tag);
}

static age_status_t sde_resolve_geometry(
    uint32_t x, uint32_t y, uint32_t width, uint32_t height,
    uint32_t req_lm, uint32_t auto_lm,
    uint32_t *lm_idx_out, uint32_t *local_x_out)
{
    uint32_t lm_idx;
    uint32_t local_x;

    if (!width || !height ||
        x >= SM8750_PANEL_WIDTH || width > SM8750_PANEL_WIDTH - x ||
        y >= SM8750_PANEL_HEIGHT || height > SM8750_PANEL_HEIGHT - y)
        return AGE_EINVAL;

    if (auto_lm) {
        if (x >= SM8750_LM_SPLIT_X) {
            lm_idx = 1U;
            local_x = x - SM8750_LM_SPLIT_X;
        } else {
            if (x + width > SM8750_LM_SPLIT_X)
                return AGE_EINVAL;
            lm_idx = 0U;
            local_x = x;
        }
    } else {
        lm_idx = req_lm < SM8750_LM_COUNT ? req_lm : 0U;
        if (lm_idx == 1U && x >= SM8750_LM_SPLIT_X) {
            local_x = x - SM8750_LM_SPLIT_X;
        } else if (lm_idx <= 1U) {
            if (x >= SM8750_LM_SPLIT_X || x + width > SM8750_LM_SPLIT_X)
                return AGE_EINVAL;
            local_x = x;
        } else {
            local_x = x;
        }
    }

    *lm_idx_out = lm_idx;
    *local_x_out = local_x;
    return AGE_OK;
}

static uint32_t sde_calc_const_alpha(uint32_t argb8888)
{
    /* DPU 12.0 uses 10-bit constant alpha: (fg10 << 16) | bg10 */
    uint32_t a8   = (argb8888 >> 24) & 0xffU;
    uint32_t fg10 = (a8 << 2) | (a8 >> 6);
    uint32_t bg10 = 0x3ffU - fg10;
    return (fg10 << 16) | bg10;
}

static uint32_t sde_calc_blend_op(uint64_t fb_iova, uint32_t argb8888)
{
    uint32_t alpha = (argb8888 >> 24) & 0xffU;
    if (fb_iova != 0ULL && alpha == 0xffU)
        return LM_BLEND_OP_SRC_OVER;
    return LM_BLEND_OP_CONST_ALPHA;
}

static uint32_t sde_calc_fg_src_sel(uint32_t sspp_idx)
{
    return 0x0000C000U | (g_sm8750_sspp_fg_code[sspp_idx] & 0xffU);
}

static uint32_t sde_calc_flush_mask(uint32_t sspp_idx, uint32_t lm_idx)
{
    return (1U << g_sm8750_sspp_flush_bits[sspp_idx]) |
           (1U << g_sm8750_lm_flush_bits[lm_idx]) |
           (1U << CTL_FLUSH_CTL_BIT);
}

static uint64_t sde_sspp_base(uint32_t sspp_idx)
{
    return SM8750_MDSS_PHYS_BASE + g_sm8750_sspp_offs[sspp_idx];
}

static uint64_t sde_lm_base(uint32_t lm_idx)
{
    return SM8750_MDSS_PHYS_BASE + SM8750_LM0_OFF +
           (uint64_t)lm_idx * SM8750_LM_STRIDE;
}

static uint64_t sde_ctl_base(uint32_t ctl_idx)
{
    return SM8750_MDSS_PHYS_BASE + SM8750_CTL0_OFF +
           (uint64_t)ctl_idx * SM8750_CTL_STRIDE;
}

static age_status_t sde_mmio_rd32(uint64_t phys, uint32_t *out)
{
    if (!g_sde.direct_mmio_ready || !g_sde.mmio || !g_sde.runtime)
        return AGE_ENOTSUP;
    return g_sde.mmio->mmio_read32(g_sde.runtime->context, phys, out);
}

static age_status_t sde_mmio_wr32(uint64_t phys, uint32_t value)
{
    if (!g_sde.direct_mmio_ready || !g_sde.mmio || !g_sde.runtime)
        return AGE_ENOTSUP;
    return g_sde.mmio->mmio_write32(g_sde.runtime->context, phys, value);
}

static void sde_save_slot_hw(struct sde_overlay_state *ov)
{
    uint64_t sspp_base = sde_sspp_base(ov->sspp_index);
    uint64_t lm_base   = sde_lm_base(ov->lm_index);
    uint32_t blend_off = LM_BLEND0_OP + ov->blend_stage * LM_BLEND_STRIDE;

    ov->saved_lm_valid = 0U;
    ov->saved_clk_valid = 0U;
    if (sde_mmio_rd32(sspp_base + SSPP_CLK_CTRL, &ov->saved_clk_ctrl) == AGE_OK)
        ov->saved_clk_valid = 1U;
    if (sde_mmio_rd32(lm_base + blend_off + LM_BLEND_OP_OFF,
                      &ov->saved_blend_op) == AGE_OK &&
        sde_mmio_rd32(lm_base + blend_off + LM_BLEND_CONST_ALPHA_OFF,
                      &ov->saved_const_alpha) == AGE_OK)
        ov->saved_lm_valid = 1U;
}

static age_status_t sde_program_slot_hw(
    const struct sde_overlay_state *ov,
    uint32_t *writes_io)
{
    uint64_t sspp_base = sde_sspp_base(ov->sspp_index);
    uint64_t lm_base   = sde_lm_base(ov->lm_index);
    uint32_t blend_off = LM_BLEND0_OP + ov->blend_stage * LM_BLEND_STRIDE;
    uint32_t dim       = ((ov->height & 0xffffU) << 16) | (ov->width & 0xffffU);
    uint32_t out_x     = ov->local_x;
    uint32_t xy;
    uint32_t fg_sel    = sde_calc_fg_src_sel(ov->sspp_index);
    uint32_t c_alpha   = sde_calc_const_alpha(ov->argb8888);
    uint32_t blend_op  = sde_calc_blend_op(ov->fb_iova, ov->argb8888);
    uint32_t lm1_mode  = 0;
    uint32_t clk_ctrl  = 0;
    uint32_t writes    = 0;
    age_status_t st;

    if (ov->lm_index == 1U &&
        sde_mmio_rd32(sde_lm_base(1U) + LM_OP_MODE, &lm1_mode) == AGE_OK &&
        (lm1_mode & LM_OP_MODE_SPLIT_LEFT_RIGHT)) {
        /* Split-LM mode uses global panel X coordinates on the right mixer */
        out_x = ov->local_x + SM8750_LM_SPLIT_X;
    }
    xy = ((ov->y & 0xffffU) << 16) | (out_x & 0xffffU);

    st = sde_mmio_rd32(sspp_base + SSPP_CLK_CTRL, &clk_ctrl);
    if (st != AGE_OK) return st;
    if (!(clk_ctrl & SSPP_CLK_CTRL_FORCE_ON)) {
        st = sde_mmio_wr32(sspp_base + SSPP_CLK_CTRL,
                           clk_ctrl | SSPP_CLK_CTRL_FORCE_ON);
        if (st != AGE_OK) return st;
        ++writes;
    }

    st = sde_mmio_wr32(sspp_base + SSPP_SRC_SIZE, dim);
    if (st != AGE_OK) return st;
    ++writes;
    st = sde_mmio_wr32(sspp_base + SSPP_SRC_XY, 0U);
    if (st != AGE_OK) return st;
    ++writes;
    st = sde_mmio_wr32(sspp_base + SSPP_OUT_SIZE, dim);
    if (st != AGE_OK) return st;
    ++writes;
    st = sde_mmio_wr32(sspp_base + SSPP_OUT_XY, xy);
    if (st != AGE_OK) return st;
    ++writes;
    st = sde_mmio_wr32(sspp_base + SSPP_SRC_UNPACK_PATTERN, SSPP_UNPACK_ARGB8888);
    if (st != AGE_OK) return st;
    ++writes;

    if (ov->fb_iova == 0ULL) {
        st = sde_mmio_wr32(sspp_base + SSPP_SRC_CONSTANT_COLOR,
                           ov->argb8888 | 0xff000000U);
        if (st != AGE_OK) return st;
        ++writes;
        st = sde_mmio_wr32(sspp_base + SSPP_SRC_FORMAT,
                           SSPP_FMT_ARGB8888 | SSPP_FMT_SOLID_FILL);
        if (st != AGE_OK) return st;
        ++writes;
    } else {
        uint32_t stride = ov->stride_bytes ? ov->stride_bytes : (ov->width * 4U);
        st = sde_mmio_wr32(sspp_base + SSPP_SRC0_ADDR,
                           (uint32_t)(ov->fb_iova & 0xffffffffULL));
        if (st != AGE_OK) return st;
        ++writes;
        st = sde_mmio_wr32(sspp_base + SSPP_SRC_YSTRIDE0, stride);
        if (st != AGE_OK) return st;
        ++writes;
        st = sde_mmio_wr32(sspp_base + SSPP_SRC_FORMAT, SSPP_FMT_ARGB8888);
        if (st != AGE_OK) return st;
        ++writes;
    }
    st = sde_mmio_wr32(sspp_base + SSPP_SRC_OP_MODE, SSPP_OP_MODE_DEFAULT);
    if (st != AGE_OK) return st;
    ++writes;

    st = sde_mmio_wr32(lm_base + blend_off + LM_BLEND_CONST_ALPHA_OFF, c_alpha);
    if (st != AGE_OK) return st;
    ++writes;
    st = sde_mmio_wr32(lm_base + blend_off + LM_BLEND_OP_OFF, blend_op);
    if (st != AGE_OK) return st;
    ++writes;
    st = sde_mmio_wr32(lm_base + blend_off + LM_BLEND_FG_SRC_SEL_OFF, fg_sel);
    if (st != AGE_OK) return st;
    ++writes;

    if (writes_io)
        *writes_io += writes;
    return AGE_OK;
}

static age_status_t sde_program_slot_lm_only(
    const struct sde_overlay_state *ov,
    uint32_t *writes_io)
{
    uint64_t lm_base   = sde_lm_base(ov->lm_index);
    uint32_t blend_off = LM_BLEND0_OP + ov->blend_stage * LM_BLEND_STRIDE;
    uint32_t fg_sel    = sde_calc_fg_src_sel(ov->sspp_index);
    uint32_t c_alpha   = sde_calc_const_alpha(ov->argb8888);
    uint32_t blend_op  = sde_calc_blend_op(ov->fb_iova, ov->argb8888);
    age_status_t st;

    st = sde_mmio_wr32(lm_base + blend_off + LM_BLEND_CONST_ALPHA_OFF, c_alpha);
    if (st != AGE_OK) return st;
    st = sde_mmio_wr32(lm_base + blend_off + LM_BLEND_OP_OFF, blend_op);
    if (st != AGE_OK) return st;
    st = sde_mmio_wr32(lm_base + blend_off + LM_BLEND_FG_SRC_SEL_OFF, fg_sel);
    if (st != AGE_OK) return st;
    if (writes_io)
        *writes_io += 3U;
    return AGE_OK;
}

static bool sde_slot_sspp_drifted(const struct sde_overlay_state *ov)
{
    uint64_t sspp_base = sde_sspp_base(ov->sspp_index);
    uint32_t exp_fmt   = ov->fb_iova == 0ULL
                         ? (SSPP_FMT_ARGB8888 | SSPP_FMT_SOLID_FILL)
                         : SSPP_FMT_ARGB8888;
    uint32_t exp_dim   = ((ov->height & 0xffffU) << 16) | (ov->width & 0xffffU);
    uint32_t out_x     = ov->local_x;
    uint32_t exp_xy;
    uint32_t cur_clk   = 0;
    uint32_t cur_fmt   = 0;
    uint32_t cur_dim   = 0;
    uint32_t cur_xy    = 0;

    if (ov->lm_index == 1U) {
        uint32_t lm1_mode = 0;
        if (sde_mmio_rd32(sde_lm_base(1U) + LM_OP_MODE, &lm1_mode) == AGE_OK &&
            (lm1_mode & LM_OP_MODE_SPLIT_LEFT_RIGHT))
            out_x += SM8750_LM_SPLIT_X;
    }
    exp_xy = ((ov->y & 0xffffU) << 16) | (out_x & 0xffffU);

    if (sde_mmio_rd32(sspp_base + SSPP_CLK_CTRL, &cur_clk) != AGE_OK ||
        !(cur_clk & SSPP_CLK_CTRL_FORCE_ON))
        return true;
    if (sde_mmio_rd32(sspp_base + SSPP_SRC_FORMAT, &cur_fmt) != AGE_OK ||
        cur_fmt != exp_fmt)
        return true;
    if (sde_mmio_rd32(sspp_base + SSPP_OUT_SIZE, &cur_dim) != AGE_OK ||
        cur_dim != exp_dim)
        return true;
    if (sde_mmio_rd32(sspp_base + SSPP_OUT_XY, &cur_xy) != AGE_OK ||
        cur_xy != exp_xy)
        return true;
    if (ov->fb_iova == 0ULL) {
        uint32_t cur_col = 0;
        if (sde_mmio_rd32(sspp_base + SSPP_SRC_CONSTANT_COLOR, &cur_col) != AGE_OK ||
            cur_col != (ov->argb8888 | 0xff000000U))
            return true;
    }
    return false;
}

static age_status_t sde_apply_overlays_internal(
    const struct sde_overlay_state *ovs,
    uint32_t count,
    uint32_t ctl_idx,
    bool fast_repair,
    bool write_flush,
    uint32_t *writes_out,
    uint32_t *fetch_act_out,
    uint32_t *pipe_act_out,
    uint32_t *flush_msk_out)
{
    uint64_t ctl_base  = sde_ctl_base(ctl_idx);
    uint32_t act_bits  = 0;
    uint32_t flush_msk = 0;
    uint32_t cur_flush = 0;
    uint32_t fetch_act = 0;
    uint32_t pipe_act  = 0;
    uint32_t writes    = 0;
    uint32_t i;
    age_status_t st;

    if (!count || count > SDE_MAX_OVERLAYS)
        return AGE_EINVAL;

    if (fast_repair) {
        /*
         * Fast path: restore LM stages and CTL active FIRST (~2 us) to beat
         * VSYNC before checking/healing slower SSPP registers if Linux touched them.
         */
        for (i = 0; i < count; ++i) {
            st = sde_program_slot_lm_only(&ovs[i], &writes);
            if (st != AGE_OK)
                return st;
            act_bits |= (1U << g_sm8750_sspp_active_bits[ovs[i].sspp_index]);
            flush_msk |= sde_calc_flush_mask(ovs[i].sspp_index, ovs[i].lm_index);
        }
        for (i = 0; i < count; ++i) {
            if (sde_slot_sspp_drifted(&ovs[i])) {
                st = sde_program_slot_hw(&ovs[i], &writes);
                if (st != AGE_OK)
                    return st;
                g_sde.stats.sspp_repairs++;
            }
        }
    } else {
        for (i = 0; i < count; ++i) {
            st = sde_program_slot_hw(&ovs[i], &writes);
            if (st != AGE_OK)
                return st;
            act_bits |= (1U << g_sm8750_sspp_active_bits[ovs[i].sspp_index]);
            flush_msk |= sde_calc_flush_mask(ovs[i].sspp_index, ovs[i].lm_index);
        }
    }

    st = sde_mmio_rd32(ctl_base + CTL_FETCH_PIPE_ACTIVE, &fetch_act);
    if (st != AGE_OK) return st;
    fetch_act |= act_bits;
    st = sde_mmio_wr32(ctl_base + CTL_FETCH_PIPE_ACTIVE, fetch_act);
    if (st != AGE_OK) return st;
    ++writes;

    st = sde_mmio_rd32(ctl_base + CTL_PIPE_ACTIVE, &pipe_act);
    if (st != AGE_OK) return st;
    pipe_act |= act_bits;
    st = sde_mmio_wr32(ctl_base + CTL_PIPE_ACTIVE, pipe_act);
    if (st != AGE_OK) return st;
    ++writes;

    if (write_flush) {
        /* Preserve any concurrent Linux DRM pending flush bits before VSYNC latch */
        if (sde_mmio_rd32(ctl_base + CTL_FLUSH, &cur_flush) == AGE_OK)
            st = sde_mmio_wr32(ctl_base + CTL_FLUSH, cur_flush | flush_msk);
        else
            st = sde_mmio_wr32(ctl_base + CTL_FLUSH, flush_msk);
        if (st != AGE_OK) return st;
        ++writes;
    }

    if (writes_out)
        *writes_out = writes;
    if (fetch_act_out)
        *fetch_act_out = fetch_act;
    if (pipe_act_out)
        *pipe_act_out = pipe_act;
    if (flush_msk_out)
        *flush_msk_out = flush_msk;
    return AGE_OK;
}

static void sde_reset_sync_state(void)
{
    g_sde.pending_flush = 0U;
    g_sde.pending_flush_frame = 0U;
    g_sde.flushed_frame_valid = 0U;
    g_sde.flushed_frame = 0U;
    g_sde.prev_frame_valid = 0U;
    g_sde.prev_frame = 0U;
    g_sde.prev_flush = 0U;
    g_sde.prev_dirty = 0U;
    g_sde.yield_frame_valid = 0U;
    g_sde.yield_frame = 0U;
    g_sde.yield_tick = 0ULL;
    g_sde.intf_seen_enabled = 0U;
    g_sde.linux_idle_count = 0U;
    g_sde.linux_idle_start_tick = 0ULL;
}

static bool sde_display_timing_ready(uint32_t ctl_idx)
{
    uint64_t intf1 = SM8750_MDSS_PHYS_BASE + SM8750_INTF1_OFF;
    uint64_t ctl_base = sde_ctl_base(ctl_idx < SM8750_CTL_COUNT ? ctl_idx : 0U);
    uint32_t timing_en = 0U;
    uint32_t lm_act = 0U;

#if !defined(__aarch64__)
    if (!g_sde.intf_seen_enabled)
        return true;
#endif
    if (sde_mmio_rd32(intf1 + INTF_TIMING_ENGINE_EN, &timing_en) != AGE_OK ||
        !(timing_en & 0xffU))
        return false;
    if (sde_mmio_rd32(ctl_base + CTL_LM_ACTIVE, &lm_act) != AGE_OK ||
        lm_act == 0U)
        return false;
    return true;
}

static void sde_suspend_auto_park(void)
{
    if (g_sde.overlay_count > 0U && g_sde.saved_req_kind != SDE_SAVED_NONE)
        g_sde.parked_for_resume = 1U;
    sde_zero(g_sde.overlays, sizeof(g_sde.overlays));
    g_sde.overlay_keep_alive = 0U;
    g_sde.overlay_count = 0U;
    g_sde.overlay_refresh_count = 0U;
    sde_reset_sync_state();
    g_sde.stats.last_dirty_reason |= SDE_DIRTY_SUSPEND;
}

static age_status_t sde_clear_overlay_internal(void)
{
    uint64_t ctl_base;
    uint32_t ctl_idx;
    uint32_t act_bits = 0;
    uint32_t flush_msk = 0;
    uint32_t cur_flush = 0;
    uint32_t fetch_act = 0;
    uint32_t pipe_act = 0;
    uint32_t i;
    age_status_t st = AGE_OK;

    if (!g_sde.overlay_count)
        return AGE_OK;
    if (!g_sde.direct_mmio_ready) {
        sde_zero(g_sde.overlays, sizeof(g_sde.overlays));
        g_sde.overlay_count = 0U;
        g_sde.overlay_keep_alive = 0U;
        g_sde.overlay_refresh_count = 0U;
        sde_reset_sync_state();
        return AGE_OK;
    }

    ctl_idx = g_sde.overlay_ctl_index < SM8750_CTL_COUNT
              ? g_sde.overlay_ctl_index : 0U;
    if (!sde_display_timing_ready(ctl_idx)) {
        sde_suspend_auto_park();
        return AGE_OK;
    }

    for (i = 0; i < g_sde.overlay_count && i < SDE_MAX_OVERLAYS; ++i) {
        const struct sde_overlay_state *ov = &g_sde.overlays[i];
        uint64_t sspp_base;
        uint64_t lm_base;
        uint32_t blend_off;

        if (!ov->active)
            continue;
        sspp_base = sde_sspp_base(ov->sspp_index);
        lm_base   = sde_lm_base(ov->lm_index);
        blend_off = LM_BLEND0_OP + ov->blend_stage * LM_BLEND_STRIDE;

        st = sde_mmio_wr32(lm_base + blend_off + LM_BLEND_FG_SRC_SEL_OFF,
                           LM_BLEND_FG_SRC_SEL_NONE);
        if (st != AGE_OK)
            return st;
        if (ov->saved_lm_valid) {
            (void)sde_mmio_wr32(lm_base + blend_off + LM_BLEND_OP_OFF,
                                ov->saved_blend_op);
            (void)sde_mmio_wr32(lm_base + blend_off + LM_BLEND_CONST_ALPHA_OFF,
                                ov->saved_const_alpha);
        }
        if (ov->saved_clk_valid) {
            (void)sde_mmio_wr32(sspp_base + SSPP_CLK_CTRL, ov->saved_clk_ctrl);
        }
        act_bits  |= (1U << g_sm8750_sspp_active_bits[ov->sspp_index]);
        flush_msk |= sde_calc_flush_mask(ov->sspp_index, ov->lm_index);
    }

    ctl_base = sde_ctl_base(ctl_idx);
    if (act_bits) {
        if (sde_mmio_rd32(ctl_base + CTL_FETCH_PIPE_ACTIVE, &fetch_act) == AGE_OK) {
            (void)sde_mmio_wr32(ctl_base + CTL_FETCH_PIPE_ACTIVE,
                                fetch_act & ~act_bits);
        }
        if (sde_mmio_rd32(ctl_base + CTL_PIPE_ACTIVE, &pipe_act) == AGE_OK) {
            (void)sde_mmio_wr32(ctl_base + CTL_PIPE_ACTIVE,
                                pipe_act & ~act_bits);
        }
    }
    if (flush_msk) {
        if (sde_mmio_rd32(ctl_base + CTL_FLUSH, &cur_flush) == AGE_OK)
            st = sde_mmio_wr32(ctl_base + CTL_FLUSH, cur_flush | flush_msk);
        else
            st = sde_mmio_wr32(ctl_base + CTL_FLUSH, flush_msk);
    }

    sde_zero(g_sde.overlays, sizeof(g_sde.overlays));
    g_sde.overlay_count = 0U;
    g_sde.overlay_keep_alive = 0U;
    g_sde.overlay_refresh_count = 0U;
    sde_reset_sync_state();
    return st;
}

#if defined(__aarch64__)
static uint64_t sde_cntpct(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static uint64_t sde_cntfrq(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}
#endif

static uint32_t sde_read_intf1_frame(bool *valid_out)
{
    uint64_t intf1 = SM8750_MDSS_PHYS_BASE + SM8750_INTF1_OFF;
    uint32_t timing_en = 0;
    uint32_t frame = 0;

    if (sde_mmio_rd32(intf1 + INTF_TIMING_ENGINE_EN, &timing_en) == AGE_OK &&
        (timing_en & 0xffU) &&
        sde_mmio_rd32(intf1 + INTF_FRAME_COUNT, &frame) == AGE_OK) {
        if (valid_out)
            *valid_out = true;
        return frame;
    }
    if (valid_out)
        *valid_out = false;
    return 0U;
}

static bool sde_tick_keep_alive(void)
{
    uint64_t ctl_base;
    uint32_t cur_pipe_act = 0;
    uint32_t cur_fetch_act = 0;
    uint32_t cur_lm_act = 0;
    uint32_t cur_flush = 0;
    uint32_t our_flush_msk = 0;
    uint32_t own_act_bits = 0;
    uint32_t linux_pipes;
    uint32_t dirty_mask = 0;
    uint32_t cur_frame = 0;
    bool frame_valid = false;
#if defined(__aarch64__)
    bool suspend_guard = true;
#else
    bool suspend_guard = g_sde.intf_seen_enabled != 0U;
#endif
    uint32_t i;
    bool did_work = false;

    if (!g_sde.direct_mmio_ready || !g_sde.overlay_count ||
        !g_sde.overlay_keep_alive || g_sde.shutting_down)
        return false;

    ctl_base = sde_ctl_base(g_sde.overlay_ctl_index < SM8750_CTL_COUNT
                            ? g_sde.overlay_ctl_index : 0U);
    cur_frame = sde_read_intf1_frame(&frame_valid);
    if (frame_valid) {
        g_sde.intf_seen_enabled = 1U;
        suspend_guard = true;
    } else if (suspend_guard) {
        /*
         * Display timing engine is disabled (screen turning off / suspend).
         * Immediately cease all MDSS MMIO before Linux collapses MDSS GDSC.
         */
        sde_suspend_auto_park();
        return false;
    }

    if (sde_mmio_rd32(ctl_base + CTL_LM_ACTIVE, &cur_lm_act) != AGE_OK)
        return false;
    if (suspend_guard && cur_lm_act == 0U) {
        sde_suspend_auto_park();
        return false;
    }
    if (sde_mmio_rd32(ctl_base + CTL_FLUSH, &cur_flush) != AGE_OK)
        return false;
    if (sde_mmio_rd32(ctl_base + CTL_PIPE_ACTIVE, &cur_pipe_act) != AGE_OK)
        return false;
    if (sde_mmio_rd32(ctl_base + CTL_FETCH_PIPE_ACTIVE, &cur_fetch_act) != AGE_OK)
        return false;

    for (i = 0; i < g_sde.overlay_count && i < SDE_MAX_OVERLAYS; ++i) {
        own_act_bits |= (1U << g_sm8750_sspp_active_bits[g_sde.overlays[i].sspp_index]);
    }
    linux_pipes = (cur_pipe_act | cur_fetch_act) & ~own_act_bits;
    if (suspend_guard && linux_pipes == 0U) {
        /*
         * Linux atomic_disable cleared all of its own SSPP pipes ahead of
         * panel blanking. Yield the CTL immediately so sde_kms commit_done
         * succeeds cleanly, and auto-park before MDSS power collapse.
         */
        if (g_sde.linux_idle_count == 0U) {
            if (cur_pipe_act & own_act_bits)
                (void)sde_mmio_wr32(ctl_base + CTL_PIPE_ACTIVE,
                                    cur_pipe_act & ~own_act_bits);
            if (cur_fetch_act & own_act_bits)
                (void)sde_mmio_wr32(ctl_base + CTL_FETCH_PIPE_ACTIVE,
                                    cur_fetch_act & ~own_act_bits);
#if defined(__aarch64__)
            g_sde.linux_idle_start_tick = sde_cntpct();
#endif
        }
        g_sde.linux_idle_count++;
#if defined(__aarch64__)
        {
            uint64_t frq = sde_cntfrq();
            uint64_t elapsed_ticks = sde_cntpct() - g_sde.linux_idle_start_tick;
            uint64_t limit_ticks = frq ? (frq * SDE_SUSPEND_IDLE_NS) / 1000000000ULL : 1000ULL;
            if (elapsed_ticks >= limit_ticks)
                sde_suspend_auto_park();
        }
#else
        if (g_sde.linux_idle_count >= 2U)
            sde_suspend_auto_park();
#endif
        return false;
    }
    g_sde.linux_idle_count = 0U;
    g_sde.linux_idle_start_tick = 0ULL;

    for (i = 0; i < g_sde.overlay_count && i < SDE_MAX_OVERLAYS; ++i) {
        const struct sde_overlay_state *ov = &g_sde.overlays[i];
        uint64_t lm_base = sde_lm_base(ov->lm_index);
        uint32_t blend_off = LM_BLEND0_OP + ov->blend_stage * LM_BLEND_STRIDE;
        uint32_t expected_fg = sde_calc_fg_src_sel(ov->sspp_index);
        uint32_t expected_op = sde_calc_blend_op(ov->fb_iova, ov->argb8888);
        uint32_t expected_alpha = sde_calc_const_alpha(ov->argb8888);
        uint32_t act_bit = 1U << g_sm8750_sspp_active_bits[ov->sspp_index];
        uint32_t cur_fg = 0;
        uint32_t cur_op = 0;
        uint32_t cur_alpha = 0;

        our_flush_msk |= sde_calc_flush_mask(ov->sspp_index, ov->lm_index);
        if (!(cur_pipe_act & act_bit) || !(cur_fetch_act & act_bit))
            dirty_mask |= SDE_DIRTY_CTL_ACTIVE;
        if (sde_mmio_rd32(lm_base + blend_off + LM_BLEND_FG_SRC_SEL_OFF,
                          &cur_fg) != AGE_OK)
            return false;
        if (cur_fg != expected_fg)
            dirty_mask |= SDE_DIRTY_LM_FG_SEL;
        if (sde_mmio_rd32(lm_base + blend_off + LM_BLEND_OP_OFF,
                          &cur_op) != AGE_OK)
            return false;
        if (cur_op != expected_op)
            dirty_mask |= SDE_DIRTY_LM_OP;
        if (sde_mmio_rd32(lm_base + blend_off + LM_BLEND_CONST_ALPHA_OFF,
                          &cur_alpha) != AGE_OK)
            return false;
        if (cur_alpha != expected_alpha)
            dirty_mask |= SDE_DIRTY_LM_ALPHA;
    }

    /* Hardware VSYNC telemetry (INTF1_FRAME_COUNT edge detection) */
    if (frame_valid) {
        g_sde.stats.last_frame = cur_frame;
        if (g_sde.prev_frame_valid && cur_frame != g_sde.prev_frame) {
            g_sde.stats.vsync_frames++;
            /* Detect if VSYNC latched a frame while flush was armed and regs were dirty */
            if (g_sde.prev_flush != 0U &&
                (g_sde.prev_dirty != 0U || (cur_flush == 0U && dirty_mask != 0U))) {
                g_sde.stats.vsync_dirty_latches++;
            }
            g_sde.flushed_frame_valid = 0U;
        }
        g_sde.prev_frame = cur_frame;
        g_sde.prev_frame_valid = 1U;
    }
    if (dirty_mask)
        g_sde.stats.last_dirty_reason = dirty_mask;
    if (cur_flush)
        g_sde.stats.last_flush = cur_flush;

    /*
     * Zero-premature-flush protocol:
     *   - When CTL_FLUSH == 0, Linux DRM is mid-commit writing LM/CTL shadow
     *     registers. Pre-heal LM + CTL_PIPE_ACTIVE silently WITHOUT setting
     *     CTL_FLUSH so VSYNC can never latch a half-written frame or cleared
     *     COLOR3_EN bit.
     *   - Once Linux writes CTL_FLUSH != 0 (commit complete), immediately
     *     heal any trailing dirty fields and OR our flush bits onto CTL_FLUSH.
     *   - On host/test harnesses without a live INTF timing engine
     *     (!frame_valid), write CTL_FLUSH immediately for backwards compat.
     */
    if (cur_flush == 0U && frame_valid) {
        if (dirty_mask != 0U) {
            if (sde_apply_overlays_internal(g_sde.overlays, g_sde.overlay_count,
                                            g_sde.overlay_ctl_index, true, false,
                                            NULL, NULL, NULL, NULL) == AGE_OK) {
                g_sde.overlay_refresh_count++;
                g_sde.stats.pre_repairs++;
                if (!g_sde.pending_flush)
                    g_sde.pending_flush_frame = cur_frame;
                g_sde.pending_flush = 1U;
                did_work = true;
            }
        } else if (g_sde.pending_flush &&
                   (uint32_t)(cur_frame - g_sde.pending_flush_frame) >= 2U) {
            /* Failsafe: Linux modified regs without ever arming CTL_FLUSH */
            uint32_t live_flush = 0U;
            if (sde_mmio_rd32(ctl_base + CTL_FLUSH, &live_flush) != AGE_OK)
                live_flush = 0U;
            if (sde_mmio_wr32(ctl_base + CTL_FLUSH, live_flush | our_flush_msk) == AGE_OK) {
                g_sde.pending_flush = 0U;
                g_sde.flushed_frame = cur_frame;
                g_sde.flushed_frame_valid = 1U;
                g_sde.stats.flush_repairs++;
                did_work = true;
            }
        }
    } else if (dirty_mask != 0U) {
        if (sde_apply_overlays_internal(g_sde.overlays, g_sde.overlay_count,
                                        g_sde.overlay_ctl_index, true, true,
                                        NULL, NULL, NULL, NULL) == AGE_OK) {
            g_sde.overlay_refresh_count++;
            g_sde.stats.flush_repairs++;
            g_sde.pending_flush = 0U;
            if (frame_valid) {
                g_sde.flushed_frame = cur_frame;
                g_sde.flushed_frame_valid = 1U;
            }
            did_work = true;
        }
    } else if (cur_flush != 0U &&
               (g_sde.pending_flush ||
                ((cur_flush & our_flush_msk) != our_flush_msk &&
                 (!frame_valid || !g_sde.flushed_frame_valid ||
                  g_sde.flushed_frame != cur_frame)))) {
        if (sde_mmio_wr32(ctl_base + CTL_FLUSH, cur_flush | our_flush_msk) == AGE_OK) {
            g_sde.pending_flush = 0U;
            if (frame_valid) {
                g_sde.flushed_frame = cur_frame;
                g_sde.flushed_frame_valid = 1U;
            }
            g_sde.stats.flush_repairs++;
            did_work = true;
        }
    }

    /* Record post-step state for next VSYNC edge audit */
    g_sde.prev_flush = did_work && (cur_flush != 0U || !frame_valid)
                       ? (cur_flush | our_flush_msk) : cur_flush;
    g_sde.prev_dirty = did_work ? 0U : dirty_mask;
    return did_work;
}

#if defined(__aarch64__)
/*
 * Check whether it is safe to yield back to age_resident_run() for IPC:
 *   1. Scanline must sit in early active scanout [80..1500], leaving >=2.8 ms
 *      before VSYNC even at 165 Hz (well above the ~0.9 ms worst-case resident
 *      stack-zero + tick gap).
 *   2. Either Linux is idle (CTL_FLUSH == 0 and no pending pre-repair), OR
 *      Linux already finished committing this frame (CTL_FLUSH != 0) and our
 *      overlay registers + flush bits are already cleanly latched into CTL_FLUSH.
 */
static bool sde_safe_to_yield_for_ipc(void)
{
    uint64_t intf1 = SM8750_MDSS_PHYS_BASE + SM8750_INTF1_OFF;
    uint64_t ctl_base = sde_ctl_base(g_sde.overlay_ctl_index < SM8750_CTL_COUNT
                                     ? g_sde.overlay_ctl_index : 0U);
    uint32_t timing_en = 0;
    uint32_t line_reg = 0;
    uint32_t cur_flush = 0;
    uint32_t our_flush_msk = 0;
    uint32_t line;
    uint32_t i;

    if (g_sde.pending_flush || g_sde.prev_dirty)
        return false;
    if (sde_mmio_rd32(intf1 + INTF_TIMING_ENGINE_EN, &timing_en) != AGE_OK ||
        !(timing_en & 0xffU))
        return true;
    if (sde_mmio_rd32(intf1 + INTF_LINE_COUNT, &line_reg) != AGE_OK)
        return true;
    line = line_reg & 0xffffU;
    g_sde.stats.last_line = line;
    if (line < SDE_KEEPALIVE_SAFE_LINE_MIN || line > SDE_KEEPALIVE_SAFE_LINE_MAX)
        return false;
    if (sde_mmio_rd32(ctl_base + CTL_FLUSH, &cur_flush) != AGE_OK)
        return false;
    if (cur_flush == 0U)
        return true;
    for (i = 0; i < g_sde.overlay_count && i < SDE_MAX_OVERLAYS; ++i) {
        const struct sde_overlay_state *ov = &g_sde.overlays[i];
        our_flush_msk |= sde_calc_flush_mask(ov->sspp_index, ov->lm_index);
    }
    return (cur_flush & our_flush_msk) == our_flush_msk;
}
#endif

static age_status_t sde_keepalive_thread(
    age_thread_id_t tid, uintptr_t user_ctx, uint64_t run_count)
{
    (void)user_ctx;
    (void)run_count;
    if (!g_sde.proc || !g_sde.runtime || g_sde.shutting_down) {
        if (g_sde.proc && g_sde.runtime && g_sde.proc->thread_exit)
            (void)g_sde.proc->thread_exit(g_sde.runtime->context, tid, AGE_OK);
        return AGE_OK;
    }
    if (!g_sde.direct_mmio_ready || !g_sde.overlay_count ||
        !g_sde.overlay_keep_alive) {
        g_sde.yield_frame_valid = 0U;
        return g_sde.proc->thread_park(g_sde.runtime->context, tid,
                                       SDE_KEEPALIVE_WAIT_KEY);
    }

#if defined(__aarch64__)
    {
        uint64_t frq = sde_cntfrq();
        uint64_t start_tick = sde_cntpct();
        uint64_t min_end = start_tick + (frq ? (frq * SDE_KEEPALIVE_BURST_NS) / 1000000000ULL : 0ULL);
        uint64_t max_end = start_tick + (frq ? (frq * SDE_KEEPALIVE_MAX_BURST_NS) / 1000000000ULL : 0ULL);
        bool fv = false;
        uint32_t entry_frame = sde_read_intf1_frame(&fv);

        if (g_sde.yield_frame_valid && frq) {
            uint64_t gap_us = ((start_tick - g_sde.yield_tick) * 1000000ULL) / frq;
            if (gap_us > (uint64_t)g_sde.stats.max_gap_us)
                g_sde.stats.max_gap_us = gap_us > 0xffffffffULL ? 0xffffffffU : (uint32_t)gap_us;
            if (fv && entry_frame != g_sde.yield_frame)
                g_sde.stats.vsync_gap_crossings++;
        }

        for (;;) {
            bool repaired = sde_tick_keep_alive();
            uint64_t now;

            if (!g_sde.overlay_count || !g_sde.overlay_keep_alive || g_sde.shutting_down)
                break;
            now = sde_cntpct();
            if (now >= max_end)
                break;
            if (!repaired && now >= min_end && sde_safe_to_yield_for_ipc())
                break;
            __asm__ volatile("yield");
        }

        if (g_sde.overlay_count && g_sde.overlay_keep_alive && !g_sde.shutting_down) {
            g_sde.yield_tick = sde_cntpct();
            g_sde.yield_frame = sde_read_intf1_frame(&fv);
            g_sde.yield_frame_valid = fv ? 1U : 0U;
            g_sde.stats.yield_count++;
        } else {
            g_sde.yield_frame_valid = 0U;
        }
    }
#else
    (void)sde_tick_keep_alive();
#endif

    if (g_sde.shutting_down) {
        (void)g_sde.proc->thread_exit(g_sde.runtime->context, tid, AGE_OK);
        return AGE_OK;
    }
    if (!g_sde.overlay_count || !g_sde.overlay_keep_alive) {
        return g_sde.proc->thread_park(g_sde.runtime->context, tid,
                                       SDE_KEEPALIVE_WAIT_KEY);
    }
    if (g_sde.proc->thread_yield)
        return g_sde.proc->thread_yield(g_sde.runtime->context, tid);
    return AGE_OK;
}

static void sde_arm_keepalive_thread(void)
{
    if (!g_sde.proc || !g_sde.runtime || g_sde.shutting_down ||
        !g_sde.direct_mmio_ready || !g_sde.overlay_count ||
        !g_sde.overlay_keep_alive)
        return;
    if (g_sde.keepalive_tid && g_sde.proc->thread_info) {
        struct age_thread_info tinfo;
        sde_zero(&tinfo, sizeof(tinfo));
        if (g_sde.proc->thread_info(g_sde.runtime->context,
                                    g_sde.keepalive_tid, &tinfo) != AGE_OK ||
            tinfo.state == AGE_THREAD_STOPPED) {
            if (g_sde.proc->handle_close)
                (void)g_sde.proc->handle_close(g_sde.runtime->context,
                                               g_sde.keepalive_tid);
            g_sde.keepalive_tid = 0U;
        }
    }
    if (!g_sde.keepalive_tid) {
        age_thread_id_t tid = 0;
        if (g_sde.proc->thread_create(g_sde.runtime->context,
                                      (uintptr_t)sde_keepalive_thread,
                                      0U, AGE_THREAD_PRIORITY_MAX,
                                      &tid) == AGE_OK) {
            g_sde.keepalive_tid = tid;
        }
    } else {
        uint32_t woken = 0;
        (void)g_sde.proc->thread_unpark(g_sde.runtime->context,
                                        SDE_KEEPALIVE_WAIT_KEY, 1U, &woken);
    }
}

static age_status_t sde_svc_compose_plan(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    struct sde_compose_req req;
    struct sde_compose_resp resp;
    uint32_t sspp_idx;
    uint32_t lm_idx;
    uint32_t local_x;
    uint32_t ctl_idx;
    uint32_t stage;
    uint64_t sspp_base;
    uint64_t lm_base;
    uint64_t ctl_base;
    uint32_t dim;
    uint32_t xy;
    uint32_t blend_off;
    uint32_t act_bit;
    uint32_t flush_mask;
    age_status_t st;

    (void)call; (void)ctx;
    if (!req_buf || req_size < sizeof(req))
        return AGE_EINVAL;
    if (!resp_buf || !resp_size || *resp_size < sizeof(resp))
        return AGE_ENOSPC;
    sde_copy(&req, req_buf, sizeof(req));
    st = sde_resolve_geometry(req.x, req.y, req.width, req.height,
                              req.lm_index, 0U, &lm_idx, &local_x);
    if (st != AGE_OK)
        return st;

    sspp_idx = req.sspp_index < SM8750_SSPP_COUNT ? req.sspp_index : 9U;
    ctl_idx  = req.ctl_index < SM8750_CTL_COUNT ? req.ctl_index : 0U;
    stage    = req.blend_stage < SM8750_LM_BLEND_STAGES ? req.blend_stage : 10U;

    sspp_base = sde_sspp_base(sspp_idx);
    lm_base   = sde_lm_base(lm_idx);
    ctl_base  = sde_ctl_base(ctl_idx);

    sde_zero(&resp, sizeof(resp));
    resp.mode           = req.fb_iova ? 2U : 1U;
    resp.sspp_base_phys = sspp_base;
    resp.lm_base_phys   = lm_base;
    resp.ctl_base_phys  = ctl_base;

    dim = ((req.height & 0xffffU) << 16) | (req.width & 0xffffU);
    xy  = ((req.y & 0xffffU) << 16) | (local_x & 0xffffU);

    push_reg(&resp, sspp_base, SSPP_CLK_CTRL, SSPP_CLK_CTRL_FORCE_ON, "SSPP_CLK_CTRL");
    push_reg(&resp, sspp_base, SSPP_SRC_SIZE, dim, "SSPP_SRC_SIZE");
    push_reg(&resp, sspp_base, SSPP_SRC_XY, 0U, "SSPP_SRC_XY");
    push_reg(&resp, sspp_base, SSPP_OUT_SIZE, dim, "SSPP_OUT_SIZE");
    push_reg(&resp, sspp_base, SSPP_OUT_XY, xy, "SSPP_OUT_XY");
    push_reg(&resp, sspp_base, SSPP_SRC_UNPACK_PATTERN, SSPP_UNPACK_ARGB8888, "SSPP_UNPACK");

    if (req.fb_iova == 0ULL) {
        push_reg(&resp, sspp_base, SSPP_SRC_CONSTANT_COLOR,
                 req.argb8888 | 0xff000000U, "SSPP_CONST_COLOR");
        push_reg(&resp, sspp_base, SSPP_SRC_FORMAT,
                 SSPP_FMT_ARGB8888 | SSPP_FMT_SOLID_FILL, "SSPP_FMT_SOLID");
    } else {
        uint32_t stride = req.stride_bytes ? req.stride_bytes : (req.width * 4U);
        push_reg(&resp, sspp_base, SSPP_SRC0_ADDR,
                 (uint32_t)(req.fb_iova & 0xffffffffULL), "SSPP_SRC0_ADDR");
        push_reg(&resp, sspp_base, SSPP_SRC_YSTRIDE0, stride, "SSPP_YSTRIDE0");
        push_reg(&resp, sspp_base, SSPP_SRC_FORMAT, SSPP_FMT_ARGB8888, "SSPP_SRC_FORMAT");
    }
    push_reg(&resp, sspp_base, SSPP_SRC_OP_MODE, SSPP_OP_MODE_DEFAULT, "SSPP_OP_MODE");

    blend_off = LM_BLEND0_OP + stage * LM_BLEND_STRIDE;
    push_reg(&resp, lm_base, blend_off + LM_BLEND_CONST_ALPHA_OFF,
             sde_calc_const_alpha(req.argb8888), "LM_BLEND_ALPHA");
    push_reg(&resp, lm_base, blend_off + LM_BLEND_OP_OFF,
             sde_calc_blend_op(req.fb_iova, req.argb8888), "LM_BLEND_OP");
    push_reg(&resp, lm_base, blend_off + LM_BLEND_FG_SRC_SEL_OFF,
             sde_calc_fg_src_sel(sspp_idx), "LM_FG_SRC_SEL");

    act_bit = 1U << g_sm8750_sspp_active_bits[sspp_idx];
    push_reg(&resp, ctl_base, CTL_FETCH_PIPE_ACTIVE, act_bit, "CTL_FETCH_ACT_BIT");
    push_reg(&resp, ctl_base, CTL_PIPE_ACTIVE, act_bit, "CTL_PIPE_ACT_BIT");

    flush_mask = sde_calc_flush_mask(sspp_idx, lm_idx);
    push_reg(&resp, ctl_base, CTL_FLUSH, flush_mask, "CTL_FLUSH");

    sde_copy(resp_buf, &resp, sizeof(resp));
    *resp_size = sizeof(resp);
    return AGE_OK;
}

static age_status_t sde_svc_mmio_read(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    struct sde_mmio_req req;
    struct sde_mmio_resp resp;
    uint64_t phys;
    uint32_t value = 0;
    age_status_t st;

    (void)ctx;
    if (!sde_caller_is_trusted(call))
        return AGE_EPERM;
    if (!g_sde.direct_mmio_ready || !g_sde.mmio || !g_sde.runtime)
        return AGE_ENOTSUP;
    if (!req_buf || req_size < sizeof(req))
        return AGE_EINVAL;
    if (!resp_buf || !resp_size || *resp_size < sizeof(resp))
        return AGE_ENOSPC;
    sde_copy(&req, req_buf, sizeof(req));
    if ((req.offset & 3U) || req.offset > SM8750_MDSS_PHYS_SIZE - 4U)
        return AGE_EINVAL;
    phys = SM8750_MDSS_PHYS_BASE + (uint64_t)req.offset;
    st = g_sde.mmio->mmio_read32(g_sde.runtime->context, phys, &value);
    if (st != AGE_OK)
        return st;
    sde_zero(&resp, sizeof(resp));
    resp.phys_addr = phys;
    resp.offset    = req.offset;
    resp.value     = value;
    sde_copy(resp_buf, &resp, sizeof(resp));
    *resp_size = sizeof(resp);
    return AGE_OK;
}

static age_status_t sde_svc_mmio_write(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    struct sde_mmio_req req;
    struct sde_mmio_resp resp;
    uint64_t phys;
    age_status_t st;

    (void)ctx;
    if (!sde_caller_is_trusted(call))
        return AGE_EPERM;
    if (!g_sde.direct_mmio_ready || !g_sde.mmio || !g_sde.runtime)
        return AGE_ENOTSUP;
    if (!req_buf || req_size < sizeof(req))
        return AGE_EINVAL;
    if (!resp_buf || !resp_size || *resp_size < sizeof(resp))
        return AGE_ENOSPC;
    sde_copy(&req, req_buf, sizeof(req));
    if ((req.offset & 3U) || req.offset > SM8750_MDSS_PHYS_SIZE - 4U)
        return AGE_EINVAL;
    phys = SM8750_MDSS_PHYS_BASE + (uint64_t)req.offset;
    st = g_sde.mmio->mmio_write32(g_sde.runtime->context, phys, req.value);
    if (st != AGE_OK)
        return st;
    sde_zero(&resp, sizeof(resp));
    resp.phys_addr = phys;
    resp.offset    = req.offset;
    resp.value     = req.value;
    sde_copy(resp_buf, &resp, sizeof(resp));
    *resp_size = sizeof(resp);
    return AGE_OK;
}

static age_status_t sde_svc_draw_rect(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    struct sde_draw_req req;
    struct sde_draw_resp resp;
    struct sde_overlay_state next;
    uint32_t lm_idx = 0;
    uint32_t local_x = 0;
    uint32_t sspp_idx;
    uint32_t ctl_idx;
    uint32_t stage;
    uint32_t writes = 0;
    uint32_t fetch_act = 0;
    uint32_t pipe_act = 0;
    uint32_t flush_msk = 0;
    uint32_t keep_alive;
    uint32_t refresh_cnt = 0;
    bool same_target;
    age_status_t st;

    (void)ctx;
    if (!sde_caller_is_trusted(call))
        return AGE_EPERM;
    if (!g_sde.direct_mmio_ready || !g_sde.mmio || !g_sde.runtime)
        return AGE_ENOTSUP;
    if (!req_buf || req_size < sizeof(req))
        return AGE_EINVAL;
    if (!resp_buf || !resp_size || *resp_size < sizeof(resp))
        return AGE_ENOSPC;
    sde_copy(&req, req_buf, sizeof(req));
    if (req.reserved || (req.flags & ~(SDE_DRAW_FLAG_KEEP_ALIVE | SDE_DRAW_FLAG_AUTO_LM)))
        return AGE_EINVAL;

    st = sde_resolve_geometry(req.x, req.y, req.width, req.height,
                              req.lm_index,
                              (req.flags & SDE_DRAW_FLAG_AUTO_LM) ? 1U : 0U,
                              &lm_idx, &local_x);
    if (st != AGE_OK)
        return st;

    sspp_idx   = req.sspp_index < SM8750_SSPP_COUNT ? req.sspp_index : 9U;
    ctl_idx    = req.ctl_index < SM8750_CTL_COUNT ? req.ctl_index : 0U;
    stage      = req.blend_stage < SM8750_LM_BLEND_STAGES ? req.blend_stage : 10U;
    keep_alive = (req.flags & SDE_DRAW_FLAG_KEEP_ALIVE) ? 1U : 0U;

    if (!sde_display_timing_ready(ctl_idx))
        return AGE_ESTATE;

    same_target = g_sde.overlay_count == 1U &&
                  g_sde.overlays[0].active &&
                  g_sde.overlays[0].sspp_index == sspp_idx &&
                  g_sde.overlays[0].lm_index == lm_idx &&
                  g_sde.overlays[0].ctl_index == ctl_idx &&
                  g_sde.overlays[0].blend_stage == stage;
    if (g_sde.overlay_count && !same_target) {
        st = sde_clear_overlay_internal();
        if (st != AGE_OK)
            return st;
    }

    sde_zero(&next, sizeof(next));
    next.active       = 1U;
    next.local_x      = local_x;
    next.y            = req.y;
    next.width        = req.width;
    next.height       = req.height;
    next.argb8888     = req.argb8888;
    next.stride_bytes = req.stride_bytes;
    next.fb_iova      = req.fb_iova;
    next.sspp_index   = sspp_idx;
    next.lm_index     = lm_idx;
    next.ctl_index    = ctl_idx;
    next.blend_stage  = stage;

    if (same_target) {
        next.saved_lm_valid    = g_sde.overlays[0].saved_lm_valid;
        next.saved_clk_valid   = g_sde.overlays[0].saved_clk_valid;
        next.saved_blend_op    = g_sde.overlays[0].saved_blend_op;
        next.saved_const_alpha = g_sde.overlays[0].saved_const_alpha;
        next.saved_clk_ctrl    = g_sde.overlays[0].saved_clk_ctrl;
        refresh_cnt            = g_sde.overlay_refresh_count;
    } else {
        sde_save_slot_hw(&next);
    }

    st = sde_apply_overlays_internal(&next, 1U, ctl_idx, false, true,
                                     &writes, &fetch_act, &pipe_act, &flush_msk);
    if (st != AGE_OK) {
        if (!same_target) {
            uint64_t sspp_base = sde_sspp_base(next.sspp_index);
            uint64_t lm_base   = sde_lm_base(next.lm_index);
            uint32_t blend_off = LM_BLEND0_OP + next.blend_stage * LM_BLEND_STRIDE;
            (void)sde_mmio_wr32(lm_base + blend_off + LM_BLEND_FG_SRC_SEL_OFF,
                                LM_BLEND_FG_SRC_SEL_NONE);
            if (next.saved_lm_valid) {
                (void)sde_mmio_wr32(lm_base + blend_off + LM_BLEND_OP_OFF,
                                    next.saved_blend_op);
                (void)sde_mmio_wr32(lm_base + blend_off + LM_BLEND_CONST_ALPHA_OFF,
                                    next.saved_const_alpha);
            }
            if (next.saved_clk_valid)
                (void)sde_mmio_wr32(sspp_base + SSPP_CLK_CTRL, next.saved_clk_ctrl);
        }
        return st;
    }

    sde_zero(g_sde.overlays, sizeof(g_sde.overlays));
    sde_copy(&g_sde.overlays[0], &next, sizeof(next));
    g_sde.overlay_count         = 1U;
    g_sde.overlay_ctl_index     = ctl_idx;
    g_sde.overlay_keep_alive    = keep_alive;
    g_sde.overlay_refresh_count = refresh_cnt;
    g_sde.saved_req_kind        = SDE_SAVED_RECT;
    g_sde.parked_for_resume     = 0U;
    sde_copy(&g_sde.saved_draw_req, &req, sizeof(req));
    sde_reset_sync_state();
    sde_arm_keepalive_thread();

    sde_zero(&resp, sizeof(resp));
    resp.applied_writes   = writes;
    resp.sspp_index       = next.sspp_index;
    resp.lm_index         = next.lm_index;
    resp.ctl_index        = next.ctl_index;
    resp.blend_stage      = next.blend_stage;
    resp.local_x          = next.local_x;
    resp.fg_src_sel       = sde_calc_fg_src_sel(next.sspp_index);
    resp.ctl_pipe_active  = pipe_act;
    resp.ctl_fetch_active = fetch_act;
    resp.ctl_flush_mask   = flush_msk;
    resp.keep_alive       = keep_alive;
    resp.refresh_count    = refresh_cnt;
    sde_copy(resp_buf, &resp, sizeof(resp));
    *resp_size = sizeof(resp);
    return AGE_OK;
}

static age_status_t sde_svc_clear_rect(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    age_status_t st;
    (void)ctx; (void)req_buf; (void)req_size; (void)resp_buf;
    if (!sde_caller_is_trusted(call))
        return AGE_EPERM;
    st = sde_clear_overlay_internal();
    g_sde.parked_for_resume = 0U;
    g_sde.saved_req_kind = SDE_SAVED_NONE;
    if (resp_size)
        *resp_size = 0;
    return st;
}

static bool sde_is_own_stage(uint32_t lm_idx, uint32_t stage)
{
    uint32_t i;
    for (i = 0; i < g_sde.overlay_count && i < SDE_MAX_OVERLAYS; ++i) {
        if (g_sde.overlays[i].active &&
            g_sde.overlays[i].lm_index == lm_idx &&
            g_sde.overlays[i].blend_stage == stage)
            return true;
    }
    return false;
}

static age_status_t sde_svc_draw_batch(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    struct sde_batch_req req;
    struct sde_batch_resp resp;
    struct sde_overlay_state next[SDE_MAX_OVERLAYS];
    uint32_t req_sspp[SDE_MAX_OVERLAYS];
    uint32_t req_stage[SDE_MAX_OVERLAYS];
    uint32_t slot_count = 0;
    uint32_t ctl_idx;
    uint32_t keep_alive;
    uint64_t ctl_base;
    uint32_t hw_pipe_act = 0;
    uint32_t hw_fetch_act = 0;
    uint32_t own_act_bits = 0;
    uint32_t used_sspp_mask = 0;
    uint32_t used_stage_mask[2] = { 0U, 0U };
    uint32_t lm_busy_mask[2] = { 0U, 0U };
    uint32_t writes = 0;
    uint32_t fetch_act = 0;
    uint32_t pipe_act = 0;
    uint32_t flush_msk = 0;
    uint32_t i, j, s;
    bool same_ctl;
    age_status_t st;

    (void)ctx;
    if (!sde_caller_is_trusted(call))
        return AGE_EPERM;
    if (!g_sde.direct_mmio_ready || !g_sde.mmio || !g_sde.runtime)
        return AGE_ENOTSUP;
    if (!req_buf || req_size < sizeof(req))
        return AGE_EINVAL;
    if (!resp_buf || !resp_size || *resp_size < sizeof(resp))
        return AGE_ENOSPC;
    sde_copy(&req, req_buf, sizeof(req));
    if (req.reserved || (req.flags & ~SDE_DRAW_FLAG_KEEP_ALIVE) ||
        req.rect_count == 0U || req.rect_count > SDE_MAX_OVERLAYS)
        return AGE_EINVAL;

    ctl_idx    = req.ctl_index < SM8750_CTL_COUNT ? req.ctl_index : 0U;
    keep_alive = (req.flags & SDE_DRAW_FLAG_KEEP_ALIVE) ? 1U : 0U;
    if (!sde_display_timing_ready(ctl_idx))
        return AGE_ESTATE;
    sde_zero(next, sizeof(next));

    /* Phase 1: Validate all input rects and auto-split rects crossing x=952 */
    for (i = 0; i < req.rect_count; ++i) {
        const struct sde_batch_rect *r = &req.rects[i];
        uint32_t x2;

        if (r->reserved || !r->width || !r->height ||
            r->x >= SM8750_PANEL_WIDTH || r->width > SM8750_PANEL_WIDTH - r->x ||
            r->y >= SM8750_PANEL_HEIGHT || r->height > SM8750_PANEL_HEIGHT - r->y)
            return AGE_EINVAL;
        if (r->sspp_index != SDE_AUTO_SELECT && r->sspp_index >= SM8750_SSPP_COUNT)
            return AGE_EINVAL;
        if (r->blend_stage != SDE_AUTO_SELECT && r->blend_stage >= SM8750_LM_BLEND_STAGES)
            return AGE_EINVAL;

        x2 = r->x + r->width;
        if (r->x < SM8750_LM_SPLIT_X && x2 > SM8750_LM_SPLIT_X) {
            if (slot_count + 2U > SDE_MAX_OVERLAYS)
                return AGE_EINVAL;
            /* Left half -> LM0 */
            next[slot_count].active    = 1U;
            next[slot_count].lm_index  = 0U;
            next[slot_count].ctl_index = ctl_idx;
            next[slot_count].local_x   = r->x;
            next[slot_count].y         = r->y;
            next[slot_count].width     = SM8750_LM_SPLIT_X - r->x;
            next[slot_count].height    = r->height;
            next[slot_count].argb8888  = r->argb8888;
            req_sspp[slot_count]       = r->sspp_index;
            req_stage[slot_count]      = r->blend_stage;
            ++slot_count;
            /* Right half -> LM1 (always auto-pick second SSPP to avoid pipe reuse) */
            next[slot_count].active    = 1U;
            next[slot_count].lm_index  = 1U;
            next[slot_count].ctl_index = ctl_idx;
            next[slot_count].local_x   = 0U;
            next[slot_count].y         = r->y;
            next[slot_count].width     = x2 - SM8750_LM_SPLIT_X;
            next[slot_count].height    = r->height;
            next[slot_count].argb8888  = r->argb8888;
            req_sspp[slot_count]       = SDE_AUTO_SELECT;
            req_stage[slot_count]      = r->blend_stage;
            ++slot_count;
        } else {
            if (slot_count + 1U > SDE_MAX_OVERLAYS)
                return AGE_EINVAL;
            next[slot_count].active    = 1U;
            next[slot_count].ctl_index = ctl_idx;
            if (r->x >= SM8750_LM_SPLIT_X) {
                next[slot_count].lm_index = 1U;
                next[slot_count].local_x  = r->x - SM8750_LM_SPLIT_X;
            } else {
                next[slot_count].lm_index = 0U;
                next[slot_count].local_x  = r->x;
            }
            next[slot_count].y        = r->y;
            next[slot_count].width    = r->width;
            next[slot_count].height   = r->height;
            next[slot_count].argb8888 = r->argb8888;
            req_sspp[slot_count]      = r->sspp_index;
            req_stage[slot_count]     = r->blend_stage;
            ++slot_count;
        }
    }

    /* Phase 2: Snapshot live CTL/LM occupancy (excluding our own active slots) */
    ctl_base = sde_ctl_base(ctl_idx);
    st = sde_mmio_rd32(ctl_base + CTL_PIPE_ACTIVE, &hw_pipe_act);
    if (st != AGE_OK) return st;
    st = sde_mmio_rd32(ctl_base + CTL_FETCH_PIPE_ACTIVE, &hw_fetch_act);
    if (st != AGE_OK) return st;
    if (g_sde.overlay_ctl_index == ctl_idx) {
        for (i = 0; i < g_sde.overlay_count && i < SDE_MAX_OVERLAYS; ++i) {
            if (g_sde.overlays[i].active)
                own_act_bits |= (1U << g_sm8750_sspp_active_bits[g_sde.overlays[i].sspp_index]);
        }
    }
    hw_pipe_act  &= ~own_act_bits;
    hw_fetch_act &= ~own_act_bits;

    for (i = 0; i < 2U; ++i) {
        uint64_t lmb = sde_lm_base(i);
        for (s = 0; s < SM8750_LM_BLEND_STAGES; ++s) {
            uint32_t fg = LM_BLEND_FG_SRC_SEL_NONE;
            uint32_t off = LM_BLEND0_OP + s * LM_BLEND_STRIDE + LM_BLEND_FG_SRC_SEL_OFF;
            st = sde_mmio_rd32(lmb + off, &fg);
            if (st != AGE_OK) return st;
            if (fg != LM_BLEND_FG_SRC_SEL_NONE && fg != 0U && !sde_is_own_stage(i, s))
                lm_busy_mask[i] |= (1U << s);
        }
    }

    /* Phase 3: Reserve explicit SSPP/stages first, then auto-assign remaining */
    for (i = 0; i < slot_count; ++i) {
        if (req_sspp[i] != SDE_AUTO_SELECT) {
            uint32_t bit = 1U << req_sspp[i];
            if (used_sspp_mask & bit)
                return AGE_EINVAL;
            used_sspp_mask |= bit;
            next[i].sspp_index = req_sspp[i];
        }
        if (req_stage[i] != SDE_AUTO_SELECT) {
            uint32_t lm = next[i].lm_index;
            uint32_t bit = 1U << req_stage[i];
            if (used_stage_mask[lm] & bit)
                return AGE_EINVAL;
            used_stage_mask[lm] |= bit;
            next[i].blend_stage = req_stage[i];
        }
    }
    for (i = 0; i < slot_count; ++i) {
        if (req_sspp[i] == SDE_AUTO_SELECT) {
            uint32_t picked = SDE_AUTO_SELECT;
            uint32_t k;
            for (k = 0; k < SM8750_SSPP_COUNT; ++k) {
                uint32_t cand = g_sm8750_auto_sspp_order[k];
                uint32_t act = 1U << g_sm8750_sspp_active_bits[cand];
                if (used_sspp_mask & (1U << cand))
                    continue;
                if ((hw_pipe_act | hw_fetch_act) & act)
                    continue;
                picked = cand;
                break;
            }
            if (picked == SDE_AUTO_SELECT)
                return AGE_EBUSY;
            used_sspp_mask |= (1U << picked);
            next[i].sspp_index = picked;
        }
        if (req_stage[i] == SDE_AUTO_SELECT) {
            uint32_t lm = next[i].lm_index;
            uint32_t picked = SDE_AUTO_SELECT;
            for (s = SM8750_LM_BLEND_STAGES; s > 0U; --s) {
                uint32_t cand = s - 1U;
                uint32_t bit = 1U << cand;
                if ((used_stage_mask[lm] | lm_busy_mask[lm]) & bit)
                    continue;
                picked = cand;
                break;
            }
            if (picked == SDE_AUTO_SELECT)
                return AGE_EBUSY;
            used_stage_mask[lm] |= (1U << picked);
            next[i].blend_stage = picked;
        }
    }

    /*
     * Phase 4: Atomic single-flush replacement on same CTL:
     *   - Inherit saved baselines for reused LM stages / SSPPs.
     *   - Program all new slots without flushing (rolling back on error).
     *   - Retire unused old LM stages / SSPPs / CTL active bits.
     *   - Emit ONE single RMW CTL_FLUSH preserving Linux pending bits.
     */
    same_ctl = (g_sde.overlay_count > 0U && g_sde.overlay_ctl_index == ctl_idx);
    if (g_sde.overlay_count && !same_ctl) {
        st = sde_clear_overlay_internal();
        if (st != AGE_OK)
            return st;
    }

    for (i = 0; i < slot_count; ++i) {
        bool inherited_lm = false;
        bool inherited_clk = false;

        if (same_ctl) {
            for (j = 0; j < g_sde.overlay_count && j < SDE_MAX_OVERLAYS; ++j) {
                const struct sde_overlay_state *old = &g_sde.overlays[j];
                if (!old->active)
                    continue;
                if (!inherited_lm && old->lm_index == next[i].lm_index &&
                    old->blend_stage == next[i].blend_stage) {
                    next[i].saved_lm_valid    = old->saved_lm_valid;
                    next[i].saved_blend_op    = old->saved_blend_op;
                    next[i].saved_const_alpha = old->saved_const_alpha;
                    inherited_lm = true;
                }
                if (!inherited_clk && old->sspp_index == next[i].sspp_index) {
                    next[i].saved_clk_valid = old->saved_clk_valid;
                    next[i].saved_clk_ctrl  = old->saved_clk_ctrl;
                    inherited_clk = true;
                }
            }
        }
        if (!inherited_clk) {
            uint64_t sspp_base = sde_sspp_base(next[i].sspp_index);
            if (sde_mmio_rd32(sspp_base + SSPP_CLK_CTRL,
                              &next[i].saved_clk_ctrl) == AGE_OK)
                next[i].saved_clk_valid = 1U;
        }
        if (!inherited_lm) {
            uint64_t lm_base   = sde_lm_base(next[i].lm_index);
            uint32_t blend_off = LM_BLEND0_OP + next[i].blend_stage * LM_BLEND_STRIDE;
            if (sde_mmio_rd32(lm_base + blend_off + LM_BLEND_OP_OFF,
                              &next[i].saved_blend_op) == AGE_OK &&
                sde_mmio_rd32(lm_base + blend_off + LM_BLEND_CONST_ALPHA_OFF,
                              &next[i].saved_const_alpha) == AGE_OK)
                next[i].saved_lm_valid = 1U;
        }
    }

    st = sde_apply_overlays_internal(next, slot_count, ctl_idx, false, false,
                                     &writes, &fetch_act, &pipe_act, &flush_msk);
    if (st != AGE_OK) {
        uint32_t rollback_act = 0U;
        for (i = 0; i < slot_count; ++i) {
            bool old_has_stage = false;
            bool old_has_sspp = false;
            if (same_ctl) {
                for (j = 0; j < g_sde.overlay_count && j < SDE_MAX_OVERLAYS; ++j) {
                    const struct sde_overlay_state *old = &g_sde.overlays[j];
                    if (!old->active)
                        continue;
                    if (old->lm_index == next[i].lm_index &&
                        old->blend_stage == next[i].blend_stage)
                        old_has_stage = true;
                    if (old->sspp_index == next[i].sspp_index)
                        old_has_sspp = true;
                }
            }
            if (!old_has_stage) {
                uint64_t lm_base   = sde_lm_base(next[i].lm_index);
                uint32_t blend_off = LM_BLEND0_OP + next[i].blend_stage * LM_BLEND_STRIDE;
                (void)sde_mmio_wr32(lm_base + blend_off + LM_BLEND_FG_SRC_SEL_OFF,
                                    LM_BLEND_FG_SRC_SEL_NONE);
                if (next[i].saved_lm_valid) {
                    (void)sde_mmio_wr32(lm_base + blend_off + LM_BLEND_OP_OFF,
                                        next[i].saved_blend_op);
                    (void)sde_mmio_wr32(lm_base + blend_off + LM_BLEND_CONST_ALPHA_OFF,
                                        next[i].saved_const_alpha);
                }
            }
            if (!old_has_sspp) {
                if (next[i].saved_clk_valid) {
                    (void)sde_mmio_wr32(sde_sspp_base(next[i].sspp_index) + SSPP_CLK_CTRL,
                                        next[i].saved_clk_ctrl);
                }
                rollback_act |= (1U << g_sm8750_sspp_active_bits[next[i].sspp_index]);
            }
        }
        if (rollback_act) {
            uint32_t cur_act = 0U;
            if (sde_mmio_rd32(ctl_base + CTL_FETCH_PIPE_ACTIVE, &cur_act) == AGE_OK)
                (void)sde_mmio_wr32(ctl_base + CTL_FETCH_PIPE_ACTIVE, cur_act & ~rollback_act);
            if (sde_mmio_rd32(ctl_base + CTL_PIPE_ACTIVE, &cur_act) == AGE_OK)
                (void)sde_mmio_wr32(ctl_base + CTL_PIPE_ACTIVE, cur_act & ~rollback_act);
        }
        if (same_ctl) {
            (void)sde_apply_overlays_internal(g_sde.overlays, g_sde.overlay_count,
                                              ctl_idx, false, false,
                                              NULL, NULL, NULL, NULL);
        }
        return st;
    }

    if (same_ctl) {
        uint32_t retire_act_bits = 0U;
        uint32_t retire_flush_msk = 0U;

        for (j = 0; j < g_sde.overlay_count && j < SDE_MAX_OVERLAYS; ++j) {
            const struct sde_overlay_state *old = &g_sde.overlays[j];
            bool stage_reused = false;
            bool sspp_reused = false;

            if (!old->active)
                continue;
            for (i = 0; i < slot_count; ++i) {
                if (next[i].lm_index == old->lm_index &&
                    next[i].blend_stage == old->blend_stage)
                    stage_reused = true;
                if (next[i].sspp_index == old->sspp_index)
                    sspp_reused = true;
            }
            if (!stage_reused) {
                uint64_t lm_base   = sde_lm_base(old->lm_index);
                uint32_t blend_off = LM_BLEND0_OP + old->blend_stage * LM_BLEND_STRIDE;
                (void)sde_mmio_wr32(lm_base + blend_off + LM_BLEND_FG_SRC_SEL_OFF,
                                    LM_BLEND_FG_SRC_SEL_NONE);
                ++writes;
                if (old->saved_lm_valid) {
                    (void)sde_mmio_wr32(lm_base + blend_off + LM_BLEND_OP_OFF,
                                        old->saved_blend_op);
                    (void)sde_mmio_wr32(lm_base + blend_off + LM_BLEND_CONST_ALPHA_OFF,
                                        old->saved_const_alpha);
                    writes += 2U;
                }
                retire_flush_msk |= (1U << g_sm8750_lm_flush_bits[old->lm_index]) |
                                    (1U << CTL_FLUSH_CTL_BIT);
            }
            if (!sspp_reused) {
                if (old->saved_clk_valid) {
                    (void)sde_mmio_wr32(sde_sspp_base(old->sspp_index) + SSPP_CLK_CTRL,
                                        old->saved_clk_ctrl);
                    ++writes;
                }
                retire_act_bits |= (1U << g_sm8750_sspp_active_bits[old->sspp_index]);
                retire_flush_msk |= (1U << g_sm8750_sspp_flush_bits[old->sspp_index]) |
                                    (1U << CTL_FLUSH_CTL_BIT);
            }
        }
        if (retire_act_bits) {
            if (sde_mmio_rd32(ctl_base + CTL_FETCH_PIPE_ACTIVE, &fetch_act) == AGE_OK) {
                fetch_act &= ~retire_act_bits;
                (void)sde_mmio_wr32(ctl_base + CTL_FETCH_PIPE_ACTIVE, fetch_act);
                ++writes;
            }
            if (sde_mmio_rd32(ctl_base + CTL_PIPE_ACTIVE, &pipe_act) == AGE_OK) {
                pipe_act &= ~retire_act_bits;
                (void)sde_mmio_wr32(ctl_base + CTL_PIPE_ACTIVE, pipe_act);
                ++writes;
            }
        }
        flush_msk |= retire_flush_msk;
    }

    {
        uint32_t cur_flush = 0U;
        if (sde_mmio_rd32(ctl_base + CTL_FLUSH, &cur_flush) == AGE_OK)
            st = sde_mmio_wr32(ctl_base + CTL_FLUSH, cur_flush | flush_msk);
        else
            st = sde_mmio_wr32(ctl_base + CTL_FLUSH, flush_msk);
        if (st != AGE_OK)
            return st;
        ++writes;
    }

    sde_zero(g_sde.overlays, sizeof(g_sde.overlays));
    sde_copy(g_sde.overlays, next, sizeof(next));
    g_sde.overlay_count         = slot_count;
    g_sde.overlay_ctl_index     = ctl_idx;
    g_sde.overlay_keep_alive    = keep_alive;
    g_sde.overlay_refresh_count = 0U;
    g_sde.saved_req_kind        = SDE_SAVED_BATCH;
    g_sde.parked_for_resume     = 0U;
    sde_copy(&g_sde.saved_batch_req, &req, sizeof(req));
    sde_reset_sync_state();
    sde_arm_keepalive_thread();

    sde_zero(&resp, sizeof(resp));
    resp.slot_count       = slot_count;
    resp.applied_writes   = writes;
    resp.ctl_index        = ctl_idx;
    resp.ctl_pipe_active  = pipe_act;
    resp.ctl_fetch_active = fetch_act;
    resp.ctl_flush_mask   = flush_msk;
    resp.keep_alive       = keep_alive;
    resp.refresh_count    = 0U;
    for (i = 0; i < slot_count; ++i) {
        resp.slots[i].sspp_index  = next[i].sspp_index;
        resp.slots[i].lm_index    = next[i].lm_index;
        resp.slots[i].blend_stage = next[i].blend_stage;
        resp.slots[i].local_x     = next[i].local_x;
        resp.slots[i].y           = next[i].y;
        resp.slots[i].width       = next[i].width;
        resp.slots[i].height      = next[i].height;
        resp.slots[i].fg_src_sel  = sde_calc_fg_src_sel(next[i].sspp_index);
    }
    sde_copy(resp_buf, &resp, sizeof(resp));
    *resp_size = sizeof(resp);
    return AGE_OK;
}

static age_status_t sde_svc_probe_hw(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    struct sde_probe_hw_resp resp;
    uint32_t ctl_idx = 0U;
    uint64_t ctl_base;
    uint64_t lm0_base = sde_lm_base(0U);
    uint64_t lm1_base = sde_lm_base(1U);
    uint32_t s;
    age_status_t st;

    (void)ctx;
    if (!sde_caller_is_trusted(call))
        return AGE_EPERM;
    if (!g_sde.direct_mmio_ready || !g_sde.mmio || !g_sde.runtime)
        return AGE_ENOTSUP;
    if (!resp_buf || !resp_size || *resp_size < sizeof(resp))
        return AGE_ENOSPC;
    if (req_size != 0U) {
        struct sde_probe_hw_req req;
        if (!req_buf || req_size < sizeof(req))
            return AGE_EINVAL;
        sde_copy(&req, req_buf, sizeof(req));
        if (req.reserved || req.ctl_index >= SM8750_CTL_COUNT)
            return AGE_EINVAL;
        ctl_idx = req.ctl_index;
    }

    sde_zero(&resp, sizeof(resp));
    resp.ctl_index            = ctl_idx;
    resp.active_overlay_count = g_sde.overlay_count;
    resp.refresh_count        = g_sde.overlay_refresh_count;
    ctl_base                  = sde_ctl_base(ctl_idx);

    st = sde_mmio_rd32(SM8750_MDSS_PHYS_BASE, &resp.mdss_hw_rev);
    if (st != AGE_OK) return st;
    st = sde_mmio_rd32(SM8750_SDE_TOP_PHYS + MDP_HW_REV_OFF, &resp.sde_top_hw_rev);
    if (st != AGE_OK) return st;
    st = sde_mmio_rd32(ctl_base + CTL_FETCH_PIPE_ACTIVE, &resp.ctl_fetch_active);
    if (st != AGE_OK) return st;
    st = sde_mmio_rd32(ctl_base + CTL_PIPE_ACTIVE, &resp.ctl_pipe_active);
    if (st != AGE_OK) return st;
    st = sde_mmio_rd32(ctl_base + CTL_LM_ACTIVE, &resp.ctl_lm_active);
    if (st != AGE_OK) return st;
    st = sde_mmio_rd32(lm0_base + LM_OUT_SIZE, &resp.lm0_out_size);
    if (st != AGE_OK) return st;
    st = sde_mmio_rd32(lm1_base + LM_OUT_SIZE, &resp.lm1_out_size);
    if (st != AGE_OK) return st;

    for (s = 0; s < SM8750_LM_BLEND_STAGES; ++s) {
        uint32_t off = LM_BLEND0_OP + s * LM_BLEND_STRIDE + LM_BLEND_FG_SRC_SEL_OFF;
        st = sde_mmio_rd32(lm0_base + off, &resp.lm0_stage_sel[s]);
        if (st != AGE_OK) return st;
        st = sde_mmio_rd32(lm1_base + off, &resp.lm1_stage_sel[s]);
        if (st != AGE_OK) return st;
    }

    sde_copy(resp_buf, &resp, sizeof(resp));
    *resp_size = sizeof(resp);
    return AGE_OK;
}

static age_status_t sde_svc_stats(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    uint32_t do_reset = 0U;

    (void)ctx;
    if (!resp_buf || !resp_size || *resp_size < sizeof(g_sde.stats))
        return AGE_ENOSPC;
    if (req_size != 0U) {
        struct sde_stats_req req;
        if (!req_buf || req_size < sizeof(req))
            return AGE_EINVAL;
        sde_copy(&req, req_buf, sizeof(req));
        if (req.reserved)
            return AGE_EINVAL;
        do_reset = req.reset;
    }
    if (do_reset && !sde_caller_is_trusted(call))
        return AGE_EPERM;
    sde_copy(resp_buf, &g_sde.stats, sizeof(g_sde.stats));
    *resp_size = sizeof(g_sde.stats);
    if (do_reset) {
        sde_zero(&g_sde.stats, sizeof(g_sde.stats));
        g_sde.prev_frame_valid = 0U;
        g_sde.yield_frame_valid = 0U;
    }
    return AGE_OK;
}

static age_status_t sde_svc_resume(
    struct age_call_context *call, void *ctx,
    const void *req_buf, size_t req_size,
    void *resp_buf, size_t *resp_size)
{
    struct sde_resume_resp resp;
    uint32_t ctl_idx = 0U;
    uint64_t intf1 = SM8750_MDSS_PHYS_BASE + SM8750_INTF1_OFF;
    uint64_t ctl_base;
    uint32_t timing_en = 0U;
    uint32_t lm_act = 0U;
    uint32_t pipe_act = 0U;
    uint32_t fetch_act = 0U;
    age_status_t st;

    (void)req_buf;
    if (!sde_caller_is_trusted(call))
        return AGE_EPERM;
    if (!g_sde.direct_mmio_ready || !g_sde.mmio || !g_sde.runtime)
        return AGE_ENOTSUP;
    if (req_size != 0U)
        return AGE_EINVAL;
    if (!resp_buf || !resp_size || *resp_size < sizeof(resp))
        return AGE_ENOSPC;

    if (g_sde.overlay_count > 0U) {
        sde_zero(&resp, sizeof(resp));
        resp.resumed_kind = 0U;
        resp.slot_count   = g_sde.overlay_count;
        resp.keep_alive   = g_sde.overlay_keep_alive;
        sde_copy(resp_buf, &resp, sizeof(resp));
        *resp_size = sizeof(resp);
        return AGE_OK;
    }
    if (!g_sde.parked_for_resume || g_sde.saved_req_kind == SDE_SAVED_NONE)
        return AGE_ENOENT;

    if (g_sde.saved_req_kind == SDE_SAVED_RECT) {
        ctl_idx = g_sde.saved_draw_req.ctl_index < SM8750_CTL_COUNT
                  ? g_sde.saved_draw_req.ctl_index : 0U;
    } else if (g_sde.saved_req_kind == SDE_SAVED_BATCH) {
        ctl_idx = g_sde.saved_batch_req.ctl_index < SM8750_CTL_COUNT
                  ? g_sde.saved_batch_req.ctl_index : 0U;
    } else {
        return AGE_ENOENT;
    }

    /* Require live post-wake display timing + active LM + at least one Linux pipe */
    ctl_base = sde_ctl_base(ctl_idx);
    if (sde_mmio_rd32(intf1 + INTF_TIMING_ENGINE_EN, &timing_en) != AGE_OK ||
        !(timing_en & 0xffU) ||
        sde_mmio_rd32(ctl_base + CTL_LM_ACTIVE, &lm_act) != AGE_OK ||
        lm_act == 0U ||
        sde_mmio_rd32(ctl_base + CTL_PIPE_ACTIVE, &pipe_act) != AGE_OK ||
        sde_mmio_rd32(ctl_base + CTL_FETCH_PIPE_ACTIVE, &fetch_act) != AGE_OK ||
        (pipe_act | fetch_act) == 0U) {
        return AGE_ESTATE;
    }

    sde_zero(&resp, sizeof(resp));
    if (g_sde.saved_req_kind == SDE_SAVED_RECT) {
        struct sde_draw_req saved;
        struct sde_draw_resp dresp;
        size_t dsz = sizeof(dresp);

        sde_copy(&saved, &g_sde.saved_draw_req, sizeof(saved));
        st = sde_svc_draw_rect(call, ctx, &saved, sizeof(saved), &dresp, &dsz);
        if (st != AGE_OK)
            return st;
        resp.resumed_kind = SDE_SAVED_RECT;
        resp.slot_count   = 1U;
        resp.keep_alive   = dresp.keep_alive;
    } else {
        struct sde_batch_req saved;
        struct sde_batch_resp bresp;
        size_t bsz = sizeof(bresp);

        sde_copy(&saved, &g_sde.saved_batch_req, sizeof(saved));
        st = sde_svc_draw_batch(call, ctx, &saved, sizeof(saved), &bresp, &bsz);
        if (st != AGE_OK)
            return st;
        resp.resumed_kind = SDE_SAVED_BATCH;
        resp.slot_count   = bresp.slot_count;
        resp.keep_alive   = bresp.keep_alive;
    }

    sde_copy(resp_buf, &resp, sizeof(resp));
    *resp_size = sizeof(resp);
    return AGE_OK;
}

static age_status_t sde_publish(const struct age_xox_runtime *runtime,
                                age_module_id_t module_id)
{
    struct age_service_descriptor desc;
    struct age_method_descriptor methods[13];
    static const struct age_uuid svc_uuid = SDE_RENDER_UUID_INIT;

    if (!runtime->service_publish)
        return AGE_ENOTSUP;

    sde_zero(&desc, sizeof(desc));
    desc.uuid                  = svc_uuid;
    desc.interface_version     = SDE_RENDER_VERSION;
    desc.flags                 = 0U;
    desc.required_capabilities = 0;
    desc.name                  = "sde_render";
    desc.description =
        "SM8750 SDE: 1=info 2..4=rm 5=plan 6..7=mmio 8..10=draw 11=probe 12=stats 13=resume";

    sde_zero(methods, sizeof(methods));
    methods[0].method_id = SDE_METHOD_INFO;
    methods[0].implementation = sde_svc_info;
    methods[1].method_id = SDE_METHOD_SCAN_RM;
    methods[1].implementation = sde_svc_scan_rm;
    methods[2].method_id = SDE_METHOD_PIN_BLK;
    methods[2].implementation = sde_svc_pin_blk;
    methods[3].method_id = SDE_METHOD_UNPIN_BLK;
    methods[3].implementation = sde_svc_unpin_blk;
    methods[4].method_id = SDE_METHOD_COMPOSE_PLAN;
    methods[4].implementation = sde_svc_compose_plan;
    methods[5].method_id = SDE_METHOD_MMIO_READ;
    methods[5].implementation = sde_svc_mmio_read;
    methods[6].method_id = SDE_METHOD_MMIO_WRITE;
    methods[6].implementation = sde_svc_mmio_write;
    methods[7].method_id = SDE_METHOD_DRAW_RECT;
    methods[7].implementation = sde_svc_draw_rect;
    methods[8].method_id = SDE_METHOD_CLEAR_RECT;
    methods[8].implementation = sde_svc_clear_rect;
    methods[9].method_id = SDE_METHOD_DRAW_BATCH;
    methods[9].implementation = sde_svc_draw_batch;
    methods[10].method_id = SDE_METHOD_PROBE_HW;
    methods[10].implementation = sde_svc_probe_hw;
    methods[11].method_id = SDE_METHOD_STATS;
    methods[11].implementation = sde_svc_stats;
    methods[12].method_id = SDE_METHOD_RESUME;
    methods[12].implementation = sde_svc_resume;

    return runtime->service_publish(runtime->context, module_id, &desc, methods, 13U);
}

__attribute__((section(".text.entry")))
age_status_t age_xox_entry(
    const struct age_xox_runtime *runtime,
    age_module_id_t module_id,
    uint32_t event,
    const void *payload,
    size_t payload_size)
{
    (void)payload;
    (void)payload_size;
    if (!runtime || runtime->abi_version != AGE_XOX_ABI_VERSION || !module_id)
        return AGE_EINVAL;

    switch (event) {
    case AGE_XOX_PROBE:
        return (runtime->heartbeat && runtime->phys_read && runtime->phys_write &&
                runtime->translate && runtime->service_publish)
            ? runtime->heartbeat(runtime->context, module_id)
            : AGE_ENOTSUP;

    case AGE_XOX_INIT:
        sde_zero(&g_sde, sizeof(g_sde));
        g_sde.runtime   = runtime;
        g_sde.module_id = module_id;
        sde_init_mmio(runtime);
        return AGE_OK;

    case AGE_XOX_START: {
        age_status_t st;
        g_sde.shutting_down = 0U;
        st = sde_publish(runtime, module_id);
        if (st != AGE_OK)
            return st;
        return runtime->heartbeat(runtime->context, module_id);
    }

    case AGE_XOX_TICK:
        sde_arm_keepalive_thread();
        (void)sde_tick_keep_alive();
        return runtime->heartbeat(runtime->context, module_id);

    case AGE_XOX_QUIESCE:
    case AGE_XOX_STOP:
    case AGE_XOX_FINI:
        g_sde.shutting_down = 1U;
        (void)sde_clear_overlay_internal();
        g_sde.parked_for_resume = 0U;
        g_sde.saved_req_kind = SDE_SAVED_NONE;
        (void)sde_unpin_internal();
        return AGE_OK;

    default:
        return AGE_OK;
    }
}
