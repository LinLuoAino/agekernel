#include <stdio.h>
#include <string.h>

#include "age/resident.h"

#define CHECK(expression)                                                     \
    do {                                                                      \
        if (!(expression)) {                                                  \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,        \
                    __LINE__, #expression);                                  \
            return 1;                                                         \
        }                                                                     \
    } while (0)

#define FAKE_SIZE 16384U
#define PAGE_OFFSET 0xffff000000000000ULL
#define OWNER 42U

static unsigned char fake_memory[FAKE_SIZE];
static unsigned char fake_arena[64U * 1024U];
static size_t fake_arena_used;

void *age_arena_alloc(struct age_arena *arena, size_t size, size_t alignment)
{
    void *result;

    (void)arena;
    if (!alignment)
        alignment = 1U;
    if (fake_arena_used > sizeof(fake_arena) ||
        size > sizeof(fake_arena) - fake_arena_used)
        return NULL;
    result = &fake_arena[fake_arena_used];
    fake_arena_used += size;
    return result;
}

age_status_t age_arena_free(struct age_arena *arena, void *address)
{
    (void)arena; (void)address;
    return AGE_OK;
}

struct age_resident_execution *volatile age_resident_current_execution;

uint64_t age_resident_now(struct age_resident *resident)
{
    (void)resident;
    return 1000U;
}

age_status_t age_resident_phys_read(void *context, uint64_t physical,
                                      void *buffer, size_t size)
{
    (void)context;
    if (physical > FAKE_SIZE || size > FAKE_SIZE - physical)
        return AGE_ECORRUPT;
    memcpy(buffer, &fake_memory[physical], size);
    return AGE_OK;
}

age_status_t age_resident_phys_write(void *context, uint64_t physical,
                                       const void *buffer, size_t size)
{
    (void)context;
    if (physical > FAKE_SIZE || size > FAKE_SIZE - physical)
        return AGE_ECORRUPT;
    memcpy(&fake_memory[physical], buffer, size);
    return AGE_OK;
}

age_status_t age_trace_phys_read(const struct age_trace *trace,
                                   const struct age_trace_snapshot *snapshot,
                                   uint64_t physical, void *buffer,
                                   size_t size)
{
    (void)trace; (void)snapshot;
    return age_resident_phys_read(NULL, physical, buffer, size);
}

age_status_t age_trace_phys_write(const struct age_trace *trace,
                                    const struct age_trace_snapshot *snapshot,
                                    uint64_t physical, const void *buffer,
                                    size_t size)
{
    (void)trace; (void)snapshot;
    return age_resident_phys_write(NULL, physical, buffer, size);
}

age_status_t age_kernel_profile_va_to_pa(const struct age_kernel_profile *profile,
                                           uint64_t virtual_address,
                                           uint64_t *physical_out)
{
    if (!profile || !physical_out ||
        !(profile->flags & AGE_KERNEL_PROFILE_HAS_PAGE_OFFSET) ||
        virtual_address < profile->page_offset)
        return AGE_EINVAL;
    *physical_out = virtual_address - profile->page_offset;
    return AGE_OK;
}

static void profile_init(struct age_kernel_profile *profile)
{
    memset(profile, 0, sizeof(*profile));
    profile->magic = AGE_KERNEL_PROFILE_MAGIC;
    profile->version = AGE_KERNEL_PROFILE_VERSION;
    profile->struct_size = sizeof(*profile);
    profile->flags = AGE_KERNEL_PROFILE_HAS_KERNEL_ROOT |
                     AGE_KERNEL_PROFILE_HAS_INIT_TASK |
                     AGE_KERNEL_PROFILE_HAS_PAGE_OFFSET;
    profile->page_shift = 12U;
    profile->levels = 4U;
    profile->va_bits = 48U;
    profile->pa_bits = 48U;
    profile->kernel_root_pa = 0x1000U;
    profile->init_task_va = PAGE_OFFSET + 0x1000U;
    profile->page_offset = PAGE_OFFSET;
    profile->physical_start = 0U;
    profile->physical_end = FAKE_SIZE;
}

static void write_pointer(uint64_t physical, uint64_t value)
{
    memcpy(&fake_memory[physical], &value, sizeof(value));
}

static uint64_t read_pointer(uint64_t physical)
{
    uint64_t value = 0U;
    memcpy(&value, &fake_memory[physical], sizeof(value));
    return value;
}

int main(void)
{
    struct age_resident resident;
    struct age_kernel_profile profile;
    struct age_ext_hook_install_request request;
    struct age_ext_hook_status status;
    struct age_ext_hook_event events[4];
    age_object_handle_t handle;
    uint32_t count = 0U;

    memset(fake_memory, 0, sizeof(fake_memory));
    memset(&resident, 0, sizeof(resident));
    profile_init(&profile);
    resident.kernel_profile = profile;
    resident.kernel_profile_loaded = true;
    write_pointer(0x2000U, 0x1111111111111111ULL);
    age_resident_ext_init();

    memset(&request, 0, sizeof(request));
    request.abi_version = AGE_EXT_INTERFACE_VERSION;
    request.struct_size = sizeof(request);
    request.scope = AGE_EXT_HOOK_LINUX_KERNEL;
    request.flags = AGE_EXT_HOOK_FUNCTION_POINTER;
    request.target = PAGE_OFFSET + 0x2000U;
    request.replacement = 0x2222222222222222ULL;
    CHECK(age_resident_ext_hook_install(&resident, OWNER, &request,
                                          &handle) == AGE_OK);
    CHECK(read_pointer(0x2000U) == 0x2222222222222222ULL);
    CHECK(age_resident_ext_hook_verify(&resident, OWNER, handle, &status) ==
          AGE_OK);
    CHECK(status.state == AGE_EXT_HOOK_STATE_ARMED);
    CHECK(status.error_count == 0U);
    CHECK(status.target == request.target);
    CHECK(status.original == 0x1111111111111111ULL);
    CHECK(status.replacement == request.replacement);
    CHECK(age_resident_ext_hook_event_poll(&resident, OWNER, handle, events,
                                             4U, &count) == AGE_OK);
    CHECK(count == 1U && events[0].type == AGE_EXT_HOOK_EVENT_INSTALLED);
    CHECK(age_resident_ext_hook_remove(&resident, OWNER, handle, 1U) == AGE_OK);
    CHECK(read_pointer(0x2000U) == 0x1111111111111111ULL);

    /* Verify detects a third-party overwrite. */
    CHECK(age_resident_ext_hook_install(&resident, OWNER, &request,
                                          &handle) == AGE_OK);
    write_pointer(0x2000U, 0x3333333333333333ULL);
    CHECK(age_resident_ext_hook_verify(&resident, OWNER, handle, &status) ==
          AGE_OK);
    CHECK(status.state == AGE_EXT_HOOK_STATE_MISMATCH);
    CHECK(status.error_count == 1U && status.mismatches == 1U);
    /* Removal refuses to clobber the unexpected value. */
    CHECK(age_resident_ext_hook_remove(&resident, OWNER, handle, 1U) ==
          AGE_ESTALE);
    CHECK(read_pointer(0x2000U) == 0x3333333333333333ULL);

    /* Owner release restores only matching armed hooks. */
    write_pointer(0x2000U, 0x1111111111111111ULL);
    age_resident_ext_init();
    CHECK(age_resident_ext_hook_install(&resident, OWNER, &request,
                                          &handle) == AGE_OK);
    CHECK(read_pointer(0x2000U) == 0x2222222222222222ULL);
    age_resident_ext_release_owner(&resident, OWNER);
    CHECK(read_pointer(0x2000U) == 0x1111111111111111ULL);

    /* Display methods currently expose the software arena surface. */
    memset(&resident, 0, sizeof(resident));
    resident.arena.size = sizeof(fake_arena);
    resident.kernel_profile = profile;
    resident.kernel_profile_loaded = true;
    fake_arena_used = 0U;
    age_resident_ext_init();
    {
        struct age_ext_display_info display_info;
        struct age_ext_rect damage = {0, 0, 64, 64};
        age_object_handle_t surface = 0U;
        void *mapping = NULL;
        size_t surface_size = 0U;

        CHECK(age_resident_ext_display_info(&resident, &display_info) ==
              AGE_OK);
        CHECK(display_info.width == 1280U && display_info.height == 720U);
        CHECK(display_info.format == AGE_EXT_FORMAT_ARGB8888);
        CHECK(age_resident_ext_surface_create(
                  &resident, OWNER, 64U, 64U, AGE_EXT_FORMAT_ARGB8888,
                  &surface, &mapping, &surface_size) == AGE_OK);
        CHECK(surface && mapping && surface_size >= 64U * 64U * 4U);
        CHECK(age_resident_ext_surface_commit(&resident, OWNER, surface,
                                               &damage, 1U) == AGE_OK);
        CHECK(age_resident_ext_surface_commit(&resident, OWNER + 1U, surface,
                                               &damage, 1U) == AGE_ESTALE);
        CHECK(age_resident_ext_surface_hide(&resident, OWNER, surface) ==
              AGE_OK);
        CHECK(age_resident_ext_surface_commit(&resident, OWNER, surface,
                                               &damage, 1U) == AGE_ESTATE);
    }

    /* Text hooks are explicitly unsupported. */
    request.flags = AGE_EXT_HOOK_TEXT_ENTRY;
    CHECK(age_resident_ext_hook_install(&resident, OWNER, &request,
                                          &handle) == AGE_ENOTSUP);
    memset(&request, 0, sizeof(request));
    request.abi_version = AGE_EXT_INTERFACE_VERSION;
    request.struct_size = sizeof(request);
    request.scope = AGE_EXT_HOOK_LINUX_KERNEL;
    request.flags = AGE_EXT_HOOK_VERIFY_ONLY;
    request.target = PAGE_OFFSET + 0x2000U;
    CHECK(age_resident_ext_hook_install(&resident, OWNER, &request,
                                          &handle) == AGE_OK);
    CHECK(read_pointer(0x2000U) == 0x1111111111111111ULL);
    CHECK(age_resident_ext_hook_verify(&resident, OWNER, handle, &status) ==
          AGE_OK);
    CHECK(status.state == AGE_EXT_HOOK_STATE_ARMED);
    CHECK(age_resident_ext_hook_remove(&resident, OWNER, handle, 1U) == AGE_OK);
    printf("age ext hook harness: OK\n");
    return 0;
}
