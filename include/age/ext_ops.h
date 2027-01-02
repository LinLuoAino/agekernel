#ifndef AGE_EXT_OPS_H
#define AGE_EXT_OPS_H

/*
 * Generic AGE capability-extension interface.
 *
 * Formerly the DFM-only "dfm_ops" interface.  It carries optional kernel
 * capabilities that do not belong to the fixed memory / process / scheduler
 * interfaces: monotonic clock and watchdog budget, task lookup and module
 * mapping lookup, thread TLS/PACGA environment, batched virtual reads with
 * page-table walk caching, AGE-owned display/input bring-up backends and the
 * owner-bound hook registry.
 *
 * The interface is fetched through runtime->query_interface() with
 * AGE_EXT_INTERFACE_UUID_INIT.  Access is capability gated per method group
 * (see enum age_module_capability in xox_abi.h):
 *
 *   AGE_CAP_EXT_CLOCK       now_ns / budget_remaining_ns
 *   AGE_CAP_EXT_TASK        task_find / task_module_find
 *   AGE_CAP_EXT_THREAD      thread_env
 *   AGE_CAP_EXT_MEMORY      task_read_batch
 *   AGE_CAP_EXT_DISPLAY     display_info / surface_*
 *   AGE_CAP_EXT_INPUT       input_touch / input_gyro
 *   AGE_CAP_LINUX_HOOK      ksym_lookup / stub_alloc / hook_*
 *
 * Every resource is owned by the calling XOX module and is revoked by the
 * resident when the module unloads, is quarantined, or is updated away.
 * Struct layouts are ABI: do not reorder fields.
 */

#include "age/types.h"
#include "age/model.h"

#define AGE_EXT_INTERFACE_VERSION (2U << 16)

/* 2b6f9d14-7c3a-4e58-9a01-6d5c8f2e4b73 */
#define AGE_EXT_INTERFACE_UUID_INIT                                     \
    {{0x2bU, 0x6fU, 0x9dU, 0x14U, 0x7cU, 0x3aU, 0x4eU, 0x58U,           \
      0x9aU, 0x01U, 0x6dU, 0x5cU, 0x8fU, 0x2eU, 0x4bU, 0x73U}}

#define AGE_EXT_TASK_COMM_MAX 32U
#define AGE_EXT_TASK_CMDLINE_MAX 256U
#define AGE_EXT_MODULE_NAME_MAX 128U

enum age_ext_surface_format {
    AGE_EXT_FORMAT_ARGB8888 = 1,
};

enum age_ext_touch_action {
    AGE_EXT_TOUCH_DOWN = 0,
    AGE_EXT_TOUCH_MOVE = 1,
    AGE_EXT_TOUCH_UP = 2,
};

/* ── task_find ─────────────────────────────────────────────────────────── */

enum age_ext_task_find_flag {
    /* Match task->comm exactly (up to 15 visible bytes, NUL padded). */
    AGE_EXT_TASK_FIND_COMM = 1U << 0,
    /* Match a space-separated substring of mm->arg_start..arg_end. */
    AGE_EXT_TASK_FIND_CMDLINE = 1U << 1,
    /* Match task->cred->uid.val. Requires a profile with cred offsets. */
    AGE_EXT_TASK_FIND_UID = 1U << 2,
    /* Match task->pid (the thread id / TID). */
    AGE_EXT_TASK_FIND_PID = 1U << 3,
    /* Match task->tgid (the process id / PID). */
    AGE_EXT_TASK_FIND_TGID = 1U << 4,
};

struct age_ext_task_find_request {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t flags;
    uint32_t uid;
    uint32_t pid;
    uint32_t tgid;
    char comm[AGE_EXT_TASK_COMM_MAX];
    char cmdline[AGE_EXT_TASK_CMDLINE_MAX];
};

struct age_ext_task_info {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t pid;
    uint32_t tgid;
    uint32_t uid;
    uint32_t state;
    uint64_t start_boottime;
    char comm[AGE_EXT_TASK_COMM_MAX];
};

/* ── task_module_find ──────────────────────────────────────────────────── */

struct age_ext_module_map_info {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t base;       /* lowest mapping start of the matched file */
    uint64_t end;        /* highest mapping end of the matched file */
    uint64_t text_base;  /* lowest executable mapping start */
    uint64_t text_end;   /* highest executable mapping end */
    uint64_t data_base;  /* lowest non-executable mapping start */
    uint64_t data_end;   /* highest non-executable mapping end */
    uint64_t inode;
    uint64_t device;
    uint32_t flags;
    uint32_t reserved;
};

/* ── thread_env ────────────────────────────────────────────────────────── */

enum age_ext_thread_env_flag {
    AGE_EXT_THREAD_ENV_TID = 1U << 0,
    AGE_EXT_THREAD_ENV_COMM = 1U << 1,
};

struct age_ext_thread_env_request {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t tid;
    uint32_t flags;
    char comm[AGE_EXT_TASK_COMM_MAX];
};

struct age_ext_thread_env {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t tid;
    uint32_t tgid;
    uint32_t state;
    uint32_t reserved;
    uint64_t start_boottime;
    uint64_t tpidr_el0;       /* task->thread.uw.tp_value */
    uint64_t apga_lo;         /* thread.keys_user.apga.lo (or thread.keys) */
    uint64_t apga_hi;         /* thread.keys_user.apga.hi (or thread.keys) */
    uint64_t user_stack_start;
    uint64_t user_stack_end;
    uint64_t user_sp;
    uint64_t user_pc;
    uint64_t kernel_stack_base;
    uint64_t kernel_stack_size;
    uint64_t task_va;
    char comm[AGE_EXT_TASK_COMM_MAX];
};

/* ── task_read_batch ───────────────────────────────────────────────────── */

/*
 * Batched virtual read.  destination points into module-owned memory.  On
 * return each item carries the number of bytes copied and its own status:
 * a short read records the copied prefix and the failing status (typically
 * AGE_ENOENT at an unmapped page).  Items are translated with one cached
 * page-table walk; upper-level entries are reused across every item.
 */
struct age_ext_read_item {
    uint64_t virtual_address;
    void *destination;
    uint32_t size;
    uint32_t flags;          /* must be 0 */
    uint32_t completed;      /* output: bytes copied */
    age_status_t status;     /* output: per-item result */
};

/* ── display / input bring-up ──────────────────────────────────────────── */

struct age_ext_display_info {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t orientation;
    uint32_t refresh_hz;
    uint32_t reserved[2];
};

struct age_ext_rect {
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
};

/*
 * Touch event as seen by AGE's input backend.  Fractional fields are
 * expressed as unsigned Q16 (0..65535 -> 0.0..1.0) so the ABI is integer
 * only.  timestamp_ns is the resident monotonic clock deadline; 0 lets the
 * backend stamp the event on arrival.
 */
struct age_ext_touch_event {
    int32_t slot;
    int32_t x;
    int32_t y;
    int32_t screen_width;
    int32_t screen_height;
    uint32_t action;
    uint32_t pressure_q16;
    uint32_t size_q16;
    uint32_t major_q16;
    uint32_t minor_q16;
    uint64_t timestamp_ns;
};

/* ── Hook API ──────────────────────────────────────────────────────────── */

enum age_ext_hook_scope {
    AGE_EXT_HOOK_AGE_SERVICE = 1,   /* AGE service method patch (existing) */
    AGE_EXT_HOOK_LINUX_KERNEL = 2,  /* Linux kernel pointer / entry hook */
    AGE_EXT_HOOK_TARGET_CODE = 3,   /* target process user code (reserved) */
};

enum age_ext_hook_flag {
    /* Replace a function/data pointer at target with replacement. */
    AGE_EXT_HOOK_FUNCTION_POINTER = 1U << 0,
    /* Instruction-entry hook; not supported by the bring-up backend. */
    AGE_EXT_HOOK_TEXT_ENTRY = 1U << 1,
    /* Only verify the target content; do not write. */
    AGE_EXT_HOOK_VERIFY_ONLY = 1U << 2,
};

enum age_ext_hook_state {
    AGE_EXT_HOOK_STATE_ARMED = 1,
    AGE_EXT_HOOK_STATE_REMOVED = 2,
    AGE_EXT_HOOK_STATE_MISMATCH = 3,
};

struct age_ext_hook_install_request {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t scope;
    uint32_t flags;
    uint64_t target;
    uint64_t replacement;
    uint64_t context;
    uint64_t reserved;
};

struct age_ext_hook_status {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t scope;
    uint32_t state;
    uint32_t backend;
    uint32_t error_count;
    uint64_t handle;
    uint64_t target;
    uint64_t original;
    uint64_t replacement;
    uint64_t installs;
    uint64_t removals;
    uint64_t mismatches;
    uint64_t last_timestamp_ns;
};

enum age_ext_hook_event_type {
    AGE_EXT_HOOK_EVENT_INSTALLED = 1,
    AGE_EXT_HOOK_EVENT_REMOVED = 2,
    AGE_EXT_HOOK_EVENT_MISMATCH = 3,
};

struct age_ext_hook_event {
    uint64_t sequence;
    age_object_handle_t hook;
    uint32_t type;
    uint32_t reserved;
    uint64_t value;
    uint64_t expected;
    uint64_t timestamp_ns;
};

struct age_ext_ops_v1 {
    uint32_t abi_version;
    uint32_t struct_size;

    uint64_t (*now_ns)(void *context);
    age_status_t (*budget_remaining_ns)(void *context, uint64_t *remaining_out);

    age_status_t (*task_find)(
        void *context, age_object_handle_t snapshot,
        const struct age_ext_task_find_request *request,
        struct age_ext_task_info *info_out);
    age_status_t (*task_module_find)(
        void *context, age_object_handle_t snapshot, age_object_handle_t task,
        const char *name, struct age_ext_module_map_info *info_out);
    age_status_t (*thread_env)(
        void *context, age_object_handle_t snapshot, age_object_handle_t task,
        const struct age_ext_thread_env_request *request,
        struct age_ext_thread_env *env_out);

    age_status_t (*task_read_batch)(
        void *context, age_object_handle_t snapshot, age_object_handle_t task,
        struct age_ext_read_item *items, uint32_t count,
        uint32_t *completed_out);

    age_status_t (*display_info)(void *context,
                                 struct age_ext_display_info *info_out);
    age_status_t (*surface_create)(void *context, uint32_t width,
                                   uint32_t height, uint32_t format,
                                   age_object_handle_t *surface_out,
                                   void **mapping_out, size_t *size_out);
    age_status_t (*surface_commit)(void *context, age_object_handle_t surface,
                                   const struct age_ext_rect *damage,
                                   uint32_t count);
    age_status_t (*surface_hide)(void *context, age_object_handle_t surface);

    age_status_t (*input_touch)(void *context,
                                const struct age_ext_touch_event *event);
    age_status_t (*input_gyro)(void *context, int32_t x, int32_t y, int32_t z,
                               uint32_t enable);

    age_status_t (*ksym_lookup)(void *context, age_object_handle_t snapshot,
                                const char *name, uint64_t *address_out);
    age_status_t (*stub_alloc)(void *context, size_t size,
                               uint64_t *kernel_va_out);
    age_status_t (*hook_install)(
        void *context, const struct age_ext_hook_install_request *request,
        age_object_handle_t *handle_out);
    age_status_t (*hook_verify)(void *context, age_object_handle_t handle,
                                struct age_ext_hook_status *status_out);
    age_status_t (*hook_remove)(void *context, age_object_handle_t handle,
                                uint32_t confirm_clear);
    age_status_t (*hook_event_poll)(void *context, age_object_handle_t handle,
                                    struct age_ext_hook_event *events,
                                    uint32_t capacity, uint32_t *count_out);
};

_Static_assert(sizeof(struct age_ext_task_find_request) == 312U,
               "AGE ext task find request ABI changed");
_Static_assert(sizeof(struct age_ext_task_info) == 64U,
               "AGE ext task info ABI changed");
_Static_assert(sizeof(struct age_ext_module_map_info) == 80U,
               "AGE ext module map info ABI changed");
_Static_assert(sizeof(struct age_ext_thread_env_request) == 48U,
               "AGE ext thread env request ABI changed");
_Static_assert(sizeof(struct age_ext_thread_env) == 144U,
               "AGE ext thread env ABI changed");
_Static_assert(sizeof(struct age_ext_read_item) == 32U,
               "AGE ext read item ABI changed");
_Static_assert(sizeof(struct age_ext_display_info) == 32U,
               "AGE ext display info ABI changed");
_Static_assert(sizeof(struct age_ext_rect) == 16U,
               "AGE ext rect ABI changed");
_Static_assert(sizeof(struct age_ext_touch_event) == 48U,
               "AGE ext touch event ABI changed");
_Static_assert(sizeof(struct age_ext_hook_install_request) == 48U,
               "AGE ext hook install request ABI changed");
_Static_assert(sizeof(struct age_ext_hook_status) == 88U,
               "AGE ext hook status ABI changed");
_Static_assert(sizeof(struct age_ext_hook_event) == 48U,
               "AGE ext hook event ABI changed");
_Static_assert(sizeof(struct age_ext_ops_v1) == 152U,
               "AGE ext ops ABI changed");

#endif
