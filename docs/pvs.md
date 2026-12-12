# 预计算可见性

离线命令 `pvs_bake` 加载场景资产，通过 `pvs_vulkan.dll` 在 Vulkan compute 队列运行软件光栅覆盖测试，将结果保存为 UID 管理的 `.binasset`。构建烘焙器需要设置 `VULKAN_SDK`。Bistro 和游戏运行时继续使用 DX12，读取资产需要的资源已经包含在引擎中。

```powershell
xmake build pvs_bake
xmake run pvs_bake --self-test
xmake run pvs_bake /Game/bistro/exterior/scene.asset /Game/bistro/exterior/pvs-1m.binasset --bounds 7 2 36 23 6 48
xmake run bistro exterior --aa taa --directional-vsm --pvs /Game/bistro/exterior/pvs-1m.binasset --benchmark 120 --camera-sweep --camera-sweep-translation --profile-output build/test-results/pvs/bistro-on.json
```

`--bounds` 接受世界坐标的最小点和最大点，网格原点对齐到世界坐标零点。默认 cell 为 1 m，可在命令末尾用 `--cell-size` 覆盖。优先覆盖可行走区域。

烘焙按面积选取最多 192 个不透明三角形或合并后的共面凸四边形。Vulkan compute 对每个 cell 与每个批次的世界 AABB 检查覆盖。只有同一个遮挡面能从整个 cell 覆盖整个 AABB，且深度完全在前方，才写入该批次的遮挡位。半遮挡、跨接缝的覆盖和未选入的遮挡面可能降低剔除率。

运行时在 CPU 查询当前 cell。常规主视图提前过滤批次，Cluster 主视图只分类可见候选的前缀。灯光 caster、反射探针和透射继续读完整的实例列表。用于烘焙的遮挡模型在 Cluster 路径保留原始几何，以免 LOD 简化使覆盖失效。未烘焙区域、被改动的目标和近裁剪面超出保护距离时保留绘制。参与烘焙的遮挡模型在运行时发生几何、变换或材质遮挡属性变化时，整份 PVS 当帧回退。
