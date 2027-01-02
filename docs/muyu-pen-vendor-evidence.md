<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# O81 手写笔与防掌误触

触控控制器通过 SPI 提供笔尖和笔环矩阵，蓝牙 HID 提供压力。两路输入异步到达。默认关闭笔输入，只打开 `muyu-pen=1` 时仍处于诊断模式，单独设置 `muyu-pen-decode=1` 不会启用笔。

| 步骤 | 设备依据与实现 |
| --- | --- |
| 选择面板 | [NvtProtocol.c](../drivers/board/muyu/touch/NvtProtocol.c)检查 NT36532 级联映射、39 字节记录、固件、尺寸和矩阵形状。普通读取 5417 字节，符合条件的笔输入读取 5433 字节 |
| 划分数据 | [PenPacket.h](../drivers/board/muyu/touch/PenPacket.h)核实互补字段、累加和及分片。普通手指帧的有效区为 4880 字节，内层值仅接受 3 或 14。错误笔帧不能转作手指输入 |
| 计算位置 | [PenSignal.h](../drivers/board/muyu/touch/PenSignal.h)从有符号矩阵估算峰值和亚像素坐标。缺少环信号、悬停或位于首末节点时，倾角不可用 |
| 同步压力 | [PenWire.h](../drivers/board/muyu/touch/PenWire.h)和[MuyuTouch.cpp](../drivers/board/muyu/touch/MuyuTouch.cpp)按会话关联压力，不沿用上个连接的接触状态 |

首帧直接落笔要求笔尖和笔环两轴有效、笔尖两轴强度均达到 1500、面板有接触标志，并在 20 毫秒内收到同会话的非零压力。其余候选需要第二帧确认。零压、压力过期 50 毫秒或面板失联 100 毫秒都会结束按下。手指分片连续缺两组或间断 100 毫秒后释放旧触点。以上为驱动的判定规则，尚需实机校验。

[板级检查器](../drivers/board/muyu/touch/tests/check_o81_inputs.py)用于核对原厂输入，回放步骤见[手写笔工具](../userland/stylus/README.md)。使用合成数据检查抬笔、悬停、换代、同帧手指和过期压力。笔尖对齐、真实 BLE 延时、倾角方向和压感标定需要实物验证。请勿提交原始笔迹、蓝牙身份或配对信息。
