<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 在 muyu 上验证 Core ML 与 HMX

本目录提供模型转换、执行路径验证和 CPU 数值对照。模型能加载、系统愿意调度到某个设备、该次预测实际提交了 HMX 运算，是三件需要分别核验的事。CDSP 的启用状态和硬件限制见[主板 NPU 说明](../../../docs/muyu-npu.md)。

## 从最小样例开始

在 macOS 上准备 Xcode、Python 3.11 或更新版本，以及本地的 scikit-learn 1.5.2 `digits.csv.gz`。仓库不附数据集、编译模型或目标机的运行记录。下列命令从本目录执行，产物存放在源码树之外。

```sh
out="$(mktemp -d)"
bash ../build-macos-arm64e.sh "$out"
python3 make_digits.py "$DIGITS_CSV_GZ" "$out"
bash build.sh "$out"
```

`DIGITS_CSV_GZ` 指向本地压缩数据文件。[生成器](make_digits.py) 先检查输入摘要，再生成固定种子的 64 → 64 → 10 分类器及 100 个留出样本。[构建脚本](build.sh) 使用同一目录中的 `libcdsprpc.dylib` 和 `Digits.mlmodel`。目标端样例 `muyu-coreml-test` 还需要匹配的 `libmuyu_vector.so`，其构建与算术语义见 [DSP 说明](../dsp/README.md)。

[自定义层](MuyuDensePair.m) 由 CPU 负责输入转换与输出拼装，矩阵运算交给外部图接口。核对时应逐项比较分数，再看分类标签。若要验证标准模型转换，在已安装 coremltools 和 NumPy 的环境中执行 `python3 test_lower_dense.py "$out"`，参见[转换器](lower_dense.py)。

## 按任务选择验证入口

| 任务 | 入口 | 检查重点 |
| --- | --- | --- |
| 核对图、权重和模型绑定 | [MuyuEspresso.m](MuyuEspresso.m)、[MuyuMIL.m](MuyuMIL.m)、[test-mil-host.sh](test-mil-host.sh) | 提供本地编译样例目录，检查张量形状、步长和数据依赖 |
| 三层投影与算术对照 | [test-dense3-host.sh](test-dense3-host.sh)、[test-exact-host.sh](test-exact-host.sh) | 使用模拟传输或本地参考结果，区分逐层舍入和逐步 FP16 乘加 |
| 图像与文字识别 | [test-image-graph.sh](test-image-graph.sh)、[test-cj.sh](test-cj.sh)、[test-orientation.sh](test-orientation.sh) | 对照本地图像、权重和预期输出，各脚本开头列出输入和可选构建模式 |
| 核对调度与执行回执 | [test-placement-host.sh](test-placement-host.sh)、[test-execution-host.sh](test-execution-host.sh) | 区分计算计划、实际提交、完成及输出发布 |
| 指定目标机上的测试组件 | [check-execution.sh](check-execution.sh)、[check-ordered.sh](check-ordered.sh)、[check-traffic.awk](check-traffic.awk) | 仅用于已部署的匹配测试环境，检查同一窗口内的调用、提交和完成记录 |

## 如何解释结果

- 模型加载和执行依赖形状、系数、算术模式与工作进程配置。系统可以回退到其他计算设备。自定义层或模拟传输的成功只覆盖所选路径。
- 做逐位比较前，先确认输入、模型摘要和 FP16 舍入位置相同。使用整数组合实现的 FP16 运算不证明硬件原生 FP16 执行。
- 归因到某次系统预测时，需把同一模型和执行窗口中的输出、匹配回执及 DSP 计数相互核对。设备累计计数本身不能确认调用者。空窗口、拒绝和不完整窗口应分别报告。
- 加载、预热、推理和释放分别计量。监听线程结束、提交前忙、真实 DSP 非零返回及超时需要单独列出。不得把恢复后的重试记成全程无错误。
- 系统桥接的消息约定见 [ANED-PROTOCOL.md](../ANED-PROTOCOL.md)。模型、输入和运行记录都应留在本地工作目录。
