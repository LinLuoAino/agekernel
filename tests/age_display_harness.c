#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "age/display.h"

#define CHECK(expression)                                                     \
    do {                                                                      \
        if (!(expression)) {                                                  \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,        \
                    __LINE__, #expression);                                  \
            return 1;                                                         \
        }                                                                     \
    } while (0)

#define HEAP_SIZE (512U * 1024U)
#define OWNER 7U
#define OWNER2 8U

static unsigned char fake_heap[HEAP_SIZE];
static size_t fake_heap_used;
static uint32_t fake_iova_next;
static uint32_t fake_alloc_calls;
static uint32_t fake_free_calls;
static uint32_t fake_map_calls;
static uint32_t fake_unmap_calls;
static int fake_map_fail;

static void fake_reset(void)
{
    memset(fake_heap, 0, sizeof(fake_heap));
    fake_heap_used = 0U;
    fake_iova_next = 0x80000000U;
    fake_alloc_calls = 0U;
    fake_free_calls = 0U;
    fake_map_calls = 0U;
    fake_unmap_calls = 0U;
    fake_map_fail = 0;
}

static age_status_t fake_alloc(void *context, size_t size, size_t alignment,
                                 void **address_out)
{
    size_t start;

    (void)context;
    if (!alignment)
        alignment = 1U;
    start = (fake_heap_used + alignment - 1U) & ~(alignment - 1U);
    if (start > sizeof(fake_heap) || size > sizeof(fake_heap) - start)
        return AGE_ENOMEM;
    *address_out = &fake_heap[start];
    fake_heap_used = start + size;
    ++fake_alloc_calls;
    return AGE_OK;
}

static void fake_free(void *context, void *address, size_t size)
{
    (void)context;
    (void)address;
    (void)size;
    ++fake_free_calls;
}

static age_status_t fake_map(void *context, void *address, size_t size,
                               uint32_t *iova_out)
{
    (void)context;
    (void)address;
    (void)size;
    ++fake_map_calls;
    if (fake_map_fail)
        return AGE_ENOMEM;
    *iova_out = fake_iova_next;
    fake_iova_next += 0x10000U;
    return AGE_OK;
}

static void fake_unmap(void *context, uint32_t iova, size_t size)
{
    (void)context;
    (void)iova;
    (void)size;
    ++fake_unmap_calls;
}

static struct age_display_buffer_ops fake_ops(void)
{
    struct age_display_buffer_ops ops;

    ops.context = NULL;
    ops.alloc = fake_alloc;
    ops.free = fake_free;
    ops.map = fake_map;
    ops.unmap = fake_unmap;
    return ops;
}

static int test_platform(void)
{
    const struct age_sde_platform *platform = age_sde_platform_sm8750();

    CHECK(platform != NULL);
    CHECK(age_sde_platform_validate(platform) == AGE_OK);
    CHECK(platform->mdp_phys == 0x0AE00000ULL);
    CHECK(platform->sde_off == 0x1000U);
    CHECK(platform->sde_len == 0x488U);
    CHECK(platform->mixer_linewidth == 2560U);
    CHECK(platform->max_blend_stages == 11U);
    CHECK(platform->ctl_count == 6U);
    CHECK(platform->mixer_count == 8U);
    CHECK(platform->sspp_count == 10U);
    CHECK(platform->intf_count == 4U);
    CHECK(platform->ctl[0].offset == 0x16000U);
    CHECK(platform->mixer[0].offset == 0x45000U &&
          platform->mixer[0].pair == 1U);
    CHECK(platform->sspp[0].offset == 0x5000U &&
          platform->sspp[0].type == AGE_SDE_SSPP_VIG);
    CHECK(platform->sspp[4].offset == 0x25000U &&
          platform->sspp[4].type == AGE_SDE_SSPP_DMA);
    CHECK(platform->intf[1].type == 1U);
    CHECK(platform->blend_op_off[10] == 0x220U);
    return 0;
}

static int test_mode(void)
{
    struct age_display_mode mode;

    CHECK(age_display_stride(1264U, AGE_DISPLAY_FORMAT_ARGB8888, 64U) ==
          5056U);
    CHECK(age_display_stride(1U, AGE_DISPLAY_FORMAT_ARGB8888, 64U) == 64U);
    CHECK(age_display_stride(0U, AGE_DISPLAY_FORMAT_ARGB8888, 64U) == 0U);
    CHECK(age_display_stride(10U, 2U, 64U) == 0U);
    CHECK(age_display_mode_init(&mode, 1264U, 2780U, 120U,
                                  AGE_DISPLAY_ROTATION_90,
                                  AGE_DISPLAY_FORMAT_ARGB8888) == AGE_OK);
    CHECK(mode.width == 1264U && mode.height == 2780U);
    CHECK(mode.stride == 5056U && mode.refresh_hz == 120U);
    CHECK(mode.rotation == AGE_DISPLAY_ROTATION_90);
    CHECK(age_display_mode_init(&mode, 0U, 2780U, 60U, 0U,
                                  AGE_DISPLAY_FORMAT_ARGB8888) == AGE_EINVAL);
    CHECK(age_display_mode_init(&mode, 1264U, 2780U, 0U, 0U,
                                  AGE_DISPLAY_FORMAT_ARGB8888) == AGE_EINVAL);
    CHECK(age_display_mode_init(&mode, 1264U, 2780U, 60U, 4U,
                                  AGE_DISPLAY_FORMAT_ARGB8888) == AGE_EINVAL);
    CHECK(age_display_mode_init(&mode, 1264U, 2780U, 60U, 0U, 2U) ==
          AGE_EINVAL);
    return 0;
}

#define MAX_FAKE_REGS 16U

struct fake_reg {
    uint64_t address;
    uint32_t value;
};

static struct fake_reg fake_regs[MAX_FAKE_REGS];
static uint32_t fake_reg_count;
static age_status_t fake_reg_status;

static void fake_regs_reset(void)
{
    memset(fake_regs, 0, sizeof(fake_regs));
    fake_reg_count = 0U;
    fake_reg_status = AGE_OK;
}

static void fake_reg_set(uint64_t address, uint32_t value)
{
    uint32_t index;

    for (index = 0U; index < fake_reg_count; ++index) {
        if (fake_regs[index].address == address) {
            fake_regs[index].value = value;
            return;
        }
    }
    if (fake_reg_count < MAX_FAKE_REGS) {
        fake_regs[fake_reg_count].address = address;
        fake_regs[fake_reg_count].value = value;
        ++fake_reg_count;
    }
}

static age_status_t fake_reg_read(void *context, uint64_t address,
                                    uint32_t *value_out)
{
    uint32_t index;

    (void)context;
    if (fake_reg_status != AGE_OK)
        return fake_reg_status;
    *value_out = 0U;
    for (index = 0U; index < fake_reg_count; ++index) {
        if (fake_regs[index].address == address) {
            *value_out = fake_regs[index].value;
            break;
        }
    }
    return AGE_OK;
}

static int test_probe(void)
{
    const struct age_sde_platform *platform = age_sde_platform_sm8750();
    struct age_sde_reg_ops regs;
    struct age_sde_probe_result result;

    regs.context = NULL;
    regs.read32 = fake_reg_read;
    fake_regs_reset();
    CHECK(age_sde_probe(platform, &regs, &result) == AGE_OK);
    CHECK(result.occupancy.ctl_mask == 0U);
    CHECK(result.occupancy.mixer_mask == 0U);
    CHECK(result.occupancy.sspp_mask == 0U);
    CHECK(result.active_lms == 0U && result.active_pipes == 0U);

    fake_reg_set(platform->mdp_phys + platform->ctl[0].offset + 0x130U, 1U);
    fake_reg_set(platform->mdp_phys + platform->ctl[0].offset + 0x12CU,
                 1U << 16);
    fake_reg_set(platform->mdp_phys + platform->mixer[0].offset + 0x04U +
                     platform->blend_op_off[1],
                 1U);
    CHECK(age_sde_probe(platform, &regs, &result) == AGE_OK);
    CHECK(result.occupancy.ctl_mask == 1U);
    CHECK(result.occupancy.mixer_mask == 1U);
    CHECK(result.occupancy.sspp_mask == 1U);
    CHECK(result.occupancy.stage_mask[0] == 1U << 1);
    CHECK(result.active_lms == 1U && result.active_pipes == (1U << 16));

    fake_reg_status = AGE_EPERM;
    CHECK(age_sde_probe(platform, &regs, &result) == AGE_EPERM);
    return 0;
}

static int test_planner(void)
{
    const struct age_sde_platform *platform = age_sde_platform_sm8750();
    struct age_sde_occupancy occupancy;
    struct age_sde_plan plan;

    memset(&occupancy, 0, sizeof(occupancy));
    CHECK(age_sde_plan_overlay(platform, &occupancy, 1264U, 720U, &plan) ==
          AGE_OK);
    CHECK(plan.mixer_count == 1U && plan.mixer[0] == 0U);
    CHECK(plan.stage[0] == 0U && plan.sspp[0] == 0U);
    CHECK(plan.ctl == 0U && plan.split_x == 1264U);
    CHECK(plan.width == 1264U && plan.height == 720U);
    CHECK(plan.flags == AGE_SDE_PLAN_USES_VIG);

    occupancy.mixer_mask = 1U;
    occupancy.ctl_mask = 1U;
    occupancy.stage_mask[0] = 1U;
    CHECK(age_sde_plan_overlay(platform, &occupancy, 1264U, 720U, &plan) ==
          AGE_OK);
    CHECK(plan.mixer_count == 1U && plan.mixer[0] == 1U);
    CHECK(plan.ctl == 1U && plan.stage[0] == 0U && plan.sspp[0] == 0U);

    memset(&occupancy, 0, sizeof(occupancy));
    CHECK(age_sde_plan_overlay(platform, &occupancy, 2780U, 1264U, &plan) ==
          AGE_OK);
    CHECK(plan.mixer_count == 2U && plan.mixer[0] == 0U &&
          plan.mixer[1] == 1U);
    CHECK(plan.split_x == 2560U);
    CHECK(plan.sspp[0] == 0U && plan.sspp[1] == 1U);
    CHECK(plan.stage[0] == 0U && plan.stage[1] == 0U);
    CHECK((plan.flags & AGE_SDE_PLAN_DUAL_MIXER) != 0U);

    occupancy.mixer_mask = 1U;
    CHECK(age_sde_plan_overlay(platform, &occupancy, 2780U, 1264U, &plan) ==
          AGE_OK);
    CHECK(plan.mixer[0] == 2U && plan.mixer[1] == 3U);
    CHECK(plan.sspp[0] == 0U && plan.sspp[1] == 1U);

    memset(&occupancy, 0, sizeof(occupancy));
    occupancy.sspp_mask = 0x0FU;
    CHECK(age_sde_plan_overlay(platform, &occupancy, 1264U, 720U, &plan) ==
          AGE_ENOSPC);

    memset(&occupancy, 0, sizeof(occupancy));
    CHECK(age_sde_plan_overlay(platform, &occupancy, 5121U, 720U, &plan) ==
          AGE_ENOSPC);
    CHECK(age_sde_plan_overlay(platform, &occupancy, 0U, 720U, &plan) ==
          AGE_EINVAL);
    occupancy.ctl_mask = 0x40U;
    CHECK(age_sde_plan_overlay(platform, &occupancy, 1264U, 720U, &plan) ==
          AGE_EINVAL);
    memset(&occupancy, 0, sizeof(occupancy));
    occupancy.stage_mask[0] = 1U << 11;
    CHECK(age_sde_plan_overlay(platform, &occupancy, 1264U, 720U, &plan) ==
          AGE_EINVAL);
    return 0;
}

static int test_pool(void)
{
    struct age_display_pool pool;
    struct age_display_buffer_ops ops = fake_ops();
    struct age_display_buffer_info info;
    age_object_handle_t first = 0U;
    age_object_handle_t second = 0U;
    age_object_handle_t handles[AGE_DISPLAY_MAX_BUFFERS];
    void *mapping = NULL;
    uint32_t iova = 0U;
    uint32_t stride = 0U;
    size_t size = 0U;
    uint32_t index;

    CHECK(age_display_pool_init(NULL, &ops) == AGE_EINVAL);
    ops.map = NULL;
    CHECK(age_display_pool_init(&pool, &ops) == AGE_EINVAL);
    fake_reset();
    ops = fake_ops();
    CHECK(age_display_pool_init(&pool, &ops) == AGE_OK);

    CHECK(age_display_pool_alloc(&pool, OWNER, 64U, 64U,
                                   AGE_DISPLAY_FORMAT_ARGB8888, &first,
                                   &mapping, &iova, &stride, &size) == AGE_OK);
    CHECK(first == AGE_DISPLAY_HANDLE_BASE);
    CHECK(mapping != NULL && iova == 0x80000000U);
    CHECK(stride == 256U && size == 64U * 256U);
    CHECK(fake_alloc_calls == 1U && fake_map_calls == 1U);
    CHECK(age_display_pool_query(&pool, OWNER, first, &info) == AGE_OK);
    CHECK(info.owner == OWNER && info.width == 64U && info.height == 64U);
    CHECK(info.stride == 256U && info.iova == 0x80000000U);
    CHECK(info.size == 64U * 256U && info.mapping == mapping);
    CHECK(age_display_pool_query(&pool, OWNER2, first, &info) == AGE_ESTALE);
    CHECK(age_display_pool_release(&pool, OWNER2, first) == AGE_ESTALE);
    CHECK(age_display_pool_release(&pool, OWNER, first) == AGE_OK);
    CHECK(fake_unmap_calls == 1U && fake_free_calls == 1U);
    CHECK(pool.frees == 1U);

    CHECK(age_display_pool_alloc(&pool, OWNER, 64U, 64U,
                                   AGE_DISPLAY_FORMAT_ARGB8888, &first,
                                   &mapping, &iova, &stride, &size) == AGE_OK);
    CHECK(age_display_pool_alloc(&pool, OWNER, 64U, 64U,
                                   AGE_DISPLAY_FORMAT_ARGB8888, &second,
                                   &mapping, &iova, &stride, &size) == AGE_OK);
    CHECK(age_display_pool_release_owner(&pool, OWNER) == AGE_OK);
    CHECK(pool.owner_releases == 2U && pool.frees == 3U);
    CHECK(fake_unmap_calls == 3U && fake_free_calls == 3U);

    fake_map_fail = 1;
    CHECK(age_display_pool_alloc(&pool, OWNER, 64U, 64U,
                                   AGE_DISPLAY_FORMAT_ARGB8888, &first,
                                   &mapping, &iova, &stride, &size) ==
          AGE_ENOMEM);
    CHECK(pool.map_failures == 1U && fake_free_calls == 4U);
    CHECK(age_display_pool_query(&pool, OWNER, first, &info) == AGE_ESTALE);
    fake_map_fail = 0;
    CHECK(age_display_pool_alloc(&pool, OWNER, 64U, 64U,
                                   AGE_DISPLAY_FORMAT_ARGB8888, &first,
                                   &mapping, &iova, &stride, &size) == AGE_OK);
    CHECK(age_display_pool_release(&pool, OWNER, first) == AGE_OK);

    for (index = 0U; index < AGE_DISPLAY_MAX_BUFFERS; ++index) {
        CHECK(age_display_pool_alloc(&pool, OWNER, 64U, 64U,
                                       AGE_DISPLAY_FORMAT_ARGB8888,
                                       &handles[index], &mapping, &iova,
                                       &stride, &size) == AGE_OK);
    }
    CHECK(age_display_pool_alloc(&pool, OWNER, 64U, 64U,
                                   AGE_DISPLAY_FORMAT_ARGB8888, &first,
                                   &mapping, &iova, &stride, &size) ==
          AGE_ENOSPC);
    CHECK(age_display_pool_release_owner(&pool, OWNER) == AGE_OK);
    CHECK(age_display_pool_alloc(&pool, OWNER, 0U, 64U,
                                   AGE_DISPLAY_FORMAT_ARGB8888, &first,
                                   &mapping, &iova, &stride, &size) ==
          AGE_EINVAL);
    CHECK(age_display_pool_alloc(&pool, OWNER, 64U, 64U, 2U, &first,
                                   &mapping, &iova, &stride, &size) ==
          AGE_EINVAL);
    return 0;
}

int main(void)
{
    CHECK(test_platform() == 0);
    CHECK(test_mode() == 0);
    CHECK(test_probe() == 0);
    CHECK(test_planner() == 0);
    CHECK(test_pool() == 0);
    printf("age display harness: OK\n");
    return 0;
}
