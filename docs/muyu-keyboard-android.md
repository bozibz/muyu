<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# O81 键盘盖与触控板

`muyu-keyboard=0` 是默认值。关闭时只发布诊断服务，不执行总线轮询、投票或 HID 输入。现有静态资料确认板端 MCU 的历史版本为 `XM_O81_V209-0729`，不能据此推断键盘盖和触控板实际版本。Mac 上的附件输入、触控手势和热插拔仍待实测。

## 设备与固件边界

- WN8030 为板端桥接 MCU，WN8012 和 FTS5452 分别对应键盘盖与触控板。三类文件不可互换。出现 `fw=2`、`st=8` 表示 ROM 已应答 `0xc8`、正在等待镜像，无法据此判断附件已经接入。
- 默认构建不含 MCU 文件。私有构建的 `--keyboard-bridge` 只引入经校验的板端文件，运行时另受默认关闭的 `muyu-keyboard-bridge` 保护。显式暂存优先，验证失败不切换文件来源。不可将原厂文件或带有该文件的产物公开。
- 现有接口只取文件 `0x8000` 后的板端应用。ROM 内部是否持久写入尚未确认，不要把离线检查当成写入或升级许可。

## 控制和输入

[桥接协议](../drivers/board/muyu/keyboard/Wn8030Protocol.h)区分总线发送、MCU 收件和键盘效果回显。F0 状态 0 只表示转发被接受。需要操作码及设置值都相符的回显才能确认设置生效。重新连接更换代次，旧代响应不再计入。出现拆除、弹针故障、收发异常或过流时，应释放原有按键和触点，阻止旧输入继续生效。

| HID 报告 | 步长 | 核对内容 |
| --- | ---: | --- |
| `0x05` 键盘 | 9 字节 | 修饰键、保留字节和 6 个键位 |
| `0x02` 相对鼠标 | 8 字节 | 五个按键位，X、Y 与滚轮使用有符号小端 16 位 |
| `0x19` 触控板 | 21 字节 | 两个按键位、三个 6 字节触点槽，末字节为记录数 |
| `0x06` 消费控制 | 5 字节 | 桥接固件可同时送两项用途 |

[HID 描述符](../drivers/board/muyu/keyboard/HidDescriptors.h)、[边缘过滤](../drivers/board/muyu/keyboard/TouchpadFilter.h)和[滚轮回退](../drivers/board/muyu/keyboard/TouchpadScroll.h)分别处理报告格式、接触边界与滚动。Android 上层手势阈值不能直接套用到 macOS。

## 离线检查

[合成回放](../drivers/board/muyu/keyboard/replay/README.md)只接受规定的匿名报文。原厂输入可用[控制路径检查](../drivers/board/muyu/keyboard/tests/check_android_keyboard.py)、[固件检查](../drivers/board/muyu/keyboard/tests/check_keyboard_firmware.py)和[描述符检查](../drivers/board/muyu/keyboard/tests/check_keyboard_hid.py)复核。主机运行 `bash drivers/board/muyu/keyboard/tests/run-host-tests.sh`。

`keyboard_sent`、`consumer_sent`、`mouse_sent` 和 `mt_sent` 都包含中性释放报告。`native_sent` 是内屏计数，不能用于证明键盘盖已连接。只记录必要的聚合计数，不收集实际按键和触点。
