#ifndef AGE_ARM64_PT_H
#define AGE_ARM64_PT_H

#include "age/types.h"

typedef age_status_t (*age_phys_read_fn)(void *context,
                                             uint64_t physical,
                                             void *buffer,
                                             size_t size);

struct age_arm64_pt_config {
    uint8_t page_shift;
    uint8_t levels;
    uint8_t va_bits;
    uint8_t pa_bits;
};

struct age_arm64_translation {
    uint64_t physical;
    uint64_t page_size;
    uint64_t descriptor;
    uint32_t level;
    uint32_t access;
};

/*
 * Small descriptor cache used by batched reads.  Upper-level table entries
 * are reused across every segment in the batch, so scattered reads in the
 * same process do not repeat the L0/L1/L2 walks.  The cache is valid only
 * for one snapshot-scoped batch call; callers must not retain it.
 */
#define AGE_ARM64_PT_CACHE_SLOTS 64U
#define AGE_ARM64_PT_CACHE_WAYS 4U
#define AGE_ARM64_PT_CACHE_SETS \
    (AGE_ARM64_PT_CACHE_SLOTS / AGE_ARM64_PT_CACHE_WAYS)

struct age_arm64_pt_cache_entry {
    uint64_t table;
    uint64_t descriptor;
    uint32_t level;
    uint32_t index;
    uint8_t valid;
    uint8_t reserved[7];
};

struct age_arm64_pt_cache {
    struct age_arm64_pt_cache_entry entries[AGE_ARM64_PT_CACHE_SLOTS];
};

enum age_arm64_access_flag {
    AGE_ARM64_ACCESS_READ = 1U << 0,
    AGE_ARM64_ACCESS_WRITE = 1U << 1,
    AGE_ARM64_ACCESS_EXECUTE = 1U << 2,
    AGE_ARM64_ACCESS_USER = 1U << 3,
    AGE_ARM64_ACCESS_ACCESSED = 1U << 4,
};

age_status_t age_arm64_pt_validate_config(
    const struct age_arm64_pt_config *config);
bool age_arm64_pt_is_canonical(const struct age_arm64_pt_config *config,
                                 uint64_t virtual_address);
age_status_t age_arm64_pt_translate(
    const struct age_arm64_pt_config *config,
    age_phys_read_fn read,
    void *context,
    uint64_t root_physical,
    uint64_t virtual_address,
    struct age_arm64_translation *translation);
void age_arm64_pt_cache_init(struct age_arm64_pt_cache *cache);
age_status_t age_arm64_pt_translate_cached(
    const struct age_arm64_pt_config *config,
    age_phys_read_fn read,
    void *context,
    uint64_t root_physical,
    uint64_t virtual_address,
    struct age_arm64_pt_cache *cache,
    struct age_arm64_translation *translation);

#endif
