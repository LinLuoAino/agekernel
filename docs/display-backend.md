# DPU overlay 方案 A：resident 显示后端（可测试基础部分）

本文记录方案 A 当前已落地的**可测试基础组件**。它们不执行真实 SDE 寄存器
写入，也不改变 `age_ext_ops_v1.display_*` 的 ABI；目标是先把平台拓扑、
overlay 资源规划、显示内存所有权和模式计算做成可 host/QEMU 验证的代码，
为后续真机 SDE 后端提供稳定的骨架。

硬件缺口与真机验证清单仍见工作区根目录的
`dpu-overlay-scheme-a-additions.md` 和 `dpu-overlay-xox-backend.md`。

## 1. 平台描述（SM8750 / plr110）

`include/age/display.h` 定义 `struct age_sde_platform`，`resident/
age_resident_display.c` 提供只读常量表 `age_sde_platform_sm8750()`：

- `mdp_phys = 0x0AE00000`、`sde_off = 0x1000`、`sde_len = 0x488`；
- 6 个 CTL（0x16000 起）、8 个有效 mixer（0x45000 起，0x45000/0x46000
  为主显示双 mixer 对）、10 个 SSPP（4 VIG @0x5000 起，6 DMA @0x25000 起）；
- 4 个 INTF（dp/dsi/dsi/dp）；
- `mixer_linewidth = 2560`、`max_blend_stages = 11`、blend-op 偏移表。

值来自
`vendor/qcom/opensource/display-devicetree/display/sun-sde-common.dtsi`。
`age_sde_platform_validate()` 检查计数、偏移、mixer pair 对称性、SSPP 类型和
stage 表，供 host 单测和未来 FDT 解析结果校验。

## 2. 只读 probe 与 Overlay 资源规划

`age_sde_probe()` 通过 `struct age_sde_reg_ops.read32` 只读访问 CTL 的
`CTL_LAYER_ACTIVE`/`CTL_PIPE_ACTIVE` 和 LM 的
`LM_BLEND0_FG_SRC_SEL_V1 + blendstage_base[stage]`，得到
`struct age_sde_probe_result`（活跃 LM/pipe、CTL 占用、SSPP 占用、每个
mixer 的 stage 占用）。它不写任何寄存器；QEMU/host 测试用合成寄存器回调
验证解码和错误传播，真机只需替换 `read32` 为 MMIO 读。

`age_sde_plan_overlay()` 接收 `struct age_sde_occupancy`（由只读
`display_probe` 未来从 SDE 寄存器填充）并输出 `struct age_sde_plan`：

- 宽度 `<= mixer_linewidth`：选一个空闲 mixer、一个空闲 VIG SSPP、一个空闲
  CTL、一个空闲 stage；
- 宽度 `> mixer_linewidth` 且 `<= 2 * mixer_linewidth`：选一对空闲 mixer，
  两个空闲 VIG SSPP，每个 mixer 取一个空闲 stage，`split_x = 2560`；
- 宽度超过双 mixer 能力、找不到 VIG/CTL/stage、或 occupancy mask 越界时
  返回 `AGE_ENOSPC`/`AGE_EINVAL`；
- 不修改任何寄存器，不假设 LM0/CTL0/SSPP0 空闲。

这对应方案 A 的“活跃管线发现 + 单 overlay 仲裁”中不依赖硬件的决策部分。

## 3. 显示模式与 stride

`age_display_mode_init()` 和 `age_display_stride()`：

- 支持 ARGB8888，stride 按 64 字节对齐；
- 1264×2780 面板的 stride 为 5056 字节；
- 校验分辨率、刷新率（1–240 Hz）、rotation（0/90/180/270）和格式。

## 4. 显示 buffer pool（IOMMU 可注入）

`struct age_display_pool` 管理最多 4 个 surface：

- `age_display_pool_init()` 接收 `struct age_display_buffer_ops`，其中
  `alloc/free/map/unmap` 由板级后端或测试桩实现；
- `age_display_pool_alloc()` 计算 stride/size，分配 CPU 内存，调用 `map` 取得
  display IOVA；映射失败会释放已分配内存并计入 `map_failures`；
- 每个 buffer 绑定 `owner`；`release()`/`release_owner()` 负责 unmap/free，
  owner 不匹配或句柄失效返回 `AGE_ESTALE`；
- `age_display_pool_query()` 返回映射、IOVA、stride、size 等信息。

当前 pool 是一个独立组件，尚未接入 resident 的 `surface_create/commit`
（真实后端仍需 SDE 提交协调和显示 SMMU/carveout 方案）。

## 5. 测试

- Host：`tests/test_age_display.py` 运行 `tests/age_display_harness.c`。
- QEMU aarch64：`tests/test_age_qemu.py` 的 `test_display_harness` 在
  `virt/cortex-a57` 下运行同一 harness。
- 覆盖：平台表/校验、1264×2780 stride、只读 probe 寄存器解码/错误传播、
  单/双 mixer 规划、占用/失败路径、VIG/CTL/stage 耗尽、buffer pool
  分配/查询/owner 释放/映射失败回滚/池满。

## 6. 仍需真机/内核侧完成的部分

- 从 FDT 动态读取 SDE 拓扑（当前为 SM8750 常量表）；
- 将 `age_sde_probe()` 接到真实 SM8750 MMIO 读；当前已提供寄存器解码逻辑和
  可注入的 `read32` 回调；
- SSPP/LM/CTL 寄存器编程、双 mixer 配置、CTL_FLUSH 时序；
- 显示 SMMU 页表或 display carveout 的 boot 预留与所有权；
- 与 SDE/DRM 每帧 atomic commit 的协调（A-1 原生 hook/stub 或 A-2 KMD）；
- `ksym_lookup`、`stub_alloc`、文本入口 hook；
- 旋转/缩放在 resident 或 ESP 侧的最终实现与真机面板方向确认。
