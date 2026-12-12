# Runtime Inspector

Local inspection and render capture for a running engine process. Types can
declare `reflect::Reflection<T>` with constexpr member and getter descriptors,
which `ClassDB::register_type<T>()` projects into runtime property metadata.
Existing registered Component members are also exposed through ClassDB.

## Run

Build `engine`, the desired application, and `engine_cli`. Enable the inspector
before starting the application.

```powershell
xmake build bistro
xmake build engine_cli
$env:RENDERER_REMOTE_INSPECTOR = '1'
xmake run bistro
```

The engine logs its PID. From another terminal, use that PID with the CLI.

```powershell
xmake run engine_cli <pid> list
xmake run engine_cli <pid> inspect render
xmake run engine_cli <pid> get render.pvs_rejected
xmake run engine_cli <pid> get render.frame_stats.frame_id render.frame_stats.gpu_ms
xmake run engine_cli <pid> query render --tag Metric --category Culling
xmake run engine_cli <pid> get world.scene.root_entity_count
xmake run engine_cli <pid> inspect 'world.scene.entities[0]'
xmake run engine_cli <pid> get 'world.scene.entities[0].components[TransformComponent].transform'
```

`list`, `inspect`, `get`, and `query` use a local named pipe with the process ID in
its name. `inspect` reports metadata and shallow values. Arrays report their
length and support explicit numeric indices, component type selectors, and field
selectors, for example `entities[name=Sun]`.

The engine pumps requests after main-thread render packet submission.
`sampled_frame_id` identifies that CPU packet. `render.pvs_rejected` counts
rejected draw batches, while the GPU timing in `render.frame_stats` belongs to
its own most recently completed `frame_id`. Requesting multiple paths into the
same value-returning getter reuses its result within the request.

Automatic inspection skips expensive and GPU-sync properties. Explicit reads
may evaluate expensive properties, but GPU-sync and device-thread reads are
disabled for property reads. The thread affinity tags are recorded in the schema.
Reflection requests execute on the main thread.

## 运行中截图和 A/B 对比

第一个终端用上面的环境变量启动引擎，定位到要比较的机位。第二个终端把下面的 `12345` 换成日志中的 PID。

```powershell
$renderer_pid = 12345
xmake run engine_cli $renderer_pid capture build/test-results/live.png
xmake run engine_cli $renderer_pid compare render.hdr_sharpening build/test-results/sharpening-ab --warmup 16 --frames 60
```

`capture` 从游戏窗口的交换链回读刚提交的完整帧，画面包含当时显示的编辑器 UI。`compare` 暂停 World 更新并隐藏编辑器 UI，依次采集关闭和开启的结果。每轮重置 TAA 历史，预热后测量指定帧数，并在计时结束后截取该轮最后一帧。采集结束后恢复原先的开关、UI 和 World 更新状态。使用会自行移动相机或改写场景的应用时，需要先停在固定机位。

输出目录包含 `off.png`、`on.png`、`diff.png` 和 `report.json`。差异图用红色标出任一 RGBA8 通道超出 `--tolerance` 的像素，默认容差为 `0`。报告记录差异像素数和占比、最大通道差、完成帧吞吐率、CPU 设备线程与整帧 GPU 时间的均值和 P95，以及开启减去关闭的差值。CPU 设备线程时间包含该线程的等待和提交。吞吐率包含渲染循环和队列排空，截图与 PNG 编码位于计时区间外。

内置开关为 `render.bloom.enabled`、`render.temporal_aa` 和 `render.hdr_sharpening`。Bistro 默认开启 TAA，`render.hdr_sharpening` 会在同一条 HDR Display Pass 中通过 `sharpen_strength` 切换 `hdr_display.hlsl` 的 CAS 分支。用 `--warmup` 和 `--frames` 可分别调整每轮预热和测量帧数，默认分别为 16 和 60。

接入新的 C++ 或 HLSL 实验时，在主线程用 `RenderSystem::register_comparison_toggle(name, setting)` 注册一个由 RenderSystem 或更长生命周期对象持有的 `bool`。在提取 `RenderPacket` 时复制该值。C++ Pass 可以据此选择路径，HLSL 可以通过现有 Pass 常量或预编译 Pipeline 变体读取该状态。编译后启动进程，即可用同一个 `compare` 命令采集。
