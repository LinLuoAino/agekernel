# dfm.xox —— DFM 的 XOX 形态移植（兜底触摸路线，bring-up）

本目录是 DFM(com.tencent.tmgp.dfm, S12 / 1.201.37119.49) 整体移植到 AGEkernel 的
**XOX 模块第一阶段**。自瞄输出走兜底方案：**驱动层触摸合成 + 完整拟人化**；
ESP / UND3 / 显示硬件等后续按 [dfm-age-mvp-und3-plan.md](../../../../dfm-age-mvp-und3-plan.md)
继续补齐。推荐的新方案（RotationInput 上游注入）只用于外部实测，不在本模块中。

> 这不是可用的成品外挂。它已经是一个可编译、可加载、可验证逻辑的 XOX 模块，
> 但真实游戏数据链、硬件显示面、输入注入后端仍需按下面“当前边界”继续实现。

## 构建产物

| 文件 | 说明 |
|---|---|
| `module.xox` | 编译产物，约 29 KB，XOX ABI 4.12，未签名 |
| `module.o` | `ld.lld -r` 合并后的可重定位对象（elf2xox 输入） |
| `host_test` | 纯逻辑宿主侧测试（不依赖 AGE/设备） |

```bash
# 在仓库根目录
make dfm-xox

# 或单独
make -C examples/xox/dfm
make -C examples/xox/dfm verify
make -C examples/xox/dfm host-test
```

交叉编译只需要 clang/ld.lld（`--target=aarch64-none-elf`），无 libc、无 C++、无 libm
（`dfm_math.c` 自带 sin/cos/tan/atan2/sqrt 近似）；模块镜像远小于 plr110 的池上限。

## 模块里有什么

- **生命周期**：`PROBE / INIT / START / TICK / QUIESCE / STOP / FINI`。
  START 时查询接口、发布 `dfm.control` 服务、创建两个 AGE 模块线程：
  - ESP/扫描线程：16 ms 周期，扫描场景、生成绘制列表、软件光栅化到 AGE surface、commit；
  - 自瞄线程：8 ms 周期，选择目标、计算 yaw/pitch 增量、生成拟人化触摸计划、逐事件提交
    给 AGE `input_touch`（带 `timestamp_ns`），并做手势冷却，避免重叠手势。
  - 两个线程每 tick 调 `heartbeat`；TICK 事件也刷新心跳。状态全部放模块全局（重入式线程）。
- **服务**（UUID `44464d2d-584f-582d-4354-524c2d303100`，名字 `dfm.control`，需要
  `AGE_CAP_PUBLISH_SERVICE`）：

  | method_id | 名 | 请求（小端） | 说明 |
  |---|---|---|---|
  | 1 | `set_target` | `u32 pid, u32 flags, u64 start_time, u64 module_base`（24 B） | 配置目标进程与 `libUE4.so` 基址；`start_time` 当前未启用（flags=0） |
  | 2 | `set_screen` | `i32 w, i32 h, i32 orientation, i32 reserved`（16 B） | 设置逻辑分辨率（surface 创建前有效） |
  | 3 | `set_sim` | `u32 enable, u32 reserved`（8 B） | 自测场景开关 |
  | 4 | `set_aim` | 5×f32 + 3×u32（32 B） | fov_limit, max_distance, touch_scale, max_yaw_step, max_pitch_step, local_team, enabled |
  | 5 | `get_status` | 无 | 返回 56 B 状态（pid、actor_count、帧数、aim 次数、触摸计划/事件数、错误数、表面帧数等） |

  用法示例（`age_bridge` 自带 `call`）：

  ```bash
  # 读取 libUE4.so 基址（用户态 bridge），构造 set_target 负载
  age_bridge base <pid> libUE4.so
  # 用 pid=12345、base=0x7a12340000 生成 set_target 负载（24 B 小端）
  python3 -c 'import struct; print(struct.pack("<IIQQ", 12345, 0, 0, 0x7a12340000).hex())'
  age_bridge call dfm.control 1 39300000000000000000000000000000000034127a000000
  age_bridge call dfm.control 5
  ```

  `set_aim` 负载示例（fov 12、距离 300、scale 1、yaw/pitch 步长 3、队伍 1、开启）：

  ```bash
  python3 -c 'import struct; print(struct.pack("<5fiII", 12.0, 300.0, 1.0, 3.0, 3.0, 1, 1, 0).hex())'
  ```

- **数据采集**（`dfm_game.c`，S12 偏移来自 DFM `game_data.h`）：
  `GWorld → PersistentLevel / Levels → ULevel::Actors → Actor`；读取
  `RootComp_Pos`、`Team_ID`、`Obj_AIFlag`、`Obj_HeroID`、血链 `Obj_Health_Chain1 →
  +0x280 → +0x3C`、`Obj_DeadFlag`，再用 `UWorld → LocalPlayers → Controller →
  Camera → ViewTargetPov` 读相机。所有读取走 AGE `memory` 接口（`snapshot_begin /
  task_open / task_read`），不使用 Linux side 进程。
- **ESP**（`dfm_esp.c`）：世界→屏幕（复刻 DFM 的 Rotator→Matrix→Perspective 数学，
  自带三角函数），画方框、血条、准星连线；`dfm_esp_rasterize` 用 alpha 混合写入
  ARGB8888 surface。忽略队友、尸体和无 AI 过滤以外的分类规则。
- **自瞄**（`dfm_aim.c`）：FOV/距离筛选、准星最近目标（跳过 AI 与队友）、目标胸
  口位置求 yaw/pitch 差、单步限速、角度→触摸像素换算。无平滑滤波（除单步限幅）。
- **拟人化触摸**（`dfm_touch.c`）：按 mrpcs 触控规则设计的兜底手势：
  起点/终点随机抖动、至少 6 个 MOVE、每步位移 ≤ 短边 1.2%（规则阈值 1.5%）、
  压力/大小/长轴/短轴在每个 MOVE 间持续变化（不恒定）、事件间隔带抖动且 < 45 ms、
  总时长 180–2000 ms、不出现重复起点。`host_test` 用 4 种分辨率 × 200 个随机种子
  验证这些约束。
- **自测场景**：未配置目标（或 `set_sim 1`）时，ESP 线程在模块内生成 5 个合成
  Actor（含 1 个队友、1 个 AI），走完“扫描→投影→绘制→提交”和“选目标→生成触摸
  计划→提交”的完整路径，用于设备/仿真器加载后验证模块活着且逻辑通。

## 与 AGE 的接口扩展

使用 [include/age/ext_ops.h](../../../include/age/ext_ops.h) 中的通用接口
`age_ext_ops_v1`（UUID `2b6f9d14-7c3a-4e58-9a01-6d5c8f2e4b73`，版本
`0x00020000`），通过 `query_interface` 获取。`manifest.json` 声明
`AGE_CAP_PUBLISH_SERVICE | AGE_CAP_EXT_CLOCK | AGE_CAP_EXT_MEMORY |
AGE_CAP_EXT_DISPLAY | AGE_CAP_EXT_INPUT`：

- `now_ns`：resident 单调时钟（供 8 ms 自瞄节拍与手势时间戳）；
- `task_read_batch`：同一 snapshot/task 下批量读（多段共享页表描述符缓存）；
- `display_info / surface_create / surface_commit / surface_hide`：AGE 拥有的显示表面；
- `input_touch / input_gyro`：AGE 拥有的输入注入入口（触摸事件带 `timestamp_ns`）。

同一接口还提供 `task_find / task_module_find / thread_env`（TLS/PACGA）与
`AGE_CAP_LINUX_HOOK` 门控的 Hook API；本模块暂未使用这些方法。

resident 侧 bring-up 后端在 `resident/age_resident_ext.c`：

- 显示：从 resident arena 分配 1280×720 ARGB8888 表面（最多 2 个，按 owner 记账），
  模块直接写映射内存，commit 做边界校验与帧计数。**不扫描输出到真实屏幕**。
- 输入：触摸事件写入 64 项 resident 环并计数。**不注入真实触摸**。
- 资源释放：模块卸载/隔离时 `age_resident_api_release_owner` 调用
  `age_resident_ext_release_owner` 回收表面与 Hook。

接口更完整的语义、能力位、调用示例和硬件后端替换点见
[docs/ext-ops.md](../../../docs/ext-ops.md)。

## 当前边界（重要）

1. **UND3 尚未接入**：DFM 的真实坐标来自 UND3（SimulationB + Capstone）。本模块目前
   读取 `RootComp_Pos` 作为位置源，这只是 bring-up 路径；若目标版本该字段被保护，
   需要把 `dfm_game.c` 的位置来源替换为 UND3 provider（`thread_env` + 语义仿真），
   并接入 AGE 侧 `thread_env/task_module_find`（`age_ext_ops_v1` 已提供）。
2. **未做实体分类**：没有按 DFM 的 class name / PlayerState 类型 / 身份表过滤，
   `Actor` 列表中可能混入非玩家对象；需要继续从 `game_thread.cpp / addr_cache.cpp`
   移植校验规则。
3. **ESP 功能子集**：只有方框、血条、连线；没有骨骼、名字/距离文本、装备/护甲、物品、
   雷达、队友标记、可见性判断等，也没有渲染性能优化。
4. **兜底自瞄只有计划器**：真实触摸注入后端（内核输入路径 / 驱动级合成）尚未实现。
   当前 `input_touch` 只写入事件环记录，不会改变游戏输入；把硬件后端接上后，`dfm_touch.c`
   生成的计划才真正生效。
5. **没有 RotationInput 路径**：按用户要求，RotationInput 只做外部实测的 markdown，
   见 `../../../../rotationinput-test-kit/`。
6. **没有反检测保证**：本模块的软件 surface 与输入环仅用于 bring-up；实际设备上
   AGE 自有显示面/输入路径是否被 mrpcs 的图层、触控、行为分析发现，仍需按测量结果
   调整。不要把它当作“已规避检测”。

## 下一步

- 接入 UND3：SimulationB/Capstone freestanding 移植、thread_env/PACGA、pose provider；
- 完成实体分类、骨骼/文本/距离/可见性、数据节流（G02 批量读）；
- 硬件显示后端（SM8750 DPU overlay plane）与硬件输入后端（内核触摸注入）；
- 外部完成 RotationInput 字段定位与实测后，再决定自瞄主方案是否切换。
