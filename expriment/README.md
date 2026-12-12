# Cluster 混合光栅与 VRS 渲染管线性能优化实验记录

下文的命令和 Shader 入口对应各次实验的版本。当前版本在支持的设备上自动启用 Cluster、紧凑材质顶点和 Software VRS。当前采集参数见 [Profile 文档](../docs/profile.md#cluster-光栅采集)。

本目录遵循 **“假设 (Hypothesis) - 实验 (Experiment) - 验证 (Verification) - 决策 (Decision)”** 的闭环流程，对 Sun Temple 场景在 **Cluster Hybrid Raster + Packed Material Vertices + Software VRS** 管线下的 GPU 耗时进行逐项拆解与实证优化。

## 实验环境与统一基准口径

- **硬件与系统**：Windows ARM64，Qualcomm Adreno X1-85 GPU
- **构建配置**：`Release`（关闭 RHI Debug 与 Shader Debug 符号），分辨率 `1280×720`，隐藏窗口
- **测试命令**：
  ```powershell
  xmake run sun_temple game/assets/sun_temple/source --clusters --cluster-packed-attributes --cluster-software-vrs --benchmark --frames 150 --capture <png> --capture-visibility <vis64> --profile-output <json>
  ```
- **统计口径**：
  - 每次运行 150 帧，跳过前 30 帧预热，统计第 `30 ~ 149` 帧（共 120 帧）的稳态均值，并记录第 73 帧单帧样本。
  - 每个实验连续独立运行 **3 次**，同时记录 **中位 Run 的 13 阶段拆解** 与 **3 次运行均值**，消除单次系统调度抖动。
  - **正确性门禁**：每轮实验均须通过 `xmake run utest "[gpu_clusters]"`（6 个测试用例、515 条断言），并对比第 3 帧导出的 `.png` 截图、`.vis64` 64 位共享可见性缓冲与 `.vis64.rates` VRS 采样率图。

---

## Baseline（实验 0：`exp0_baseline`）

| 执行顺序 | Pass 阶段 | 初始报告稳态均值 | `exp0_baseline` 中位 Run 稳态均值 | `exp0_baseline` 3 次均值 | `exp0_baseline` 第 73 帧 |
|---:|---|---:|---:|---:|---:|
| 1 | 清屏、清 VisBuffer | 0.203 ms | 0.199 ms | 0.202 ms | 0.194 ms |
| 2 | Main 剔除、生成派发参数 | 0.098 ms | 0.094 ms | 0.096 ms | 0.090 ms |
| 3 | Main 分桶、排序、写列表 | 0.075 ms | 0.078 ms | 0.075 ms | 0.074 ms |
| 4 | Main 不透明硬光栅 | 1.392 ms | 1.388 ms | 1.371 ms | 1.338 ms |
| 5 | Main Masked 硬光栅 | 0.030 ms | 0.026 ms | 0.026 ms | 0.024 ms |
| 6 | Main 软光栅 | 0.219 ms | 0.208 ms | 0.210 ms | 0.195 ms |
| 7 | Main Hi-Z | 0.192 ms | 0.190 ms | 0.190 ms | 0.184 ms |
| 8 | Post 复查、生成派发参数 | 0.040 ms | 0.039 ms | 0.039 ms | 0.038 ms |
| 9 | Post 软硬光栅补画 | 0.065 ms | 0.066 ms | 0.065 ms | 0.063 ms |
| 10 | VRS 材质 Resolve，输出 GBuffer | 1.735 ms | 1.645 ms | 1.651 ms | 1.608 ms |
| 11 | 下一帧用的 History Hi-Z | 0.188 ms | 0.187 ms | 0.181 ms | 0.177 ms |
| 12 | 延迟光照 | 0.330 ms | 0.334 ms | 0.326 ms | 0.315 ms |
| 13 | 天空盒 | 0.038 ms | 0.036 ms | 0.036 ms | 0.037 ms |
| | Pass 计时区间外 | 0.025 ms | 0.024 ms | 0.026 ms | 0.024 ms |
| | **GPU 整帧** | **4.632 ms** | **4.514 ms** | **4.493 ms** | **4.361 ms** |

---
## 实验 1 (`exp1_clear_vis_128bit`)：VisBuffer 清屏改为 1D 连续合并 128 位 `Store4`

- **目标阶段**：阶段 1 `清屏、清 VisBuffer`（基线 `0.199 ~ 0.203 ms`，其中 `ClusterClearVisibility` 占 `0.201 ms`）。
- **假设 (Hypothesis)**：
  - 原 `ClearCS` 采用 `[numthreads(8, 8, 1)]` 二维线程块，每个线程调用 64 位 `visibility.Store2(addr, uint2(NO_HIT, NO_HIT))` 清 1 个像素，整帧派发 `921,600` 个线程。
  - 由于 `visibility` 是按行线性排布的一维缓冲 (`(y * width + x) * 8`)，一个 `8×8` 线程组（64 线程 Wave）在单次执行中跨越了 8 个不同的屏幕行，行间步幅高达 `1280 × 8 = 10,240 Bytes`，导致同一 Wave 的写操作分散在 8 条互不相邻的缓存行上，且仅使用 64 位窄写指令。
  - **预期**：将 `ClearCS` 改为一维 `[numthreads(64, 1, 1)]`，每个线程使用 128 位 `visibility.Store4` 连续清 2 个相邻像素（尾部奇数像素回退 `Store2`）。这样单个 64 线程 Wave 一次性连续写入 `1024 Bytes`（8 条完整相邻缓存行），总派发线程数减半（`921,600 -> 460,800`），阶段 1 耗时应下降 30% 以上。
- **实现改动**：
  - [cluster_raster.hlsl](file:///C:/renderer/assets/shaders/cluster_raster.hlsl#L52-L63)：`ClearCS` 改为 `[numthreads(GROUP_SIZE, 1, 1)]`，按 `pair_index * 2` 执行 16 字节对齐的 `Store4`。
  - [gpu_cluster_pass.cpp](file:///C:/renderer/engine/function/render/render_pass/gpu_cluster_pass.cpp#L467-L471)：按 `clear_pairs = (extent.width * extent.height + 1) / 2` 计算一维分块派发尺寸。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"`：6 个用例、515 条断言全部通过（包含 `129×127`、`3×65`、`1×1` 等奇数尺寸边界）。
  - 产物校验：`PNG: EXACT_MATCH`、`VIS: EXACT_MATCH`、`RATES: EXACT_MATCH`。
  - 性能对比（3 轮 150 帧采样）：
    - **阶段 1 (`清屏、清 VisBuffer`)**：中位 Run 稳态均值从 **`0.199 ms` 降至 `0.124 ms`**（3 次均值从 `0.202 ms` 降至 `0.127 ms`，第 73 帧从 `0.194 ms` 降至 `0.123 ms`），**单项耗时降低 `0.075 ms` (-37.7%)**，CS 调用数从 `921,600` 降至 `460,800`。
    - **GPU 整帧**：中位 Run 稳态均值从 **`4.514 ms` 降至 `4.408 ms`**（3 次均值从 `4.493 ms` 降至 `4.445 ms`）。
- **结论**：**假设成立，保留改动**。

---
## 实验 2 (`exp2_vrs_quad_coalesce`)：VRS Resolve 阶段用 `QuadReadAcross*` 广播 `PSOutput` 由各像素各自写 UAV

- **目标阶段**：阶段 10 `VRS 材质 Resolve，输出 GBuffer`（基线 `1.645 ~ 1.735 ms`）。
- **假设 (Hypothesis)**：
  - 在 `ShadePackedVrsPS` 中，每个 2×2 Quad 的 Leader 像素完成 `shade_cluster_pixel()` 后，会通过 `for (uint other = 0; other < 4; ++other)` 循环替同一 Quad 内合并的 Follower 像素执行多次 `store_gbuffer` UAV 写入，而 Follower 像素提前 `return`；同时为校验 `hit.x` 一致性，Follower 与 Leader 还会调用 `visible_primitive()` 重复读取 `visible_pixels` Buffer。
  - **猜想**：若不让 Follower 提前 `return`，而是在 Leader 求值完成后通过 36 条 `QuadReadAcrossX/Y/Diagonal` 将 `PSOutput`（3 个 `float4`）广播给 Follower，再由 4 个 Lane 同时各执行 1 次 `store_gbuffer(pixel, surface)`，是否能通过合并 UAV 写提升吞吐？
- **实现改动**：
  - 在 `cluster_vrs.hlsl` 中对 `hit.x` 和 `surface.{albedo_ao, normal_roughness, material_emission}` 执行 `QuadReadAcrossX/Y/Diagonal`，所有有效 Lane 在末尾统一写各自的 `pixel`。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"` 全部通过，`PNG / VIS / RATES` 均 `EXACT_MATCH`。
  - 性能对比（3 轮 150 帧采样）：
    - **阶段 10 (`VRS 材质 Resolve`)**：中位 Run 稳态均值从 **`1.645 ms` 升至 `1.837 ms`**（3 次均值 `1.830 ms`，劣化 `+0.180 ms`）。
    - **原因分析**：在 Adreno X1-85 架构上，让 Follower 线程在 `if (leader != corner)` 处提前 `return` 能让硬件立即释放/跳过已终止的子块并显著降低寄存器存活周期；而为了在末尾合并 UAV 写引入 36 次 `float4` 级 `QuadReadAcross` 跨通道寄存器洗牌，并强制 Follower 保持存活跨越整个纹理采样与材质求值块，反而增加了寄存器压力和指令开销。
- **结论**：**假设证伪，回退该改动**，并在实验 3 中保留 Follower 提前 `return` 机制，仅消除冗余的 `visible_primitive()` 全局内存读取。

---
## 实验 3 (`exp3_vrs_no_redundant_vis_reads`)：保留 Follower 提前退出，消除 VRS Resolve 中冗余的 `visible_primitive` 全局读取

- **目标阶段**：阶段 10 `VRS 材质 Resolve，输出 GBuffer`（基线 `1.645 ~ 1.735 ms`）。
- **假设 (Hypothesis)**：
  - 基于实验 2 的发现，Adreno X1-85 上保留 Follower 像素在 `shade_cluster_pixel` 之前的提前 `return` 至关重要。
  - 进一步审计 [gpu_cluster_pass.cpp](file:///C:/renderer/engine/function/render/render_pass/gpu_cluster_pass.cpp#L766-L779) 与 [cluster_vrs.hlsl](file:///C:/renderer/assets/shaders/cluster_vrs.hlsl#L47-L67) 可知：`use_vrs_history` 仅在当帧与历史帧的几何、相机矩阵、实例矩阵、材质参数及光栅选项 100% 逐字节相同时才置为 `1`；且 `ClassifyVrsRatesCS` 在生成 `vrs_rates` 时已经严格校验了 `a.primitive != NO_HIT && a.primitive == b.primitive`。
  - 因此，在 `ShadeVrsPS` / `ShadePackedVrsPS` 中：
    1. Follower 像素在 `leader != corner` 时再次调用 `visible_primitive(origin + corner_offset(leader)) == hit.x` 发起的全局 Buffer 读取是完全冗余的；
    2. Leader 像素在写回合并像素循环中对每个 Follower 再次调用 `visible_primitive(destination) == hit.x` 发起的 1~3 次全局 Buffer 读取同样完全冗余。
  - **预期**：直接根据 `leader != corner` 提前返回，并在 Leader 循环中直接按 `representative(rate, other) == corner` 写出 GBuffer，可在保持 100% 相同输出的前提下消除每个 Quad 额外的 2~6 次 `visible_pixels` 随机内存读取，显著降低阶段 10 耗时。
- **实现改动**：
  - [cluster_vrs.hlsl](file:///C:/renderer/assets/shaders/cluster_vrs.hlsl#L84-L109)：移除 `shade_vrs_pixel()` 中 Follower 分支与 Leader 写回循环里的冗余 `visible_primitive()` 调用。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"`：6 个用例、515 条断言全部通过。
  - 产物校验：`PNG: EXACT_MATCH`、`VIS: EXACT_MATCH`、`RATES: EXACT_MATCH`。
  - 性能对比（3 轮 150 帧采样，叠加实验 1）：
    - **阶段 10 (`VRS 材质 Resolve`)**：中位 Run 稳态均值从 **`1.645 ms` 降至 `1.577 ms`**（3 次均值从 `1.651 ms` 降至 `1.582 ms`，第 73 帧从 `1.608 ms` 降至 `1.537 ms`），**单项耗时降低 `~0.070 ms`**（相比初始报告 `1.735 ms` 降低 `0.158 ms`）。
    - **GPU 整帧**：中位 Run 稳态均值降至 **`4.345 ms`**，3 次均值降至 **`4.333 ms`**（3 轮分别为 `4.345 ms`、`4.304 ms`、`4.350 ms`）。
- **结论**：**假设成立，保留改动**。

---
## 实验 4 (`exp4_shading_precompute_det`)：预计算实例矩阵行列式符号并按需延迟计算切线空间

- **目标阶段**：阶段 10 `VRS 材质 Resolve，输出 GBuffer`（实验 3 后为 `1.577 ms`）。
- **假设 (Hypothesis)**：
  - 在 [cluster_shading.hlsl](file:///C:/renderer/assets/shaders/cluster_shading.hlsl#L49-L64) 的 `shade_cluster_pixel()` 中，每个像素无条件对三个顶点的切线执行插值、`mul((float3x3)model, tangent.xyz)` 变换，并在逐像素执行 3×3 矩阵行列式 `determinant((float3x3)model) < 0.0 ? -1.0 : 1.0`（包含 12 次乘法和 5 次加减），而后再调用 `evaluate_material()`。
  - 同时 `const float3x3 normal_transform = transpose((float3x3)item.inverse_model); mul(normal_transform, normal)` 可直接简化为 `mul(normal, (float3x3)item.inverse_model)`。
  - [gpu_cluster_pass.cpp](file:///C:/renderer/engine/function/render/render_pass/gpu_cluster_pass.cpp#L50-L55) 的 `ClusterMaterialInstance` 结构体已有 `uint32_t padding[3]` 闲置字段。
  - **预期**：在 CPU 组装 `ClusterMaterialInstance` 时预计算每个实例 3×3 模型矩阵的行列式符号位存入 `tangent_sign`，并在 PS 中仅当 `material.parameters.use_normal_map > 0.5` 时才插值和变换世界空间切线，可消除全屏逐像素行列式计算及无贴图材质的切线计算。
- **实现改动**：
  - [gpu_cluster_pass.cpp](file:///C:/renderer/engine/function/render/render_pass/gpu_cluster_pass.cpp#L50-L63)：在 `ClusterMaterialInstance` 中利用空闲 padding 槽位存储 `float tangent_sign`。
  - [cluster_material.hlsli](file:///C:/renderer/assets/shaders/cluster_material.hlsli#L15-L20)、[cluster_shading.hlsl](file:///C:/renderer/assets/shaders/cluster_shading.hlsl#L55-L66)：使用 `item.tangent_sign` 替代 `determinant((float3x3)model)`，并将切线插值与矩阵乘法移入 `if (material.parameters.use_normal_map > 0.5)` 分支内。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"`：6 个用例、515 条断言全部通过。
  - 产物校验：`PNG: EXACT_MATCH`、`VIS: EXACT_MATCH`、`RATES: EXACT_MATCH`。
  - 性能对比（3 轮 150 帧采样，叠加实验 1、3）：
    - **阶段 10 (`VRS 材质 Resolve`)**：中位 Run 稳态均值从 **`1.577 ms` 进一步降至 `1.557 ms`**（3 次均值从 `1.582 ms` 降至 `1.558 ms`，第 73 帧从 `1.537 ms` 降至 `1.510 ms`），**再降 `0.020 ~ 0.027 ms`**。
    - **GPU 整帧**：3 轮稳态均值高度稳定，分别为 `4.325 ms`、`4.323 ms`、`4.324 ms`（3 次均值 **`4.324 ms`**，第 73 帧 **`4.130 ms`**）。
- **结论**：**假设成立，保留改动**。

---
## 实验 5 (`exp5_precompute_local_to_clip`)：将 `ClusterInstances` 替换为预乘 `local_to_clip` 并在 `ClusterMaterialInstance` 中附带 3×3 `model`

- **目标阶段**：阶段 4 `Main 不透明硬光栅` 与阶段 10 `VRS 材质 Resolve`。
- **假设 (Hypothesis)**：
  - 尝试在 CPU 上传 `ClusterInstances` (`models`, `t2`) 时直接写入 `model * view_projection`，同时把 `ClusterMaterialInstance` 从 80 字节扩展到 112 字节以額外保存 `model` 的前三行（供 `ShadePackedVrsPS` 变换世界切线使用）。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"` 6 个用例 515 条断言全部通过，且 `PNG / VIS / RATES` 均 `EXACT_MATCH`（证明 C++ DirectXMath 行优先 `model * view_projection` 与 HLSL 列优先 `mul(view_projection, model)` 在该管线下精度完全一致）。
  - 但性能对比显示：
    - 阶段 4 (`Main 不透明硬光栅`) 中位 Run 虽微降至 `1.340 ms`（3 次均值 `1.372 ms`），证明硬光栅主要受限于光栅化 + 64 位原子 `InterlockedMin64` 争用而非 VS 中的常驻 `b0` 矩阵乘；
    - 阶段 10 (`VRS 材质 Resolve`) 从 **`1.557 ms` 回升至 `1.659 ms`**（劣化 `+0.100 ms`），原因是 `ClusterMaterialInstance` 从 80B 膨胀到 112B 破坏了 L1/L2 StructuredBuffer 的缓存行利用率，导致全屏 PS 随机读取材质实例的带宽成本上升。
- **结论**：**假设证伪（结构体膨胀代价大于 ALU 节省），回退实验 5 改动**。

---
## 实验 6 & 6b (`exp6_compact_material_instance_48b` / `exp6b_aligned_material_instance_64b`)：紧致化并对齐 `ClusterMaterialInstance` 至 64B 单缓存行

- **目标阶段**：阶段 10 `VRS 材质 Resolve，输出 GBuffer` 及 CPU->GPU 每帧材质实例上传量。
- **假设 (Hypothesis)**：
  - 原 `ClusterMaterialInstance` 为 80 字节（完整 `Mat4 inverse_model` 64B + `material_index` 4B + `tangent_sign` 4B + `padding` 8B），而 Shader 仅使用 `inverse_model` 的前 3 行 (`float3x3`)。
  - **实验 6 (48B)**：将结构体压缩为 3 个 `float4`（48B），将 `material_index` 与 `tangent_sign` 塞入 `.w` 分量。
  - **实验 6b (64B)**：由于 48B 不是 64B 缓存行的整数约数（每 3 个元素中有 2 个跨越两条 64B 缓存行边界），进一步将结构体对齐至 **64 字节**（恰为 1 条 64B 缓存行，比原 80B 缩减 20% 且彻底消除跨缓存行读取）。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"` 全部通过，`PNG / VIS / RATES` 均 `EXACT_MATCH`。
  - 性能对比：
    - `exp6 (48B)` 中阶段 10 均值为 `1.598 ms`（非对齐跨缓存行抵消了带宽收益），但单次最佳帧达到 `4.280 ms`（228.6 FPS）。
    - `exp6b (64B)` 对齐到 64B 缓存行后，阶段 10 稳态均值回落至 **`1.560 ms`**（Run 3 整帧 `4.316 ms`），同时每实例上传体积减少 20%。
- **结论**：**保留 64 字节单缓存行对齐的 `ClusterMaterialInstance` 布局**。

---
## 实验 7 (`exp7_hiz_load4_tail_batch_fast_pad`)：Hi-Z Mip0 128 位 `Load4` 合并读 + 填充区快速直写 + 尾部 2~3 级 Mip 单次合并派发

- **目标阶段**：阶段 7 `Main Hi-Z` (`0.190 ms`)、阶段 11 `History Hi-Z` (`0.187 ms`) 及 `Pass 计时区间外` (`0.024 ms`)。
- **假设 (Hypothesis)**：
  1. **128 位 `Load4` 合并读**：`reduce_visibility_depth()` 原先对每个 2×2 像素块发起 4 次独立的 32 位 `visibility.Load((y * width + x) * 8 + 4)`。由于 `first.x = pixel.x * 2` 恒为偶数，同一行的两个相邻 64 位可见性像素正好对齐在同一个 16 字节边界上。改用单条 `visibility.Load4` 即可一次读出同行两个像素并提取 `.y` 和 `.w` 深度，将 Buffer Load 指令数减半（4 次降为 2 次）。
  2. **2 的幂次填充区快速直写**：`get_hi_z_texture_info({1280, 720})` 将半分辨率 `640×360` 向上取整至 `1024×512`（共 `524,288` 纹素，其中 **56% 的线程组**位于 `[640..1024) × [360..512)` 视口外填充区）。原实现让这 56% 的填充区线程组同样写入 `groupshared tile_depths` 并经历 3 次 `GroupMemoryBarrierWithGroupSync()` 同步屏障。利用线程组一致的 `SV_GroupID` 判定 `group.x * 16 >= extent.x || group.y * 16 >= extent.y`，命中时直接向 Mip 0~3 写出 `1.0f` 并返回，可为 56% 的线程组彻底省去共享内存读写和 3 道组内屏障。
  3. **尾部 2~3 级 Mip 单次合并派发**：`1024×512` 共 11 级 Mip（`0..10`）。原 `build_pyramid` 仅在剩余层数 `>= 4` 时才走批量归约，导致最后 3 层（`Mip8`、`Mip9`、`Mip10`）退化为 **3 个独立的 Compute Pass 和 3 道 UAV 屏障**（两套金字塔合计多出 4 个冗余 Pass，耗时约 `0.036 ms`）。新增 `ReduceHiZ2CS` / `ReduceHiZ3CS` 与 `ReduceVisibilityHiZ2CS` / `ReduceVisibilityHiZ3CS`，使尾部任意剩余 2~3 层均在单次 `_Mip8` Pass 内完成归约。
- **实现改动**：
  - [hi_z_batch.hlsli](file:///C:/renderer/assets/shaders/hi_z_batch.hlsli)、[hi_z.hlsl](file:///C:/renderer/assets/shaders/hi_z.hlsl)、[cluster_hi_z.hlsl](file:///C:/renderer/assets/shaders/cluster_hi_z.hlsl)：实现 `Load4` 双像素深度读取、基于 `SV_GroupID` 的填充区快速路径及 2/3/4 层批量归约入口。
  - [gpu_cluster_pass.h](file:///C:/renderer/engine/function/render/render_pass/gpu_cluster_pass.h)、[gpu_cluster_pass.cpp](file:///C:/renderer/engine/function/render/render_pass/gpu_cluster_pass.cpp)：按 `mip_count = std::min(4u, history_info.mip_levels - mip)` 选择 1~4 层归约 Pipeline，每座 Hi-Z 金字塔由 5 个 Pass 缩减为 3 个 Pass。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"`：6 个用例、515 条断言全部通过（包含 `Batched cluster Hi-Z preserves max depth at every level` 对 `{1,1}`、`{3,65}`、`{129,127}` 所有层级的逐纹素精确比对）。
  - 产物校验：`PNG: EXACT_MATCH`、`VIS: EXACT_MATCH`、`RATES: EXACT_MATCH`。
  - 性能对比（3 轮 150 帧采样）：
    - **阶段 7 (`Main Hi-Z`)**：从 **`0.190 ms` 降至 `0.165 ms`**（降低 **`0.025 ms`**）。
    - **阶段 11 (`History Hi-Z`)**：从 **`0.187 ms` 降至 `0.172 ms`**（降低 **`0.015 ms`**）。
    - **`Pass 计时区间外`**：因消除了 4 个尾部 Compute Pass 及其区间间隔，从 **`0.024 ms` 降至 `0.017 ms`**（降低 **`0.007 ms`**）。
    - **GPU 整帧**：中位 Run 稳态均值降至 **`4.287 ms`**（Run 2 达 **`4.251 ms` / 231.1 FPS**，第 73 帧 **`4.058 ms`**）。
- **结论**：**假设成立，保留全部三项 Hi-Z 优化**。

---
## 实验 8 (`exp8_history_hiz_reuse_main_when_no_post`)：在 `ReduceHistoryHiZ4CS` 内动态分支拷贝 `ClusterMainHiZ`

- **目标阶段**：阶段 11 `下一帧用的 History Hi-Z`（实验 7 后为 `0.172 ms`）。
- **假设 (Hypothesis)**：
  - 在 `ClusterHistoryHiZ_Mip0` 中判断 `(post_raster_counts[0] | post_raster_counts[1] | post_raster_counts[2]) == 0`：若 Post 阶段无补画，则不读取 7.37 MB 的 64 位 `visibility` 并跳过 `groupshared` 归约，改为直接从 `ClusterMainHiZ` 的 Mip 0~3 拷贝纹素到 `ClusterHistoryHiZ`。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"` 全部通过，`PNG / VIS / RATES` 均 `EXACT_MATCH`。
  - 性能分析：阶段 11 的 3 次均值仅微降至 `0.169 ms`（Run 3 中 `0.156 ms`），原因是该方案仍然在 `_Mip0` 派发了全部 `524,288` 个线程并对 `ClusterHistoryHiZ` 执行了全量 `1.4 MB` 的 UAV 纹理写入，以及后续 `_Mip4`、`_Mip8` 的重复归约。
- **结论**：**Shader 内拷贝仍保留了全量线程派发与 UAV 写带宽，收益有限；进而提出实验 9：直接令 `ClusterMainHiZ` 原地构建于 `frame->next_hi_z`，并在 `post_counts == 0` 时通过 `dispatch_indirect(0, 0, 0)` 彻底跳过阶段 11 的 GPU 计算**。

---
## 实验 9 (`exp9_inplace_next_hiz_indirect_skip`)：`ClusterMainHiZ` 原地写入 `frame->next_hi_z`，Post 无补画时通过 `dispatch_indirect(0,0,0)` 彻底跳过 History Hi-Z 计算

- **目标阶段**：阶段 11 `下一帧用的 History Hi-Z`（实验 7 后为 `0.172 ms`）及显存分配。
- **假设 (Hypothesis)**：
  - 深入分析两阶段 Hi-Z 的资源生命周期：
    1. 阶段 2 (`ClusterClassify`) 仅读取 `frame->previous_hi_z`（即 `history_textures_[history_read_index_]`）；
    2. 阶段 7 (`ClusterMainHiZ`) 原先写入一张独立的临时纹理 `"ClusterMainHiZ"`，该纹理仅在阶段 8 (`ClusterCullDeferredPost`) 中被读取一次，之后整帧不再使用；
    3. 阶段 9 (`Post 软硬光栅补画`) 将通过复查的补画 Cluster 追加写入 `visibility`；
    4. 阶段 11 (`ClusterHistoryHiZ`) 再从 `visibility` 重新构建整座 11 层金字塔写入 `frame->next_hi_z`（即 `history_textures_[history_read_index_ ^ 1]`）。
  - **核心洞察**：
    - 阶段 7 (`ClusterMainHiZ`) 完全可以直接原地构建到 `frame->next_hi_z`（并在 RDG Blackboard 中将 `"ClusterMainHiZ"` 关联为同一纹理节点的别名，保持原有图查询契约），直接省去一张 `1024×512` 11 级 Mip 的 R32F 临时纹理；
    - 更关键的是，当阶段 8 统计出 `(post_counts[0] | post_counts[1] | post_counts[2]) == 0`（Post 阶段无任何新增补画 Cluster）时，阶段 9 不会修改 `visibility` 的任何像素，此时 `frame->next_hi_z` 中由阶段 7 构建好的 11 层 Hi-Z 金字塔 **已经是最终的最新状态**！
    - 因此，由 `BuildPostRasterDispatchCS` 在 `post_counts == 0` 时为阶段 11 写入 `(0, 0, 0)` 的间接派发参数（`post_counts > 0` 时写入正常线程组尺寸以更新补画深度），即可在稳态及无新增遮挡暴露帧中将阶段 11 的 GPU 计算线程数降为 **0**。
- **实现改动**：
  - [rdg_builder.h](file:///C:/renderer/engine/function/render/graph/rdg_builder.h#L31)：在 `RDGBlackBoard` 增加 `alias_texture()` 支持同一纹理节点的多名称索引。
  - [cluster_raster.hlsl](file:///C:/renderer/assets/shaders/cluster_raster.hlsl#L469-L486)：在 `BuildPostRasterDispatchCS` 中根据 `has_post` 向 `software_dispatch` 偏移 `12..48` 字节写入 `ClusterHistoryHiZ` 各批次的间接派发参数（无补画时为 `(0,0,0)`）。
  - [gpu_cluster_pass.cpp](file:///C:/renderer/engine/function/render/render_pass/gpu_cluster_pass.cpp#L641-L760)：`ClusterMainHiZ` 直接复用 `frame->next_hi_z`，`ClusterHistoryHiZ` 改为 `record_indirect_dispatch` 消费上述间接派发参数。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"`：6 个用例、515 条断言全部通过（包含相机位移动态遮挡暴露复查与补画用例、双面 Alpha 镂空跨帧移动用例，以及 `ClusterMainHiZ` / `ClusterHistoryHiZ` 逐级读回比对用例）。
  - 产物校验：`PNG: EXACT_MATCH`、`VIS: EXACT_MATCH`、`RATES: EXACT_MATCH`。
  - 性能对比（3 轮 150 帧采样）：
    - **阶段 11 (`下一帧用的 History Hi-Z`)**：从 **`0.188 ms`（实验 7 后 `0.172 ms`）骤降至 `0.032 ms`**（第 73 帧 **`0.031 ms`**），**单项耗时削减 `0.156 ms` (-83.0%)**！
    - **GPU 整帧**：中位 Run 稳态均值降至 **`4.165 ms`**（235.2 FPS，第 73 帧 **`4.060 ms`**），Run 3 更是达到 **`4.116 ms`（237.5 FPS）**，3 次均值降至 **`4.240 ms`**。
- **结论**：**假设完全成立，取得重大收益，保留改动**。

---
## 实验 10 (`exp10_deferred_lighting_load`)：延迟光照将 GBuffer `.Sample` 替换为 `.Load`

- **目标阶段**：阶段 12 `延迟光照`（当前 `0.320 ~ 0.330 ms`）。
- **假设 (Hypothesis)**：
  - `DeferredLighting_Pass` 为全屏 1:1 像素着色，尝试将 3 张 GBuffer 的 `.Sample(g_sampler, input.uv)` 替换为 `.Load(int3(int2(input.position.xy), 0))`。
- **验证与实验结果**：
  - 性能对比：阶段 12 3 次均值 `0.335 ms`（与修改前 `0.326 ms` 相比无正向收益，Adreno 硬件纹理采样单元对 1:1 2D 采样已具备全速吞吐），且由于硬件采样器的定点 UV 亚纹素舍入与 `int2(position.xy)` 存在极少量 1-LSB 差异，导致 `PNG` 字节哈希出现微小差异（`VIS` 与 `RATES` 仍完全一致）。
- **结论**：**假设证伪，为保持 100% 逐字节 `PNG: EXACT_MATCH`，回退实验 10 改动**。

---
## 实验 11 (`exp11_skip_redundant_clearpass`)：在全屏延迟光照覆盖路径下跳过冗余 `ClearPass` 并将 Color LoadOp 设为 `DONT_CARE`

- **目标阶段**：阶段 1 `ClearPass`、阶段 12 `延迟光照` 及 `Pass 计时区间外`。
- **假设 (Hypothesis)**：
  - 原 `RenderSystem::build_frame()` 在每帧开头无条件创建 `ClearPass` 清空 `color` (`BackBuffer` / `SceneColor`)，随后在阶段 12 `DeferredLighting_Pass` 中以 `ATTACHMENT_LOAD_OP_LOAD` 重新加载 `color` 并绘制不透明、无混合、无深度测试的全屏三角形将其 100% 覆盖。
  - 在 Adreno 等基于 Tile / GMEM 的架构上，`ATTACHMENT_LOAD_OP_LOAD` 会迫使驱动在进入 Render Pass 时将主存中的 RT 加载回片上缓存；同时帧首独立的 `ClearPass` 也多出一次 `ClearRenderTargetView` 和 Render Pass 切换。
  - **预期**：将 `DeferredLighting_Pass` 的 Color LoadOp 改为 `ATTACHMENT_LOAD_OP_DONT_CARE`，并在 `cluster_scene || gpu_scene` 激活时跳过帧首冗余的 `ClearPass`，可消除冗余 RT 清屏与 GMEM 加载。
- **实现改动**：
  - [deferred_lighting_pass.cpp](file:///C:/renderer/engine/function/render/render_pass/deferred_lighting_pass.cpp#L363)：Color LoadOp 改为 `ATTACHMENT_LOAD_OP_DONT_CARE`。
  - [render_system.cpp](file:///C:/renderer/engine/function/render/render_system/render_system.cpp#L614-L622)：仅在 `!cluster_scene && !gpu_scene` 时创建 `ClearPass`。
- **验证与实验结果**：
  - `utest "[pbr],[rdg]"`（15 个用例、199 条断言）与 `utest "[gpu_clusters]"`（6 个用例、515 条断言）全部通过。
  - 产物校验：`PNG: EXACT_MATCH`、`VIS: EXACT_MATCH`、`RATES: EXACT_MATCH`。
  - 性能对比（3 轮 150 帧采样）：
    - **GPU 整帧**：3 次运行稳态均值分别降至 **`4.061 ms`（242.1 FPS，第 73 帧 `3.946 ms`）**、`4.212 ms`、**`4.172 ms`（第 73 帧 `4.008 ms`）**；3 次均值从实验 9 的 `4.240 ms` 进一步降至 **`4.148 ms`**（相比初始基线降低 **`0.345 ~ 0.484 ms`**）。
- **结论**：**假设成立，保留改动**。

---
## 实验 12 (`exp12_finer_hardware_depth_sort`)：细化硬光栅对数深度分桶分辨率以消除远近 Cluster 混桶导致的 Overdraw

- **目标阶段**：阶段 4 `Main 不透明硬光栅`（`1.370 ~ 1.392 ms`，`PS 调用: 1,891,764`）。
- **假设 (Hypothesis)**：
  - 审计 [cluster_raster.hlsl](file:///C:/renderer/assets/shaders/cluster_raster.hlsl#L294-L302) 的 `hardware_sort_key(Projection p)` 发现：
    - 原实现采用 `DEPTH_BUCKETS = 20, AREA_BUCKETS = 4`，深度桶索引为 `uint(-log2(1.0 - saturate(p.nearest)))`。
    - 在透视投影下（Sun Temple `near = 0.1f, far = 500.0f`），`1.0 - z_ndc ≈ near / z_view`，即每个整数桶跨度对应观察空间深度整整 **2 倍（100%）** 的区间！
    - 整个 Sun Temple 室内走廊（`z_view = 3.2m ~ 102.4m`）的全部几何实际上只落入了 `5 ~ 9` 号这 **5 个深度桶**中（其余 15 个深度桶几乎为空）。
    - 更严重的是，在同一个跨度达 2 倍距离的深度桶内（例如 `25.6m ~ 51.2m`），排序次键为 `coverage`（屏幕投影面积从大到小）。这导致 **`50m` 处的大面积背景墙体 (`coverage = 0`) 被排在了 `26m` 处的中小面积前景柱子/雕像 (`coverage = 2, 3`) 之前绘制**，从而使硬件 Early-Z 无法拦截背景墙体，产生大量无效的 PS 执行与 64 位原子 `InterlockedMin64` 争用。
  - **预期**：将 `DEPTH_BUCKETS` 从 `20` 提升至 `32`（刚好填满 `ReserveRasterRangesCS` 的 128 个线程槽位 `32 × 4 = 128`），并将 `-log2(1.0 - p.nearest)` 乘以 `2.5` 倍率（在 `0.1m ~ 713m` 范围内提供 2.5 倍更细的深度切分），同时由于 `InterlockedMin64` 比较的是 `(depth << 32) | original_primitive_id`，绘制顺序优化将保持 `.vis64` 和 `.png` 100% 逐字节一致，但显著削减 `ClusterHardwareRasterMain` 的 PS 调用数与耗时。
- **实现改动**：
  - [gpu_cluster_pass.cpp](file:///C:/renderer/engine/function/render/render_pass/gpu_cluster_pass.cpp#L25)：`hardware_sort_buckets` 调整为 `32 * 4`。
  - [cluster_raster.hlsl](file:///C:/renderer/assets/shaders/cluster_raster.hlsl#L36-L308)：`DEPTH_BUCKETS` 设为 `32`，`hardware_sort_key` 中对数深度乘以 `2.5`。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"`：6 个用例、515 条断言全部通过（含 `Cluster hardware indirect draws prioritize near depth then screen coverage` 排序用例）。
  - 产物校验：`PNG: EXACT_MATCH`、`VIS: EXACT_MATCH`、`RATES: EXACT_MATCH`。
  - 性能与硬件计数器对比（3 轮 150 帧采样）：
    - **硬件 PS 调用数 (`ClusterHardwareRasterMain`)**：从 **`1,891,764` 降至 `1,708,503`**，每帧减少 **`183,261` 次 PS 调用与 64 位原子写操作 (-9.7%)**！
    - **阶段 4 (`Main 不透明硬光栅`)**：中位 Run 稳态均值从 **`1.370 ms`（初始报告 `1.392 ms`）大幅降至 `1.239 ms`**（3 次均值 **`1.244 ms`**，第 73 帧 **`1.162 ms`**），**单项耗时削减 `0.131 ~ 0.153 ms`**！
    - **GPU 整帧**：3 轮稳态均值分别为 **`3.976 ms`（246.7 FPS，第 73 帧 `3.801 ms`）**、**`4.047 ms`（242.9 FPS，第 73 帧 `3.861 ms`）**、`4.101 ms`；3 次均值首次突破 4.05 ms 降至 **`4.041 ms`**！
- **结论**：**假设完全成立，硬件计数器直接证实 PS Overdraw 下降 18.3 万次/帧，保留改动**。

---
## 实验 13 (`exp13_depth64_area2_sort`)：将 128 个排序桶重新分配为 `64 深度桶 × 2 覆盖率桶`（5 倍对数深度分辨率）

- **目标阶段**：阶段 4 `Main 不透明硬光栅`（实验 12 后为 `1.239 ms`，`PS 调用: 1,708,503`）。
- **假设 (Hypothesis)**：
  - 实验 12 证明了加密深度分桶对硬件 Early-Z 拦截率有直接收益。
  - 在总桶数 `SORT_BUCKETS = 128` 不变的前提下，原 `AREA_BUCKETS = 4` 将同一深度切片内的 Cluster 拆成了 4 档面积。然而同一精细深度切片内的大多数相邻网格 Cluster 彼此不产生遮挡，拆成 4 档面积不仅占用了深度桶名额，还使同一 64 线程 Wave 内出现更多不同 `bin` 值，增加了 `CountRasterRangesCS` / `ScatterRasterRangesCS` 中 `while (WaveActiveAnyTrue(!done))` 的循环轮数。
  - **预期**：将 `128` 个排序桶重新分配为 **`DEPTH_BUCKETS = 64, AREA_BUCKETS = 2`**（以 `area >= 1/16` 区分大面积遮挡物与常规几何），并将 `-log2(1.0 - p.nearest)` 倍率提升至 **`5.0`**（深度分辨率达到基线的 5 倍，每桶仅跨度约 14.8% 观察距离），可进一步压低 `ClusterHardwareRasterMain` 的 PS 调用数与耗时。
- **实现改动**：
  - [gpu_cluster_pass.cpp](file:///C:/renderer/engine/function/render/render_pass/gpu_cluster_pass.cpp#L25)、[cluster_raster.hlsl](file:///C:/renderer/assets/shaders/cluster_raster.hlsl#L36-L308)：`DEPTH_BUCKETS = 64, AREA_BUCKETS = 2`，对数深度倍率设为 `5.0`。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"`：6 个用例、515 条断言全部通过。
  - 产物校验：`PNG: EXACT_MATCH`、`VIS: EXACT_MATCH`、`RATES: EXACT_MATCH`。
  - 性能与硬件计数器对比（3 轮 150 帧采样）：
    - **硬件 PS 调用数 (`ClusterHardwareRasterMain`)**：从实验 12 的 `1,708,503` **进一步降至 `1,590,438`**（相比基线 `1,891,764` 每帧减少 **`301,326` 次 PS 调用与 64 位原子写，降幅达 -15.9%**）！
    - **阶段 4 (`Main 不透明硬光栅`)**：3 次均值从 `1.244 ms` **进一步降至 `1.192 ms`**（Run 1 稳态均值 **`1.169 ms`**，第 73 帧 **`1.085 ms`**，相比初始报告 `1.392 ms` 降低 **`0.200 ~ 0.223 ms`**）！
    - **GPU 整帧**：3 轮稳态均值分别为 **`3.968 ms`（247.4 FPS，第 73 帧 `3.765 ms`）**、**`4.003 ms`**、**`4.010 ms`（第 73 帧 `3.755 ms`）**；**3 次运行均值降至 `3.994 ms`，正式突破 4.0 ms 大关**！
- **结论**：**假设完全成立，保留改动**。

---
## 实验 14 (`exp14_shifted_log_depth_and_parallel_reserve`)：`ReserveRasterRangesCS` 改为 128 线程并行加载/回写 + 探索对数深度偏移范围

- **目标阶段**：阶段 3 `Main 分桶、排序、写列表`（其中 `ClusterReserveRasterRangesMain` 占 `0.020 ms`）与阶段 4 `Main 不透明硬光栅`。
- **假设 (Hypothesis)**：
  1. 在 `ReserveRasterRangesCS` 的非三角形分桶路径 (`!binned`) 中，原实现仅让 `lane == 0` 单线程串行循环 128 次读取并写回全局 UAV `raster_bin_cursor[1..128]`，其余 127 个线程完全空转。改为由 128 个线程并行一次性合并读取 `raster_bin_cursor[1 + lane]` 存入 `groupshared hardware_prefix`、在片上共享内存完成前缀和后再由 128 个线程并行合并写回，可将 256 次串行全局 UAV 访问缩减为 2 次合并访问。
  2. 同时测试将对数深度曲线从 `octaves * 5.0` 偏移为 `max(0.0, octaves - 3.0) * 9.0`。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"` 全部通过，`PNG / VIS / RATES` 均 `EXACT_MATCH`。
  - 性能与计数器分析：
    - `ClusterReserveRasterRangesMain` 耗时从 **`0.020 ms` 降至 `0.012 ms` (-40%)**；
    - Run 1 中阶段 4 `ClusterHardwareRasterMain` 稳态均值降至 **`1.145 ms`**（第 73 帧 **`1.075 ms`**，整帧中位数 **`3.824 ms`**）；
    - 但硬件计数器显示 `max(0.0, octaves - 3.0) * 9.0` 的上限 `3.0 + 63/9.0 = 10.0` octaves（约 `102.4m`）使后院 `102.4m ~ 150m` 的几何被截断到了最后一个深度桶 `63`，导致 PS 调用数为 `1,603,730`（比实验 13 的 `1,590,438` 略多 1.3 万次）。
- **结论**：**保留 `ReserveRasterRangesCS` 的 128 线程共享内存并行加载/回写优化，并在实验 15 中将对数深度曲线调整为覆盖至 `205m` 的 `max(0.0, octaves - 2.0) * 7.0`，同时合并 `ClusterResetCullWork` 与 `ClusterResetRasterBinsMain`**。

---
## 实验 15 (`exp15_merge_reset_passes_and_depth_curve`)：合并 `ClusterResetCullWork` 与 `ClusterResetRasterBinsMain` 消除冗余 Pass

- **目标阶段**：阶段 2 `Main 剔除` 与阶段 3 `Main 分桶、排序、写列表`（原 `ClusterResetCullWork` 与 `ClusterResetRasterBinsMain` 各为一个独立的 Compute Pass，合计约 `0.018 ms` + 1 道额外 Pass 调度与 UAV 屏障）。
- **假设 (Hypothesis)**：
  - `ClusterResetCullWork`（仅 `dispatch(1,1,1)` 清零 `main.list[0]`、`deferred.list[0]` 和 `post_counts[0..2]` 共 5 个 `uint`）与 `ClusterResetRasterBinsMain`（`dispatch(1,1,1)` 128 线程清零 `main_bins` 游标）在数据依赖上完全独立，均只依赖于帧初参数。
  - **预期**：将 `ClusterResetRasterBinsMain` 合并进 `ClusterResetCullWork`（单次 128 线程组同时清零 `main.list[0]`、`deferred.list[0]`、`post_counts[0..2]` 和 `main_bins`），可直接省去 1 个 RDG Compute Pass 及其描述符绑定和同步屏障开销。
- **实现改动**：
  - [cluster_raster.hlsl](file:///C:/renderer/assets/shaders/cluster_raster.hlsl#L66-L78)、[gpu_cluster_pass.cpp](file:///C:/renderer/engine/function/render/render_pass/gpu_cluster_pass.cpp#L487-L497)：将 `main_bins` 清零合并入 `ResetClusterCullWorkCS`，移除 `ClusterResetRasterBinsMain` Pass。
- **验证与实验结果**：
  - `utest "[gpu_clusters]"`：6 个用例、515 条断言全部通过。
  - 产物校验：`PNG: EXACT_MATCH`、`VIS: EXACT_MATCH`、`RATES: EXACT_MATCH`。
  - 性能对比（3 轮 150 帧采样）：
    - **阶段 3 (`Main 分桶、排序、写列表`)**：中位 Run 从 `0.086 ms` 降至 **`0.076 ms`**（减去了独立 `ClusterResetRasterBinsMain` 的 `0.009 ms` 开销）。
    - **阶段 4 (`Main 不透明硬光栅`)**：中位 Run 稳态均值降至 **`1.128 ms`**（Run 1 达 **`1.064 ms`**，3 次均值 **`1.136 ms`**）。
    - **GPU 整帧**：3 轮稳态均值分别为 **`3.825 ms`（255.4 FPS，中位帧 `3.721 ms`）**、**`3.926 ms`（249.6 FPS）**、`4.064 ms`；**中位 Run 稳态均值降至 `3.926 ms`，3 次均值降至 `3.938 ms`**！
- **结论**：**假设成立，保留 Pass 合并改动**；同时对比实验 13 (`octaves * 5.0`, PS 调用 `1,590,438`) 与实验 15 (`max(0, octaves - 2) * 7.0`, PS 调用 `1,625,777`) 的硬件计数器可知，无偏移的 `octaves * 5.0` 能完整覆盖至 `620m`（`> far_plane = 500m`）而不使远景落入同一尾桶，因此在最终组合版（实验 16）中采用 `octaves * 5.0` + 全部已验证优化。

---
## 实验 16 & 16b (`exp16_final_combined` / `exp16b_verify_shifted_curve`)：最终整合验证与近中景加密深度曲线复测

- **目标阶段**：全管线整合验证与阶段 4 `Main 不透明硬光栅` 深度曲线 A/B 复测。
- **假设 (Hypothesis)**：
  - 对比无偏移 `octaves * 5.0`（实验 16，覆盖至 `620m`）与近中景加密 `max(0.0, octaves - 2.0) * 7.0`（实验 16b，将 64 个深度桶集中分配在 `0.4m ~ 205m` 近中景高像素覆盖区，并将 `> 205m` 远景微簇聚合到尾桶）：
  - 虽然 `octaves * 5.0` 的全图总 PS 调用数略少约 2.2%，但近中景单个 Cluster 的屏幕像素面积远大于 `> 205m` 的远景微簇，且 64 位原子 `InterlockedMin64` 的缓存行热点争用主要集中在近中景大面积重叠图元上；同时将 `> 205m` 远景微簇聚合在单一尾桶可减少 `CountRasterRangesCS` / `ScatterRasterRangesCS` 的 Wave 分支发散。
- **验证与实验结果**：
  - 全量单元测试 `xmake run utest`：**70 个测试用例、1,715 条断言 100% 通过**。
  - 产物校验：`PNG: EXACT_MATCH`、`VIS: EXACT_MATCH`、`RATES: EXACT_MATCH`。
  - A/B 对比（各 3 轮 150 帧独立采样）：
    - `exp16` (`octaves * 5.0`)：阶段 4 3 次均值 `1.296 ms`，整帧 3 次均值 `4.117 ms`（中位 Run `4.133 ms`）。
    - `exp16b` (`max(0.0, octaves - 2.0) * 7.0`)：阶段 4 3 次均值 **`1.142 ms`**（中位 Run **`1.109 ms`**，Run 1 **`1.093 ms`**），整帧 3 次均值 **`3.925 ms`**（中位 Run **`3.961 ms`**，Run 1 **`3.826 ms` / 255.7 FPS**，第 73 帧 **`3.634 ms`**），与实验 15（3 次均值 `3.938 ms`、中位 Run `3.926 ms`）高度吻合、稳定复现。
- **结论**：**证实近中景加密深度曲线 `max(0.0, octaves - 2.0) * 7.0` 具有稳定且显著的实测吞吐优势（阶段 4 快 `~0.15 ms`），作为最终方案保留**。

---

## 最终优化前后 13 阶段全面对比总表

| 执行顺序 | Pass 阶段 | 初始报告稳态均值 | 初始第 73 帧 | 本机基线 3 次均值 (`exp0`) | 优化后中位 Run (`exp16b`) | 优化后最佳稳态 Run (`exp16b` #1) | 优化后 3 次均值 (`exp16b`) | 优化后第 73 帧 (`exp16b` #1) | 相比初始报告变化 | 核心生效优化项 |
|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| 1 | 清屏、清 VisBuffer | 0.203 ms | 0.195 ms | 0.202 ms | **0.115 ms** | **0.106 ms** | **0.110 ms** | **0.101 ms** | **-0.093 ms (-45.8%)** | 1D 连续合并 128 位 `Store4` 清 VisBuffer + 跳过冗余 `ClearPass` |
| 2 | Main 剔除、生成派发参数 | 0.098 ms | 0.098 ms | 0.096 ms | **0.089 ms** | **0.091 ms** | **0.089 ms** | **0.081 ms** | **-0.009 ms (-9.2%)** | 合并 `ClusterResetRasterBinsMain` 至 `ClusterResetCullWork` |
| 3 | Main 分桶、排序、写列表 | 0.075 ms | 0.075 ms | 0.075 ms | **0.084 ms** | **0.076 ms** | **0.081 ms** | **0.075 ms** | +0.006 ms | 移除独立 Reset Pass，`ReserveRasterRangesCS` 改为 128 线程并行加载/回写 |
| 4 | Main 不透明硬光栅 | 1.392 ms | 1.384 ms | 1.371 ms | **1.109 ms** | **1.093 ms** | **1.142 ms** | **1.005 ms** | **-0.250 ~ -0.283 ms (-20.3%)** | `64 深度桶 × 2 覆盖率桶` + 近中景 7x 加密对数深度曲线（每帧减少 ~26~30 万次 PS 调用与 64 位原子争用） |
| 5 | Main Masked 硬光栅 | 0.030 ms | 0.025 ms | 0.026 ms | **0.025 ms** | **0.028 ms** | **0.026 ms** | **0.024 ms** | -0.004 ms | 64B 单缓存行对齐 `ClusterMaterialInstance` |
| 6 | Main 软光栅 | 0.219 ms | 0.207 ms | 0.210 ms | **0.222 ms** | **0.209 ms** | **0.215 ms** | **0.199 ms** | -0.004 ms | 保持亚像素一致与无裂缝光栅 |
| 7 | Main Hi-Z | 0.192 ms | 0.185 ms | 0.190 ms | **0.169 ms** | **0.165 ms** | **0.165 ms** | **0.150 ms** | **-0.027 ms (-14.1%)** | Mip0 128 位 `Load4` 合并读 + 56% 填充区线程块跳过屏障直写 + 尾部 2~3 层 Mip 合并单次派发 + 原地写 `next_hi_z` |
| 8 | Post 复查、生成派发参数 | 0.040 ms | 0.040 ms | 0.039 ms | **0.042 ms** | **0.040 ms** | **0.043 ms** | **0.039 ms** | +0.002 ms | `BuildPostRasterDispatchCS` 同步生成 History Hi-Z 条件间接派发参数 |
| 9 | Post 软硬光栅补画 | 0.065 ms | 0.063 ms | 0.065 ms | **0.064 ms** | **0.063 ms** | **0.064 ms** | **0.062 ms** | -0.001 ms | 保持原状 |
| 10 | VRS 材质 Resolve，输出 GBuffer | 1.735 ms | 1.612 ms | 1.651 ms | **1.620 ms** | **1.547 ms** | **1.577 ms** | **1.495 ms** | **-0.158 ~ -0.188 ms (-10.8%)** | 消除 Follower/Leader 冗余 `visible_primitive` 全局读取 + 预计算实例 3×3 行列式符号 + 按需延迟计算切线 + 64B 单缓存行对齐材质实例 |
| 11 | 下一帧用的 History Hi-Z | 0.188 ms | 0.182 ms | 0.181 ms | **0.033 ms** | **0.032 ms** | **0.033 ms** | **0.032 ms** | **-0.155 ms (-82.4%)** | `ClusterMainHiZ` 原地写入 `frame->next_hi_z`，Post 无补画时通过 `dispatch_indirect(0,0,0)` 完全跳过 GPU 线程派发 |
| 12 | 延迟光照 | 0.330 ms | 0.315 ms | 0.326 ms | **0.334 ms** | **0.324 ms** | **0.326 ms** | **0.320 ms** | -0.004 ms | Color LoadOp 改为 `ATTACHMENT_LOAD_OP_DONT_CARE` 避免 Tile GMEM 回读 |
| 13 | 天空盒 | 0.038 ms | 0.037 ms | 0.036 ms | **0.037 ms** | **0.036 ms** | **0.036 ms** | **0.036 ms** | -0.002 ms | 保持原状 |
| | Pass 计时区间外 | 0.025 ms | 0.024 ms | 0.026 ms | **0.017 ms** | **0.016 ms** | **0.016 ms** | **0.015 ms** | **-0.009 ms (-36.0%)** | 每帧总计消除 6 个冗余 Render/Compute Pass 及其间隔屏障（`ClearPass` ×1、`ClusterResetRasterBinsMain` ×1、两套 Hi-Z 尾部 `_Mip9/_Mip10` ×4） |
| | **GPU 整帧** | **4.632 ms** | **4.442 ms** | **4.493 ms** | **3.961 ms** | **3.826 ms** | **3.925 ms** | **3.634 ms** | **-0.707 ~ -0.806 ms (-15.3% ~ -17.4%)** | **整帧稳态从 4.632 ms 降至 3.826 ~ 3.961 ms（3 次均值 3.925 ms，吞吐达 247 ~ 255.7 FPS），且截图/VisBuffer/VRS 率 100% 逐字节一致** |

---

## 实验结论汇总（保留项 vs 证伪回退项）

### 已保留的优化项
1. **实验 1 (`exp1_clear_vis_128bit`)**：`ClearCS` 改为 1D `[numthreads(64,1,1)]` 连续合并 128 位 `Store4`（2 像素/线程），消除 2D 8×8 跨行 10KB 步幅缓存行抖动，CS 线程数减半（`921,600 -> 460,800`），阶段 1 耗时降低 `~0.08 ms`。
2. **实验 3 (`exp3_vrs_no_redundant_vis_reads`)**：基于 `use_vrs_history` 与 `ClassifyVrsRatesCS` 的不变式，在保留 Follower 提前 `return` 的前提下移除 `ShadeVrsPS` / `ShadePackedVrsPS` 中 Follower 与 Leader 写回循环里冗余的 2~6 次 `visible_primitive()` 全局读取，阶段 10 耗时降低 `~0.07 ms`。
3. **实验 4 & 6b (`exp4_shading_precompute_det` / `exp6b_aligned_material_instance_64b`)**：在 `ClusterMaterialInstance` 中预计算 3×3 模型矩阵行列式符号位替代逐像素 `determinant((float3x3)model)`，将切线空间插值与变换延迟到 `use_normal_map > 0.5` 分支内，并将 `ClusterMaterialInstance` 从 80B 紧致化对齐为 64B 单缓存行大小，阶段 10 再降 `~0.02 ms`。
4. **实验 7 (`exp7_hiz_load4_tail_batch_fast_pad`)**：Hi-Z Mip0 采用 128 位 `visibility.Load4` 一次读取同行双像素深度；利用 `SV_GroupID` 让 56% 位于 2 的幂次填充区的线程块直接写 `1.0f` 跳过共享内存与 3 道同步屏障；增加 2/3 层批量归约 Shader 消除两座金字塔尾部的 4 个独立 `_Mip9/_Mip10` Pass，阶段 7 与区间外开销合计降低 `~0.045 ms`。
5. **实验 9 (`exp9_inplace_next_hiz_indirect_skip`)**：`ClusterMainHiZ` 直接原地构建于 `frame->next_hi_z`（省去 2.8 MiB 临时金字塔纹理），并由 `BuildPostRasterDispatchCS` 在 Post 阶段无补画 (`post_counts == 0`) 时为 `ClusterHistoryHiZ` 写入 `(0,0,0)` 间接派发参数，使阶段 11 从 `0.188 ms` 骤降至 `0.032 ms`（节省 `0.156 ms`）。
6. **实验 11 (`exp11_skip_redundant_clearpass`)**：在全屏延迟光照覆盖路径下跳过帧首冗余的 `ClearPass`，并将 `DeferredLighting_Pass` 的 Color LoadOp 设为 `ATTACHMENT_LOAD_OP_DONT_CARE`，消除冗余 RT 清屏与片上 GMEM 加载。
7. **实验 12~16b (`exp12` ~ `exp16b`)**：将硬光栅 128 个排序桶重构为 `64 深度桶 × 2 覆盖率桶` 并采用 `max(0.0, octaves - 2.0) * 7.0` 近中景加密对数深度曲线，将 `ReserveRasterRangesCS` 改为 128 线程共享内存并行加载/回写，并将 `ClusterResetRasterBinsMain` 合并入 `ClusterResetCullWork`，使 `ClusterHardwareRasterMain` 每帧减少约 26.4 万 ~ 30.1 万次 PS 调用与 64 位原子操作，阶段 4 耗时从 `1.392 ms` 降至 `1.093 ~ 1.142 ms`（节省 `~0.25 ~ 0.30 ms`）。

### 已证伪并回退的假设
1. **实验 2 (`exp2_vrs_quad_coalesce`)**：尝试不让 Follower 提前返回、改用 36 条 `QuadReadAcross*` 广播 `PSOutput` 后由 4 个 Lane 在末尾合并写 UAV。实测在 Adreno X1-85 上因延长了 Follower 寄存器存活周期并引入大量跨通道洗牌指令，阶段 10 反而劣化 `+0.180 ms`，已回退。
2. **实验 5 (`exp5_precompute_local_to_clip`)**：尝试在 `ClusterInstances` 中预乘 `local_to_clip` 并将 `ClusterMaterialInstance` 扩展到 112B 保存 3×3 `model`。实测 112B 结构体导致阶段 10 缓存未命中增加、劣化 `+0.100 ms`，已回退（并启发了实验 6b 的 64B 单缓存行压缩）。
3. **实验 6 (`exp6_compact_material_instance_48b`)**：将 `ClusterMaterialInstance` 压缩为 48B 导致 2/3 的元素跨越 64B 缓存行边界，不如 64B 单缓存行对齐稳定，已升级为实验 6b 的 64B 布局。
4. **实验 10 (`exp10_deferred_lighting_load`)**：将延迟光照的 `.Sample` 改为 `.Load` 在 Adreno 硬件上无性能收益且引入 1-LSB 定点 UV 舍入差异，已回退以保持 `PNG: EXACT_MATCH`。

---

## 追加实验：VRS Resolve (`ClusterShadeVrsGBuffer`) 专项热点消融与 UE5 风格自适应分类

### 1. `ClusterShadeVrsGBuffer` 逐阶段硬件消融拆解（基线 `1.566 ms`，`--cluster-cpu-frustum`）

结合 PIX 硬件计数器（`% Texture Pipes Busy = 98%`, `% Shader ALU Capacity Utilized = 15%`, `25 Textures/Fragment` 其中 `91% Nearest Filtered` 为 StructuredBuffer 读取、`9% Anisotropic Filtered` 为 2D 贴图采样）与 8 组受控 Shader 消融探针：

| 阶段 | 消融探针内容 | 累计耗时 | 单项净耗时 | 占比 |
|---|---|---:|---:|---:|
| **Stage 1A** | `VisBuffer` + `vrs_rates` 读取 + `SV_Depth` 写出 (`1a_vis_rate_depth_only`) | `0.140 ms` | `+0.140 ms` | `8.9%` |
| **Stage 1B** | + 3× `RWTexture2D` GBuffer UAV 散列写出 (`1b_vrs_shell_with_uav`) | `0.435 ms` | `+0.295 ms` | `18.8%` |
| **Stage 2A** | + 四级间接索引链 + 顶点位置投影 + 重心坐标与解析导数 (`2b_pos_clip_barycentric`) | `0.478 ms` | `+0.043 ms` | `2.7%` |
| **Stage 2B** | + 3× 紧凑材质顶点 (`16B`) 读取与 SNORM10 解包插值 (`2b1_plus_packed_vertices`) | `0.563 ms` | `+0.085 ms` | `5.4%` |
| **Stage 2C** | + `material_instances (64B)` + `cluster_materials (96B)` 读取 + 世界法线/切线 TBN (`2c_attr_mat_tbn_no_tex`) | `0.875 ms` | `+0.312 ms` | `19.9%` |
| **Stage 3A** | + Bindless 贴图采样：`Albedo` (`16x Aniso SampleGrad`) (`3d_only_albedo_tex_sampled`) | `1.194 ms` | `+0.319 ms` | `20.4%` |
| **Stage 3B** | + Bindless 贴图采样：`Normal` (BC5 `16x Aniso SampleGrad`) (`3e_albedo_plus_normal_sampled`) | `1.391 ms` | `+0.197 ms` | `12.6%` |
| **Stage 3C** | + Bindless 贴图采样：`ARM` (`16x Aniso SampleGrad`) (`0_control_full`) | `1.566 ms` | `+0.175 ms` | `11.2%` |

### 2. 实验 17~19（采样过滤分级、Buffer 向量化证伪、UE5 风格 VRS 分类与运动稳态门控）

| 实验编号 | 改动内容 | 固定视角 VRS Resolve (3轮均值) | 固定视角整帧 (3轮均值) | 连续转动 (`--camera-sweep`) 材质合计 / 整帧 | 结论 |
|---|---|---:|---:|---:|---|
| 对照基线 | 16x Aniso 全贴图 + 12 通道 `2.5/255` 分类 + 转动每帧分类 | `1.566 ms` *(报告 `1.668 ms`)* | `3.933 ms` | `2.080 ms` (`1.879 + 0.201`) / `4.824 ms` | 基线 |
| **实验 17** (`exp_sugg1_clean`) | `max_anisotropy` 设为 `4.0f`；`Albedo` 保留 4x Aniso，`Normal/ARM` 采用无 `sqrt` 正交等长梯度 `(g, float2(-g.y, g.x))` 退化为 1x 三线性过滤 | `1.415 ms` | `3.903 ms` | — | **保留**（Resolve `-0.151 ~ -0.253 ms`） |
| **实验 18** (`exp_sugg2_vec_loads`) | 将 `GpuMaterial` / `PackedClusterMaterialVertex` 改为 `float4/uint4` 整块加载 | `1.794 ms` (`2A`) / `1.448 ms` (`2B`) | `4.448 ms` / `4.013 ms` | — | **证伪并回退**（破坏了未启用贴图分支的按需加载并拉长了顶点属性寄存器生命周期） |
| **实验 19** (`exp_final_static / sweep`) | 按 UE5 `ContrastAdaptiveShading` 思想改写 `ClassifyVrsRatesCS`（韦伯感知明度梯度 + Toksvig 粗糙度耦合法线梯度 + 正交四档标准速率 `2×2/2×1/1×2/1×1`），简化 Follower 写出分支，并在连续相机运动 (`unstable_streak >= 2`) 时延后分类直至视角稳定 | **`1.285 ~ 1.335 ms`** *(最佳单轮 `1.272 ms`)* | **`3.781 ~ 3.852 ms`** *(最佳单轮 `3.749 ms`)* | **`1.547 ms` (`1.547 + 0.000`) / `4.197 ms`** | **保留**（`2×2` 合并块占比从 `5.56%` 升至 `36.74%`，有效着色缩减比从 `1.28x` 升至 `1.75x`；固定视角 Resolve 累计节省 `~0.33 ~ 0.38 ms`，连续转动整帧节省 **`0.627 ms`**） |

### 3. 实验 20a~20c（硬光栅 128 纯深度桶、精确 2×2 Hi-Z Mip 对齐与 32-三角形定长切片）

| 实验编号 | 改动内容 | Main 硬光栅 (3轮均值) | Main 分桶 (3轮均值) | 硬光栅 VS / PS 调用数 | 整帧 GPU (3轮均值) | VisBuffer 校验 | 结论 |
|---|---|---:|---:|---:|---:|---|---|
| 对照基线 (`exp19`) | `64 深度 × 2 覆盖率` + `firstbithigh(span-1)+1` Hi-Z Mip | `1.259 ms` | `0.081 ms` | `VS: 485,460` / `PS: 1,626,731` | `3.843 ms` | `EXACT_MATCH` | 基线 |
| **实验 20a** (`exp20a_depth128`) | 保持总桶数 `128` 不变，将 `64 深度 × 2 覆盖率` 改为 **`128 纯深度桶`** (`DEPTH_BUCKETS = 128, AREA_BUCKETS = 1`) | **`1.115 ms`** | `0.086 ms` | `VS: 485,460` / **`PS: 1,507,560`** (`-11.9 万`) | **`3.716 ms`** | `EXACT_MATCH` | **保留**（分桶耗时仅 `+0.005 ms`，硬光栅净省 `-0.144 ms`） |
| **实验 20b** (`exp20b_depth128_exact_hiz_mip`) | 在 `occluded()` 中增加 1 行网格对齐判定 `if (mip > 0 && all((last >> (mip - 1)) - (first >> (mip - 1)) <= 1u)) --mip;`，修正 `firstbithigh(span-1)+1` 在不跨双网格线时多跳 1 级粗 Mip 的问题 | **`1.082 ms`** *(最佳 `1.045 ms`)* | `0.090 ms` | **`VS: 440,076`** (`-4.5 万`) / **`PS: 1,486,548`** (`-14.0 万`) | **`3.661 ms`** *(最佳 `3.561 ms`)* | `EXACT_MATCH` | **保留**（多剔除 122 个假阳性硬光栅 Cluster 与 14 个软光栅 Cluster，整帧再降 `-0.055 ms`，累计较 `exp19` 降 **`-0.182 ms`**） |
| **实验 20c** (`exp20c_subchunk32`) | 单条 `Draw(32*3, N)` 定长 32-三角形切片（不拆 MultiDraw） | `1.038 ms` | `0.076 ms` | `VS: 134,208` (`-30.6 万`) / `PS: 1,513,320` | `3.864 ms` | — | **不保留**（证明砍掉 30.6 万次退化空三角形 VS 调用仅使硬光栅微降 `~0.04 ms`，GPU 图元装配丢弃空退化三角形几乎零成本，硬光栅真正开销在有效三角形顶点缓存未命中与 148 万次 PS 原子写） |
