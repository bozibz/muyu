<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# UniXNU muyu

[English](README.md) · [开发文档](docs/README.md) · [已知问题](docs/known-issues.md)

在 **小米平板 7 Pro**（`muyu`）上原生运行 **macOS 27.3**（`26C5035r`）。本项目基于 [UniXNU](https://github.com/UniXNU/UniXNU) 独立开发。

12 GB 机型可临时引导进入桌面，也可从内置存储启动，保留 macOS / Android 双启动菜单。8 GB 机型尚未验证。

## 硬件支持

| 项目 | 状态 | 说明 |
| --- | --- | --- |
| CPU | ✅ 可用 | 骁龙 8s Gen 3（SM8635），八核，16 KiB 系统页 |
| [GPU 与 Metal](docs/GRAPHICS.md) | ✅ 可用 | Adreno 735，TurnipMetal，GPU 基础页 4 KiB |
| 存储 | ✅ 可用 | UFS，APFS Data 持久化 |
| 内屏与触控 | ✅ 可用 | 3200 × 2136，60 / 120 Hz，多点触控与旋转 |
| [视频硬解](docs/muyu-decode-check.md) | ✅ 单路 | 4K HEVC Main / Main10、VP9、AV1，零拷贝输出 |
| [扬声器](docs/muyu-audio-quality.md) | ✅ 可用 | 立体声播放 |
| USB-C 与 OTG | ✅ 可用† | USB 有线网络与外设 |
| [Wi-Fi](docs/muyu-wifi-transfer.md) | ✅ 可用† | WCN7850，隔空投送待验证 |
| [蓝牙](docs/muyu-bt-voice.md) | ✅ 可用† | 基础连接，双向通话待验证 |
| 电池与充电 | ✅ 可用† | 电量显示，支持小米 67 W 快充 |
| 视频硬编 | 🟡 部分可用 | 4K HEVC Main10 回环短测通过 |
| 麦克风 | 🟡 部分可用 | 两路麦克风分别通过采集短测 |
| 传感器 | 🟡 部分可用 | 可读取环境光和运动数据，自动亮度待验证 |
| [睡眠与唤醒](docs/muyu-sleep-wake.md) | 🧪 实验性 | 唤醒时可能黑屏或重启 |
| [Hexagon NPU](docs/muyu-npu.md) | 🧪 实验性 | HMX 自检通过，默认关闭 |
| 输入配件 | ⚪ 待验证 | [键盘盖与触控板](docs/muyu-keyboard-android.md)、[手写笔](docs/muyu-pen-vendor-evidence.md)默认关闭 |
| 摄像与外接显示 | ❌ 暂不可用 | [前后摄像头](docs/muyu-camera.md)、[USB-C DisplayPort](docs/muyu-displayport.md) |

† 标注项尚未深入测试。67 W 为快充规格，实际峰值功率待验证。

## 构建与引导

[构建指南](docs/BUILDING.md) · [临时引导与恢复](docs/INSTALL.md) · [常驻引导与回退](docs/BOOT-CHAIN.md)

仅提供源码，系统镜像与厂商固件需自行准备。进入桌面需要平板上已有匹配的 `macos_root` 系统卷。操作前请备份数据并确认能恢复原系统。

感谢 [UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng)、`yehua123-oos/UniXNU-muyu`、[erhai](https://github.com/yzddmr6/onepluspad-2pro-macos) 和 Project Silicium 的贡献者。

[BSD-2-Clause-Patent](LICENSE) · [组件许可](NOTICE) · [来源与致谢](PROVENANCE.md)
