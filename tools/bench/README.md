<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 120 fps 拖窗基准工具（`tools/bench/`）

真手指拖窗请看 [单指拖窗分段计时](FINGER-DRAG.md)。新版 `--finger` 只观察实际移窗，配合 `muyu-trace drag` 和 [离线分析器](finger_drag.py) 比较触摸、HID、桌面提交与 DPU 锁存。以下自动测试不覆盖这条路径。

[自动测试入口](../lab/bench/run.sh) 与本目录共用构建脚本、窗口程序、采集脚本和离线解析器。用 `MUYU_TRACE_BIN` 指定已构建的 `muyu-trace`，用 `MUYU_BENCH_OUT` 指定记录目录。离线分析无需运行设备端入口。

- `auto-window-drag.m`：窗口拖动基准源码，参数固定为 `960x680`、半径 `130.1`、圆心 `(320.0, 222.5)`、时长 `13s`、频率 `120 Hz`。
- `build.sh`：以 `arm64e` + `-fobjc-arc -O2` 编译并 `codesign --force --sign - --pagesize 4096` 签名到 `tools/bench/out/auto-window-drag`。
- `run-auto-drag.sh`：设备端单轮脚本，采集 `drag.log`、`thermal-series.txt`、`cap.{disp,gpu}.bin`、`cap.json`。
- `serialization.py`：离线解析 `ETR1` `cap.{disp,gpu}.bin`，计算 `SwapSub[N+1] - GpuRetire[N]` 的 `p50`/`p95` 与完全串行帧占比。

设备端脚本需要预先放置 `/tmp/auto-window-drag` 和 `/tmp/muyu-trace`。追踪工具源码见 [muyu-trace.c](../../userland/frametrace-analyze/muyu-trace.c)。
