#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "age/core.h"
#include "age/interfaces.h"
#include "age/xox_image.h"
#include "age/xox_loader.h"

#define TEST_MMIO_ALLOW_BASE 0x0AE00000ULL
#define TEST_MMIO_ALLOW_SIZE 0x00094000ULL
#define TEST_MMIO_TEST_OFF   0x00001000ULL

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,          \
                    __LINE__, #expr);                                         \
            return 1;                                                         \
        }                                                                     \
    } while (0)

struct mmio_sim {
    uint64_t clock_ns;
    bool mmio_mapped;
    uint64_t mapped_base;
    size_t mapped_size;
    uint32_t reg_value;
    bool test_unprivileged;
    bool test_unsupported_host;
    age_status_t last_probe_status;
    age_status_t stop_call_status;
};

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
    struct mmio_sim *sim = context;

    sim->clock_ns += 100;
    return sim->clock_ns;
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

static age_status_t sim_mmio_map(void *context, uint64_t physical,
                                 size_t size)
{
    struct mmio_sim *sim = context;

    if (!sim || !size || physical > UINT64_MAX - size)
        return AGE_EINVAL;
    if (physical < TEST_MMIO_ALLOW_BASE ||
        physical + size > TEST_MMIO_ALLOW_BASE + TEST_MMIO_ALLOW_SIZE)
        return AGE_EPERM;
    sim->mmio_mapped = true;
    sim->mapped_base = physical;
    sim->mapped_size = size;
    return AGE_OK;
}

static age_status_t sim_mmio_read32(void *context, uint64_t physical,
                                    uint32_t *value_out)
{
    struct mmio_sim *sim = context;

    if (!sim || !value_out || (physical & 3ULL))
        return AGE_EINVAL;
    if (physical < TEST_MMIO_ALLOW_BASE ||
        physical + 4ULL > TEST_MMIO_ALLOW_BASE + TEST_MMIO_ALLOW_SIZE)
        return AGE_EPERM;
    if (!sim->mmio_mapped || physical < sim->mapped_base ||
        physical + 4ULL > sim->mapped_base + sim->mapped_size)
        return AGE_ESTATE;
    *value_out = sim->reg_value;
    return AGE_OK;
}

static age_status_t sim_mmio_write32(void *context, uint64_t physical,
                                     uint32_t value)
{
    struct mmio_sim *sim = context;

    if (!sim || (physical & 3ULL))
        return AGE_EINVAL;
    if (physical < TEST_MMIO_ALLOW_BASE ||
        physical + 4ULL > TEST_MMIO_ALLOW_BASE + TEST_MMIO_ALLOW_SIZE)
        return AGE_EPERM;
    if (!sim->mmio_mapped || physical < sim->mapped_base ||
        physical + 4ULL > sim->mapped_base + sim->mapped_size)
        return AGE_ESTATE;
    sim->reg_value = value;
    return AGE_OK;
}

static age_status_t sim_exec_map(void *context,
                                 const struct age_xox_image_view *image,
                                 struct age_xox_mapping *mapping_out)
{
    (void)image;
    mapping_out->handle = context;
    return AGE_OK;
}

static age_status_t sim_exec_link(void *context,
                                  struct age_xox_mapping *mapping,
                                  const struct age_xox_image_view *image,
                                  const struct age_xox_runtime *runtime,
                                  age_module_id_t module_id)
{
    (void)context;
    (void)mapping;
    (void)image;
    (void)runtime;
    (void)module_id;
    return AGE_OK;
}

static void sim_exec_unmap(void *context, struct age_xox_mapping *mapping)
{
    (void)context;
    mapping->handle = NULL;
}

static age_status_t sim_exec_invoke(void *context,
                                    const struct age_xox_mapping *mapping,
                                    const struct age_xox_runtime *runtime,
                                    age_module_id_t module_id,
                                    uint32_t event,
                                    const void *data,
                                    size_t data_size)
{
    struct mmio_sim *sim = context;
    const struct age_uuid mmio_uuid = AGE_MMIO_INTERFACE_UUID_INIT;
    const struct age_mmio_ops_v1 *mmio = NULL;
    const void *iface = NULL;
    uint32_t val = 0;
    age_status_t st;

    (void)mapping;
    (void)data;
    (void)data_size;
    if (!runtime || !runtime->query_interface || !module_id)
        return AGE_EINVAL;

    if (event == AGE_XOX_PROBE) {
        st = runtime->query_interface(runtime->context, &mmio_uuid,
                                      age_version(2, 0), &iface);
        if (st != AGE_EVERSION)
            return AGE_ESTATE;
        st = runtime->query_interface(runtime->context, &mmio_uuid,
                                      AGE_MMIO_INTERFACE_VERSION, &iface);
        if (st != AGE_OK || !iface)
            return AGE_ESTATE;
        mmio = iface;
        if (mmio->abi_version != AGE_MMIO_INTERFACE_VERSION ||
            mmio->struct_size != sizeof(*mmio) || !mmio->mmio_map ||
            !mmio->mmio_read32 || !mmio->mmio_write32)
            return AGE_ESTATE;

        if (sim->test_unprivileged) {
            if (mmio->mmio_map(runtime->context, TEST_MMIO_ALLOW_BASE,
                               TEST_MMIO_ALLOW_SIZE) != AGE_EPERM)
                return AGE_ESTATE;
            if (mmio->mmio_read32(runtime->context,
                                  TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF,
                                  &val) != AGE_EPERM)
                return AGE_ESTATE;
            if (mmio->mmio_write32(runtime->context,
                                   TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF,
                                   0x12345678U) != AGE_EPERM)
                return AGE_ESTATE;
            sim->last_probe_status = AGE_EPERM;
            return AGE_OK;
        }

        if (sim->test_unsupported_host) {
            if (mmio->mmio_map(runtime->context, TEST_MMIO_ALLOW_BASE,
                               TEST_MMIO_ALLOW_SIZE) != AGE_ENOTSUP)
                return AGE_ESTATE;
            if (mmio->mmio_read32(runtime->context,
                                  TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF,
                                  &val) != AGE_ENOTSUP)
                return AGE_ESTATE;
            if (mmio->mmio_write32(runtime->context,
                                   TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF,
                                   0x12345678U) != AGE_ENOTSUP)
                return AGE_ESTATE;
            sim->last_probe_status = AGE_ENOTSUP;
            return AGE_OK;
        }

        /* Parameter & boundary guards before mapping */
        if (mmio->mmio_map(runtime->context, TEST_MMIO_ALLOW_BASE, 0U) !=
            AGE_EINVAL)
            return AGE_ESTATE;
        if (mmio->mmio_map(runtime->context, 0x16000000ULL, 0x10000U) !=
            AGE_EPERM)
            return AGE_ESTATE;
        if (mmio->mmio_read32(runtime->context,
                              TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF,
                              NULL) != AGE_EINVAL)
            return AGE_ESTATE;
        if (mmio->mmio_read32(runtime->context,
                              TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF + 2ULL,
                              &val) != AGE_EINVAL)
            return AGE_ESTATE;
        if (mmio->mmio_write32(runtime->context,
                               TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF + 1ULL,
                               1U) != AGE_EINVAL)
            return AGE_ESTATE;
        if (mmio->mmio_read32(runtime->context,
                              TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF,
                              &val) != AGE_ESTATE)
            return AGE_ESTATE;

        /* Valid map + guarded read/write round-trip */
        if (mmio->mmio_map(runtime->context, TEST_MMIO_ALLOW_BASE,
                           TEST_MMIO_ALLOW_SIZE) != AGE_OK)
            return AGE_ESTATE;
        if (mmio->mmio_write32(runtime->context,
                               TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF,
                               0x53444501U) != AGE_OK)
            return AGE_ESTATE;
        if (mmio->mmio_read32(runtime->context,
                              TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF,
                              &val) != AGE_OK ||
            val != 0x53444501U)
            return AGE_ESTATE;
        /* Out-of-bounds read/write after mapping must still fail */
        if (mmio->mmio_read32(runtime->context,
                              TEST_MMIO_ALLOW_BASE + TEST_MMIO_ALLOW_SIZE,
                              &val) != AGE_EPERM)
            return AGE_ESTATE;
        sim->last_probe_status = AGE_OK;
        return AGE_OK;
    }

    if (event == AGE_XOX_STOP) {
        st = runtime->query_interface(runtime->context, &mmio_uuid,
                                      AGE_MMIO_INTERFACE_VERSION, &iface);
        if (st == AGE_OK && iface) {
            age_status_t map_st;
            age_status_t wr_st;
            age_status_t rd_st;

            mmio = iface;
            /* New mappings are forbidden during STOP, while R/W teardown on
             * already-mapped regions must succeed for clean hardware restore. */
            map_st = mmio->mmio_map(runtime->context, TEST_MMIO_ALLOW_BASE,
                                    TEST_MMIO_ALLOW_SIZE);
            wr_st = mmio->mmio_write32(runtime->context,
                                       TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF,
                                       0x53444500U);
            rd_st = mmio->mmio_read32(runtime->context,
                                      TEST_MMIO_ALLOW_BASE + TEST_MMIO_TEST_OFF,
                                      &val);
            sim->stop_call_status = (map_st == AGE_ESTATE && wr_st == AGE_OK &&
                                     rd_st == AGE_OK && val == 0x53444500U)
                                    ? AGE_OK
                                    : AGE_ECORRUPT;
        }
    }

    if (event == AGE_XOX_START || event == AGE_XOX_TICK)
        return runtime->heartbeat(runtime->context, module_id);
    return AGE_OK;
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

static size_t build_test_xox(uint8_t *buf, size_t cap, uint8_t seed,
                             uint64_t capabilities)
{
    struct age_xox_header hdr;
    struct age_xox_manifest man;
    static const uint8_t text_stub[16] = {
        0x1f, 0x20, 0x03, 0xd5, 0xc0, 0x03, 0x5f, 0xd6,
        0x1f, 0x20, 0x03, 0xd5, 0xc0, 0x03, 0x5f, 0xd6,
    };
    size_t text_off;
    size_t man_off;
    size_t total;
    size_t i;

    memset(&hdr, 0, sizeof(hdr));
    memset(&man, 0, sizeof(man));
    for (i = 0; i < sizeof(man.identity.uuid.bytes); ++i)
        man.identity.uuid.bytes[i] = (uint8_t)(seed + i);
    for (i = 0; i < sizeof(man.identity.build_hash); ++i)
        man.identity.build_hash[i] = (uint8_t)(seed ^ i);
    snprintf(man.name, sizeof(man.name), "mmio.test.%u", seed);
    man.capabilities = capabilities;
    man.watchdog_timeout_ns = 1000000000ULL;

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

static int run_case(bool enable_host_mmio, bool grant_cap,
                    age_status_t expected_probe)
{
    struct mmio_sim sim;
    struct age_host_ops host;
    struct age_core_config core_cfg;
    struct age_xox_loader_config loader_cfg;
    struct age_core *core = NULL;
    struct age_xox_loader *loader = NULL;
    uint8_t image[512];
    size_t image_size;
    age_module_id_t mod_id = 0;

    memset(&sim, 0, sizeof(sim));
    sim.test_unprivileged = !grant_cap;
    sim.test_unsupported_host = grant_cap && !enable_host_mmio;

    memset(&host, 0, sizeof(host));
    host.abi_version = AGE_HOST_ABI_VERSION;
    host.struct_size = sizeof(host);
    host.capabilities = AGE_HOST_CAP_EXECUTION_SLOTS |
                        (enable_host_mmio ? AGE_HOST_CAP_DEVICE_MMIO : 0ULL);
    host.context = &sim;
    host.alloc = sim_alloc;
    host.free = sim_free;
    host.time_ns = sim_time;
    host.execution_slot = sim_slot;
    host.relax = sim_relax;
    if (enable_host_mmio) {
        host.mmio_map = sim_mmio_map;
        host.mmio_read32 = sim_mmio_read32;
        host.mmio_write32 = sim_mmio_write32;
    }

    age_core_default_config(&core_cfg);
    CHECK(age_core_create(&host, &core_cfg, &core) == AGE_OK);

    age_xox_loader_default_config(&loader_cfg);
    loader_cfg.max_modules = 4;
    loader_cfg.executor.abi_version = AGE_XOX_EXECUTOR_ABI_VERSION;
    loader_cfg.executor.struct_size = sizeof(loader_cfg.executor);
    loader_cfg.executor.context = &sim;
    loader_cfg.executor.map = sim_exec_map;
    loader_cfg.executor.link = sim_exec_link;
    loader_cfg.executor.unmap = sim_exec_unmap;
    loader_cfg.executor.invoke = sim_exec_invoke;
    CHECK(age_xox_loader_create(core, &loader_cfg, &loader) == AGE_OK);

    image_size = build_test_xox(image, sizeof(image), grant_cap ? 0x22 : 0x11,
                                grant_cap ? AGE_CAP_MMIO : 0ULL);
    CHECK(image_size > 0);
    CHECK(age_xox_loader_load(loader, image, image_size, &mod_id) == AGE_OK);
    CHECK(sim.last_probe_status == expected_probe);

    CHECK(age_xox_loader_unload(loader, mod_id) == AGE_OK);
    if (grant_cap && enable_host_mmio)
        CHECK(sim.stop_call_status == AGE_OK);

    CHECK(age_xox_loader_destroy(loader) == AGE_OK);
    age_core_destroy(core);
    return 0;
}

int main(void)
{
    CHECK(run_case(true, false, AGE_EPERM) == 0);
    CHECK(run_case(false, true, AGE_ENOTSUP) == 0);
    CHECK(run_case(true, true, AGE_OK) == 0);
    puts("age mmio harness: OK");
    return 0;
}
