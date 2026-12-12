# Cluster GPU Driven 渲染

## Cluster 混合光栅与 Visibility Buffer

支持 Shader Model 6.6、64 位 Buffer 原子操作及直接索引纹理资源的设备默认使用 Cluster 光栅和 PBR 着色。设备或帧配置不适用时，渲染器自动使用常规路径。

资产包 cooker 使用 meshoptimizer 为静态 Mesh 烘焙 Cluster 和 LOD。每个 Cluster 最多 64 个局部顶点和 124 个三角形。层级和选级误差保存于 Mesh 的可选二进制区段。旧资产包使用原始 Cluster，松散资产首次使用时生成并缓存派生数据。场景实例共享上传到 Device 的几何，运行时按屏幕误差选择 LOD，默认误差为 1 像素，可在 Renderer Debug 调整。

1. Main 用当前视图做视锥剔除，用上一帧物体和相机变换查询历史 Hi-Z。候选写入可见与待复查列表。历史无效时，通过视锥测试的 Cluster 直接进入 Main。
2. 可见的不透明 Cluster 按投影最长边和深度裁剪条件选择软硬路径。软光栅阈值为 32 像素。Main 的 Count、Reserve、Scatter 按最近深度从近到远生成不透明硬光栅区间。双面 Masked Cluster 进入单独的硬光栅桶。
3. Main 的不透明硬光栅对排序后的区间做三角形计数前缀和，生成只含实际三角形的索引流与间接参数，再通过一次间接索引绘制读写 D32 做 Early-Z。索引保留原区间顺序，片元写回原三角形 ID。紧凑管线不可用或不透明硬光栅区间超过 8192 时，沿用按区间实例化的间接 Draw。GPU 写入命令计数，只执行有几何的绘制。Post 也使用按区间实例化的间接 Draw。双面 Masked 硬光栅只读 D32，通过 Alpha 裁剪的片元才写 Visibility Buffer。软光栅为每个区间间接派发一个 64 线程组，缓存变换后的顶点，按 wave 选择矩形或扫描线遍历。三路都在 Graphics Queue 上对共享的 Visibility Buffer 执行 64 位原子深度比较。
4. 从 Main 的 Visibility Buffer 直接归约最大深度，构建当帧 Hi-Z 并复查待定 Cluster。复查通过的 Cluster 追加到 Post 的对应光栅列表，再通过间接参数补写共享 Visibility Buffer。
5. Software VRS 从 Visibility Buffer 读取最近三角形和深度，用 16 字节材质顶点重建透视校正的 UV、纹理梯度和法线，写入 GBuffer。连续稳定帧复用采样率图，变化帧逐像素求值。最终 Visibility Buffer 更新 Main 的 Hi-Z 纹理作为下一帧历史。更新只调度与视口相交的线程组，沿用 Main 写入填充区的最远深度。每个线程组最多归约四级。Device 成功提交后发布历史。分辨率变化或帧号不连续时，历史失效。
6. 材质顶点可打包时，背面剔除的不透明 PBR 和双面 Masked PBR 可以进入 Cluster 路径。无法打包材质顶点的网格及其他常规 PBR 批次使用常规 GBuffer 补画。补画复用当帧最终 Cluster Hi-Z，只跳过能证明完全位于前景深度之后的批次，保留等深覆盖和原绘制顺序。自定义 RDG 回调可能改变场景深度，有回调时沿用直接绘制。两路共用一次延迟光照。

Main 的 Masked 硬光栅在 GPU 统计到 1024–4096 个区间时生成紧凑索引，每个区间读取一次 Alpha 贴图索引和阈值。像素仍按原有 UV 梯度和采样器执行 Alpha 裁剪。GPU 通过命令计数选择紧凑索引或原有实例化绘制。

### 方向光阴影

方向光使用未抖动相机拟合光空间投影。`set_cluster_directional_shadows(true)` 开启实验性的 GPU 阴影。支持的原始 Cluster 共用主视图的几何和材质表，从完整候选列表在光空间剔除。Compute 给每个实例预计算矩阵，将通过剔除的 Cluster 按是否 alpha 裁剪和三角形数量压紧，并生成间接参数。硬件光栅将不透明和 alpha 裁剪两组写入原有 D32 阴影图。带简化层级的几何、非 Cluster 材质和部分索引范围仍由原始网格直绘补齐。`[directional_shadow]` 验证画面外 caster、光空间边界和 alpha 孔洞的真实深度输出。

`set_virtual_directional_shadows(true)` 开启双层方向光 clipmap。两级的光空间覆盖宽度分别为 80 和 160 世界单位，每级有 16×16 个 128×128 页。GBuffer 深度按采样层级标记 PCF 所需的页。GPU 只提交与脏页相交的原始 Cluster，两个层级复用同一张 2048² 临时 D32，分别把脏页复制进持久 R32F 图集。延迟光照在近层边缘混合两级，并逐 tap 合并常规直绘深度。

页键对齐到固定光空间网格。相机转动保留驻留，平移跨页后重叠页保持原物理槽，只生成新请求且未驻留的页。光方向、深度范围、caster 几何、变换、alpha 阈值、贴图引用或帧连续性变化时重建受影响层级的映射。可作为 UAV 或渲染目标的 alpha 贴图每帧刷新。`[virtual_shadow]` 回读页表、深度和间接参数，覆盖跨页复用、远层请求和 caster 更新。

```powershell
xmake run sun_temple game/assets/sun_temple/source --cook
xmake run sun_temple game/assets/sun_temple/source --benchmark --frames 150
xmake run utest "[gpu_clusters]"
```

`--capture-visibility <bin-path>` 在预热帧回读共享 Visibility Buffer。每个像素占 64 位，低 32 位为三角形 ID，高 32 位为深度。功能测试验证剔除、同深度像素、硬光栅排序、LOD、双面 Alpha 裁剪和遮挡变化后的当帧补画。

早期按实例提交的 GPU Driven 实验记录见 [第一阶段 Profile](../doc/optimization/gpu_driven_stage_a/README.md)。

## 实现前的审计基线

以下为 2026-11-18 基于 `ed7cac3` 的历史记录。

## 已有基础

| 能力 | 当前状态 |
|---|---|
| Game / Render / Device 队列、场景快照 | 已有，`RenderPacket::instances` 保存 DrawBatch |
| RDG Compute、Structured/Raw Buffer 的 SRV/UAV | 已有，实际 GPU 测试覆盖一般读写与连续 UAV 访问 |
| Indirect Draw / Indexed Draw / Dispatch | RHI、延迟命令列表和 DX12 都有入口 |
| 标准间接参数布局 | `RHIIndexedIndirectCommand` 已包含五个标准字段；普通 Draw 也有四字段布局 |
| 原生 INDIRECT_ARGUMENT 状态 | RHI 枚举及 DX12 映射已有，执行间接命令时会转换参数 Buffer 状态 |
| 静态几何 DEFAULT heap | 已有，暂存资源保留到提交完成 |
| 多帧提交、临时描述符与上传区 fence 保护 | 已有，可作为 GPU Driven 的同步基础 |
| 资源数组绑定 | 已有固定数组与 register space 功能测试；尚不是完整的全局索引资源系统 |
| 对象/材质 ID、全局 Buffer 雏形 | 已有旧路径，未接入当前 GBuffer/Depth Shader，需要重整 |

核心证据：

- `engine/function/render/rhi/rhi.h`：`draw_indirect`、`draw_indexed_indirect`、`dispatch_indirect`。
- `engine/platform/dx12/dx12_copy.cpp:192`：`execute_indirect()` 调用真实的 DX12 ExecuteIndirect；Graphics/Compute 调用前也刷新了绑定。
- `engine/platform/dx12/platform_rhi.cpp`：提交区间和 fence 回收。
- `test/render/test_dx12.cpp`：Structured Buffer、描述符数组、常量快照、多帧资源等功能覆盖。

## 1. 场景路径仍由 CPU 逐对象驱动

`RenderMeshManager::prepare_batches()` 在 Render 线程逐个调用 CPU 视锥测试，产生 `current_batches_`。GBuffer 与 Depth Pass 捕获这份向量，随后在 Device 回调中逐对象：

1. 更新 PerObject 常量。
2. GBuffer 更新材质参数和七个纹理绑定，并选择正面/背面/双面 Pipeline。
3. 绑定该网格的 VB/IB。
4. 调用普通 `draw_indexed()`。

证据：`render_mesh_manager.cpp:56`、`g_buffer_pass.cpp:347`、`depth_pre_pass.cpp:180`。

仅替换最后一个函数不会消除以上 CPU 循环。新路径应将全量候选对象交给 GPU，生成可见列表和 Args；Device 的场景绘制命令数量随 Pipeline/状态分组变化，而不是逐可见对象增长。CPU 路径应保留用于功能对照与暂不支持的材质。

## 2. GPU Scene 有雏形，但数据链没有接通

已有 `ObjectInfo`、`MaterialInfo`、`VertexInfo`，组件也有每个 submesh 的 object ID。然而：

- `allocate_bindless_id()` 只写入 CPU `unordered_map`，没有同步到 Shader 可索引的全局描述符表。已有 texture ID 不等于 DX12 GPU heap 槽位。
- `VertexBuffer::vertex_id_`、`IndexBuffer::index_id_` 在当前代码中只有零初始化，没有完整分配/注册路径；`set_buffer_data()` 的 ID 参数没有被填写。
- 当前 GBuffer Shader 读取 b1/b2 常量和 t0～t6；没有用 object ID 读取全局对象、网格和材质表。
- 旧 `ObjectInfo` 的 bounds 没有在组件更新路径中填写；GPU 剔除应取得当前 DrawBatch 中有效的网格 bounds。
- 旧 array buffer helper 没有设置结构 stride，不能原样当作 `StructuredBuffer<ObjectInfo>` 的已完成实现。

建议在现有 RenderResourceManager 基础上统一整理 Device 侧 GPU Scene，避免维护两套互相不一致的可写对象/材质表。至少需要：

| 数据 | 用途 |
|---|---|
| Instance/Object | 稳定逻辑 ID、变换、bounds、geometry ID、material ID、状态/分组信息 |
| Geometry/Submesh | index count、first index、vertex base 或属性偏移、可访问的几何范围 |
| Material | 完整 PBR 参数、纹理 View 索引、Sampler 索引、材质程序类别 |
| Draw/Bin Metadata | Pipeline/状态分组与对应参数区间；对象到组的映射 |

RenderPacket 第一版可以继续全量快照，增加稳定的几何/材质标识与必要版本；Device 比较/同步到持久 GPU Scene，后续再优化 dirty ranges。当前 DrawMaterial 只有参数快照与纹理引用，尚不足以表达持久材质表的身份。

## 3. 几何绑定和逐绘制对象身份尚需设计

目前每个网格各自保存 position/normal/tangent/UV/index Buffer。标准间接命令只包含绘制参数，当前 CommandSignature 不会在每条命令间改变 VB/IB 或对象常量。因此，一次执行当前类型的多条间接命令，会继承同一套已绑定的几何和描述符。

建议第一版采用公共几何池：统一的属性/索引 Buffer，加上 Geometry 表中的范围和偏移，按组绑定后批量执行标准 Indexed Indirect。这样高层和剔除 Shader 都不需要原生 GPU 地址或 DX12 VBV/IBV 格式。

还必须让 VS 知道当前对象是谁。可选择：

- GPU 输出 instance-rate 对象 ID 流，标准命令的 `first_instance` 指向该流的对应位置；RHI 已有 `use_instance_index` 输入布局支持，需要 Shader 和 Pass 接入。
- 或扩展 RHI 的间接命令布局，让每条命令写入对象 ID root constant。该方案也需要 RootSignature 关联的 CommandSignature 抽象。

两种方案不必同时实现。不能假定直接使用现有 PerObject CB 或仅把 Draw 换成 Indirect 就能区分对象。[DX12 StartInstanceLocation 语义](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-drawindexedinstanced)

## 4. 间接接口缺少 GPU Count，并且 Signature 每次创建

当前调用是 `ExecuteIndirect(signature, count, args, offset, nullptr, 0)`，其中 count 来自 CPU，CountBuffer 固定为空。每次调用还会创建一个新的 CommandSignature。

建议补充一个 RHI 参数描述或重载，表达：参数 Buffer、参数偏移、最大命令数、stride、可选 GPU CountBuffer 及其偏移；同时覆盖即时与延迟命令列表。DX12 缓存三种标准 CommandSignature，并检查四字节对齐、范围和容量。

注意 GPU Count 并非最小原型的绝对前提：可以固定命令槽数，由 GPU 将不可见命令的 instance_count 写成零。要实现紧凑列表并减少无效命令处理，再使用 CountBuffer。`dispatch_indirect()` 的三个 group count 本来就能由 GPU 填写。[ExecuteIndirect 的 CountBuffer 语义](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-executeindirect)

普通 ExecuteIndirect 仍继承当前 PSO；不同 Pipeline 要分组提交。首版不依赖 Work Graphs、Mesh Shader 或 GPU 动态选择任意 PSO。

## 5. RDG 缺少间接消费、几何消费和 Buffer 延迟导入语义

这是接入真实 GPU 参数生产链之前必须解决的问题：

- 现有 `output_indirect_draw()` 仅在 Compute 上创建输出边，编译器将其视为写入。它不能代替 Draw/Dispatch 对 Args 的读取声明。
- 普通 `.read()` 把 Buffer 当作 Shader 资源并尝试准备 DescriptorSet，状态也设为 SHADER_RESOURCE，不适合作为纯间接参数消费。
- 回调里调用 `resolve()` 或 DX12 中实际转换为 INDIRECT_ARGUMENT，不会自动告诉 RDG 生产者/消费者关系。
- GPU 生成的 instance-rate ID 流还需要 VERTEX_BUFFER 读取依赖；类似地可能需要 INDEX_BUFFER 访问声明。
- 当前只有外部 Texture 按规格导入和延迟绑定；Buffer import 要直接给 RHIBufferRef，没有 `bind_external_buffer()`。
- RDG Copy Pass 只提供纹理入口；GPU Scene 的 Buffer 区间上传还需要 Buffer copy/transfer 访问与执行支持。
- RDGBufferBuilder 缺少结构 stride 配置，后续创建 Structured Buffer 时要补齐。

建议 API 方向（名称待实现时确定）：

| 层 | 需要表达的能力 |
|---|---|
| Render/Compute Pass Builder | `indirect_read`，Args 和可选 Count 都是读，不生成 Shader 描述符 |
| Render Pass Builder | Vertex/Index 输入读取，或统一的显式 Buffer access 声明 |
| Buffer Builder / RDGBuilder | 按 RHIBufferInfo 声明外部 Buffer，Device 执行前绑定实际对象并校验规格 |
| Buffer Builder | stride、Buffer 用途和容量 |
| Copy Pass | Buffer 区间 copy 与 TRANSFER_SRC/DST 访问 |

延迟导入还需要稳定的逻辑资源标识：同一 GPU Scene Buffer 在图中使用多次时仍应共享别名/依赖分析，不能等 Device 绑定后才发现不同逻辑输入实际指向同一分配。

UAV 写入、间接读取、Shader 读取/顶点读取之间的依赖与状态转换要出现在图中，不能依靠 Pass 创建顺序或 `never_cull()` 掩盖缺失的数据边。

## 6. GPU 剔除、分组与参数生产 Shader 尚不存在

当前没有场景剔除 Compute Shader、命令压缩、Bin counter/reset、GPU 可见实例列表、Args 生成或计数溢出处理。

首版应包含 Reset 与 Cull/BuildArgs：

1. 清空每组计数和所需的间接参数初值。
2. 读取 GPU Scene 和相机数据，做保守视锥剔除。
3. 为可见对象分配输出位置，写入对象 ID/Draw Metadata 和 Indexed Indirect 参数。
4. 写入每组计数或 group count，并保证计数不超容量。

当前反射和 DX12 UAV 创建没有完整的 Append/Consume Structured Buffer、隐式 UAV Counter 支持。首版可以使用已支持的 RWStructuredBuffer/RWByteAddressBuffer 加显式计数和 InterlockedAdd，不必先扩展 Append API。

不要继续用 Render 侧 CPU 视锥结果作为唯一输入来证明 GPU 剔除已完成。HZB 遮挡、层次化 meshlet/cluster 剔除和 GPU LOD 是后续增强项。

## 7. 完整纹理材质路径缺少全局可索引绑定

这不是完成无贴图/单材质 GPU Driven 原型的硬前提，但要批量处理不同材质的真实场景，必须有明确策略。

现有单元素纹理表缓存每个提交区间都会清空；DescriptorSet 绑定还会复制描述符记录。它不是跨帧稳定的资源索引表，也不能把已有 CPU bindless map 自动变成 GPU 资源数组。

建议扩展 RootSignature/DescriptorSet，支持 Device 管理的持久索引资源表、容量、空槽 fallback 和 fence 后槽位回收。Shader 从 Material 表取 View/Sampler 索引。资源仍通过 DescriptorSet 绑定，不恢复逐槽位资源绑定 API。

当前主要是 FXC/D3DCompile、SM5.0 和 D3DReflect。基础剔除/间接执行可继续使用它们；动态纹理描述符数组需要升级相应 Shader 路径。SM5.1 资源数组是可选起点，若选择 SM6.x 则需要 DXC 与对应 DXIL 反射。RHI 还应报告实际设备的 Shader Model、Resource Binding Tier 等能力，不能仅凭支持 DX12 假定支持所有索引方式。[微软 SM5.1 动态索引示例](https://learn.microsoft.com/en-us/windows/win32/direct3d12/dynamic-indexing-using-hlsl-5-1)

## 8. 数据更新、ID 和资源生命周期需要接入 Device fence

现有旧对象表由组件 tick 直接调用 map，帧索引来自 Game 的 `current_frame_index()`；材质表是单份持久 mapped Buffer。它们未被当前场景 Shader 消费，因此不能将其现状当成 GPU Scene 的安全更新方案。

接入前应统一为 Device 在取得可用 frame slot 后上传该帧快照；材质/对象表采用分帧版本或有同步保证的上传和更新。ID allocator 也不能在仍有 RenderPacket 或 GPU 命令引用旧数据时立即把 ID 发给新对象。缓冲扩容、纹理替换、描述符覆盖同样必须保留旧版本到对应 fence 完成。

通用提交 fence 机制已经存在；这里缺的是把 GPU Scene 的数据版本、表槽和逻辑 ID 生命周期纳入它。

## 建议实施阶段

### A. 跑通基础闭环（已实现）

补齐 RDG 访问/导入、标准间接调用与 Signature 缓存；整理 Device GPU Scene、公共几何池和对象 ID 输入。用简单不透明材质完成：

```text
SceneUpload → Reset → GPU Cull/BuildArgs → IndexedIndirect → 输出/读回
```

当前实现直接使用紧凑输出与 CountBuffer。这个阶段不要求 Visibility Buffer 或 Bindless 纹理。

### B. 接入本引擎的场景渲染

加入 GPU Material Buffer 与可索引纹理绑定；Depth、GBuffer 都消费 GPU 结果，Device 只按少量 Pipeline/状态组提交。处理背面/正面/双面与 Alpha Mask 的分组差异。先验证不透明 PBR，暂不支持的材质显式走已有路径；接入 Sun Temple 并保留 CPU 对照入口。

### C. Visibility Buffer 与材质着色分组

在上述数据寻址和间接执行可用后，再实现 Visibility Pass、可见实例/三角形 ID、属性与导数恢复、Material Resolve 和像素/quad 的 shading bins。首版 Resolve 输出现有 GBuffer，继续复用 Deferred Lighting 与 Bloom。Alpha Mask/WPO 等影响可见性的材质工作需要放在可见性阶段；透明路径另行处理。

## 功能验收

第一阶段新增了实际 Indirect GPU 输出测试；完整目标的功能验收清单如下，材质/纹理分组、描述符回收、同画质场景对照仍需后续阶段完成：

- Compute 写 Args，再经 RDG 的 Indirect Draw 绘制并回读像素。
- 固定参数、GPU Count、空列表、超过一个命令、非零参数偏移和最大数量限制。
- 不同几何、不同对象变换、多个实例，证明对象 ID、index/base vertex 正确。
- 不同材质/纹理/渲染状态，验证分组与资源索引。
- 相机移动触发 GPU 剔除，正常帧不依赖 CPU 回读可见数。
- 多帧在途的场景更新、对象删除、ID/描述符回收和 Buffer 扩容。
- 即时与延迟命令列表，启用 DX12 调试层。
- Sun Temple 同配置图像对照和 Profile：CPU 场景录制量、GPU 剔除耗时、有效命令数和整帧吞吐；统计计数异步回读。

第一阶段的具体覆盖与边界以上面的实现说明和功能测试为准。
