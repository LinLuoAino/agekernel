#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "age/core.h"
#include "age/interfaces.h"
#include "age/xox_image.h"
#include "age/xox_loader.h"
#include "sm8750_sde_regs.h"
#include "sde_render_api.h"

_Static_assert(SDE_METHOD_MMIO_WRITE == 7U, "reserved raw write method ID");
_Static_assert(sizeof(struct sde_info_resp) == 72U, "sde_info_resp size");
_Static_assert(sizeof(struct sde_mmio_req) == 8U, "sde_mmio_req size");
_Static_assert(sizeof(struct sde_mmio_resp) == 16U, "sde_mmio_resp size");
_Static_assert(sizeof(struct sde_draw_req) == 56U, "sde_draw_req size");
_Static_assert(sizeof(struct sde_draw_resp) == 48U, "sde_draw_resp size");
_Static_assert(sizeof(struct sde_batch_req) == 144U, "sde_batch_req size");
_Static_assert(sizeof(struct sde_batch_resp) == 160U, "sde_batch_resp size");
_Static_assert(sizeof(struct sde_probe_hw_req) == 8U, "sde_probe_hw_req size");
_Static_assert(sizeof(struct sde_probe_hw_resp) == 128U, "sde_probe_hw_resp size");
_Static_assert(sizeof(struct sde_stats_req) == 8U, "sde_stats_req size");
_Static_assert(sizeof(struct sde_stats_resp) == 48U, "sde_stats_resp size");
_Static_assert(sizeof(struct sde_resume_resp) == 16U, "sde_resume_resp size");

#define MOCK_MDSS_BASE SM8750_MDSS_PHYS_BASE
#define MOCK_MDSS_SIZE 0x00094000U
#define MOCK_MDSS_WORDS (MOCK_MDSS_SIZE / 4U)

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,          \
                    __LINE__, #expr);                                         \
            return 1;                                                         \
        }                                                                     \
    } while (0)

extern age_status_t age_xox_entry(
    const struct age_xox_runtime *runtime,
    age_module_id_t module_id,
    uint32_t event,
    const void *payload,
    size_t payload_size);

struct sde_mock_hw {
    uint64_t clock_ns;
    bool mapped;
    uint64_t mapped_base;
    size_t mapped_size;
    uint32_t regs[MOCK_MDSS_WORDS];
    uint32_t write_calls;
    uint32_t flush_count;
    uint32_t last_flush_val;
};

static uint32_t *hw_reg_ptr(struct sde_mock_hw *hw, uint64_t phys)
{
    if (phys < MOCK_MDSS_BASE || (phys & 3ULL) ||
        phys - MOCK_MDSS_BASE >= MOCK_MDSS_SIZE)
        return NULL;
    return &hw->regs[(phys - MOCK_MDSS_BASE) / 4U];
}

static uint32_t hw_rd(struct sde_mock_hw *hw, uint64_t phys)
{
    uint32_t *p = hw_reg_ptr(hw, phys);
    return p ? *p : 0xdeadbeefU;
}

static void hw_wr(struct sde_mock_hw *hw, uint64_t phys, uint32_t val)
{
    uint32_t *p = hw_reg_ptr(hw, phys);
    if (p)
        *p = val;
}

static void *sim_alloc(void *context, size_t size, size_t alignment)
{
    (void)context;
    (void)alignment;
    return calloc(1, size);
}

static void sim_free(void *context, void *address, size_t size)
{
    (void)context;
    (void)size;
    free(address);
}

static uint64_t sim_time(void *context)
{
    struct sde_mock_hw *hw = context;
    hw->clock_ns += 1000000ULL;
    return hw->clock_ns;
}

static uint32_t sim_slot(void *context)
{
    (void)context;
    return 0;
}

static void sim_relax(void *context)
{
    (void)context;
}

static age_status_t sim_persist_read(void *context, uint32_t record,
                                     void *buffer, size_t size)
{
    (void)context; (void)record; (void)buffer; (void)size;
    return AGE_ENOENT;
}

static age_status_t sim_persist_write(void *context, uint32_t record,
                                      const void *buffer, size_t size)
{
    (void)context; (void)record; (void)buffer; (void)size;
    return AGE_OK;
}

static void sim_emergency_reboot(void *context, uint32_t reason)
{
    (void)context; (void)reason;
}

static age_status_t sim_phys_read(void *context, uint64_t physical,
                                  void *buffer, size_t size)
{
    (void)context; (void)physical;
    if (buffer && size)
        memset(buffer, 0, size);
    return AGE_OK;
}

static age_status_t sim_phys_write(void *context, uint64_t physical,
                                   const void *buffer, size_t size)
{
    (void)context; (void)physical; (void)buffer; (void)size;
    return AGE_OK;
}

static age_status_t sim_translate(void *context,
                                  const struct age_arm64_pt_config *config,
                                  uint64_t root_physical,
                                  uint64_t virtual_address,
                                  struct age_arm64_translation *translation)
{
    (void)context; (void)config; (void)root_physical;
    (void)virtual_address; (void)translation;
    return AGE_ENOTSUP;
}

static age_status_t sim_mmio_map(void *context, uint64_t physical, size_t size)
{
    struct sde_mock_hw *hw = context;

    if (!hw || !size || physical > UINT64_MAX - size)
        return AGE_EINVAL;
    if (physical < MOCK_MDSS_BASE ||
        physical + size > MOCK_MDSS_BASE + MOCK_MDSS_SIZE)
        return AGE_EPERM;
    hw->mapped = true;
    hw->mapped_base = physical;
    hw->mapped_size = size;
    return AGE_OK;
}

static age_status_t sim_mmio_read32(void *context, uint64_t physical,
                                    uint32_t *value_out)
{
    struct sde_mock_hw *hw = context;
    uint32_t *p;

    if (!hw || !value_out || (physical & 3ULL))
        return AGE_EINVAL;
    if (!hw->mapped || physical < hw->mapped_base ||
        physical + 4ULL > hw->mapped_base + hw->mapped_size)
        return AGE_ESTATE;
    p = hw_reg_ptr(hw, physical);
    if (!p)
        return AGE_EPERM;
    *value_out = *p;
    return AGE_OK;
}

static age_status_t sim_mmio_write32(void *context, uint64_t physical,
                                     uint32_t value)
{
    struct sde_mock_hw *hw = context;
    uint32_t *p;

    if (!hw)
        return AGE_EINVAL;
    hw->write_calls++;
    if (physical & 3ULL)
        return AGE_EINVAL;
    if (!hw->mapped || physical < hw->mapped_base ||
        physical + 4ULL > hw->mapped_base + hw->mapped_size)
        return AGE_ESTATE;
    p = hw_reg_ptr(hw, physical);
    if (!p)
        return AGE_EPERM;
    *p = value;
    if (physical == MOCK_MDSS_BASE + SM8750_CTL0_OFF + CTL_FLUSH) {
        hw->flush_count++;
        hw->last_flush_val = value;
        *p = 0U; /* DSI video mode auto-clears CTL_FLUSH on VSYNC latch */
    }
    return AGE_OK;
}

static age_status_t exec_map(void *context,
                             const struct age_xox_image_view *image,
                             struct age_xox_mapping *mapping_out)
{
    (void)image;
    mapping_out->handle = context;
    return AGE_OK;
}

static const struct age_xox_runtime *g_sde_runtime = NULL;
static age_module_id_t g_sde_mod_id = 0;

static age_status_t dummy_patch_fn(
    struct age_call_context *call, void *patch_ctx,
    age_next_fn next, void *next_ctx,
    const void *req, size_t req_size,
    void *resp, size_t *resp_size)
{
    (void)call; (void)patch_ctx;
    return next(next_ctx, req, req_size, resp, resp_size);
}

static age_status_t exec_link(void *context,
                              struct age_xox_mapping *mapping,
                              const struct age_xox_image_view *image,
                              const struct age_xox_runtime *runtime,
                              age_module_id_t module_id)
{
    (void)context; (void)mapping; (void)image;
    g_sde_runtime = runtime;
    g_sde_mod_id = module_id;
    return AGE_OK;
}

static void exec_unmap(void *context, struct age_xox_mapping *mapping)
{
    (void)context;
    mapping->handle = NULL;
}

static age_status_t exec_invoke(void *context,
                                const struct age_xox_mapping *mapping,
                                const struct age_xox_runtime *runtime,
                                age_module_id_t module_id,
                                uint32_t event,
                                const void *payload,
                                size_t payload_size)
{
    (void)context; (void)mapping;
    return age_xox_entry(runtime, module_id, event, payload, payload_size);
}

static uint32_t xox_checksum(const uint8_t *bytes, size_t size)
{
    size_t checksum_off = offsetof(struct age_xox_header, checksum);
    uint32_t hash = 2166136261U;
    size_t i;

    for (i = 0; i < size; ++i) {
        uint8_t v = (i >= checksum_off && i < checksum_off + 4U) ? 0U : bytes[i];
        hash ^= v;
        hash *= 16777619U;
    }
    return hash;
}

static size_t build_sde_stub_xox(uint8_t *buf, size_t cap)
{
    struct age_xox_header hdr;
    struct age_xox_manifest man;
    static const uint8_t text_stub[16] = {
        0x1f, 0x20, 0x03, 0xd5, 0xc0, 0x03, 0x5f, 0xd6,
        0x1f, 0x20, 0x03, 0xd5, 0xc0, 0x03, 0x5f, 0xd6,
    };
    static const uint8_t uuid_bytes[16] = {
        0xa6, 0xe4, 0xc1, 0x00, 0x53, 0x44, 0x45, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    };
    size_t text_off;
    size_t man_off;
    size_t total;
    size_t i;

    memset(&hdr, 0, sizeof(hdr));
    memset(&man, 0, sizeof(man));
    memcpy(man.identity.uuid.bytes, uuid_bytes, sizeof(uuid_bytes));
    for (i = 0; i < sizeof(man.identity.build_hash); ++i)
        man.identity.build_hash[i] = (uint8_t)(0x42U ^ i);
    snprintf(man.name, sizeof(man.name), "sde.render");
    man.capabilities = AGE_CAP_PUBLISH_SERVICE | AGE_CAP_DYNAMIC_MEMORY |
                       AGE_CAP_MMIO;
    man.watchdog_timeout_ns = 2000000000ULL;

    text_off = (sizeof(hdr) + 15U) & ~15U;
    man_off = (text_off + sizeof(text_stub) + 7U) & ~7U;
    total = (man_off + sizeof(man) + 7U) & ~7U;
    if (total > cap)
        return 0;

    memset(buf, 0, total);
    hdr.magic = AGE_XOX_MAGIC;
    hdr.header_size = (uint32_t)sizeof(hdr);
    hdr.format_version = AGE_XOX_FORMAT_VERSION;
    hdr.required_abi_version = AGE_ABI_VERSION;
    hdr.architecture = AGE_XOX_ARCH_AARCH64;
    hdr.image_size = total;
    hdr.text_offset = text_off;
    hdr.text_size = sizeof(text_stub);
    hdr.manifest_offset = man_off;
    hdr.manifest_size = sizeof(man);
    hdr.signature_offset = total;
    hdr.signature_size = 0;

    memcpy(buf, &hdr, sizeof(hdr));
    memcpy(buf + text_off, text_stub, sizeof(text_stub));
    memcpy(buf + man_off, &man, sizeof(man));
    hdr.checksum = xox_checksum(buf, total);
    memcpy(buf, &hdr, sizeof(hdr));
    return total;
}

int main(void)
{
    static struct sde_mock_hw hw;
    struct age_host_ops host;
    struct age_core_config core_cfg;
    struct age_xox_loader_config loader_cfg;
    struct age_core *core = NULL;
    struct age_xox_loader *loader = NULL;
    struct age_service_ref svc;
    const struct age_uuid svc_uuid = SDE_RENDER_UUID_INIT;
    uint8_t xox_blob[512];
    size_t xox_size;
    age_module_id_t mod_id = 0;
    age_module_id_t gateway_id = 0;

    const uint64_t dma5_base = MOCK_MDSS_BASE + SM8750_SSPP_DMA5_OFF;
    const uint64_t dma4_base = MOCK_MDSS_BASE + SM8750_SSPP_DMA4_OFF;
    const uint64_t dma3_base = MOCK_MDSS_BASE + SM8750_SSPP_DMA3_OFF;
    const uint64_t dma2_base = MOCK_MDSS_BASE + SM8750_SSPP_DMA2_OFF;
    const uint64_t dma1_base = MOCK_MDSS_BASE + SM8750_SSPP_DMA1_OFF;
    const uint64_t lm0_base  = MOCK_MDSS_BASE + SM8750_LM0_OFF;
    const uint64_t lm1_base  = MOCK_MDSS_BASE + SM8750_LM1_OFF;
    const uint64_t ctl0_base = MOCK_MDSS_BASE + SM8750_CTL0_OFF;
    const uint32_t st10_off  = LM_BLEND0_OP + 10U * LM_BLEND_STRIDE;
    const uint32_t st9_off   = LM_BLEND0_OP + 9U * LM_BLEND_STRIDE;
    const uint32_t st8_off   = LM_BLEND0_OP + 8U * LM_BLEND_STRIDE;
    uint32_t s;

    memset(&hw, 0, sizeof(hw));
    /* Seed realistic SM8750 hardware state: HW_REV + Linux VIG0 active on CTL0 */
    hw_wr(&hw, MOCK_MDSS_BASE + 0x0000U, 0xB0000000U);
    hw_wr(&hw, SM8750_SDE_TOP_PHYS + 0x0000U, 0xB0000001U);
    hw_wr(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE, 1U << 16);
    hw_wr(&hw, ctl0_base + CTL_PIPE_ACTIVE, 1U << 16);
    hw_wr(&hw, ctl0_base + CTL_LM_ACTIVE, 0x00000003U);
    hw_wr(&hw, lm0_base + LM_OP_MODE, 0x00000000U);
    hw_wr(&hw, lm1_base + LM_OP_MODE, LM_OP_MODE_SPLIT_LEFT_RIGHT);
    hw_wr(&hw, lm0_base + LM_OUT_SIZE, (3040U << 16) | 952U);
    hw_wr(&hw, lm1_base + LM_OUT_SIZE, (3040U << 16) | 952U);
    for (s = 0; s < SM8750_LM_BLEND_STAGES; ++s) {
        uint32_t off = LM_BLEND0_OP + s * LM_BLEND_STRIDE;
        hw_wr(&hw, lm0_base + off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);
        hw_wr(&hw, lm1_base + off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);
    }
    hw_wr(&hw, lm0_base + LM_BLEND0_OP + LM_BLEND_FG_SRC_SEL_OFF, 0x0000C040U);
    hw_wr(&hw, lm0_base + st10_off + LM_BLEND_OP_OFF, 0x00000011U);
    hw_wr(&hw, lm0_base + st10_off + LM_BLEND_CONST_ALPHA_OFF, 0x00AA0055U);
    hw_wr(&hw, dma5_base + SSPP_CLK_CTRL, 0x00000000U);

    memset(&host, 0, sizeof(host));
    host.abi_version = AGE_HOST_ABI_VERSION;
    host.struct_size = sizeof(host);
    host.capabilities = AGE_HOST_CAP_PERSISTENCE |
                        AGE_HOST_CAP_REBOOT |
                        AGE_HOST_CAP_EXECUTION_SLOTS |
                        AGE_HOST_CAP_PHYSICAL_MEMORY |
                        AGE_HOST_CAP_PAGE_TABLE_WALK |
                        AGE_HOST_CAP_DEVICE_MMIO;
    host.context = &hw;
    host.alloc = sim_alloc;
    host.free = sim_free;
    host.time_ns = sim_time;
    host.execution_slot = sim_slot;
    host.relax = sim_relax;
    host.persist_read = sim_persist_read;
    host.persist_write = sim_persist_write;
    host.emergency_reboot = sim_emergency_reboot;
    host.phys_read = sim_phys_read;
    host.phys_write = sim_phys_write;
    host.translate = sim_translate;
    host.mmio_map = sim_mmio_map;
    host.mmio_read32 = sim_mmio_read32;
    host.mmio_write32 = sim_mmio_write32;

    age_core_default_config(&core_cfg);
    CHECK(age_core_create(&host, &core_cfg, &core) == AGE_OK);

    /* Match the resident's module order: nucleus, Linux gateway, then SDE. */
    {
        const struct age_module_descriptor gateway = {
            .abi_version = AGE_ABI_VERSION,
            .struct_size = sizeof(gateway),
            .identity.uuid.bytes[0] = 0x5EU,
            .name = "age.linux.gateway",
        };
        CHECK(age_module_register(core, &gateway, &gateway_id) == AGE_OK);
        CHECK(gateway_id == 2U);
    }

    age_xox_loader_default_config(&loader_cfg);
    loader_cfg.max_modules = 4;
    loader_cfg.executor.abi_version = AGE_XOX_EXECUTOR_ABI_VERSION;
    loader_cfg.executor.struct_size = sizeof(loader_cfg.executor);
    loader_cfg.executor.context = &hw;
    loader_cfg.executor.map = exec_map;
    loader_cfg.executor.link = exec_link;
    loader_cfg.executor.unmap = exec_unmap;
    loader_cfg.executor.invoke = exec_invoke;
    CHECK(age_xox_loader_create(core, &loader_cfg, &loader) == AGE_OK);

    xox_size = build_sde_stub_xox(xox_blob, sizeof(xox_blob));
    CHECK(xox_size > 0);
    CHECK(age_xox_loader_load(loader, xox_blob, xox_size, &mod_id) == AGE_OK);
    CHECK(hw.mapped && hw.mapped_base == MOCK_MDSS_BASE &&
          hw.mapped_size == MOCK_MDSS_SIZE);

    CHECK(age_service_acquire(core, AGE_NUCLEUS_MODULE_ID, &svc_uuid,
                              SDE_RENDER_VERSION, &svc) == AGE_OK);

    /* 1. INFO reports direct_mmio_ready == 1 */
    {
        struct sde_info_resp info;
        size_t sz = sizeof(info);
        CHECK(age_service_call(core, &svc, SDE_METHOD_INFO, NULL, 0,
                               &info, &sz) == AGE_OK);
        CHECK(sz == sizeof(info));
        CHECK(info.direct_mmio_ready == 1U);
        CHECK(info.mdp_phys_base == MOCK_MDSS_BASE);
    }

    /* 2. MMIO_READ verifies HW_REV and rejects unaligned / out-of-range */
    {
        struct sde_mmio_req req = { .offset = 0x1000U, .value = 0U };
        struct sde_mmio_resp resp;
        size_t sz = sizeof(resp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_MMIO_READ,
                               &req, sizeof(req), &resp, &sz) == AGE_OK);
        CHECK(resp.value == 0xB0000001U);

        req.offset = 2U;
        sz = sizeof(resp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_MMIO_READ,
                               &req, sizeof(req), &resp, &sz) == AGE_EINVAL);

        req.offset = (uint32_t)SM8750_MDSS_PHYS_SIZE;
        sz = sizeof(resp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_MMIO_READ,
                               &req, sizeof(req), &resp, &sz) == AGE_EINVAL);
    }

    /* Even privileged callers must never reach raw MMIO via method 7. */
    {
        const age_module_id_t callers[] = { AGE_NUCLEUS_MODULE_ID, gateway_id, mod_id };
        const struct sde_mmio_req req = { .offset = 0U, .value = 1U };
        const uint32_t before = hw.write_calls;
        size_t i;

        for (i = 0; i < sizeof(callers) / sizeof(callers[0]); ++i) {
            struct age_service_ref ref;
            struct sde_mmio_resp resp;
            size_t sz = sizeof(resp);
            CHECK(age_service_acquire(core, callers[i], &svc_uuid,
                                      SDE_RENDER_VERSION, &ref) == AGE_OK);
            CHECK(age_service_call(core, &ref, SDE_METHOD_MMIO_WRITE,
                                   &req, sizeof(req), &resp, &sz) == AGE_EPERM);
            CHECK(sz == 0U);
            CHECK(age_service_call(core, &ref, SDE_METHOD_MMIO_WRITE,
                                   NULL, 0, NULL, NULL) == AGE_EPERM);
            CHECK(hw.write_calls == before);
        }
    }

    /* 3. DRAW_RECT on left panel (LM0) with DMA5 + KEEP_ALIVE */
    {
        struct sde_draw_req req;
        struct sde_draw_resp resp;
        size_t sz = sizeof(resp);

        memset(&req, 0, sizeof(req));
        req.x = 64U;
        req.y = 128U;
        req.width = 320U;
        req.height = 160U;
        req.argb8888 = 0xCCFF2010U;
        req.sspp_index = 9U;   /* DMA5 */
        req.lm_index = 0U;
        req.ctl_index = 0U;
        req.blend_stage = 10U;
        req.flags = SDE_DRAW_FLAG_KEEP_ALIVE | SDE_DRAW_FLAG_AUTO_LM;

        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_RECT,
                               &req, sizeof(req), &resp, &sz) == AGE_OK);
        CHECK(resp.sspp_index == 9U && resp.lm_index == 0U &&
              resp.blend_stage == 10U && resp.local_x == 64U);
        CHECK(resp.fg_src_sel == 0x0000C005U);
        CHECK(resp.ctl_pipe_active == ((1U << 16) | (1U << 5)));
        CHECK(resp.ctl_fetch_active == ((1U << 16) | (1U << 5)));
        CHECK(resp.ctl_flush_mask == ((1U << 14) | (1U << 6) | (1U << 17)));
        CHECK(hw.write_calls > 0U);
        CHECK(hw.flush_count == 1U);

        /* Verify exact hardware register writes (including SSPP_CLK_CTRL force on) */
        CHECK(hw_rd(&hw, dma5_base + SSPP_CLK_CTRL) == SSPP_CLK_CTRL_FORCE_ON);
        CHECK(hw_rd(&hw, dma5_base + SSPP_SRC_SIZE) == ((160U << 16) | 320U));
        CHECK(hw_rd(&hw, dma5_base + SSPP_OUT_SIZE) == ((160U << 16) | 320U));
        CHECK(hw_rd(&hw, dma5_base + SSPP_OUT_XY) == ((128U << 16) | 64U));
        CHECK(hw_rd(&hw, dma5_base + SSPP_SRC_FORMAT) ==
              (SSPP_FMT_ARGB8888 | SSPP_FMT_SOLID_FILL));
        CHECK(hw_rd(&hw, dma5_base + SSPP_SRC_OP_MODE) == SSPP_OP_MODE_DEFAULT);
        CHECK(hw_rd(&hw, dma5_base + SSPP_SRC_CONSTANT_COLOR) == 0xFFFF2010U);
        CHECK(hw_rd(&hw, lm0_base + st10_off + LM_BLEND_OP_OFF) ==
              LM_BLEND_OP_CONST_ALPHA);
        CHECK(hw_rd(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) ==
              0x0000C005U);
        CHECK(hw_rd(&hw, lm0_base + st10_off + LM_BLEND_CONST_ALPHA_OFF) ==
              ((0x333U << 16) | 0x0CCU));
        CHECK(hw_rd(&hw, ctl0_base + CTL_PIPE_ACTIVE) == ((1U << 16) | (1U << 5)));
        CHECK(hw_rd(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE) ==
              ((1U << 16) | (1U << 5)));
    }

    /* 4. Simulate Linux DRM overwriting stage 10 -> AGE_XOX_TICK restores it */
    hw_wr(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF,
          LM_BLEND_FG_SRC_SEL_NONE);
    hw_wr(&hw, ctl0_base + CTL_PIPE_ACTIVE, 1U << 16);
    CHECK(age_xox_loader_tick(loader) == AGE_OK);
    CHECK(hw.flush_count == 2U);
    CHECK(hw_rd(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) ==
          0x0000C005U);
    CHECK(hw_rd(&hw, ctl0_base + CTL_PIPE_ACTIVE) == ((1U << 16) | (1U << 5)));

    /* 5. Move rect to right half (x=1000 -> LM1, local_x=48): auto-clears LM0 */
    {
        struct sde_draw_req req;
        struct sde_draw_resp resp;
        size_t sz = sizeof(resp);

        memset(&req, 0, sizeof(req));
        req.x = 1000U;
        req.y = 200U;
        req.width = 300U;
        req.height = 120U;
        req.argb8888 = 0xFF00FF00U;
        req.sspp_index = 9U;
        req.ctl_index = 0U;
        req.blend_stage = 10U;
        req.flags = SDE_DRAW_FLAG_AUTO_LM;

        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_RECT,
                               &req, sizeof(req), &resp, &sz) == AGE_OK);
        CHECK(resp.lm_index == 1U && resp.local_x == 48U);
        CHECK(resp.ctl_flush_mask == ((1U << 14) | (1U << 7) | (1U << 17)));
        /* Old LM0 stage 10 must be restored cleanly */
        CHECK(hw_rd(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) ==
              LM_BLEND_FG_SRC_SEL_NONE);
        CHECK(hw_rd(&hw, lm0_base + st10_off + LM_BLEND_OP_OFF) == 0x00000011U);
        CHECK(hw_rd(&hw, lm0_base + st10_off + LM_BLEND_CONST_ALPHA_OFF) ==
              0x00AA0055U);
        /* New LM1 stage 10 + global X=1000 (split-LM mode) must be active */
        CHECK(hw_rd(&hw, lm1_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) ==
              0x0000C005U);
        CHECK(hw_rd(&hw, dma5_base + SSPP_OUT_XY) == ((200U << 16) | 1000U));
    }

    /* 6. Boundary checks: crossing 952 LM split or invalid flags rejected */
    {
        struct sde_draw_req req;
        struct sde_draw_resp resp;
        size_t sz = sizeof(resp);

        memset(&req, 0, sizeof(req));
        req.x = 900U;
        req.y = 100U;
        req.width = 100U; /* 900 + 100 > 952 split */
        req.height = 50U;
        req.flags = SDE_DRAW_FLAG_AUTO_LM;
        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_RECT,
                               &req, sizeof(req), &resp, &sz) == AGE_EINVAL);

        req.x = 100U;
        req.flags = 0x8000U;
        sz = sizeof(resp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_RECT,
                               &req, sizeof(req), &resp, &sz) == AGE_EINVAL);
    }

    /* 7. CLEAR_RECT restores LM1 stage, SSPP_CLK_CTRL and clears only DMA5 bit */
    {
        size_t sz = 0;
        CHECK(age_service_call(core, &svc, SDE_METHOD_CLEAR_RECT,
                               NULL, 0, NULL, &sz) == AGE_OK);
        CHECK(hw_rd(&hw, lm1_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) ==
              LM_BLEND_FG_SRC_SEL_NONE);
        CHECK(hw_rd(&hw, dma5_base + SSPP_CLK_CTRL) == 0U);
        CHECK(hw_rd(&hw, ctl0_base + CTL_PIPE_ACTIVE) == (1U << 16));
        CHECK(hw_rd(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE) == (1U << 16));
    }

    /* 8. PROBE_HW reads live revisions, CTL active masks, and LM0/LM1 stages */
    {
        struct sde_probe_hw_resp pr;
        size_t sz = sizeof(pr);
        CHECK(age_service_call(core, &svc, SDE_METHOD_PROBE_HW,
                               NULL, 0, &pr, &sz) == AGE_OK);
        CHECK(sz == sizeof(pr));
        CHECK(pr.mdss_hw_rev == 0xB0000000U);
        CHECK(pr.sde_top_hw_rev == 0xB0000001U);
        CHECK(pr.ctl_pipe_active == (1U << 16));
        CHECK(pr.ctl_lm_active == 0x00000003U);
        CHECK(pr.lm0_out_size == ((3040U << 16) | 952U));
        CHECK(pr.lm0_stage_sel[0] == 0x0000C040U);
        CHECK(pr.lm0_stage_sel[10] == LM_BLEND_FG_SRC_SEL_NONE);
        CHECK(pr.active_overlay_count == 0U);

        /* Short non-empty PROBE_HW request must be rejected with AGE_EINVAL */
        {
            uint16_t short_req = 0U;
            sz = sizeof(pr);
            CHECK(age_service_call(core, &svc, SDE_METHOD_PROBE_HW,
                                   &short_req, sizeof(short_req),
                                   &pr, &sz) == AGE_EINVAL);
        }
    }

    /* 9. DRAW_BATCH: cross-952 auto-split + auto-avoid busy DMA5 & LM0 stage10 */
    {
        struct sde_batch_req breq;
        struct sde_batch_resp bresp;
        struct sde_probe_hw_resp pr;
        uint32_t flushes_before = hw.flush_count;
        uint32_t expected_flush;
        size_t sz = sizeof(bresp);

        /* Mark DMA5 busy in CTL and LM0 stage 10 busy with DMA5 */
        hw_wr(&hw, ctl0_base + CTL_PIPE_ACTIVE, (1U << 16) | (1U << 5));
        hw_wr(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE, (1U << 16) | (1U << 5));
        hw_wr(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF, 0x0000C005U);

        memset(&breq, 0, sizeof(breq));
        breq.ctl_index = 0U;
        breq.flags = SDE_DRAW_FLAG_KEEP_ALIVE;
        breq.rect_count = 3U;

        /* Rect 0: crosses x=952 (800..1100) -> auto-splits into LM0(152w) + LM1(148w) */
        breq.rects[0].x = 800U;
        breq.rects[0].y = 100U;
        breq.rects[0].width = 300U;
        breq.rects[0].height = 120U;
        breq.rects[0].argb8888 = 0xFFFF0000U;
        breq.rects[0].sspp_index = SDE_AUTO_SELECT;
        breq.rects[0].blend_stage = SDE_AUTO_SELECT;

        /* Rect 1: left LM0 only */
        breq.rects[1].x = 50U;
        breq.rects[1].y = 400U;
        breq.rects[1].width = 200U;
        breq.rects[1].height = 150U;
        breq.rects[1].argb8888 = 0xCC00FF00U;
        breq.rects[1].sspp_index = SDE_AUTO_SELECT;
        breq.rects[1].blend_stage = SDE_AUTO_SELECT;

        /* Rect 2: right LM1 only */
        breq.rects[2].x = 1100U;
        breq.rects[2].y = 600U;
        breq.rects[2].width = 240U;
        breq.rects[2].height = 180U;
        breq.rects[2].argb8888 = 0xAA0000FFU;
        breq.rects[2].sspp_index = SDE_AUTO_SELECT;
        breq.rects[2].blend_stage = SDE_AUTO_SELECT;

        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_BATCH,
                               &breq, sizeof(breq), &bresp, &sz) == AGE_OK);
        CHECK(bresp.slot_count == 4U);
        CHECK(hw.flush_count == flushes_before + 1U); /* Single atomic CTL_FLUSH */

        /* Auto-picked DMA4(8), DMA3(7), DMA2(6), DMA1(5) avoiding busy DMA5(9) */
        CHECK(bresp.slots[0].sspp_index == 8U && bresp.slots[0].lm_index == 0U &&
              bresp.slots[0].blend_stage == 9U && bresp.slots[0].local_x == 800U &&
              bresp.slots[0].width == 152U);
        CHECK(bresp.slots[1].sspp_index == 7U && bresp.slots[1].lm_index == 1U &&
              bresp.slots[1].blend_stage == 10U && bresp.slots[1].local_x == 0U &&
              bresp.slots[1].width == 148U);
        CHECK(bresp.slots[2].sspp_index == 6U && bresp.slots[2].lm_index == 0U &&
              bresp.slots[2].blend_stage == 8U && bresp.slots[2].local_x == 50U);
        CHECK(bresp.slots[3].sspp_index == 5U && bresp.slots[3].lm_index == 1U &&
              bresp.slots[3].blend_stage == 9U && bresp.slots[3].local_x == 148U);

        /* Verify hardware registers for all 4 slots */
        CHECK(hw_rd(&hw, dma4_base + SSPP_CLK_CTRL) == SSPP_CLK_CTRL_FORCE_ON);
        CHECK(hw_rd(&hw, dma3_base + SSPP_CLK_CTRL) == SSPP_CLK_CTRL_FORCE_ON);
        CHECK(hw_rd(&hw, dma2_base + SSPP_CLK_CTRL) == SSPP_CLK_CTRL_FORCE_ON);
        CHECK(hw_rd(&hw, dma1_base + SSPP_CLK_CTRL) == SSPP_CLK_CTRL_FORCE_ON);
        CHECK(hw_rd(&hw, dma4_base + SSPP_OUT_SIZE) == ((120U << 16) | 152U));
        CHECK(hw_rd(&hw, dma3_base + SSPP_OUT_SIZE) == ((120U << 16) | 148U));
        CHECK(hw_rd(&hw, dma3_base + SSPP_OUT_XY) == ((100U << 16) | 952U));
        CHECK(hw_rd(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C005U);
        CHECK(hw_rd(&hw, lm0_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C004U);
        CHECK(hw_rd(&hw, lm0_base + st8_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C002U);
        CHECK(hw_rd(&hw, lm1_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C003U);
        CHECK(hw_rd(&hw, lm1_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C001U);

        expected_flush = (1U << 13) | (1U << 25) | (1U << 24) | (1U << 12) |
                         (1U << 6) | (1U << 7) | (1U << 17);
        CHECK(bresp.ctl_flush_mask == expected_flush);
        CHECK(hw.last_flush_val == expected_flush);

        /* Overflowing 4 slots (3 split rects = 6 slots) fails atomically without disturbing active slots */
        breq.rects[1].x = 900U;
        breq.rects[1].width = 120U;
        breq.rects[2].x = 900U;
        breq.rects[2].width = 120U;
        sz = sizeof(bresp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_BATCH,
                               &breq, sizeof(breq), &bresp, &sz) == AGE_EINVAL);
        CHECK(hw_rd(&hw, lm0_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C004U);

        /* Simulate DRM clearing our 4 stages, COLOR3_EN, and pending Linux VIG0 flush ->
         * AGE background thread restores all 4 slots AND preserves Linux VIG0 flush bit (bit 0) */
        hw_wr(&hw, lm0_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);
        hw_wr(&hw, lm0_base + st9_off + LM_BLEND_OP_OFF, 0x00000100U); /* bit 30 cleared by color3_v1 */
        hw_wr(&hw, lm1_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);
        hw_wr(&hw, ctl0_base + CTL_FLUSH, 1U << 0); /* pending Linux VIG0 flush */
        CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_OK);
        CHECK(hw_rd(&hw, lm0_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C004U);
        CHECK(hw_rd(&hw, lm0_base + st9_off + LM_BLEND_OP_OFF) == LM_BLEND_OP_CONST_ALPHA);
        CHECK(hw_rd(&hw, lm1_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C003U);
        CHECK(hw.last_flush_val == (expected_flush | (1U << 0)));
        sz = sizeof(pr);
        CHECK(age_service_call(core, &svc, SDE_METHOD_PROBE_HW,
                               NULL, 0, &pr, &sz) == AGE_OK);
        CHECK(pr.active_overlay_count == 4U && pr.refresh_count == 1U);

        /* Live-INTF zero-premature-flush check + SDE_METHOD_STATS:
         * With INTF1 timing active and CTL_FLUSH == 0, pre-repair restores LM
         * without arming CTL_FLUSH; once Linux sets CTL_FLUSH, our bits OR in. */
        {
            const uint64_t intf1_base = MOCK_MDSS_BASE + SM8750_INTF1_OFF;
            struct sde_stats_req sreq = { .reset = 1U, .reserved = 0U };
            struct sde_stats_resp sresp;
            uint32_t flushes_pre;

            hw_wr(&hw, intf1_base + INTF_TIMING_ENGINE_EN, 1U);
            hw_wr(&hw, intf1_base + INTF_FRAME_COUNT, 100U);
            hw_wr(&hw, intf1_base + INTF_LINE_COUNT, 500U);
            hw_wr(&hw, ctl0_base + CTL_FLUSH, 0U);
            hw_wr(&hw, lm0_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);
            flushes_pre = hw.flush_count;

            CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_OK);
            CHECK(hw_rd(&hw, lm0_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C004U);
            CHECK(hw.flush_count == flushes_pre); /* Must NOT prematurely write CTL_FLUSH */

            hw_wr(&hw, ctl0_base + CTL_FLUSH, 1U << 0);
            CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_OK);
            CHECK(hw.flush_count == flushes_pre + 1U);
            CHECK(hw.last_flush_val == (expected_flush | (1U << 0)));

            sz = sizeof(sresp);
            CHECK(age_service_call(core, &svc, SDE_METHOD_STATS,
                                   &sreq, sizeof(sreq), &sresp, &sz) == AGE_OK);
            CHECK(sz == sizeof(sresp));
            CHECK(sresp.pre_repairs >= 1U && sresp.flush_repairs >= 1U);
            CHECK(sresp.vsync_dirty_latches == 0U);

            /* Simulate display suspend (INTF1 timing engine turns off 1 -> 0):
             * thread must auto-park cleanly without further MMIO writes. */
            hw_wr(&hw, intf1_base + INTF_TIMING_ENGINE_EN, 0U);
            flushes_pre = hw.flush_count;
            CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_EPENDING);
            CHECK(hw.flush_count == flushes_pre);
            sz = sizeof(sresp);
            sreq.reset = 0U;
            CHECK(age_service_call(core, &svc, SDE_METHOD_STATS,
                                   &sreq, sizeof(sreq), &sresp, &sz) == AGE_OK);
            CHECK((sresp.last_dirty_reason & (1U << 5)) != 0U);
            sz = sizeof(pr);
            CHECK(age_service_call(core, &svc, SDE_METHOD_PROBE_HW,
                                   NULL, 0, &pr, &sz) == AGE_OK);
            CHECK(pr.active_overlay_count == 0U);

            /* Verify SDE_METHOD_RESUME after suspend auto-park:
             *  - Rejected with AGE_ESTATE while INTF1 timing is still off
             *  - Rejected with AGE_ESTATE when timing/LM are on but Linux hasn't committed pipes yet
             *  - Succeeds once Linux commits pipes, auto-picking fresh idle SSPP/LM slots
             *  - Idempotent (resumed_kind == 0) if called again while already active */
            {
                struct sde_resume_resp rresp;
                size_t rsz = sizeof(rresp);

                CHECK(age_service_call(core, &svc, SDE_METHOD_RESUME,
                                       NULL, 0, &rresp, &rsz) == AGE_ESTATE);

                hw_wr(&hw, intf1_base + INTF_TIMING_ENGINE_EN, 1U);
                hw_wr(&hw, ctl0_base + CTL_LM_ACTIVE, 0x00000003U);
                hw_wr(&hw, ctl0_base + CTL_PIPE_ACTIVE, 0U);
                hw_wr(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE, 0U);
                rsz = sizeof(rresp);
                CHECK(age_service_call(core, &svc, SDE_METHOD_RESUME,
                                       NULL, 0, &rresp, &rsz) == AGE_ESTATE);

                /* Simulate Linux resuming with VIG0 + DMA5 busy & fresh reset SSPP/LM state */
                hw_wr(&hw, ctl0_base + CTL_PIPE_ACTIVE, (1U << 16) | (1U << 5));
                hw_wr(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE, (1U << 16) | (1U << 5));
                hw_wr(&hw, dma4_base + SSPP_CLK_CTRL, 0U);
                hw_wr(&hw, dma3_base + SSPP_CLK_CTRL, 0U);
                hw_wr(&hw, dma2_base + SSPP_CLK_CTRL, 0U);
                hw_wr(&hw, dma1_base + SSPP_CLK_CTRL, 0U);
                hw_wr(&hw, lm0_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);
                hw_wr(&hw, lm0_base + st8_off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);
                hw_wr(&hw, lm1_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);
                hw_wr(&hw, lm1_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);

                rsz = sizeof(rresp);
                CHECK(age_service_call(core, &svc, SDE_METHOD_RESUME,
                                       NULL, 0, &rresp, &rsz) == AGE_OK);
                CHECK(rsz == sizeof(rresp));
                CHECK(rresp.resumed_kind == 2U && rresp.slot_count == 4U &&
                      rresp.keep_alive == 1U);
                CHECK(hw_rd(&hw, lm0_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C004U);
                CHECK(hw_rd(&hw, lm1_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C003U);

                /* Second call while already active is an idempotent no-op */
                rsz = sizeof(rresp);
                CHECK(age_service_call(core, &svc, SDE_METHOD_RESUME,
                                       NULL, 0, &rresp, &rsz) == AGE_OK);
                CHECK(rresp.resumed_kind == 0U && rresp.slot_count == 4U);
            }

            /* 10. Back-to-back DRAW_BATCH replacement:
             * Replaces 4 slots (DMA4/3/2/1) with 1 slot on LM0 (reusing DMA4 + LM0 st9,
             * retiring DMA3/2/1 + LM0 st8 + LM1 st10/st9) in ONE atomic RMW CTL_FLUSH
             * while preserving pending Linux VIG0 flush bit (bit 0). */
            {
                struct sde_batch_req breq2;
                struct sde_batch_resp bresp2;
                uint32_t flushes_rep;

                memset(&breq2, 0, sizeof(breq2));
                breq2.ctl_index = 0U;
                breq2.flags = SDE_DRAW_FLAG_KEEP_ALIVE;
                breq2.rect_count = 1U;
                breq2.rects[0].x = 100U;
                breq2.rects[0].y = 120U;
                breq2.rects[0].width = 220U;
                breq2.rects[0].height = 90U;
                breq2.rects[0].argb8888 = 0xFF112233U;
                breq2.rects[0].sspp_index = SDE_AUTO_SELECT;
                breq2.rects[0].blend_stage = SDE_AUTO_SELECT;

                hw_wr(&hw, ctl0_base + CTL_FLUSH, 1U << 0);
                flushes_rep = hw.flush_count;
                sz = sizeof(bresp2);
                CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_BATCH,
                                       &breq2, sizeof(breq2), &bresp2, &sz) == AGE_OK);
                CHECK(bresp2.slot_count == 1U);
                CHECK(bresp2.slots[0].sspp_index == 8U && bresp2.slots[0].lm_index == 0U &&
                      bresp2.slots[0].blend_stage == 9U);
                CHECK(hw.flush_count == flushes_rep + 1U); /* Single atomic flush */
                CHECK((hw.last_flush_val & (1U << 0)) != 0U); /* Linux VIG0 flush preserved */
                CHECK(hw_rd(&hw, lm0_base + st8_off + LM_BLEND_FG_SRC_SEL_OFF) == LM_BLEND_FG_SRC_SEL_NONE);
                CHECK(hw_rd(&hw, lm1_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) == LM_BLEND_FG_SRC_SEL_NONE);
                CHECK(hw_rd(&hw, lm1_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF) == LM_BLEND_FG_SRC_SEL_NONE);
                CHECK(hw_rd(&hw, dma3_base + SSPP_CLK_CTRL) == 0U);
                CHECK(hw_rd(&hw, dma2_base + SSPP_CLK_CTRL) == 0U);
                CHECK(hw_rd(&hw, dma1_base + SSPP_CLK_CTRL) == 0U);
                CHECK(hw_rd(&hw, dma4_base + SSPP_CLK_CTRL) == SSPP_CLK_CTRL_FORCE_ON);
                CHECK(hw_rd(&hw, ctl0_base + CTL_PIPE_ACTIVE) ==
                      ((1U << 16) | (1U << 5) | (1U << 4)));
            }
        }

        /* 11. CLEAR_RECT preserves concurrent Linux CTL_FLUSH bits & discards parked snapshot */
        hw_wr(&hw, ctl0_base + CTL_FLUSH, 1U << 0);
        sz = 0;
        CHECK(age_service_call(core, &svc, SDE_METHOD_CLEAR_RECT,
                               NULL, 0, NULL, &sz) == AGE_OK);
        {
            struct sde_resume_resp rresp;
            size_t rsz = sizeof(rresp);
            CHECK(age_service_call(core, &svc, SDE_METHOD_RESUME,
                                   NULL, 0, &rresp, &rsz) == AGE_ENOENT);
        }
        CHECK((hw.last_flush_val & (1U << 0)) != 0U);
        CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_EPENDING); /* parks cleanly */
        CHECK(hw_rd(&hw, lm0_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF) == LM_BLEND_FG_SRC_SEL_NONE);
        CHECK(hw_rd(&hw, lm0_base + st8_off + LM_BLEND_FG_SRC_SEL_OFF) == LM_BLEND_FG_SRC_SEL_NONE);
        CHECK(hw_rd(&hw, lm1_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) == LM_BLEND_FG_SRC_SEL_NONE);
        CHECK(hw_rd(&hw, lm1_base + st9_off + LM_BLEND_FG_SRC_SEL_OFF) == LM_BLEND_FG_SRC_SEL_NONE);
        CHECK(hw_rd(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C005U);
        CHECK(hw_rd(&hw, dma4_base + SSPP_CLK_CTRL) == 0U);
        CHECK(hw_rd(&hw, dma3_base + SSPP_CLK_CTRL) == 0U);
        CHECK(hw_rd(&hw, dma2_base + SSPP_CLK_CTRL) == 0U);
        CHECK(hw_rd(&hw, dma1_base + SSPP_CLK_CTRL) == 0U);
        CHECK(hw_rd(&hw, ctl0_base + CTL_PIPE_ACTIVE) == ((1U << 16) | (1U << 5)));
        CHECK(hw_rd(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE) == ((1U << 16) | (1U << 5)));
    }

    /* 12. DRAW_RECT same_target resets pending_flush + display-off rejection +
     *     CTL_LM_ACTIVE == 0 & linux_pipes == 0 auto-park paths */
    {
        const uint64_t intf1_base = MOCK_MDSS_BASE + SM8750_INTF1_OFF;
        struct sde_draw_req dreq;
        struct sde_draw_resp dresp;
        struct sde_stats_req sreq;
        struct sde_stats_resp sresp;
        struct sde_probe_hw_resp pr;
        uint32_t flushes_before;
        size_t sz;

        /* Release busy DMA5/LM0 st10 before single-rect tests */
        hw_wr(&hw, ctl0_base + CTL_PIPE_ACTIVE, 1U << 16);
        hw_wr(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE, 1U << 16);
        hw_wr(&hw, ctl0_base + CTL_LM_ACTIVE, 0x00000003U);
        hw_wr(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);
        hw_wr(&hw, intf1_base + INTF_TIMING_ENGINE_EN, 1U);
        hw_wr(&hw, intf1_base + INTF_FRAME_COUNT, 200U);

        memset(&dreq, 0, sizeof(dreq));
        dreq.x = 64U;
        dreq.y = 128U;
        dreq.width = 200U;
        dreq.height = 100U;
        dreq.argb8888 = 0xFFFF0000U;
        dreq.sspp_index = 9U;
        dreq.lm_index = 0U;
        dreq.ctl_index = 0U;
        dreq.blend_stage = 10U;
        dreq.flags = SDE_DRAW_FLAG_KEEP_ALIVE | SDE_DRAW_FLAG_AUTO_LM;

        sz = sizeof(dresp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_RECT,
                               &dreq, sizeof(dreq), &dresp, &sz) == AGE_OK);

        /* Dirty stage while CTL_FLUSH == 0 -> sets pending_flush=1 & intf_seen_enabled=1 */
        hw_wr(&hw, ctl0_base + CTL_FLUSH, 0U);
        hw_wr(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);
        CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_OK);

        /* Display-off check while intf_seen_enabled==1: DRAW_RECT must reject with AGE_ESTATE */
        hw_wr(&hw, intf1_base + INTF_TIMING_ENGINE_EN, 0U);
        sz = sizeof(dresp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_RECT,
                               &dreq, sizeof(dreq), &dresp, &sz) == AGE_ESTATE);
        hw_wr(&hw, intf1_base + INTF_TIMING_ENGINE_EN, 1U);

        /* same_target DRAW_RECT must reset pending_flush so advancing frame doesn't fire failsafe */
        dreq.argb8888 = 0xFF00FF00U;
        sz = sizeof(dresp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_RECT,
                               &dreq, sizeof(dreq), &dresp, &sz) == AGE_OK);
        flushes_before = hw.flush_count;
        hw_wr(&hw, intf1_base + INTF_FRAME_COUNT, 205U);
        hw_wr(&hw, ctl0_base + CTL_FLUSH, 0U);
        CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_OK);
        CHECK(hw.flush_count == flushes_before);

        /* CTL_LM_ACTIVE == 0 auto-park */
        sreq.reset = 1U;
        sreq.reserved = 0U;
        sz = sizeof(sresp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_STATS,
                               &sreq, sizeof(sreq), &sresp, &sz) == AGE_OK);
        hw_wr(&hw, ctl0_base + CTL_LM_ACTIVE, 0U);
        CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_EPENDING);
        sreq.reset = 0U;
        sz = sizeof(sresp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_STATS,
                               &sreq, sizeof(sreq), &sresp, &sz) == AGE_OK);
        CHECK((sresp.last_dirty_reason & (1U << 5)) != 0U);

        /* linux_pipes == 0 (2 cycles) yields CTL then auto-parks */
        hw_wr(&hw, ctl0_base + CTL_LM_ACTIVE, 0x00000003U);
        hw_wr(&hw, ctl0_base + CTL_PIPE_ACTIVE, 1U << 16);
        hw_wr(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE, 1U << 16);
        sz = sizeof(dresp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_RECT,
                               &dreq, sizeof(dreq), &dresp, &sz) == AGE_OK);
        CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_OK); /* sets intf_seen_enabled=1 */
        /* Linux atomic_disable clears VIG0 (leaving only our DMA5 active) */
        hw_wr(&hw, ctl0_base + CTL_PIPE_ACTIVE, 1U << 5);
        hw_wr(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE, 1U << 5);
        CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_OK); /* tick 1: yields DMA5 */
        CHECK(hw_rd(&hw, ctl0_base + CTL_PIPE_ACTIVE) == 0U);
        CHECK(hw_rd(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE) == 0U);
        CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_EPENDING); /* tick 2: parks */
        sz = sizeof(pr);
        CHECK(age_service_call(core, &svc, SDE_METHOD_PROBE_HW,
                               NULL, 0, &pr, &sz) == AGE_OK);
        CHECK(pr.active_overlay_count == 0U);
    }

    /* 13. QUIESCE -> START rollback resets shutting_down & recreates stopped keepalive thread */
    {
        const uint64_t intf1_base = MOCK_MDSS_BASE + SM8750_INTF1_OFF;
        struct sde_draw_req dreq;
        struct sde_draw_resp dresp;
        size_t sz;

        hw_wr(&hw, intf1_base + INTF_TIMING_ENGINE_EN, 1U);
        hw_wr(&hw, ctl0_base + CTL_LM_ACTIVE, 0x00000003U);
        hw_wr(&hw, ctl0_base + CTL_PIPE_ACTIVE, 1U << 16);
        hw_wr(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE, 1U << 16);
        hw_wr(&hw, dma5_base + SSPP_CLK_CTRL, 0U);

        memset(&dreq, 0, sizeof(dreq));
        dreq.x = 64U;
        dreq.y = 128U;
        dreq.width = 200U;
        dreq.height = 100U;
        dreq.argb8888 = 0xFF0000FFU;
        dreq.sspp_index = 9U;
        dreq.lm_index = 0U;
        dreq.ctl_index = 0U;
        dreq.blend_stage = 10U;
        dreq.flags = SDE_DRAW_FLAG_KEEP_ALIVE | SDE_DRAW_FLAG_AUTO_LM;

        sz = sizeof(dresp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_RECT,
                               &dreq, sizeof(dreq), &dresp, &sz) == AGE_OK);
        CHECK(g_sde_runtime != NULL && g_sde_mod_id == mod_id);
        /* Quiesce sets shutting_down=1; dispatching lets old thread exit -> STOPPED */
        CHECK(age_xox_entry(g_sde_runtime, g_sde_mod_id, AGE_XOX_QUIESCE, NULL, 0) == AGE_OK);
        CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_OK);
        CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_ENOENT);
        /* Rollback resumes old module via AGE_XOX_START */
        CHECK(age_xox_entry(g_sde_runtime, g_sde_mod_id, AGE_XOX_START, NULL, 0) == AGE_OK);
        sz = sizeof(dresp);
        CHECK(age_service_call(core, &svc, SDE_METHOD_DRAW_RECT,
                               &dreq, sizeof(dreq), &dresp, &sz) == AGE_OK);
        /* Dirty LM stage -> recreated keep-alive thread must actively repair it */
        hw_wr(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF, LM_BLEND_FG_SRC_SEL_NONE);
        hw_wr(&hw, ctl0_base + CTL_FLUSH, 1U << 0);
        CHECK(age_thread_dispatch(core, sim_time(&hw)) == AGE_OK);
        CHECK(hw_rd(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) == 0x0000C005U);
    }

    /* 14. Permission isolation: untrusted peer module denied privileged methods & patching */
    {
        struct age_module_descriptor peer_desc;
        struct age_service_ref peer_svc;
        age_module_id_t peer_id = 0;
        struct sde_info_resp info;
        struct sde_mmio_req mreq = { .offset = 0x1000U, .value = 0U };
        struct sde_mmio_resp mresp;
        struct sde_draw_req dreq;
        struct sde_draw_resp dresp;
        struct sde_batch_req breq;
        struct sde_batch_resp bresp;
        struct sde_probe_hw_resp pr;
        struct sde_stats_req sreq;
        struct sde_stats_resp sresp;
        struct age_patch_manifest pman;
        struct age_patch_operation pop;
        struct age_patch_transaction ptx;
        const uint32_t before = hw.write_calls;
        size_t sz;

        memset(&peer_desc, 0, sizeof(peer_desc));
        peer_desc.abi_version = AGE_XOX_ABI_VERSION;
        peer_desc.struct_size = sizeof(peer_desc);
        peer_desc.identity.uuid.bytes[0] = 0x99U;
        peer_desc.identity.build_hash[0] = 0x55U;
        snprintf(peer_desc.name, sizeof(peer_desc.name), "untrusted.peer");
        peer_desc.capabilities = AGE_CAP_PATCH_MODULE;
        CHECK(age_module_register(core, &peer_desc, &peer_id) == AGE_OK);
        CHECK(age_service_acquire(core, peer_id, &svc_uuid,
                                  SDE_RENDER_VERSION, &peer_svc) == AGE_OK);

        /* Read-only INFO and STATS(reset=0) remain allowed */
        sz = sizeof(info);
        CHECK(age_service_call(core, &peer_svc, SDE_METHOD_INFO,
                               NULL, 0, &info, &sz) == AGE_OK);
        sreq.reset = 0U;
        sreq.reserved = 0U;
        sz = sizeof(sresp);
        CHECK(age_service_call(core, &peer_svc, SDE_METHOD_STATS,
                               &sreq, sizeof(sreq), &sresp, &sz) == AGE_OK);

        /* Privileged / mutating / MMIO methods must fail with AGE_EPERM */
        sz = sizeof(mresp);
        CHECK(age_service_call(core, &peer_svc, SDE_METHOD_MMIO_READ,
                               &mreq, sizeof(mreq), &mresp, &sz) == AGE_EPERM);
        sz = sizeof(mresp);
        CHECK(age_service_call(core, &peer_svc, SDE_METHOD_MMIO_WRITE,
                               &mreq, sizeof(mreq), &mresp, &sz) == AGE_EPERM);
        CHECK(sz == 0U && hw.write_calls == before);
        memset(&dreq, 0, sizeof(dreq));
        sz = sizeof(dresp);
        CHECK(age_service_call(core, &peer_svc, SDE_METHOD_DRAW_RECT,
                               &dreq, sizeof(dreq), &dresp, &sz) == AGE_EPERM);
        sz = 0;
        CHECK(age_service_call(core, &peer_svc, SDE_METHOD_CLEAR_RECT,
                               NULL, 0, NULL, &sz) == AGE_EPERM);
        memset(&breq, 0, sizeof(breq));
        sz = sizeof(bresp);
        CHECK(age_service_call(core, &peer_svc, SDE_METHOD_DRAW_BATCH,
                               &breq, sizeof(breq), &bresp, &sz) == AGE_EPERM);
        sz = sizeof(pr);
        CHECK(age_service_call(core, &peer_svc, SDE_METHOD_PROBE_HW,
                               NULL, 0, &pr, &sz) == AGE_EPERM);
        sreq.reset = 1U;
        sz = sizeof(sresp);
        CHECK(age_service_call(core, &peer_svc, SDE_METHOD_STATS,
                               &sreq, sizeof(sreq), &sresp, &sz) == AGE_EPERM);
        {
            struct sde_resume_resp rresp;
            size_t rsz = sizeof(rresp);
            CHECK(age_service_call(core, &peer_svc, SDE_METHOD_RESUME,
                                   NULL, 0, &rresp, &rsz) == AGE_EPERM);
        }

        /* Service must NOT be patchable (AGE_SERVICE_PATCHABLE removed) */
        memset(&pman, 0, sizeof(pman));
        pman.abi_version = AGE_XOX_ABI_VERSION;
        pman.struct_size = sizeof(pman);
        pman.identity.uuid.bytes[0] = 0xAAU;
        snprintf(pman.name, sizeof(pman.name), "sde.hijack");
        CHECK(age_patch_begin(core, peer_id, &pman, &ptx) == AGE_OK);
        memset(&pop, 0, sizeof(pop));
        pop.service_uuid = svc_uuid;
        pop.interface_major = age_version_major(SDE_RENDER_VERSION);
        pop.method_id = SDE_METHOD_MMIO_WRITE;
        pop.mode = AGE_PATCH_WRAP;
        pop.implementation = dummy_patch_fn;
        CHECK(age_patch_stage(&ptx, &pop) == AGE_EPERM);
        age_patch_abort(&ptx);
    }

    /* 15. Active overlay direct age_xox_loader_unload() (without prior CLEAR_RECT):
     *     Verifies Finding #1 (MMIO allowed during UNLOADING) + RMW CTL_FLUSH */
    hw_wr(&hw, ctl0_base + CTL_FLUSH, 1U << 0);
    CHECK(age_xox_loader_unload(loader, mod_id) == AGE_OK);
    CHECK(hw_rd(&hw, lm0_base + st10_off + LM_BLEND_FG_SRC_SEL_OFF) == LM_BLEND_FG_SRC_SEL_NONE);
    CHECK(hw_rd(&hw, dma5_base + SSPP_CLK_CTRL) == 0U);
    CHECK(hw_rd(&hw, ctl0_base + CTL_PIPE_ACTIVE) == (1U << 16));
    CHECK(hw_rd(&hw, ctl0_base + CTL_FETCH_PIPE_ACTIVE) == (1U << 16));
    CHECK((hw.last_flush_val & (1U << 0)) != 0U);

    CHECK(age_xox_loader_destroy(loader) == AGE_OK);
    age_core_destroy(core);
    puts("sde_render closed-loop harness: OK");
    return 0;
}
