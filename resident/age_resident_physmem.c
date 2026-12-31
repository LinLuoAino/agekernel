#include "age/resident.h"
#include "age/mmu.h"

static void age_resident_phys_copy(void *destination,
                                     const void *source,
                                     size_t size)
{
    uint8_t *out = destination;
    const uint8_t *in = source;
    size_t index = 0;

    /* Copy 8 bytes at a time: the byte-wise version reaches only ~0.5 GiB/s on 1 MiB reads. */
    for (; index + 8U <= size; index += 8U) {
        uint64_t word;

        __builtin_memcpy(&word, in + index, sizeof(word));
        __builtin_memcpy(out + index, &word, sizeof(word));
    }
    for (; index < size; ++index)
        out[index] = in[index];
}

static void age_resident_phys_clean(const void *address, size_t size)
{
#if defined(__aarch64__)
    uintptr_t line;
    uintptr_t end;

    if (!size)
        return;
    line = (uintptr_t)address & ~((uintptr_t)63U);
    end = (uintptr_t)address + size;
    while (line < end) {
        __asm__ volatile("dc cvac, %0" : : "r"(line) : "memory");
        if (line > UINTPTR_MAX - 64U)
            break;
        line += 64U;
    }
    __asm__ volatile("dsb ish" : : : "memory");
#else
    (void)address;
    (void)size;
#endif
}

static void *age_resident_api_alloc(void *context, size_t size,
                                      size_t alignment)
{
    return age_resident_memory_alloc((struct age_resident *)context,
                                       size, alignment);
}

static void age_resident_api_free(void *context, void *address, size_t size)
{
    age_resident_memory_free((struct age_resident *)context, address,
                               size);
}

/* Physical access range without a kernel profile. RAM on this device is
 * non-contiguous: the low bank starts at 0x80000000, the main bank is around
 * 0x8c0000000 (observed max 0xaffdbf000 in /proc/iomem), so the window uses
 * the real top of RAM. Holes contain MMIO; verify an address is RAM before
 * writing. */
#define AGE_PHYS_DEFAULT_START 0x80000000ULL
#define AGE_PHYS_DEFAULT_END 0xC00000000ULL

static bool age_resident_phys_range(const struct age_resident *resident,
                                    uint64_t physical,
                                    size_t size,
                                    uint64_t *start_out,
                                    uint64_t *end_out)
{
    uint64_t start;
    uint64_t end;

    if (resident->kernel_profile_loaded) {
        start = resident->kernel_profile.physical_start;
        end = resident->kernel_profile.physical_end;
    } else {
        start = AGE_PHYS_DEFAULT_START;
        end = AGE_PHYS_DEFAULT_END;
    }
    if (physical < start || physical > end || size > end - physical)
        return false;
    if (start_out)
        *start_out = start;
    if (end_out)
        *end_out = end;
    return true;
}

age_status_t age_resident_phys_read(void *context,
                                        uint64_t physical,
                                        void *buffer,
                                        size_t size)
{
    struct age_resident *resident = context;
    uint8_t *destination = buffer;
    void *linear = NULL;

    if (!resident || (!buffer && size) || physical > UINT64_MAX - size ||
        !age_resident_phys_range(resident, physical, size, NULL, NULL))
        return AGE_EINVAL;
    /* On a linear pre-map hit, memcpy directly: no PTE update and no TLB invalidation. */
    if (age_mmu_linear_window(physical, size, &linear)) {
        age_resident_phys_copy(destination, linear, size);
        return AGE_OK;
    }
    while (size) {
        uint64_t page = physical & ~((uint64_t)AGE_PAGE_SIZE - 1U);
        size_t offset = (size_t)(physical - page);
        size_t chunk = AGE_PAGE_SIZE - offset;
        void *mapped;
        age_status_t status;

        if (chunk > size)
            chunk = size;
        /* For consecutive pages, map only the first page; subsequent pages just
         * rewrite the PTE and invalidate once. Unmap after the whole span to
         * avoid two full barriers per page. */
        status = age_mmu_phys_window_active()
            ? age_mmu_remap_ram_page(page, &mapped)
            : age_mmu_map_ram_page(page, &mapped);
        if (status != AGE_OK)
            return status;
        age_resident_phys_copy(destination,
                                  (const uint8_t *)mapped + offset,
                                  chunk);
        physical += chunk;
        destination += chunk;
        size -= chunk;
    }
    (void)age_mmu_unmap_ram_page();
    return AGE_OK;
}

age_status_t age_resident_phys_write(void *context,
                                         uint64_t physical,
                                         const void *buffer,
                                         size_t size)
{
    struct age_resident *resident = context;
    const uint8_t *source = buffer;
    void *linear = NULL;

    if (!resident || (!buffer && size) || physical > UINT64_MAX - size ||
        !age_resident_phys_range(resident, physical, size, NULL, NULL))
        return AGE_EINVAL;
    if (age_mmu_linear_window(physical, size, &linear)) {
        age_resident_phys_copy(linear, source, size);
        return AGE_OK;
    }
    while (size) {
        uint64_t page = physical & ~((uint64_t)AGE_PAGE_SIZE - 1U);
        size_t offset = (size_t)(physical - page);
        size_t chunk = AGE_PAGE_SIZE - offset;
        void *mapped;
        age_status_t status;

        if (chunk > size)
            chunk = size;
        status = age_mmu_map_ram_page(page, &mapped);
        if (status != AGE_OK)
            return status;
        age_resident_phys_copy((uint8_t *)mapped + offset, source, chunk);
        age_resident_phys_clean((uint8_t *)mapped + offset, chunk);
        status = age_mmu_unmap_ram_page();
        if (status != AGE_OK)
            return status;
        physical += chunk;
        source += chunk;
        size -= chunk;
    }
    return AGE_OK;
}

age_status_t age_resident_kernel_profile_install(
    struct age_resident *resident,
    const struct age_kernel_profile *profile)
{
    struct age_trace_backend backend;
    struct age_trace_policy policy;
    struct age_model_allocator allocator;
    struct age_api_config api_config;
    age_status_t status;

    if (!resident || !profile ||
        age_kernel_profile_validate(profile) != AGE_OK ||
        !profile->physical_end ||
        profile->physical_end <= profile->physical_start ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_KERNEL_ROOT) ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_INIT_TASK))
        return AGE_EINVAL;
    if (resident->kernel_profile_loaded) {
        const uint8_t *current = (const uint8_t *)&resident->kernel_profile;
        const uint8_t *candidate = (const uint8_t *)profile;
        size_t compare_size = profile->struct_size;
        size_t index;

        if (compare_size > sizeof(*profile))
            compare_size = sizeof(*profile);
        for (index = 0; index < compare_size; ++index) {
            if (current[index] != candidate[index])
                return AGE_EBUSY;
        }
        for (; index < sizeof(*profile); ++index) {
            if (current[index])
                return AGE_EBUSY;
        }
        return AGE_OK;
    }
    age_resident_phys_copy(&backend,
                             &(struct age_trace_backend){0},
                             sizeof(backend));
    backend.abi_version = AGE_TRACE_ABI_VERSION;
    backend.struct_size = sizeof(backend);
    backend.context = resident;
    backend.read = age_resident_phys_read;
    backend.write = age_resident_phys_write;
    backend.live_epoch = NULL;
    age_trace_default_policy(&policy);
    policy.flags |= AGE_TRACE_ALLOW_PHYS_WRITE;
    /* The resident validates addresses against the RAM window itself: when no
     * profile is installed, do not disable physical read/write because
     * age_mmu_map_ram_page does not need a profile. */
    policy.flags &= ~(AGE_TRACE_REQUIRE_PROFILE |
                      AGE_TRACE_REQUIRE_PHYS_RANGE);
    status = age_trace_init(&resident->trace, &backend, &policy, profile);
    if (status != AGE_OK)
        return status;
    allocator.context = resident;
    allocator.alloc = age_resident_api_alloc;
    allocator.free = age_resident_api_free;
    age_api_default_config(&api_config);
    status = age_api_create(&resident->trace, &allocator, &api_config,
                              &resident->api);
    if (status != AGE_OK)
        return status;
    resident->kernel_profile = resident->trace.profile;
    resident->kernel_profile_loaded = true;
    resident->trace_initialized = true;
    return AGE_OK;
}

age_status_t age_resident_process_root(struct age_resident *resident,
                                           uint32_t pid,
                                           uint64_t process_start_time,
                                           uint64_t *root_physical_out)
{
    struct age_kernel_process process;
    age_status_t status;

    if (!resident || !resident->kernel_profile_loaded ||
        !root_physical_out)
        return AGE_ESTATE;
    status = age_kernel_find_process(
        &resident->kernel_profile, age_resident_phys_read, resident, pid,
        process_start_time, &process);
    if (status != AGE_OK)
        return status;
    *root_physical_out = process.pgd_pa;
    return AGE_OK;
}

static bool age_resident_ranges_overlap(uint64_t a_start,
                                        uint64_t a_size,
                                        uint64_t b_start,
                                        uint64_t b_size)
{
    uint64_t a_end;
    uint64_t b_end;

    if (!a_size || !b_size)
        return false;
    if (a_start > UINT64_MAX - a_size || b_start > UINT64_MAX - b_size)
        return true;
    a_end = a_start + a_size;
    b_end = b_start + b_size;
    return a_start < b_end && b_start < a_end;
}

static bool age_resident_mmio_allowed(const struct age_resident *resident,
                                      uint64_t physical,
                                      size_t size)
{
    uint64_t allow_base = (uint64_t)AGE_MMIO_ALLOW_BASE;
    uint64_t allow_size = (uint64_t)AGE_MMIO_ALLOW_SIZE;
    uint64_t allow_end;
    uint64_t end;

    if (!resident || !size || physical > UINT64_MAX - size)
        return false;
    if (!allow_size || allow_base > UINT64_MAX - allow_size)
        return false;
    allow_end = allow_base + allow_size;
    end = physical + size;
    if (physical < allow_base || end > allow_end)
        return false;
    if (age_resident_ranges_overlap(physical, size,
                                    resident->platform.gicd_base,
                                    resident->platform.gicd_size) ||
        age_resident_ranges_overlap(physical, size,
                                    resident->platform.gicr_base,
                                    resident->platform.gicr_size) ||
        age_resident_ranges_overlap(physical, size,
                                    (uint64_t)AGE_LOAD_ADDR,
                                    (uint64_t)AGE_STAGE_SIZE) ||
        age_resident_ranges_overlap(physical, size,
                                    (uint64_t)AGE_MODULE_HEAP_ADDR,
                                    (uint64_t)AGE_MODULE_HEAP_SIZE) ||
        age_resident_ranges_overlap(physical, size,
                                    (uint64_t)AGE_PHYS_WINDOW_ADDR,
                                    (uint64_t)AGE_PHYS_WINDOW_SIZE) ||
        age_resident_ranges_overlap(physical, size,
                                    (uint64_t)AGE_LINEAR_PHYS_BASE,
                                    (uint64_t)AGE_LINEAR_PHYS_SIZE))
        return false;
    if (resident->kernel_profile_loaded &&
        resident->kernel_profile.physical_end >
            resident->kernel_profile.physical_start &&
        age_resident_ranges_overlap(
            physical, size,
            resident->kernel_profile.physical_start,
            resident->kernel_profile.physical_end -
                resident->kernel_profile.physical_start))
        return false;
    return true;
}

static bool age_resident_mmio_is_mapped(const struct age_resident *resident,
                                        uint64_t physical,
                                        size_t size)
{
    uint32_t index;

    if (!resident || !size || physical > UINT64_MAX - size)
        return false;
    for (index = 0; index < AGE_MMIO_MAX_REGIONS; ++index) {
        const struct age_resident_mmio_region *region =
            &resident->mmio_regions[index];

        if (!region->active || physical < region->base)
            continue;
        if (size <= region->size &&
            physical - region->base <= region->size - size)
            return true;
    }
    return false;
}

age_status_t age_resident_mmio_map(void *context,
                                   uint64_t physical,
                                   size_t size)
{
    struct age_resident *resident = context;
    struct age_resident_mmio_region *free_slot = NULL;
    uint64_t page_start;
    uint64_t raw_end;
    uint64_t page_end;
    uint64_t page_span_u64;
    size_t page_span;
    uint32_t index;
    age_status_t status;

    if (!resident || !size || physical > UINT64_MAX - size)
        return AGE_EINVAL;
    page_start = physical & ~((uint64_t)AGE_PAGE_SIZE - 1U);
    raw_end = physical + size;
    if (raw_end > UINT64_MAX - (AGE_PAGE_SIZE - 1U))
        return AGE_EINVAL;
    page_end = (raw_end + AGE_PAGE_SIZE - 1U) &
               ~((uint64_t)AGE_PAGE_SIZE - 1U);
    if (page_end <= page_start)
        return AGE_EINVAL;
    page_span_u64 = page_end - page_start;
    if (page_span_u64 > SIZE_MAX)
        return AGE_EINVAL;
    page_span = (size_t)page_span_u64;
    if (!age_resident_mmio_allowed(resident, page_start, page_span))
        return AGE_EPERM;
    if (age_resident_mmio_is_mapped(resident, page_start, page_span))
        return AGE_OK;
    for (index = 0; index < AGE_MMIO_MAX_REGIONS; ++index) {
        if (!resident->mmio_regions[index].active) {
            free_slot = &resident->mmio_regions[index];
            break;
        }
    }
    if (!free_slot)
        return AGE_ENOSPC;
    status = age_mmu_map_device(page_start, page_span);
    if (status != AGE_OK)
        return status;
    free_slot->base = page_start;
    free_slot->size = page_span;
    free_slot->active = true;
    return AGE_OK;
}

age_status_t age_resident_mmio_read32(void *context,
                                      uint64_t physical,
                                      uint32_t *value_out)
{
    struct age_resident *resident = context;

    if (!resident || !value_out || (physical & 3ULL))
        return AGE_EINVAL;
    if (!age_resident_mmio_allowed(resident, physical, sizeof(uint32_t)))
        return AGE_EPERM;
    if (!age_resident_mmio_is_mapped(resident, physical, sizeof(uint32_t)))
        return AGE_ESTATE;
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" : : : "memory");
    *value_out = *(const volatile uint32_t *)(uintptr_t)physical;
    __asm__ volatile("dsb ld" : : : "memory");
#else
    *value_out = 0;
#endif
    return AGE_OK;
}

age_status_t age_resident_mmio_write32(void *context,
                                       uint64_t physical,
                                       uint32_t value)
{
    struct age_resident *resident = context;

    if (!resident || (physical & 3ULL))
        return AGE_EINVAL;
    if (!age_resident_mmio_allowed(resident, physical, sizeof(uint32_t)))
        return AGE_EPERM;
    if (!age_resident_mmio_is_mapped(resident, physical, sizeof(uint32_t)))
        return AGE_ESTATE;
#if defined(__aarch64__)
    __asm__ volatile("dsb st" : : : "memory");
    *(volatile uint32_t *)(uintptr_t)physical = value;
    __asm__ volatile("dsb sy" : : : "memory");
#else
    (void)value;
#endif
    return AGE_OK;
}
