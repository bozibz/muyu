<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 已知限制与验证范围

硬件目标为小米平板 7 Pro（`muyu`，SM8635）。主要实测来自 12 GB 设备，不能外推到所有固件、内存容量或配件组合。主机模型、临时引导和常驻使用分别记录。

| 模块 | 使用边界 |
| --- | --- |
| [内屏与图形](GRAPHICS.md) | O81 默认 120 Hz，可选 60 Hz。90 Hz 有切组失锁风险，144 Hz 未开放。跨显示分区出现光标欠载或花屏时可用 `piano-dpu-cursor=0` 回退 |
| [USB-C 显示](muyu-displayport.md) | 普通构建不加载 PianoDp。HPD 信号或观察服务出现不能证明外接屏出图 |
| [相机](muyu-camera.md) | 前后摄均未完成实拍。观察构建只发布静态要求，预期 ID 不能算作传感器读回 |
| [视频](muyu-decode-check.md) | 4K 测试应区分编码、解码、实际帧交付和退出后的资源释放。历史构建出现过会话超时和退出后复位。不能用一个格式的结果替代另一个格式 |
| [音频](muyu-audio-quality.md)与[蓝牙](muyu-bt-voice.md) | 播放路径与录音分开验收。双麦独立性、实际声学效果和耳机双向通话仍待实机复核 |
| [键盘盖](muyu-keyboard-android.md)与[手写笔](muyu-pen-vendor-evidence.md) | 默认关闭。合成回放不能验证附件固件、触点定位、压感和掌拒效果 |
| [NPU](muyu-npu.md) | CDSP 默认关闭。仅部分结构和数据类型有处理路径。系统框架可能回退到其他设备 |
| [睡眠](muyu-sleep-wake.md) | 已有接电定时恢复及电源键实测。合盖、活动视频挂起和纯电池深睡功耗仍未验证 |

## 安装与恢复

- 首次只按[临时引导指南](INSTALL.md)操作。已有系统的菜单、倒计时、回退包和用户数据应独立备份。不要向原厂引导分区写入纯 UEFI 镜像。
- 保留所有固件、身份及校准信息在本地。厂商文件名不代表已核对版本和摘要。
- Data 种子容量会限制可用空间。出现 `ENOSPC` 时先确认种子与已有存储的尺寸、可用容量及恢复条件，不要自动重建持久存储。旧 `/Library/GPUBundles` 副本可能遮蔽系统插件，先核对[迁移脚本](../tools/migrations/retire-legacy-gpubundles.sh)的适用条件。
