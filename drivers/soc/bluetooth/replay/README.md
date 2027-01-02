<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 蓝牙通话脱敏回放

[回放器](main.cpp) 只处理一个本地文本文件。它使用项目的 HFP 编解码协商检查器和 SCO 链路状态机，按顺序检查单个对端的控制和传输元数据。没有蓝牙或音频接口，不向设备发送任何指令，也不打开系统蓝牙记录。无需平板、原厂文件或联网。

## 直接试用

从仓库或离线包根目录运行。脚本用本地 C++20 编译器生成临时程序，退出时清理。下面的文件全部是合成输入，时间戳与包顺序均为测试安排。

```sh
dir=drivers/soc/bluetooth/replay
bash "$dir/replay.sh" --trace "$dir/msbc-setup.txt"
bash "$dir/replay.sh" --trace "$dir/cvsd-accept.txt"
bash "$dir/replay.sh" --trace "$dir/cvsd-fallback.txt"
bash "$dir/replay.sh" --trace "$dir/transparent.txt"
bash "$dir/replay.sh" --trace "$dir/lc3-metadata.txt" --allow-lc3
```

| 输入 | 预期摘要 |
|---|---|
| [mSBC 主动建立](msbc-setup.txt) | 双方明确选择 mSBC，主机收发均为 16 kHz PCM，7.5 ms 的整段对应 240 字节。 |
| [CVSD 被动接受](cvsd-accept.txt) | 双方没有声明可协商。保留默认 CVSD 与明确选中 CVSD 的区别。 |
| [宽带失败回落](cvsd-fallback.txt) | 第一次同步建立失败，再协商 CVSD 后连接成功。拒绝计数为 1。 |
| [透明传输](transparent.txt) | 仅含传输元数据，包长参考已有日志。看不到双方的编解码协商，归为未决。 |
| [LC3 参数](lc3-metadata.txt) | 必须显式允许离线解析该提议。这个参数只控制文件检查，不改变硬件、系统服务或驱动配置。 |

## 输入约定

每行以十进制相对微秒开头，之后用一个 ASCII 空格分隔动作及参数。行尾用 LF，最后一行可省略 LF。时间单调不减，最大 24 小时，最多 200 万条，每条最多 160 个可打印 ASCII 字符，文件最大 64 MiB。只允许普通文件，拒绝目录、管道、设备、标准输入和末级符号链接。

| 动作 | 参数与规则 |
|---|---|
| `BEGIN`、`END` | 标记一个独立的服务级连接。可连续写多个已结束的连接，不能交错。每个连接至少完成特征交换或发出过增强同步命令。 |
| `HF`、`AG` | 后接一行经过筛选的编解码控制消息。仅接受 [HFP 规则](../../../../docs/muyu-bt-hfp.md) 中的 BRSF、BAC、BCC、BCS、OK 和 ERROR。只保留与这些步骤对应的终结响应。 |
| `SETUP`、`ACCEPT` | 后接增强同步命令的 57 字节公共部分，以连续 114 个十六进制字符表示。先去掉 H4 类型、操作码、长度及开头的 2 字节句柄或 6 字节地址。两种命令各有独立的长度定义。不要输入整个 HCI 包。 |
| `STATUS n` | 命令状态，范围 0 至 255。非零终止这次尝试，零才进入等待同步连接阶段。 |
| `SYNC type slots window rx tx air` | 成功同步通知。依次为连接类型、发送间隔、重传窗口、空口收发字节数、空口模式。类型 0 是 SCO，2 是 eSCO。间隔单位 625 微秒。 |
| `SYNCERR n` | 同步连接建立失败，非零错误码。 |
| `CHANGE slots window rx tx` | 成功的同步参数变化通知。 |
| `TX n` | 发给控制器的 HCI 数据字节数，1 至 255。 |
| `RX status n` | 控制器交付的状态和 HCI 数据字节数，状态 0 至 3，长度 0 至 255。只提供数字，不带数据内容。 |
| `CLOSE` | 结束同步媒体链路。服务级连接仍可用于下一次协商。 |

不提供真实地址、句柄、电话号码、语音、原始 ACL 或 HCI 转储。不要把完整 AT 会话传给这个程序。所有身份字段使用内存中的占位值。只解析这一份文件，不推断并行通话。多链路并发由 [共存测试](../tests/voice_coexist_host.cpp) 单独验证。

## 结果

- 退出码 0 表示输入完整，未观察到明确矛盾。退出码 1 表示格式、顺序、超时、策略或编解码与空口参数发生冲突。退出码 2 表示文件或参数不可用。
- `confirmed` 只在正确的 BCS 提议、应答和最终 OK 完成后计数。特征交换结束但无最终明确选择时，`default_cvsd` 单列。协商中的缺尾、超过 5 秒的等待和无序消息会被拒绝。安卓部分厂商重试特例不由回放器自动补发。
- `rejected` 记录轨迹内的拒绝或连接失败，正常的失败后回落也会计入。它不直接决定文件是否有效。`unresolved` 表示仅凭可见参数无法归属到确定的主机 PCM 路径，包括透明传输和外部通道。
- `links` 按非空数据字节区分双向、单向与无数据。接收总字节 `rx_bytes` 包括带错误标记的数据，只有状态 0 计入 `clean_rx_bytes`。状态 1、2、3 各自计入 `rx_suspect`、`rx_missing`、`rx_partial`。长度 0 单独计入 `rx_empty`。这些数字不能说明可懂度或无线丢包率。
- `max_tx_gap_us`、`max_rx_gap_us` 是同一同步链路上相邻记录的最大间隔。不同链路之间的时间空隙不计入。程序不会输出输入路径、逐行原文或绝对时刻。
- `consistent=true` 不能单独证明协商成功或实际通话正常。应同时核对 `opened`、`links`、`unresolved`、`rejected` 及状态计数。

已有 XNU 文本日志另用 [历史记录检查器](../tests/check_voice_history.py) 只读筛选。它不会把摘要伪装成完整时间线。详见[离线验收说明](../../../../docs/muyu-bt-voice.md)。
