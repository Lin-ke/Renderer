# Sun Temple 离线可见名单实验

已完成固定视角的上限测试。设备为 Adreno X1-85，ARM64 Release，1280×720。每组交替运行三轮，每轮 150 帧，统计第 30–149 帧。

从基线 VisBuffer 取得出现在最终像素中的 `primitive >> 7`，再用候选表查回实例。场景共有 1,056 个实例、47,933 个 Cluster 候选。最终可见 147 个实例和 951 个 Cluster。147 个实例关联 7,033 个候选。

| 方案 | 提交候选 | GPU 整帧 | 同组基线 | 节省 |
|---|---:|---:|---:|---:|
| 可见实例名单，保留原剔除流程 | 7,033 | 3.916 ms | 4.083 ms | 0.167 ms |
| 精确 Cluster 名单，保留原剔除流程 | 951 | 3.681 ms | 4.083 ms | 0.403 ms |
| 精确 Cluster 直通，保留 Hi-Z 与 Post | 951 | 3.684 ms | 4.083 ms | 0.399 ms |
| 精确 Cluster 直通，省去 Hi-Z 与 Post | 951 | 3.400 ms | 4.157 ms | 0.757 ms |

全部 18 次运行的截图、VisBuffer 和 VRS rate 与基线逐字节一致。几何表、候选 ID、材质索引和 GPU 批量间接提交沿用原实现。计时从名单准备好开始。该名单只覆盖本次固定相机和场景，CPU SOC 或 PVS 需另测名单生成成本和移动视角覆盖率。

精确名单省去 Hi-Z 和 Post 后，VRS Resolve 为 1.658 ms，Main 不透明硬光栅为 0.903 ms。离 3 ms 目标还差约 0.40 ms。

- [实验报告与复跑方式](../build/test-results/profile-3ms-20261127/frozen-visibility/README.md)
- [逐轮计时与校验](../build/test-results/profile-3ms-20261127/frozen-visibility/summary.csv)
- [实验补丁](../build/test-results/profile-3ms-20261127/frozen-visibility/frozen-visibility.patch)
