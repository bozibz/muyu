<!-- SPDX-License-Identifier: BSD-2-Clause-Patent AND BSD-3-Clause -->
# 板载音频

平台为 O81、SM8635，板级依据取自 `OS4.0.4.0.XOYCNXM` 的设备树、音频策略、PAL、AudioReach 与 ACF。Android 配置、主机模型和实际声学结果分别核验。扬声器能播放不代表双麦、回声参考和通话路径已经通过验收。

## 扬声器与功放

功放通道资料沿用原板级功放说明的 `BSD-3-Clause` 许可。其余说明沿用 `BSD-2-Clause-Patent`。

HAL 接受双声道 S16。扬声器图将信号转换成 48 kHz、四个 32 位 TDM 槽，短帧同步、延迟一位，槽掩码 15，位时钟 6.144 MHz。旋转映射见[扬声器路由](../drivers/board/muyu/audio/SpeakerRoute.h)和[四槽混音](../drivers/board/muyu/audio/SpeakerMix.h)。

| AW88261 通道 | I²C | Reset / IRQ GPIO | 设备树标签 | Music 槽 |
| --- | --- | --- | --- | --- |
| 0 | `0x34` | 30 / 47 | top_left | 2 |
| 1 | `0x35` | 149 / 69 | top_right | 0 |
| 2 | `0x36` | 123 / 31 | bottom_right | 1 |
| 3 | `0x37` | 124 / 129 | bottom_left | 3 |

设备树标签和旧横屏定位存在差异。变更映射前必须逐槽复核，不能仅按 I²C 地址排序。[功放配置](../drivers/board/muyu/audio/MuyuAudioAcf.h)按原厂 Music 场景解析。寄存器量化步长表示名义衰减，不能据此计算声压。保留原有静音、保护、过热处理及启动失败回滚顺序。

## 输入和处理

[双麦路由](../drivers/board/muyu/audio/capture/MicRouteMuyu.h)经过 WCD9395 与 SoundWire，原始 HAL 输出 48 kHz 双声道 S16。AMIC1 与 AMIC5 要求独立验证。通道隔离测试比较同一声道跨窗口及同一窗口的左右幅度比，目标均为至少 4∶1。只有安静输入、双路同时有波形或两个非零计数，均不足以判断路由正确。使用[通道报告](../drivers/board/muyu/audio/tests/mic_report.py)核查脱敏统计。录音与真实声道定位仍待实测。

原厂策略在语音通信场景启用 AEC 和 NS，普通录音、唤醒与 HDR 配置不同。本项目的[回声参考](../drivers/board/muyu/audio/EchoReference.h)只处理可选降噪客户端的输入，原始双声道不经过这条处理链。[降噪处理](../userland/audio-mic-ns/MicNsCore.c)须分别验证近端、远端和双讲。

| 选择 | 行为 |
| --- | --- |
| `muyu-audio=192`、`64`、`0` | 分别选择全双工、仅播放、关闭普通音频。另可用 `muyu-audio-capture-hw=0` 禁用硬件采集 |
| `muyu-audio-eq`、`muyu-audio-o81-profile` | 默认关闭。O81 曲线还需要 EQ 开启。通过 `PlaybackO81ProfileLatched` 和 `PlaybackLastO81EqFrames` 核对实际处理 |
| `muyu-audio-precision` | 独立的播放精度开关。对比曲线时保持一致 |
| `muyu-audio-echo` | 默认关闭。需有效降噪客户端和板载双工图，关闭时清理参考匹配 |

## 离线检查

- [播放图](../drivers/board/muyu/audio/tests/check_muyu_playback_graph.py)、[功放](../drivers/board/muyu/audio/tests/check_muyu_amplifiers.py)、[路由](../drivers/board/muyu/audio/tests/check_muyu_audio_routes.py)、[语音处理](../drivers/board/muyu/audio/tests/check_muyu_voice_processing.py)均依赖对应版本的本地原厂输入。参数以各工具的 `--help` 为准。
- [合成台架](../drivers/board/muyu/audio/tests/run-host-tests.sh)用于核对报文、回滚和处理行为。实际播放另需核对缺帧、削顶、停播残留和功放异常。没有明确授权时不要启用麦克风测试，也不要提交声音样本。

蓝牙通话有独立的[控制和音频路径](muyu-bt-voice.md)。
