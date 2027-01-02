<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 蓝牙耳机与通话

本机原厂配置对应 WCN7850 Hamilton 2.0。历史启动记录选用 `image/hmtbtfw20.tlv` 和 `image/hmtnv20.bin`，匹配逻辑见 [BtFirmware.c](../drivers/soc/bluetooth/BtFirmware.c)。引导成功只确认控制器识别，A2DP 播放和 HFP 双向通话需分别验收。

Android 的 PAL 配置将耳机播放和采集分别接到 `SLIM-DEV1-RX-7` 与 `SLIM-DEV1-TX-7`。公开端点为 PCM16 单声道 8/16 kHz。厂商 HAL 也能处理 H4 类型 `03`，但现有板级快照没有活跃 SCO 呼叫。不能从文件中存在某条路由推断实际空口选择。

## 核对一次连接

1. 从[协商记录](muyu-bt-hfp.md)确定双方角色、最终选择和同步连接结果。将每次连接分开，断链后不得沿用上次的句柄或编解码器。
2. 使用 [BtScoFormat.h](../drivers/soc/bluetooth/BtScoFormat.h) 区分主机格式、空口格式和帧长。只在能力、传输方式与连接完成事件一致时使用对应转换。
3. 通过 [HCI 桥接](../drivers/soc/bluetooth/ErhaiBtHciShim.h)核对上下行包数、字节数、错误包、回执与队列积压。连接成功后单独检验双向声音、静音、断链和重新连接。真实通话仍待复核。

| 路径 | 7.5 ms 对应的数据量 | 适用边界 |
| --- | --- | --- |
| CVSD 配套 PCM | 60 个 8 kHz 样本，共 120 字节 | 主机侧 16,000 B/s |
| 控制器处理 mSBC | 120 个 16 kHz 样本，共 240 字节 | 主机侧 32,000 B/s，需要透明空口及控制器支持 |
| 透明 mSBC | H2 头 2 字节、编码块 57 字节、填充 1 字节 | 最小完整单元 60 字节，不能用单个分片判断协商结果 |
| LC3-SWB | 240 个 32 kHz 样本，对应 58 字节编码块和 2 字节 H2 头 | 仅原厂参数与离线格式核对 |

## 离线复核

[控制器](../drivers/soc/bluetooth/tests/check_muyu_bt_controller.py)、[原厂路由](../drivers/soc/bluetooth/tests/check_muyu_bt_routes.py)和[mSBC 检查器](../drivers/soc/bluetooth/tests/check_muyu_msbc.py)只用于匹配版本的本地资料。用[脱敏回放说明](../drivers/soc/bluetooth/replay/README.md)准备合成或已脱敏的事件，按[历史计数检查器](../drivers/soc/bluetooth/tests/check_voice_history.py)区分完整窗口和累计统计。不要保存或公开设备地址、配对信息、音频和原始 HCI 日志。
