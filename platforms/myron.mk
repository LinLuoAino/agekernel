# Redmi K90 Pro Max (25102RKBEC, codename myron), SM8850 / Canoe, 16 GiB RAM
# Kernel: 6.12.69-android16-6-g43b5ab7e247d-abogki561813157-4k (aarch64, 4 KiB pages)
# Verified against the device's live /proc/iomem (stock boot, 2026-12-31):
#   c7800000-c98affff : Kernel code       <- kernel Image load base 0xC7800000
#   c9d40000-ca04ffff : Kernel data       <- _end = 0xCA050000 (image_size 0x2850000)
#   c4800000-d77fffff : System RAM         <- ABL Kernel region 0xC7800000..0xD7800000
#   cfffe000-cfffffff : reserved (8 KiB)   <- firmware reserve, clear of the stage
#   8c0000000-bffffefff : System RAM       <- high bank, free until 0xbe6418000
#   (c98b0000-c9d3ffff below the stage, d1800000-d5bfffff, d5c1e000-d5d0dfff,
#    d601f000-d77fefff above it: none inside 0xCB800000..0xCF600000)
KERNEL_IMAGE ?= dist/myron/kernel
KERNEL_BASE_ADDR := 0xC7800000
KERNEL_REGION_SIZE := 0x10000000
MAX_KERNEL_SIZE := 0x04000000

# AGE stage starts at the kernel load base + 64 MiB window and runs 62 MiB to
# 0xCF600000.  The kernel image ends at 0xCA050000 (base + image_size
# 0x2850000), leaving ~23.7 MiB clear before the stage; the next reserved
# range above the stage is the 8 KiB firmware reserve at 0xCFFFE000, 10 MiB
# above the stage end.
AGE_LOAD_ADDR := 0xCB800000
AGE_STAGE_SIZE := 0x03E00000
AGE_RESIDENT_LIMIT := 0xCD000000
AGE_INNER_LIMIT := 0xCE780000

# Pool geometry inside the 62 MiB window (0xCB800000..0xCF600000).
AGE_DTB_CAPACITY := 0x00200000
AGE_IPC_SIZE := 0x00C00000
AGE_PERSIST_SIZE := 0x00080000
AGE_XOX_POOL_SIZE := 0x01800000
AGE_MODULE_MEMORY_LIMIT := 0x02000000

# 448 MiB inside the high System RAM range 0x8C0000000..0xBFFFFF000
# (iomem: 8c0000000-bffffefff System RAM, first reservation at 0xbe6418000).
# 0x8C0000000 is 1 GiB aligned, in L1 slot 35, different from the stage's
# slot 3, and clear of the DTB reservations (lcp_dare ends 0x886000000).
AGE_MODULE_HEAP_ADDR := 0x8C0000000
AGE_MODULE_HEAP_SIZE := 0x1C000000
AGE_MODULE_HEAP_MIN_ADDR := 0x800000000
AGE_MODULE_HEAP_MAX_ADDR := 0x900000000

# dist/myron/runtime.dtb: the device's Canoe Alt. Thermal Profile v2 DTB with
# /memory filled from the physical DRAM banks seen in /proc/iomem:
# [0x80000000, +0x80000000) and [0x880000000, +0x380000000) (top of RAM 0xC00000000).
PLATFORM_LAYOUT_ARGS := --runtime-dtb dist/myron/runtime.dtb
