<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 小米平板 7 Pro 的 Hexagon NPU

默认启动保留 `muyu-cdsp=0`。CDSP 关闭时只发布诊断状态，两个逻辑 ANE 服务要求提供方的 `muyu-cdsp-enabled` 属性为真。引导器仅在 `muyu-cdsp=1` 和 `muyu-ane-discovery=1` 各出现一次时添加逻辑设备节点。日常配置仍为 Balanced。

## 功能边界

- **HMX 会话**　同一工作线程可在有界批次内复用 UserPD。模型切换、空闲和工作线程退出前调用 `muyu_npu_end_batch`，检查返回值。释放电源请求失败或监听线程退出异常时，调用方应记录失败。主机库和 [DSP 模块](../userland/cdsp-npu/dsp/README.md) 应从同一提交构建。
- **Core ML**　可使用自定义层或实验性系统桥接。只支持能够验证结构、权重和缓冲区布局的模型。系统可以选择其他计算设备，单次预测成功不能证明使用了 HMX。参见[Core ML 使用和验证](../userland/cdsp-npu/coreml/README.md)。
- **OCR**　中日文单行识别与文本方向判断有独立的测试路径。合并时使用本地 26C5035r 的中日文模型，在模拟 HMX 上识别出“小米平板”，25 行共 500 个候选排序结果与参考实现一致。该结果不代表系统 Vision 已在平板上全程使用 HMX。

## 主机复测

在仓库根目录运行。后两项需要 macOS、Xcode 和安装了 NumPy 的 Python。方向测试自动在临时目录生成 MIL 1.3 数据，只检查权重解码和卷积输出。完整方向推理还需要与设备编译缓存匹配的 HWX、MIL、权重和位置张量。

```sh
python3 -B tools/checks/check-boot-args.py --self-test
python3 -B tools/host-tests.py --sanitize --run drivers/soc/cdsp/ userland/cdsp-npu/ test_metal_graph_policy
bash userland/cdsp-npu/coreml/test-spatial-host.sh
python3 -B userland/cdsp-npu/coreml/sequence_fixture.py
```

主机检查包括 arm64e 编译、Hexagon v73 模块构建、模拟传输、Core ML 数值对照和 Metal 回退。当前版本仍需在平板上复测连续预测、切换模型、监听线程退出、实际电源释放、睡眠恢复与 Vision 调度。

### Dense3 计数与输出核对

[设备探针](../userland/cdsp-npu/tests/dense3_device.c) 保留原有的数值验证与退出状态。历史字段 `calls_before`、`calls_after` 只统计成功返回。新增的 `accounting` 按测试前后的差值分别列出总调用、成功、非零返回、故障、门控拒绝、映射与解除映射，以及进程内的预测、干净退出、监听器和控制请求重试。进程内的预测包含预热。重复测试时不把早期重试带入下一轮。

- 取样失败、ABI 不一致、启动代次改变或累计计数回退时，`accounting` 为 `null`。当总调用与分类不符，或已知非零来源超过实际非零总数时，`unmatched_nonzero` 为 `null`。
- 只有释放、监听器结束和关闭状态全部通过后，才计入干净退出。库重试计数只包括已登记、尚未提交给 DSP 的忙返回。原始非零值一直保留。重试后即使余数为零，`transport_clean` 仍为假。
- `transport_clean` 对照此独立负载的 [Core ML 复核规则](../userland/cdsp-npu/coreml/measure_dense3.m)，核对每批 3 次映射、12 次成功的辅助调用、1 次正常退出以及每帧 1 次预测。它不适用于多个并发客户端，也不替代原有的零错误验收。主机模拟永远不会声称设备 HMX 或传输验收通过。
- 例如，40 次预测、4 批关闭、88 次成功、5 次非零，在没有同一窗口的重试证据时仍有 1 次无法解释。观察到 1 次相应的重试时，数值上可以核对，但无法由设备级累计计数证明某一次具体调用的归属。

可单独运行 `sh userland/cdsp-npu/tests/run-host-tests.sh` 检查 [计数模型](../userland/cdsp-npu/tests/dense3_accounting_host.c) 和模拟的实际输出。该测试不连接平板。
