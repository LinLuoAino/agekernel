#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "age/resident.h"
#include "age/mmu.h"

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,          \
                    __LINE__, #expr);                                         \
            return 1;                                                         \
        }                                                                     \
    } while (0)

static uint32_t g_mmu_map_calls = 0U;
static uint64_t g_mmu_last_addr = 0ULL;
static size_t g_mmu_last_size = 0U;
static age_status_t g_mmu_next_status = AGE_OK;

age_status_t age_mmu_map_device(uint64_t address, size_t size)
{
    g_mmu_map_calls++;
    g_mmu_last_addr = address;
    g_mmu_last_size = size;
    return g_mmu_next_status;
}

age_status_t age_mmu_map_ram_page(uint64_t physical, void **address_out)
{
    (void)physical; (void)address_out;
    return AGE_ENOTSUP;
}

age_status_t age_mmu_remap_ram_page(uint64_t physical, void **address_out)
{
    (void)physical; (void)address_out;
    return AGE_ENOTSUP;
}

bool age_mmu_phys_window_active(void) { return false; }

bool age_mmu_linear_window(uint64_t physical, size_t size, void **address_out)
{
    (void)physical; (void)size; (void)address_out;
    return false;
}

age_status_t age_mmu_unmap_ram_page(void) { return AGE_OK; }

void *age_resident_memory_alloc(struct age_resident *resident,
                                size_t size, size_t alignment)
{
    (void)resident; (void)size; (void)alignment;
    return NULL;
}

void age_resident_memory_free(struct age_resident *resident,
                              void *address, size_t size)
{
    (void)resident; (void)address; (void)size;
}

void age_trace_default_policy(struct age_trace_policy *policy)
{
    if (policy)
        memset(policy, 0, sizeof(*policy));
}

age_status_t age_trace_init(struct age_trace *trace,
                            const struct age_trace_backend *backend,
                            const struct age_trace_policy *policy,
                            const struct age_kernel_profile *profile)
{
    (void)trace; (void)backend; (void)policy; (void)profile;
    return AGE_ENOTSUP;
}

void age_api_default_config(struct age_api_config *config)
{
    if (config)
        memset(config, 0, sizeof(*config));
}

age_status_t age_api_create(struct age_trace *trace,
                            const struct age_model_allocator *allocator,
                            const struct age_api_config *config,
                            struct age_api **api_out)
{
    (void)trace; (void)allocator; (void)config; (void)api_out;
    return AGE_ENOTSUP;
}

age_status_t age_kernel_find_process(const struct age_kernel_profile *profile,
                                     age_phys_read_fn read_fn, void *context,
                                     uint32_t pid, uint64_t start_time,
                                     struct age_kernel_process *out)
{
    (void)profile; (void)read_fn; (void)context;
    (void)pid; (void)start_time; (void)out;
    return AGE_ENOTSUP;
}

int main(void)
{
    static struct age_resident res;
    uint32_t val = 0x12345678U;

    memset(&res, 0, sizeof(res));
    res.platform.gicd_base = 0x17A00000ULL;
    res.platform.gicd_size = 0x00010000ULL;
    res.platform.gicr_base = 0x17A60000ULL;
    res.platform.gicr_size = 0x00100000ULL;

#if (AGE_MMIO_ALLOW_SIZE == 0ULL)
    /* Default-deny build: all MMIO calls must be rejected with AGE_EPERM */
    CHECK(age_resident_mmio_map(&res, 0x0AE00000ULL, 0x1000U) == AGE_EPERM);
    CHECK(age_resident_mmio_read32(&res, 0x0AE00000ULL, &val) == AGE_EPERM);
    CHECK(age_resident_mmio_write32(&res, 0x0AE00000ULL, 0x55U) == AGE_EPERM);
    CHECK(g_mmu_map_calls == 0U);
    puts("age resident mmio default-deny harness: OK");
    return 0;
#else
    uint32_t i;
    /* Invalid arguments & integer/page-round overflow checks */
    CHECK(age_resident_mmio_map(NULL, AGE_MMIO_ALLOW_BASE, 0x1000U) == AGE_EINVAL);
    CHECK(age_resident_mmio_map(&res, AGE_MMIO_ALLOW_BASE, 0U) == AGE_EINVAL);
    CHECK(age_resident_mmio_map(&res, UINT64_MAX - 16ULL, 32U) == AGE_EINVAL);
    CHECK(age_resident_mmio_map(&res, UINT64_MAX - 16ULL, 8U) == AGE_EINVAL);
    CHECK(age_resident_mmio_read32(NULL, AGE_MMIO_ALLOW_BASE, &val) == AGE_EINVAL);
    CHECK(age_resident_mmio_read32(&res, AGE_MMIO_ALLOW_BASE, NULL) == AGE_EINVAL);
    CHECK(age_resident_mmio_read32(&res, AGE_MMIO_ALLOW_BASE + 2ULL, &val) == AGE_EINVAL);
    CHECK(age_resident_mmio_write32(NULL, AGE_MMIO_ALLOW_BASE, 1U) == AGE_EINVAL);
    CHECK(age_resident_mmio_write32(&res, AGE_MMIO_ALLOW_BASE + 2ULL, 1U) == AGE_EINVAL);

    /* Out-of-allowlist rejection */
    CHECK(age_resident_mmio_map(&res, AGE_MMIO_ALLOW_BASE - 0x1000ULL, 0x1000U) == AGE_EPERM);
    CHECK(age_resident_mmio_map(&res, AGE_MMIO_ALLOW_BASE + AGE_MMIO_ALLOW_SIZE, 0x1000U) == AGE_EPERM);
    CHECK(age_resident_mmio_map(&res, AGE_MMIO_ALLOW_BASE, AGE_MMIO_ALLOW_SIZE + 0x1000U) == AGE_EPERM);
    CHECK(age_resident_mmio_read32(&res, AGE_MMIO_ALLOW_BASE - 4ULL, &val) == AGE_EPERM);
    CHECK(age_resident_mmio_write32(&res, AGE_MMIO_ALLOW_BASE + AGE_MMIO_ALLOW_SIZE, 1U) == AGE_EPERM);

    /* Overlap rejection against GICD / GICR / kernel_profile */
    res.platform.gicd_base = AGE_MMIO_ALLOW_BASE + 0x2000ULL;
    res.platform.gicd_size = 0x1000ULL;
    CHECK(age_resident_mmio_map(&res, AGE_MMIO_ALLOW_BASE + 0x2000ULL, 0x1000U) == AGE_EPERM);
    res.platform.gicd_base = 0x17A00000ULL;

    res.platform.gicr_base = AGE_MMIO_ALLOW_BASE + 0x3000ULL;
    res.platform.gicr_size = 0x1000ULL;
    CHECK(age_resident_mmio_map(&res, AGE_MMIO_ALLOW_BASE + 0x3000ULL, 0x1000U) == AGE_EPERM);
    res.platform.gicr_base = 0x17A60000ULL;

    res.kernel_profile_loaded = true;
    res.kernel_profile.physical_start = AGE_MMIO_ALLOW_BASE + 0x4000ULL;
    res.kernel_profile.physical_end   = AGE_MMIO_ALLOW_BASE + 0x5000ULL;
    CHECK(age_resident_mmio_map(&res, AGE_MMIO_ALLOW_BASE + 0x4000ULL, 0x1000U) == AGE_EPERM);
    res.kernel_profile_loaded = false;

    /* Unmapped read/write inside allowlist returns AGE_ESTATE */
    CHECK(age_resident_mmio_read32(&res, AGE_MMIO_ALLOW_BASE, &val) == AGE_ESTATE);
    CHECK(age_resident_mmio_write32(&res, AGE_MMIO_ALLOW_BASE, 1U) == AGE_ESTATE);

    /* Failed age_mmu_map_device does not consume slot or mark region mapped */
    g_mmu_next_status = AGE_ENOMEM;
    CHECK(age_resident_mmio_map(&res, AGE_MMIO_ALLOW_BASE, 0x1000U) == AGE_ENOMEM);
    CHECK(age_resident_mmio_read32(&res, AGE_MMIO_ALLOW_BASE, &val) == AGE_ESTATE);
    g_mmu_next_status = AGE_OK;
    g_mmu_map_calls = 0U;

    /* Unaligned sub-page map rounds out to 4 KiB page and caches region */
    CHECK(age_resident_mmio_map(&res, AGE_MMIO_ALLOW_BASE + 0x10ULL, 0x20U) == AGE_OK);
    CHECK(g_mmu_map_calls == 1U);
    CHECK(g_mmu_last_addr == AGE_MMIO_ALLOW_BASE && g_mmu_last_size == 0x1000U);

    /* Duplicate / sub-range map reuses existing slot without calling age_mmu_map_device */
    CHECK(age_resident_mmio_map(&res, AGE_MMIO_ALLOW_BASE + 0x100ULL, 0x40U) == AGE_OK);
    CHECK(g_mmu_map_calls == 1U);

    /* Read/write inside mapped page succeeds; outside still returns AGE_ESTATE */
    CHECK(age_resident_mmio_read32(&res, AGE_MMIO_ALLOW_BASE + 0x100ULL, &val) == AGE_OK);
    CHECK(age_resident_mmio_write32(&res, AGE_MMIO_ALLOW_BASE + 0x100ULL, 0xAAU) == AGE_OK);
    CHECK(age_resident_mmio_read32(&res, AGE_MMIO_ALLOW_BASE + 0x1000ULL, &val) == AGE_ESTATE);

    /* Fill remaining 7 slots (total AGE_MMIO_MAX_REGIONS == 8); 9th distinct page fails AGE_ENOSPC */
    for (i = 1U; i < AGE_MMIO_MAX_REGIONS; ++i) {
        CHECK(age_resident_mmio_map(&res, AGE_MMIO_ALLOW_BASE + (uint64_t)i * 0x1000ULL,
                                    0x1000U) == AGE_OK);
    }
    CHECK(g_mmu_map_calls == AGE_MMIO_MAX_REGIONS);
    CHECK(age_resident_mmio_map(&res,
                                AGE_MMIO_ALLOW_BASE + (uint64_t)AGE_MMIO_MAX_REGIONS * 0x1000ULL,
                                0x1000U) == AGE_ENOSPC);

    puts("age resident mmio allowlist harness: OK");
    return 0;
#endif
}
