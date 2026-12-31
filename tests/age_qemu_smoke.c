#include "age/arm64_pt.h"
#include "age/trace.h"

#define DESC_VALID (1ULL << 0)
#define DESC_TABLE (1ULL << 1)
#define MEMORY_SIZE (64U * 1024U)

struct fake_memory {
    unsigned char bytes[MEMORY_SIZE];
    uint32_t reads;
    uint64_t epoch;
};

static struct fake_memory memory;
void *memcpy(void *destination, const void *source, size_t size)
{
    unsigned char *out = destination;
    const unsigned char *in = source;

    while (size--)
        *out++ = *in++;
    return destination;
}

void *memset(void *destination, int value, size_t size)
{
    unsigned char *out = destination;

    while (size--)
        *out++ = (unsigned char)value;
    return destination;
}

static struct age_arm64_pt_config pt_config = {12U, 4U, 48U, 48U};
static struct age_kernel_profile profile;

static void zero(void *address, unsigned long size)
{
    unsigned char *bytes = address;

    while (size--)
        *bytes++ = 0U;
}

static void copy(void *destination, const void *source, unsigned long size)
{
    unsigned char *out = destination;
    const unsigned char *in = source;

    while (size--)
        *out++ = *in++;
}

static age_status_t fake_read(void *context, uint64_t physical, void *buffer,
                                size_t size)
{
    struct fake_memory *fake = context;

    if (physical > MEMORY_SIZE || size > MEMORY_SIZE - physical)
        return AGE_ECORRUPT;
    copy(buffer, &fake->bytes[physical], size);
    ++fake->reads;
    return AGE_OK;
}

static uint64_t fake_epoch(void *context)
{
    return ((struct fake_memory *)context)->epoch;
}

static uint64_t *entry(uint64_t physical)
{
    return (uint64_t *)(void *)&memory.bytes[physical];
}

static void install(uint64_t va, uint64_t pa)
{
    uint32_t l0 = (uint32_t)((va >> 39) & 0x1ffU);
    uint32_t l1 = (uint32_t)((va >> 30) & 0x1ffU);
    uint32_t l2 = (uint32_t)((va >> 21) & 0x1ffU);
    uint32_t l3 = (uint32_t)((va >> 12) & 0x1ffU);

    *entry(0x1000U + l0 * 8U) = 0x2000U | DESC_VALID | DESC_TABLE;
    *entry(0x2000U + l1 * 8U) = 0x3000U | DESC_VALID | DESC_TABLE;
    *entry(0x3000U + l2 * 8U) = 0x4000U | DESC_VALID | DESC_TABLE;
    *entry(0x4000U + l3 * 8U) = pa | DESC_VALID | DESC_TABLE;
}

static void uart_putc(char character)
{
    volatile unsigned int *uart = (volatile unsigned int *)(void *)0x09000000UL;

    while (uart[6] & 0x20U) { }
    uart[0] = (unsigned int)(unsigned char)character;
}

static void sh_write0(const char *string)
{
    while (*string)
        uart_putc(*string++);
}

static void sh_exit(unsigned long code)
{
    unsigned long block[2];
    register unsigned long x0 __asm__("x0") = 0x20UL;
    register unsigned long *x1 __asm__("x1") = block;

    block[0] = 0x20026UL;
    block[1] = code;
    __asm__ volatile("hlt #0xf000" : "+r"(x0) : "r"(x1) : "memory");
    for (;;)
        __asm__ volatile("wfe");
}

static int check_cache(void)
{
    struct age_arm64_pt_cache cache;
    struct age_arm64_translation translation;
    uint64_t first = 0x0000001234567000ULL;
    uint64_t second = 0x0000001234568000ULL;
    uint32_t before;

    install(first, 0x9000U);
    install(second, 0xa000U);
    age_arm64_pt_cache_init(&cache);
    memory.reads = 0U;
    if (age_arm64_pt_translate_cached(&pt_config, fake_read, &memory,
                                        0x1000U, first, &cache,
                                        &translation) != AGE_OK ||
        translation.physical != 0x9000U || memory.reads != 4U)
        return 1;
    before = memory.reads;
    if (age_arm64_pt_translate_cached(&pt_config, fake_read, &memory,
                                        0x1000U, second, &cache,
                                        &translation) != AGE_OK ||
        translation.physical != 0xa000U ||
        memory.reads != before + 1U)
        return 2;
    return 0;
}

static int check_batch(void)
{
    struct age_trace_backend backend;
    struct age_trace_policy policy;
    struct age_trace_snapshot snapshot;
    struct age_trace trace;
    struct age_trace_read_range ranges[2];
    uint32_t completed = 0U;

    zero(&memory, sizeof(memory));
    memory.epoch = 1U;
    zero(&profile, sizeof(profile));
    profile.magic = AGE_KERNEL_PROFILE_MAGIC;
    profile.version = AGE_KERNEL_PROFILE_VERSION;
    profile.struct_size = sizeof(profile);
    profile.flags = AGE_KERNEL_PROFILE_HAS_KERNEL_ROOT |
                    AGE_KERNEL_PROFILE_HAS_INIT_TASK;
    profile.page_shift = 12U;
    profile.levels = 4U;
    profile.va_bits = 48U;
    profile.pa_bits = 48U;
    profile.kernel_root_pa = 0x1000U;
    profile.init_task_va = 0xffff000000001000ULL;
    profile.physical_start = 0U;
    profile.physical_end = MEMORY_SIZE;
    install(0x0000001234567000ULL, 0x9000U);
    copy(&memory.bytes[0x9678U], "QEMU!!", 6U);
    zero(&backend, sizeof(backend));
    backend.abi_version = AGE_TRACE_ABI_VERSION;
    backend.struct_size = sizeof(backend);
    backend.context = &memory;
    backend.read = fake_read;
    backend.live_epoch = fake_epoch;
    age_trace_default_policy(&policy);
    if (age_trace_init(&trace, &backend, &policy, &profile) != AGE_OK)
        return 1;
    if (age_trace_snapshot_begin(&trace, &snapshot) != AGE_OK)
        return 2;
    zero(ranges, sizeof(ranges));
    ranges[0].virtual_address = 0x0000001234567678ULL;
    ranges[0].buffer = &memory.bytes[0x100U];
    ranges[0].size = 6U;
    ranges[1].virtual_address = 0x0000001234569000ULL;
    ranges[1].buffer = &memory.bytes[0x110U];
    ranges[1].size = 4U;
    if (age_trace_read_virtual_batch(&trace, &snapshot, 0U, ranges, 2U,
                                       &completed) != AGE_ENOENT ||
        completed != 1U || ranges[0].status != AGE_OK ||
        ranges[0].completed != 6U || ranges[1].status != AGE_ENOENT ||
        memory.bytes[0x100U] != 'Q' || memory.bytes[0x105U] != '!' ||
        ranges[1].completed != 0U)
        return 3;
    if (age_trace_snapshot_end(&trace, &snapshot) != AGE_OK)
        return 4;
    return 0;
}

int main(void)
{
    int result;

    result = check_cache();
    if (result) {
        sh_write0("QEMU age smoke: cache FAIL\n");
        sh_exit(100U + (unsigned long)result);
    }
    result = check_batch();
    if (result) {
        sh_write0("QEMU age smoke: batch FAIL\n");
        sh_exit(200U + (unsigned long)result);
    }
    sh_write0("QEMU age smoke: OK\n");
    sh_exit(0U);
    return 0;
}
