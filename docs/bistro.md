# Bistro v5.2 导入与预览

`bistro` 样例可打开 Amazon Lumberyard Bistro 的室外、原版室内和酒杯版室内场景。初次导入时，解压 ZIP 并保留 FBX 与 `Textures/` 的相对目录结构。下例使用 `game/assets/bistro/source`，也可以传入其他解压路径。源资源的许可证和署名见压缩包内的 `LICENSE.txt` 和 `README.txt`。

```powershell
xmake build bistro
xmake run bistro exterior --import game/assets/bistro/source
xmake run bistro interior --import game/assets/bistro/source
xmake run bistro interior_wine --import game/assets/bistro/source

xmake run bistro
xmake run bistro interior
xmake run bistro interior_wine
xmake run bistro exterior --capture build/test-results/bistro-exterior.png
```

每套场景的入口是 `/Game/bistro/<场景名>/scene.asset`，由 AssetManager 加载。导入后的 `.asset` 和 `.binasset` 位于 `game/assets/bistro/`，运行时可直接读取。Git 忽略该目录。WASD 移动，右键拖动转向，Space/Ctrl 升降，Ctrl+S 保存。

## 抗锯齿

默认抗锯齿为 `--aa taa`（交互、截图和 benchmark 均默认启用）。TAA 在线性 HDR 空间以单 Pass 跑在主 RDG 内：每帧按 8 相位 Halton 抖动移动投影采样位置，使用 3×3 最近深度膨胀做重投影运动矢量、YCoCg 空间 3×3 Variance Clipping 防鬼影、5-tap Catmull-Rom 历史采样防模糊，酒杯版对透射表面启用反应权重以减少玻璃折射拖影，随后在 `HDRDisplay` 色调映射阶段叠加轻量 CAS 自适应锐化。镜头跳变、场景或物体变换会重置历史。

`--aa ssaa` 以输出宽高的两倍渲染场景，在色调映射前平均四个线性 HDR 样本，适合高参考画质对照。`--aa off` 可在同机位关闭抗锯齿对照。

```powershell
xmake run bistro exterior --capture build/test-results/bistro-aa.png --aa ssaa
xmake run bistro exterior --aa taa
xmake run bistro exterior --aa taa --benchmark 60 --capture build/test-results/bistro-taa.png
xmake run bistro exterior --aa ssaa --benchmark 60 --capture build/test-results/bistro-ssaa.png
```

`--benchmark 60` 用无界面窗口固定当前机位，预热 16 帧，再测量 60 帧。报告包含端到端 FPS、GPU 帧时间和设备线程用时。截图可以与测量一起启用，截图回读发生在计时结束后。用相同的 `--look-at` 与 `--exposure` 固定两次测量的视角和曝光。

`--benchmark-visible` 在固定机位下保留可见窗口和编辑器 UI。`--benchmark-lite` 关闭会话采集，只测量完成帧的墙钟吞吐。`--profile-output` 导出逐帧 CPU、GPU Pass 与 RDG 数据，以及同名离线 HTML 报告。两种测量都从预热排空后开始。

```powershell
xmake run bistro exterior --aa taa --benchmark 180 --benchmark-visible --benchmark-lite
xmake run bistro exterior --aa taa --benchmark 90 --benchmark-visible --profile-output build/test-results/bistro-exterior-taa.json
```

方向光阴影默认使用 Virtual Shadow Maps（VSM）。`--directional-vsm` 可显式指定默认模式。`--gpu-directional-shadows` 对支持的 Cluster 启用光空间 GPU 剔除和间接绘制，使用 2048² 阴影图。`--camera-sweep` 在 benchmark 中以 120 帧为周期绕起始机位左右转动 15°。

```powershell
xmake run bistro exterior --aa taa --benchmark 120 --camera-sweep --profile-output build/test-results/bistro-vsm-sweep.json
xmake run bistro exterior --aa taa --benchmark 120 --camera-sweep --gpu-directional-shadows --profile-output build/test-results/bistro-shadow-cluster.json
```

VSM 根据主视图深度按需请求两级光空间 clipmap 的 128×128 阴影页。相机转动保留已驻留页，平移跨页时保留窗口的重叠页。不支持 VSM 的场景自动回退到方向光阴影图。`--camera-sweep-translation` 在摆动基础上叠加横移 ±6 世界单位。

```powershell
xmake run bistro exterior --aa taa --benchmark 90 --profile-output build/test-results/bistro-vsm-fixed.json
xmake run bistro exterior --aa taa --benchmark 120 --camera-sweep --camera-sweep-translation --profile-output build/test-results/bistro-vsm-translate.json
```

可用 `--pvs /Game/bistro/exterior/pvs-1m.binasset` 开启主视图预计算剔除。见 [PVS 烘焙命令](pvs.md)。

`--ao-mode graphics` 使用默认的像素着色器。`--ao-mode compute` 把同一 AO 算法放到 graphics queue 上 dispatch，`--ao-mode async` 允许 RDG 将其与独立的阴影重绘重叠。阴影缓存命中时，AO 在 graphics queue 执行。用相同镜头轨迹比较后两种模式可单独测量队列调度。Profile 的 GPU Pass 记录包含实际执行队列。

```powershell
xmake run bistro exterior --ao-mode compute --benchmark 240 --camera-sweep --camera-sweep-translation --profile-output build/test-results/bistro-ao-compute.json
xmake run bistro exterior --ao-mode async --benchmark 240 --camera-sweep --camera-sweep-translation --profile-output build/test-results/bistro-ao-async.json
```

### Windows Auto SR

```powershell
xmake run bistro exterior --fullscreen --aa off
```

`--fullscreen` 启动无边框全屏，Esc 退出。Windows 11 的 Auto SR 由系统针对 `bistro.exe` 开启。在 Xbox Game Bar（Win+G）的显示组件里启用 Auto SR，并通过状态指示确认已生效。全屏时可在 Windows 的逐应用图形设置里选择系统支持的 16:9 分辨率。`--capture` 保存应用内部画面，发生在系统超分之前。 [Microsoft Auto SR 设置说明](https://support.microsoft.com/en-us/windows/ai/ai-features/automatic-super-resolution)

导入保留 FBX 网格层级，读取 BaseColor、Normal、Specular 及 Emissive 贴图，并为室外烘焙 HDR 天空盒。Bistro v5.2 的 201 张 Specular DDS 红通道均为零，以 Falcor 的用法读取 G/B 粗糙度和金属度。室内墙裙和油画画布使用双面材质，覆盖 FBX 中朝向不一致的面。旧场景可用 `xmake run bistro <场景名> --refresh-materials` 单独更新材质。

GBuffer 保留 RGB 自发光的线性 HDR 值。室外使用包含透明裁剪的方向光阴影图、HDR 漫反射辐照和 GGX 预滤波反射，环境光使用材质 AO。室内点光源使用平方反比衰减。

室外启用半分辨率屏幕空间环境光遮蔽。Pass 从深度重建局部几何，在四个切面内积分可见环境光，并按深度和法线重建到全分辨率。遮蔽影响漫反射环境光和间接镜面光，范围限于当前深度缓冲中的几何。默认强度为 `0.9`，同机位截图可加 `--ambient-occlusion 0` 对照。 [GTAO 技术报告](https://research.activision.com/publications/archives/atvi-tr-16-01practical-realtime-strategies-for-accurate-indirect-occlusion)

室外的远景法线过滤在延迟光照中混合相近深度和底色的样本，减轻窄檐口和倒角在缩至一两个像素时产生的明暗断纹。过滤从相机前方 27 米开始渐入，到 43 米达到设定强度。用 `--distant-normal-filter 0` 在同机位关闭过滤。排查太阳阴影可用 `--no-directional-shadows`。

室外将随包的 Radiance HDR 作为线性浮点纹理解码，按 Falcor 的经纬映射和左手场景坐标烘焙，环境强度采用 `BistroExterior.pyscene` 的 `10`。烘焙保留太阳周围的环境亮度，并把亮斑中积分出来的能量交给方向光，经阴影图计算遮挡。已导入的室外场景可单独刷新日照和天空盒。 [Falcor 经纬映射](https://github.com/NVIDIAGameWorks/Falcor/blob/master/Source/Falcor/Utils/Math/MathHelpers.slang)

```powershell
xmake run bistro exterior --refresh-daylight game/assets/bistro/source
```

酒杯版的玻璃、水、冰和酒液从随包 Falcor 场景取得折射率、吸收系数、粗糙度和介质优先级。透射 Pass 每像素最多收集六个界面，按介质优先级计算吸收，再以屏幕空间采样近似折射和反射。已导入的场景运行 `--refresh-materials` 即可使用这些属性。

室外 `MASTER_Glass_Exterior` 保留原底色和法线贴图，使用带介电涂层的不透明粗糙导体，与 PBRT 参考场景的材质类型一致。直射光和预滤波 HDR 环境光均计算涂层反射。已导入的室外场景可用 `xmake run bistro exterior --refresh-materials` 更新窗片。 [PBRT 材质](https://github.com/mmp/pbrt-v4-scenes/blob/master/bistro/materials.pbrt#L1119-L1127) · [Khronos 涂层模型](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_materials_clearcoat)

室内透射 Pass 在屏幕采样失效时查询三个世界空间探针。探针缓存含直接照明的线性 HDR 辐亮度和不透明深度，深度用于纠正来自离轴探针的反射与折射射线。`--no-reflection-fallback` 可关闭透射材质的探针和天空回退，用于同机位对照。 [局部环境反射与视差校正](https://seblagarde.wordpress.com/2012/09/29/image-based-lighting-approaches-and-parallax-corrected-cubemap/)

场景色在线性 HDR 中合成透射，再应用曝光、Khronos PBR Neutral 色调映射和 sRGB 编码。`--exposure` 以 EV 为单位。室外默认 `-2.5`，原版室内默认 `0`，酒杯版使用按官方室内图校准的 `+0.75`，关闭立方体阴影时为 `+0.4`。比较遮挡效果时可固定两张图的曝光。

## 画面对照

画面目标以 [NVIDIA ORCA 的 Bistro 画廊](https://developer.nvidia.com/orca/amazon-lumberyard-bistro) 和资源包内的 Falcor 场景参数为依据。画廊和 FBX 的默认机位不同。截图支持锁定相机位置、观察目标和垂直 FOV，以下命令采用室外 FBX 的起始视角。

```powershell
xmake run bistro exterior --capture build/test-results/bistro-fidelity/exterior.png --look-at 14.612 4.293 41.809 10.673 3.433 30.103 60
```

官方室外第一张图的机位可用店铺雨棚、路灯和井盖近似复现。画面边缘和俯角仍有少量差异。 [官方室外图](https://d29g4g2dyqv443.cloudfront.net/sites/default/files/akamai/Bistro_Exterior_1.png)

```powershell
xmake run bistro exterior --capture build/test-results/bistro-daylight/orca-exterior-2.png --look-at -22.15 5.65 -0.78 -21.174 5.436 -0.735 38.20
```

室外还可复现 PBRT 的 Vespa 机位。发布图使用 PBRT 的景深和照明配置，便于检查同一构图中的阴影、材质和反射差异。 [参考相机参数](https://github.com/mmp/pbrt-v4-scenes/blob/master/bistro/bistro_vespa.pbrt) · [参考渲染](https://github.com/mmp/pbrt-v4-scenes/blob/master/images/bistro/bistro_vespa.png)

```powershell
xmake run bistro exterior --capture build/test-results/bistro-fidelity/vespa-view.png --look-at -9.7 2.5 -4.3 -7.5 1.6 0.25 45
```

酒杯版另有一个按画廊照片中吊灯、画框和前景酒杯拟合的机位。用下面的命令对照灯光和材质，画幅和原始相机参数仍有差异。 [官方室内图](https://d29g4g2dyqv443.cloudfront.net/sites/default/files/akamai/Bistro_Interior_1.png)

```powershell
xmake run bistro interior_wine --capture build/test-results/bistro-probes/wine-reference.png --look-at -1.02765 3.07284 1.70362 -0.03168 2.98466 1.71992 38.42746
```

原版室内使用 FBX 的四个点光位置。酒杯版从吊灯、壁灯、风扇灯和吧台灯的网格与发光贴图拟合 17 个圆盘或球形面光，并根据屏幕深度计算短距离接触阴影。现有酒杯版场景可通过以下命令升级灯光。

```powershell
xmake run bistro interior_wine --refresh-lighting
```

酒杯版同时使用面光源视角的立方体深度图来计算屏幕外遮挡。阴影图每面为 256²，半影随光源半径和遮挡距离变化。相机移动时复用缓存，光源位置或投影几何变化时重建。`--no-area-shadows` 关闭立方体阴影，用于同机位对照接触阴影。 [PCSS 原文](https://developer.download.nvidia.com/SDK/9.5/Samples/MEDIA/docPix/docs/PCSS.pdf)

两个室内版本都在半分辨率追踪可见表面的一次漫反射反弹，按深度和法线滤波后合成到线性 HDR，供透射和显示 Pass 使用。`--diffuse-bounce 0` 可关闭，在同一机位对照直接照明。室内默认强度为 `0.85`。

阴影图覆盖光源周围 24 米，当前按不透明遮挡求解。探针只能恢复采集到的不透明表面，透射物体之间的屏幕外反射、多次间接光反弹、透明阴影和原版相机动画仍有待复现。

```powershell
xmake build utest
xmake run utest "[bistro]"
xmake run utest "[ambient_occlusion]"
xmake run utest "[clearcoat]"
xmake run utest "[supersampling]"
xmake run utest "[temporal_aa]"
xmake run utest "[bistro_taa]"
xmake run utest "[bistro_taa_exterior]"
xmake run utest "[bistro_taa_wine]"
xmake run utest "[transmission]"
xmake run utest "[reflection_probe]"
xmake run utest "[diffuse_bounce]"
xmake run utest "[area_light]"
xmake run utest "[area_shadow]"
```

`[bistro]` 从 `BISTRO_DIR` 或默认解压目录导入室外和酒杯版场景，验证原生资源的 DX12 截图及墙裙和画布的可见性。`[bistro_taa]`（隐藏标签，可按室外/酒杯版单独跑 `[bistro_taa_exterior]` / `[bistro_taa_wine]`）直接加载已导入的 `game/assets/bistro`，在同一相机轨迹（静止收敛 → 平滑旋转横移 → 镜头瞬移重置）下连续录制 `TAA + CAS`、`AA Off`、`SSAA 2x2` 逐帧 PNG 与 4× 放大差异图，并生成离线逐帧对照页面 `build/test-results/bistro-taa-exterior/viewer.html` 与 `build/test-results/bistro-taa-wine/viewer.html`（支持键盘切帧、2×/4×/8× 像素放大、分屏拉帘和按住 Tab 瞬切）；可通过环境变量 `BISTRO_TAA_VIEW="ex ey ez tx ty tz fov"` 覆盖起始视角。`[ambient_occlusion]` 验证接触处变暗、开阔地面和发光材质保持原有亮度。`[transmission]` 验证嵌套介质吸收和屏幕外反射。`[reflection_probe]` 单独验证离轴探针的视差校正和发光材质更新。`[diffuse_bounce]` 验证可见表面的反弹染色。`[area_light]` 验证圆盘光的朝向、光色和遮挡，`[area_shadow]` 对照画面外挡板移开前后的截图。
