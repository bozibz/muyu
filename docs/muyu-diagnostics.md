<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 小米平板 7 Pro 硬件诊断

这两个工具按需运行。它们不会安装常驻服务、改动启动参数或刷写设备。

## 查看硬件资料

[采集脚本](../tools/probe/muyu-hw-truth-dump.py)按视频、GPU 与 LLCC、保留内存、传感器、显示、相机、USB 与 DP、手写笔、CDSP 九组输出 JSON 和 Markdown。先从仓库根目录检查本地输入即可，无需连接设备。

```sh
work=$(mktemp -d)
python3 -B tools/probe/muyu-hw-truth-dump.py --fdt boards/muyu/muyu.dts \
  --out "$work/hardware.json" --md "$work/hardware.md"
```

仓库 DTS 是模板，脚本不展开 include，内存布局等字段可能缺失。正式对照优先使用目标平板导出的完整 DTB。可通过 `--sysfs-dump`、`--dmesg`、`--sensors-list` 和 `--vendor-dir` 补充同一设备、同一版本的离线材料。

`verified` 表示脚本找到了该组所检查的字段。`partial` 和 `unverified` 标出缺项。状态不代表设备功能可用。内存候选位置还需核对固件、内核保留区和热重启留存情况，不要按报告直接改启动参数。

### 从 Android 读取

先用 `--print-adb-plan` 检查命令。只有显式使用 `--adb` 才会执行 ADB，连接多台设备时用 `--adb-target` 指定目标。`--su` 仅供已授权的设备手动选择，默认不使用。脚本读取设备树、内核日志、传感器列表、部分 sysfs 属性和厂商文件列表。

采集失败时报告保留其余结果，`capture_errors` 记录失败步骤，命令返回 1。没有采集到的字段不能作为硬件不支持某项功能的依据。报告文件仅供当前用户读写，分享前检查设备树路径、硬件标识和厂商信息。原始日志和报告均应留在仓库外。

## 查看 IOKit 服务继承关系

[探针](../userland/abi-probe/muyu-abi-probe.c)在 macOS 上只读查询六类服务各自的首个匹配实例。下列命令仅在临时目录构建并签名 arm64e 可执行文件。

```sh
work=$(mktemp -d)
python3 -B userland/abi-probe/build.py "$work"
"$work/install/usr/local/bin/muyu-abi-probe" --iokit
```

逐行查看 `present`、`absent` 和实际继承检查结果。返回 0 表示至少发现一项，且已发现的服务均满足预期继承关系。返回 1 表示存在不匹配或不能确认的继承关系，2 表示参数错误，3 表示没有匹配的服务。宿主 Mac 的结果不能代替目标平板验收。

`reference_slot_limit` 是实验分支的静态参考值。探针没有实测内核 vtable 长度，也不能证明所有方法签名或槽位兼容。

## 离线回归

```sh
python3 -B tests/tools/test_muyu_hw_truth_dump.py
bash userland/abi-probe/tests/run-host-tests.sh
```
