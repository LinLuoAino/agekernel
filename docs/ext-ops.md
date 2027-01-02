# AGE 能力扩展接口（age_ext_ops_v1）

[include/age/ext_ops.h](../include/age/ext_ops.h) 定义通用扩展接口
`age_ext_ops_v1`，取代原先仅面向 DFM 的 `age_dfm_ops_v1` /
`docs/dfm-ops.md`。接口通过 `runtime->query_interface()` 获取，UUID 为
`2b6f9d14-7c3a-4e58-9a01-6d5c8f2e4b73`，版本为 `0x00020000`。

它把不属于固定 memory / process / scheduler 三类接口的能力集中到一个
**按能力位门控**的追加接口中：

| 能力组 | 能力位 | 方法 |
|---|---|---|
| 时钟 / 预算 | `AGE_CAP_EXT_CLOCK` | `now_ns`、`budget_remaining_ns` |
| 任务查询 | `AGE_CAP_EXT_TASK` | `task_find`、`task_module_find` |
| 线程环境 | `AGE_CAP_EXT_THREAD` | `thread_env`（TLS / PACGA） |
| 批量读 | `AGE_CAP_EXT_MEMORY` | `task_read_batch` |
| 显示面 | `AGE_CAP_EXT_DISPLAY` | `display_info`、`surface_create/commit/hide` |
| 输入注入 | `AGE_CAP_EXT_INPUT` | `input_touch`、`input_gyro` |
| Hook | `AGE_CAP_LINUX_HOOK`（别名 `AGE_CAP_HOOK`） | `ksym_lookup`、`stub_alloc`、`hook_install/verify/remove`、`hook_event_poll` |

模块必须在 manifest 的 `capabilities` 中声明对应位。`query_interface` 对
没有任何扩展能力位的模块返回 `AGE_EPERM`；取得接口后，每个方法仍会再次检查
本组能力位，缺失时返回 `AGE_EPERM`。**旧的 memory / process 接口不变，仍没有
能力位门控**；本接口不重复它们的语义。

## 1. 调用方式

```c
#include "age/ext_ops.h"

const struct age_uuid ext_uuid = AGE_EXT_INTERFACE_UUID_INIT;
const void *raw = NULL;
const struct age_ext_ops_v1 *ext;

status = runtime->query_interface(runtime->context, &ext_uuid,
                                  AGE_EXT_INTERFACE_VERSION, &raw);
if (status != AGE_OK)
        return status;                 /* AGE_EPERM / AGE_EVERSION / AGE_ENOENT */
ext = raw;
if (ext->struct_size < sizeof(*ext))
        return AGE_EVERSION;
```

- 先比较 `abi_version`/`struct_size`，再访问字段；`query_interface` 已做
  主版本匹配，但模块侧仍应防御旧结构。
- 所有方法第一个参数是 `runtime->context`，由 loader 绑定到调用模块；
  模块不能伪造 owner。
- 返回 `AGE_ENOTSUP` 表示 host/resident 后端没有实现该回调（老宿主兼容）。
- 模块卸载、隔离或被更新替换时，resident 调用
  `age_resident_ext_release_owner()` 回收表面、Hook 等 owner 资源。

## 2. 时钟与预算

```c
uint64_t now_ns(void *ctx);                       /* 单调纳秒；失败返回 0 */
age_status_t budget_remaining_ns(void *ctx, uint64_t *remaining_ns);
```

- `now_ns`：resident 单调时钟，用于 8 ms 自瞄周期、触摸事件时间戳等。
- `budget_remaining_ns`：当前模块执行槽的 watchdog 剩余预算。没有活动执行
  上下文时返回 `AGE_ESTATE`；预算耗尽返回剩余值 0。模拟器/扫描器可以按该
  值切分工作，避免长时间计算触发隔离。

## 3. task_find：按条件查任务

```c
struct age_ext_task_find_request {
    uint32_t abi_version;      /* 填 AGE_EXT_INTERFACE_VERSION */
    uint32_t struct_size;      /* sizeof(struct age_ext_task_find_request) */
    uint32_t flags;            /* AGE_EXT_TASK_FIND_*，至少一位 */
    uint32_t uid;
    uint32_t pid;              /* TID */
    uint32_t tgid;             /* PID */
    char comm[32];             /* 与 task->comm 精确匹配，NUL 结尾 */
    char cmdline[256];         /* 在用户 cmdline 中查找的字面子串 */
};

struct age_ext_task_info {
    uint32_t abi_version, struct_size;
    uint32_t pid, tgid, uid, state;
    uint64_t start_boottime;
    char comm[32];
};
```

```c
struct age_ext_task_find_request req = {
    .abi_version = AGE_EXT_INTERFACE_VERSION,
    .struct_size = sizeof(req),
    .flags = AGE_EXT_TASK_FIND_CMDLINE,
    .cmdline = "com.tencent.tmgp.dfm",
};
struct age_ext_task_info info;
status = ext->task_find(runtime->context, snapshot, &req, &info);
```

| flag | 语义 |
|---|---|
| `AGE_EXT_TASK_FIND_COMM` | `task->comm` 精确匹配（内核 comm 仅 15 可见字符） |
| `AGE_EXT_TASK_FIND_CMDLINE` | 读 `mm->arg_start..mm->arg_end`，NUL 归一为空格后做子串匹配 |
| `AGE_EXT_TASK_FIND_UID` | 读 `task->cred->uid.val`，需要 profile 1.3 的 cred 偏移 |
| `AGE_EXT_TASK_FIND_PID` | 匹配 `task->pid`（线程 ID） |
| `AGE_EXT_TASK_FIND_TGID` | 匹配 `task->tgid`（进程 ID） |

多 flag 为 AND 关系。遍历全局任务链表（受 walk limit 保护），跳过没有
`mm` 的内核线程。comm 只用于辅助，定位进程应优先使用 cmdline 或 tgid。
`state` 来自 `task_struct.__state`；uid/state 在没有对应 profile 偏移时为 0。
返回 `AGE_ENOENT` 表示没有任务匹配；返回 `AGE_ENOTSUP` 表示 profile 缺少
该过滤条件所需的偏移。

## 4. task_module_find：查目标进程的模块映射

```c
age_status_t task_module_find(void *ctx, age_object_handle_t snapshot,
                              age_object_handle_t task, const char *name,
                              struct age_ext_module_map_info *out);
```

`name` 是映射文件路径的 basename（也接受完整路径后缀，例如
`libUE4.so`）。实现遍历任务 mm 的 Maple Tree VMA，读取
`file->f_path.dentry->d_name.name`，聚合同名文件的全部映射：

| 字段 | 含义 |
|---|---|
| `base` / `end` | 该文件最低映射起点 / 最高映射终点 |
| `text_base` / `text_end` | 带 `VM_EXEC` 的映射范围 |
| `data_base` / `data_end` | 非可执行映射范围 |
| `inode` / `device` | 文件身份（来自 VMA 的 file identity） |
| `flags` | 最后一次匹配 VMA 的 `vm_flags` |

需要 kernel profile 1.3 的 `AGE_KERNEL_PROFILE_HAS_VMA_PATH` 及
`file_f_path/path_dentry/dentry_name/qstr_name` 偏移；否则返回
`AGE_ENOTSUP`。`name` 必须在 128 字节内 NUL 结尾。

## 5. thread_env：线程 TLS、PACGA 与寄存器环境

```c
struct age_ext_thread_env_request {
    uint32_t abi_version, struct_size;
    uint32_t tid;
    uint32_t flags;                 /* TID 或 COMM */
    char comm[32];
};

struct age_ext_thread_env {
    uint32_t abi_version, struct_size;
    uint32_t tid, tgid, state, reserved;
    uint64_t start_boottime;
    uint64_t tpidr_el0;
    uint64_t apga_lo, apga_hi;
    uint64_t user_stack_start, user_stack_end;
    uint64_t user_sp, user_pc;
    uint64_t kernel_stack_base, kernel_stack_size;
    uint64_t task_va;
    char comm[32];
};
```

调用：

```c
struct age_ext_thread_env_request req = {
    .abi_version = AGE_EXT_INTERFACE_VERSION,
    .struct_size = sizeof(req),
    .flags = AGE_EXT_THREAD_ENV_COMM,
    .comm = "GameThread",
};
struct age_ext_thread_env env;
status = ext->thread_env(runtime->context, snapshot, task, &req, &env);
```

- `AGE_EXT_THREAD_ENV_TID` 用 `tid` 在目标进程（同一 tgid）内查找线程；
  `AGE_EXT_THREAD_ENV_COMM` 用 `task->comm` 查找。两者可同选。
- `tpidr_el0` 取 `task->thread.uw.tp_value`。
- `apga_lo/apga_hi` 取 APGA 键的 16 字节。较新内核（如 OnePlus 6.12 /
  Android 16）字段为 `task->thread.keys_user.apga`；旧布局为
  `task->thread.keys.apga`。profile 的 `thread_apga` 偏移由生成器从 DWARF/BTF
  自动选择，二者都支持。
- `user_sp/user_pc` 从内核栈顶的 `pt_regs` 读取（`sp` 偏移 256、`pc` 偏移
  264，`pt_regs` 总长 272 字节，栈大小取 profile 的 `kernel_stack_size`，
  缺省 16 KiB）。
- `user_stack_start/end` 通过 `mm->start_stack` 与带 `VM_GROWSDOWN` 的 VMA
  求出；找不到时退化为 `start_stack` 所在页。
- 依赖 profile 1.3 的 `AGE_KERNEL_PROFILE_HAS_THREAD_ENV` 和
  `task_thread/thread_tp_value/thread_apga/task_stack` 偏移；缺失时返回
  `AGE_ENOTSUP`，不猜测地址。

## 6. task_read_batch：多段页表遍历优化

```c
struct age_ext_read_item {
    uint64_t virtual_address;   /* 输入 */
    void *destination;          /* 输入：模块内存 */
    uint32_t size;              /* 输入：字节数 */
    uint32_t flags;             /* 输入：必须为 0 */
    uint32_t completed;         /* 输出：实际拷贝字节数 */
    age_status_t status;        /* 输出：该项结果 */
};

age_status_t task_read_batch(void *ctx, age_object_handle_t snapshot,
                             age_object_handle_t task,
                             struct age_ext_read_item *items,
                             uint32_t count, uint32_t *completed_out);
```

语义：

- 每项独立执行；失败项不会阻止后续项，`status` 给出该项错误，短读在
  `completed` 中记录已拷贝前缀（例如跨页读到未映射页时）。
- `completed_out` 为 `status == AGE_OK` 的项数，可为 `NULL`。
- 返回值是第一个失败项的 status；全部成功返回 `AGE_OK`。`flags != 0`
  或 `size != 0 && destination == NULL` 的项保持 `AGE_EINVAL`，使顶层返回
  `AGE_EINVAL`。
- 单次调用最多 256 项，超过返回 `AGE_EINVAL`（可在模块侧分批）。

**真正的多段页表遍历优化**（`core/age_trace.c` + `core/age_arm64_pt.c`）：

1. 一次调用只分配一个 `age_arm64_pt_cache`（64 项、4 路组相联，约 2 KiB
   栈上缓冲），所有 `items[]` 复用。
2. 缓存键是 `(页表物理地址, 层级, 索引)` 的完整描述符；同一 2 MiB 块内的
   多个页只重新读取变化的最后一级表项，L0/L1/L2 遍历只做一次。
3. 同一段内物理地址连续的页会被合并为最多 64 KiB 的批量物理读，减少
   `phys_read` 调用次数。
4. 只读路径不写页表、不设置 dirty/access 位，也不要求 `AGE_TRACE_ALLOW_PHYS_WRITE`。
5. 快照一致性沿用 `age_trace` 规则：`snapshot` 失效返回 `AGE_ESTALE`；
   物理地址越界/传输超过 `max_transfer` 时对应项返回错误。

## 7. 显示与输入（bring-up 后端）

这些方法沿用原 DFM 扩展的语义，只做了通用化改名：

```c
age_status_t display_info(void *ctx, struct age_ext_display_info *out);
age_status_t surface_create(void *ctx, uint32_t w, uint32_t h, uint32_t fmt,
                            age_object_handle_t *surface_out,
                            void **mapping_out, size_t *size_out);
age_status_t surface_commit(void *ctx, age_object_handle_t surface,
                            const struct age_ext_rect *damage, uint32_t count);
age_status_t surface_hide(void *ctx, age_object_handle_t surface);
age_status_t input_touch(void *ctx, const struct age_ext_touch_event *event);
age_status_t input_gyro(void *ctx, int32_t x, int32_t y, int32_t z,
                        uint32_t enable);
```

- `display_info` 返回 1280×720、stride 5120、ARGB8888、60 Hz 的 bring-up
  固定值。
- `surface_create` 从 resident arena 按页分配 `w*h*4` 字节，最多 2 个，
  清 0，返回 owner 句柄和可写映射；模块直接写像素。
- `surface_commit` 校验 owner、隐藏状态和脏矩形，只做帧计数，**不扫描
  输出到真实屏幕**。
- `input_touch` 校验 slot/坐标/action 后写入 64 项 resident 事件环并计数，
  **不注入真实触摸**；`timestamp_ns` 为绝对单调时间，0 表示立即。
- `input_gyro` 只累加三轴并计数，**不注入真实传感器**。

硬件后端的替换点见原文档保留的约束：DPU overlay plane 替换 surface
后端；内核输入路径替换 touch/gyro 后端。当前 bring-up 后端仅用于证明
ABI、所有权与生命周期。DPU 方案 A 已落地的平台描述、overlay 规划和显示
buffer pool 可测试组件见 [display-backend.md](display-backend.md)。

## 8. AGE Hook API

```c
enum age_ext_hook_scope {
    AGE_EXT_HOOK_AGE_SERVICE = 1,   /* 已由 age_patch 提供，本接口返回 ENOTSUP */
    AGE_EXT_HOOK_LINUX_KERNEL = 2,  /* 当前唯一实现 */
    AGE_EXT_HOOK_TARGET_CODE = 3,   /* 预留 */
};

enum age_ext_hook_flag {
    AGE_EXT_HOOK_FUNCTION_POINTER = 1U << 0,
    AGE_EXT_HOOK_TEXT_ENTRY = 1U << 1,   /* 未实现，返回 ENOTSUP */
    AGE_EXT_HOOK_VERIFY_ONLY = 1U << 2,
};
```

```c
age_status_t hook_install(void *ctx,
    const struct age_ext_hook_install_request *req,
    age_object_handle_t *handle_out);
age_status_t hook_verify(void *ctx, age_object_handle_t handle,
                         struct age_ext_hook_status *status_out);
age_status_t hook_remove(void *ctx, age_object_handle_t handle,
                         uint32_t confirm_clear);
age_status_t hook_event_poll(void *ctx, age_object_handle_t handle,
                             struct age_ext_hook_event *events,
                             uint32_t capacity, uint32_t *count_out);
```

### Hook 安装请求

```c
struct age_ext_hook_install_request {
    uint32_t abi_version, struct_size;
    uint32_t scope, flags;
    uint64_t target;       /* 内核虚拟地址，8 字节对齐 */
    uint64_t replacement;  /* 新的函数/数据指针 */
    uint64_t context;      /* 模块自定义，仅回传 */
    uint64_t reserved;
};
```

当前后端实现 **函数指针替换**（数据指针单次 64 位写）：

1. 只接受 `scope == AGE_EXT_HOOK_LINUX_KERNEL` 与
   `AGE_EXT_HOOK_FUNCTION_POINTER`（可叠加 `VERIFY_ONLY`）。
2. `target` 必须能通过 kernel profile 的 `page_offset`/`kimage_voffset`
   换算为物理地址，且 8 字节对齐；`replacement` 非 0（VERIFY_ONLY 除外）。
3. 安装前读取并保存原值，写入 replacement，记录 owner/句柄/事件。
4. 同一 target 已被其他活动 hook 占用返回 `AGE_EBUSY`；句柄总数 16。
5. `hook_verify` 重新读取 target，与期望值比较；不一致时状态变为
   `AGE_EXT_HOOK_STATE_MISMATCH` 并记录事件，返回 `AGE_OK` 且
   `error_count/mismatches` 递增。Verify-only hook 的期望值是安装时读到的
   原值。
6. `hook_remove(confirm_clear)` 要求 `confirm_clear != 0`；只有当前值仍等于
   replacement 时才恢复原值，否则返回 `AGE_ESTALE` 并记录 mismatch，避免
   覆盖别人写入的指针。
7. `hook_event_poll` 每次最多返回 8 条该句柄的事件（安装/移除/不匹配），
   每条带序号、target 当前值、期望值和时间戳。
8. 模块卸载/隔离时 `age_resident_ext_release_owner` 自动恢复仍处于 armed
   且值匹配的 hook，并清空槽位。

### 尚未实现的方法

- `ksym_lookup`：需要内核 kallsyms 提供者；当前 profile 没有 kallsyms
  偏移，返回 `AGE_ENOTSUP`。板级移植可通过 host 回调替换。
- `stub_alloc`：需要在 Linux direct map 中映射 AGE 保留的可执行页；当前
  返回 `AGE_ENOTSUP`。
- 文本入口 hook（指令重定位、I-cache 广播、跨 CPU rendezvous）未实现，
  必须显式使用函数指针 hook；`AGE_EXT_HOOK_TEXT_ENTRY` 返回
  `AGE_ENOTSUP`。

## 9. 兼容性与迁移

| 旧（DFM） | 新（通用） |
|---|---|
| `include/age/dfm_ops.h` | `include/age/ext_ops.h` |
| `age_dfm_ops_v1` | `age_ext_ops_v1` |
| `AGE_DFM_INTERFACE_VERSION/UUID_INIT` | `AGE_EXT_INTERFACE_VERSION/UUID_INIT` |
| `age_dfm_read_item` / `age_dfm_display_info` / `age_dfm_rect` / `age_dfm_touch_event` | `age_ext_*` 同名结构 |
| `AGE_DFM_FORMAT_ARGB8888` / `AGE_DFM_TOUCH_*` | `AGE_EXT_FORMAT_ARGB8888` / `AGE_EXT_TOUCH_*` |
| `host.dfm_*` / `age_resident_dfm_*` | `host.ext_*` / `age_resident_ext_*` |

- 旧 UUID 不再提供；模块需改用新 UUID 与 `AGE_EXT_INTERFACE_VERSION`
  （`0x00020000`）。
- `age_ext_ops_v1` 结构体尺寸为 152 字节；新增字段全部追加在尾部，后续
  扩展必须继续遵守 `abi_version/struct_size` 与 `_Static_assert` 约束。
- 新增能力位位于 `xox_abi.h` 的 20..25 位；`AGE_CAP_HOOK` 是既有
  `AGE_CAP_LINUX_HOOK`（19 位）的通用别名。
- kernel profile 升至 **1.3**（320 字节）。前 256 字节保持与 1.2 兼容，
  新增的线程/cred/VMA 路径偏移放在扩展块；旧 1.2 profile 仍可用于
  原有功能，但新接口会返回 `AGE_ENOTSUP`。
- 生成 profile 时，`make_kernel_profile.py` 会自动探测新偏移；对
  DWARF/BTF 未展开的嵌套成员可用 `--overrides` 显式提供：
  `task_struct.thread`、`thread_struct.uw.tp_value`、
  `thread_struct.keys_user.apga`（或 `thread_struct.keys.apga`）、
  `task_struct.cred`、`cred.uid`、`mm_struct.start_stack`、
  `file.f_path`、`path.dentry`、`dentry.d_name`、`qstr.name`。

## 10. 使用方

- `examples/xox/dfm/`：已迁移到 `age_ext_ops_v1`，manifest 声明
  `AGE_CAP_PUBLISH_SERVICE | AGE_CAP_EXT_CLOCK | AGE_CAP_EXT_MEMORY |
  AGE_CAP_EXT_DISPLAY | AGE_CAP_EXT_INPUT`。
- 主机侧单元测试：`tests/age_arm64_pt_harness.c`（缓存复用）、
  `tests/age_trace_harness.c`（批量读/短读）、
  `tests/age_api_harness.c`（task_find/task_module_find/thread_env/批量读）、
  `tests/age_ext_hook_harness.c`（Hook API）。
- QEMU aarch64 裸机测试：`tests/test_age_qemu.py` 在 `virt/cortex-a57` 下运行
  `tests/age_qemu_smoke.c`（页表缓存 + 批量读）、`tests/age_api_harness.c`
  （task_find/task_module_find/thread_env/批量读）和
  `tests/age_ext_hook_harness.c`（Hook API），使用
  `tests/age_qemu_libc.c` 提供最小 freestanding libc 桩。
