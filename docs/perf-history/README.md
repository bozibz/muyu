<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 性能基线

[baseline.json](baseline.json) 是 [perf-gate.py](../../tools/lab/perf-gate.py) 的默认比较输入。它包含已有设备样本和目标阈值。未测量的项目保留为 `null`，不能改成零或当作通过。

候选记录应单独保存。比较前核对同一机型、内存、图形栈、刷新率、亮度、供电和负载。吞吐用 MB/s，功率用 mW，内核唤醒与总唤醒分别统计。不要从亮屏或接电数据推算纯电池待机。

在仓库根运行 `python3 -B tools/lab/perf-gate.py --help` 查看候选记录格式和比较选项。只在确认硬件结果可复现后更新基线。
