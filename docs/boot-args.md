<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 启动参数与预算

[构建入口](../tools/build) 默认使用 `--page-profile mixed16k`（16 KiB CPU 页表 + 4 KiB 外设 SMMU/DMA）与 `--profile bringup`。显式的 `--boot-arg KEY=VALUE` 可覆盖同名默认值。

## 常用参数

| 参数 | 默认值 / 含义 |
| --- | --- |
| `--page-profile` | 默认 `mixed16k`（未带种子时 `vm_compression_limit=163840`，即 16K 页下 2.5 GiB；带种子时改用 `vm_compressor=4`）；可选 `--page-profile 4k`（`655360`）作为回退 |
| `--profile daily` | 移除 `-v`、`rootauth=0`、`acm_fastsim=1`、`panic_on_crash_disabled=1` 和 `piano-reset-after` |
| `piano-reset-after` | bringup 默认 60 秒，`--reset-after 0` 取消自动复位 |
| `data-persist=0` | 仅易失 Data（纯 RAM 验证模式） |
| `piano-wifi-awdl` | 默认 `1`（启用原生 BSD `awdl0` / `PianoAirLink` 与 AirDrop）；传 `0` 关闭 |
| `piano-wifi-boot-on` | 原生启动默认 `0`，允许在系统 UI 中自由开关 Wi-Fi；传 `1` 强制开机上电 |
| `sm8750-bt-coex-clamp` | 默认 `1`（启用蓝牙/Wi-Fi 共存限流） |
| `sm8750-bt-le-dedup` | 默认 `1`（启用 BLE 扫描去重） |
| `muyu-audio=192` | 默认播放与内置双麦全双工。`64` 仅播放，`0` 关闭普通音频。WCD9395 采集按需启动，硬件效果待复测。 |
| `muyu-audio-capture-hw=0` | 关闭硬件采集，不发布内置麦克风就绪。 |
| `muyu-audio-mic-test=1` | 只用于明确选择的独占测试。传输就绪 5 秒后自动采集约 2 秒。另加 `muyu-mic-isolate=1` 会分三段测试双路、仅 AMIC1、仅 AMIC5。详见[双麦验证](muyu-audio-quality.md)。 |
| `piano-dpu-idle-refresh=1` | 亮屏静置后从 120 降至 60 Hz，默认关闭。动态刷新启用时须同时加 `piano-dpu-dyn-idle=1`。O81 的空闲策略仅使用同一面板指令组。 |
| `piano-dpu-idle-bw=0` | 关闭静置期间的平均带宽下调，保留刷新率策略。详见[亮屏功耗对照](GRAPHICS.md)。 |
| `muyu-thermal-shutdown` | 默认 `1`（≥107 °C 持续 1 s 应急关机保护），应保持开启 |
| `muyu-x4-isolate` | `daily-quiet.plist` 设为 `1`。三集群调度下，原本首选 X4 的实时和固定优先级线程组桶改为首选 A720，保留前台交互偏好及跨集群调度。用 `--boot-arg muyu-x4-isolate=0` 恢复原策略。 |
| `piano-sleep-max` | `daily-quiet.plist` 设为 `86400`（24 小时）；切勿设为 `0` |
| `piano-dpu-cursor` | 默认 `1`（硬件光标）；传 `0` 应急退回软件光标 |
| `piano-boot-args` | ADT 尾部由工具生成，请勿手工指定 |

## 持久化桌面构建的 Wi-Fi 参数组

`muyu` 桌面镜像应保留以下基线参数（改动 boot-args 时请勿删减）：

```text
piano-wifi=8 piano-wifi-country=CN piano-wifi-cal=1 piano-wifi-qmi-stock=1
piano-wifi-wmiinit-ext=16 piano-wifi-l6pre=9892799 piano-wifi-l6rxsel=2
piano-wifi-rxhash=2 piano-wifi-rxhash-postvdev=1 piano-wifi-l7=7999
piano-wifi-defer=3 piano-wifi-apple80211=1 piano-wifi-sheng=511
piano-wifi-native-boot=1 piano-wifi-phy=3 piano-wifi-iova=1
```

## 长度上限与校验

[打包器](../tools/boot/boot-build-kc.py) 规范化空格后为 `CommandLine` 保留最多 **895 ASCII 字节**，内核合并后最多 **4095 字节**。

`tools/build boot --profile daily` 使用驱动默认值 `native-gop-display-builtin=1`、`native-gop-display-120=1`、`piano-dpu=2`、`piano-dpu-flip=4`，省去这四个参数。配方和 `--boot-arg` 仍可显式覆盖，命令行优先。使用 `--boot-recipe boards/muyu/profiles/daily-quiet.plist`、持久化 Data、配套种子、信任缓存和项目镜像时，可用 `--dry-run` 复核长度。


```bash
python3 -B tools/checks/check-boot-args.py --boot-args='-v native-ufs-root=1 data-persist=0'
python3 -B tools/checks/check-bootargs-len.py
```
