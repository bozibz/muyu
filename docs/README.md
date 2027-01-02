<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 小米平板 7 Pro 开发文档

本仓库适用于 `muyu`（SM8635）。先读[已知限制](known-issues.md)，再选择与设备状态相符的流程。

| 目的 | 入口 |
| --- | --- |
| 在主机准备输入、复现构建 | [构建环境](BUILDING.md) · [内核补丁顺序](kernel/xnu-12377.121.6-patches.md) |
| 使用已有系统卷进行一次临时引导 | [临时引导与恢复](INSTALL.md) · [启动参数](boot-args.md) |
| 核对常驻引导、菜单或回退包 | [引导链](BOOT-CHAIN.md) |
| 查代码归属与许可 | [架构](ARCHITECTURE.md) · [来源与许可](../PROVENANCE.md) |

## 子系统

| 类别 | 设计与验证 |
| --- | --- |
| 显示和图形 | [图形栈与测量](GRAPHICS.md) · [USB-C 外接显示](muyu-displayport.md) |
| 视频与相机 | [硬件编解码与交付检查](muyu-decode-check.md) · [相机探测与限制](muyu-camera.md) |
| 输入 | [键盘盖与触控板](muyu-keyboard-android.md) · [手写笔](muyu-pen-vendor-evidence.md) |
| 音频与无线 | [板载音频](muyu-audio-quality.md) · [蓝牙语音](muyu-bt-voice.md) · [HFP 协商](muyu-bt-hfp.md) · [Wi-Fi 计数](muyu-wifi-transfer.md) |
| 电源 | [睡眠与唤醒](muyu-sleep-wake.md) · [DDR 与 ADSP 资源](muyu-ddr-resources.md) |
| 计算与诊断 | [Hexagon 与 Core ML](muyu-npu.md) · [只读诊断](muyu-diagnostics.md) · [性能基线](perf-history/README.md) |

[返回项目首页](../README.md)
