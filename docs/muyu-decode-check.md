<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 4K 编解码与交付核验

[检查器](../tools/lab/bench/check-video-decode.py) 只读取文件，不连接设备。适用于 [VideoToolbox 台架](../tools/lab/bench/video-vt-bench.m) 的独立 HEVC Main、HEVC Main10、VP9 和 AV1 模式。每次只运行一种格式，避免用多路合计值证明某一路硬解。

## 单次输出

在测试设备上运行对应的台架，保存 JSON。以下是一次短片循环，去掉 30 帧预热，测量其余 150 帧。

~~~sh
video-vt-bench --decode-ceiling --ceiling-10bit --ceiling-frames 180 --ceiling-warmup 30 --ceiling-inflight 4 --gop 15 --json > main10.json
~~~

在保存数据的主机上执行下列命令。

~~~sh
python3 -B tools/lab/bench/check-video-decode.py main10.json --codec hevc-main10 --frames 180 --warmup 30
~~~

| 格式 | 台架模式 | 检查器选项 | 预期像素 |
| --- | --- | --- | --- |
| HEVC Main | `--decode-ceiling` | `--codec hevc-main` | 420v |
| HEVC Main10 | `--decode-ceiling --ceiling-10bit` | `--codec hevc-main10` | x420 |
| VP9 | `--vp9-4k` | `--codec vp9` | 420v |
| AV1 | `--av1-4k` | `--codec av1` | 420v |

VP9、AV1 的帧数、预热和提交深度使用 `--codec-frames`、`--warmup`、`--inflight`。外部输入需要与台架兼容的单个完整 8 位 4:2:0 帧组，首帧为关键帧，使用 `--vp9-ivf` 或 `--av1-ivf` 选择本地合成的 IVF。保留编码参数、码率、帧组长度和输入摘要，避免将不同内容当作同一次对照。

## 每帧交付

台架逐个提交编号核对回调、非空图像、IOSurface、双平面尺寸与像素格式。检查器遇到逐帧交付字段时自动验证，使用 `--require-delivery` 还会拒绝旧版汇总。回调可以乱序到达，`completion_inversions` 记录相邻编号完成时刻的逆序次数。重复、遗漏或无法归属的回调都使本次检查失败。

`submit_to_first_output_ms` 自首个提交起算，`session_create_ms` 和 `session_invalidate_ms` 分别记录会话创建和失效的耗时。等待剩余图像可能和回调交付重叠。不要将各时段简单相加。此模式核验每帧元数据，`pixel_content_verified` 为假。核对像素内容需要额外的合成图案或参考数据。

## 退出后的完整验收

使用 [video-watch.sh](../tools/lab/bench/video-watch.sh) 将同一负载的前后采样保存在主机上，先取 `before`、执行单个负载，再立即取 `after`。若提供前后文件，检查器会要求 31 个连续退出采样、同一开机与桌面、可用的电池和传感器数据、无新视频错误、实际硬件中断增长，以及核心关停后至少 60 秒的连续记录。两次传给工具的硬件计数必须与独立采样相吻合。

~~~sh
python3 -B tools/lab/bench/check-video-decode.py av1.json --codec av1 --frames 7200 --warmup 120 --before av1.before --after av1.after --require-delivery
~~~

只提供应用 JSON 时，`post_exit_verified` 始终为假。单次结果必须同时满足硬件属性、IOSurface 格式、回调交付、零拷贝计数、无新错误或拒绝、驱动首尾原始计数与上报增量一致。启动前已有错误通过 `baseline_errors` 单列。稳态帧率扣除了码流准备和预热，帧间隔取解码回调时间差，不能由此认定屏幕已按刷新率逐帧呈现。短合成片也不能替代真实复杂长片、跳播和播放器兼容性验收。

## 合成运动片段的像素与帧序

`--verify-samples` 只接受单个 VP9 或 AV1 合成测试片段及其已核对的参考文件。固定输入为 4K、每秒 30 帧、120 帧的完整帧组。每次至少连续解码两轮。每帧选取 20 × 12 个区域，在每个区域中核对 2 × 2 个亮度值和一对 Cb、Cr，同时检查显示时间戳、回调编号和跨轮边界。任意样本不符都判失败。该模式会读取图像内容，输出中不包含稳态帧率。未取样的像素不在结论范围内。

~~~sh
python3 -B tools/lab/bench/make-ivf-samples.py --codec vp9 vp9-4k-motion.ivf vp9-4k-motion.mvs
video-vt-bench --vp9-4k --vp9-ivf vp9-4k-motion.ivf --verify-ivf-samples vp9-4k-motion.mvs --codec-frames 240 --inflight 4 --json > vp9-samples.json
python3 -B tools/lab/bench/check-video-decode.py vp9-samples.json --codec vp9 --frames 240 --verify-samples
~~~

这条路径需要编入像素对照选项的诊断程序。普通台架输出不会被当成像素检查结果。输入及参考摘要不符会在检查时被拒绝。需要验证硬件关停时同样提供 `--before` 和 `--after`。


## HEVC Main10 回环与会话交接

`--main10-encode-only` 只核对硬件编码和 hvcC。用 `--main10-verify` 检查合成图像的 x420 亮度、色度和有效低位；`--main10-async-finish` 另覆盖末帧异步回执。编码与解码都要确认硬件属性、回调数量和错误计数。

诊断版的 `muyu-metal-probe --video --idle-handoff-smoke --json` 只生成一帧 Main10 关键帧，保留第一个解码实例，再用相同关键帧创建第二个实例。将报告和同一时间窗口的脱敏驱动事件交给[交接检查器](../tools/lab/bench/check-video-handoff.py)。必须按顺序观察到同一会话的预算清退和清退确认，且两帧均成功交付。只有两帧或缺少驱动计数时不能确认该场景已触发。

[运动样片说明](muyu-ivf-samples.md)列出固定参考格式和异常样本处理。
