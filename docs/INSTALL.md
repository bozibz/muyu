<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 使用已有系统卷临时引导 macOS

本文适用于已解锁、能恢复原系统的 Xiaomi Pad 7 Pro（`muyu`，SM8635）。验收目标为 macOS 27.3（26C5035r），默认使用 16 KiB CPU 页。建议先完成[主机检查](BUILDING.md)。

**进入桌面需要平板上已有与本次构建匹配的只读 `macos_root`。** 缺少根卷或根清单时，只能检查早期引导。本文不创建分区、不安装根卷，也不提供常驻刷写步骤。

## 1. 准备与恢复条件

- 确认设备型号、内存容量和当前系统版本。备份个人数据、原厂引导及现有可启动配置，准备对应版本的官方恢复包，确保能独立进入原厂恢复环境。
- 仅在自己的设备和已授权的调试环境下操作。保持原分区表、出厂校准、启动槽位及解锁状态。不要刷写、擦除、切槽或回锁。板级文件中 256 GB 参考布局的 1–31 号分区均受保护。不同容量或批次不可套用示例 LBA。
- 使用 `bringup`、`data-persist=0` 和 `piano-nvram-log=0`，不追加 `--esp`、`--persistent-data`、常驻配置或睡眠试验。Data 的修改会在重启时丢失。不要复用持久化测试种子。
- 使用同一构建生成的根卷、Data 种子、GPU 插件与信任缓存。厂商文件、设备树、镜像、带口令的配方和构建缓存均保存在仓库外，不公开设备标识、校准数据或完整日志。

## 2. 生成匹配的输入

以下命令从仓库根目录运行。使用独立的输入副本与空输出目录，主机必须有足够空间容纳 SDK、系统卷、工具链和中间文件。

```bash
set -eu
: "${MUYU_INPUTS:?指定外部输入目录}"
: "${MUYU_BUILD:?指定外部构建目录}"
mkdir -p "$MUYU_INPUTS/vendor" "$MUYU_INPUTS/git" "$MUYU_INPUTS/apple" "$MUYU_BUILD"
python3 -B tools/checks/check-persist-plan.py --self-test
```

**内存映射和打包设备树使用不同输入。** 将已授权导出的本机实时 FDT 存为 `live-fdt.dtb`，用于提取 DDR 和 HLOS 内存范围。将对应固件的原厂 ABL DTB 另存为 `muyu-stock-dtb.dtb`，供打包使用。不要把启动后已注入数据的 FDT 改名当成原厂 DTB。8 GB 与 12 GB 机型不能共用内存图。

```bash
python3 -B tools/muyu-memory.py --fdt "$MUYU_INPUTS/live-fdt.dtb" \
  --output "$MUYU_INPUTS/muyu-memory.json"
```

对照 [Apple 输入锁](../pins/apple.lock.toml)、[构建锁](../pins/kernel-build.lock.toml)和[固件清单](../pins/firmware.lock.toml)准备输入。主机需要匹配的 CLTools、KDK、iPhoneOS 与 MacOSX SDK。已合法取得的 Apple 输入可用 `tools/fetch-inputs.py verify` 检查。首次构建可能需要联网准备上游源码、工具和容器，离线时须预先缓存。

| `$MUYU_INPUTS/vendor/` 中的文件 | 用途 |
| --- | --- |
| `novatek_nt36532_o81_fw_csot.bin` | O81 触控 |
| `gen71100_gmu.bin`、`gen71100_sqe.fw`、`gen71100_zap.mbn` | Adreno 735 |
| `aw882xx_acf.bin` | 选配的 AW88261 功放配置 |
| `vpu30_2v.mbn` | 视频硬件加速，存在时构建器核对长度与摘要 |

```bash
python3 -B tools/fetch-inputs.py verify --cache "$MUYU_INPUTS/apple"
tools/check-host.sh --inputs "$MUYU_INPUTS"
python3 -B tools/repro.py verify
```

## 3. 在 macOS 主机制作桌面种子

已有匹配输入时可直接进入第 4 步。Linux 或 WSL2 可用 Docker 编译内核和打包，系统卷及原生 Metal 插件须在 macOS 主机制作。跨机器复制后重新核对文件摘要。

[卷构建脚本](../tools/build-muyu-volumes.sh)使用 macOS 的 APFS 工具及管理员权限。先核对 `MUYU_BUILD` 指向全新的主机目录。在 `$MUYU_INPUTS/muyu-desktop-recipe.toml` 准备私有配方，或用 `MUYU_RECIPE` 指定路径。字段见[卷生成器](../image/build_volumes.py)。不要把该文件加入源码。

以下示例选用回退栈 NativeMetal V2。上游版本见[版本锁](../pins/native-metal-v2.lock.toml)。如果已有 TurnipMetal 配套卷，保持其原始插件和配方，参见[图形栈](GRAPHICS.md)。

```bash
git clone https://github.com/UniXNU/NativeMetal.git "$MUYU_INPUTS/git/NativeMetal"
git clone https://gitlab.freedesktop.org/mesa/mesa.git "$MUYU_INPUTS/git/mesa-nativemetal"
tools/build-muyu-volumes.sh
gpu="$MUYU_BUILD/native-metal-v2"
tools/build native-metal-v2 --inputs "$MUYU_INPUTS" --output "$gpu"
export MUYU_SEED="$gpu/scratch-data-nmv2-ram.img"
export MUYU_TRUST="$gpu/apple-gpu-nmv2.trustcache"
python3 -B tools/stage-metal-seed.py \
  --seed "$MUYU_BUILD/volumes/scratch-data.img" \
  --trust "$MUYU_BUILD/volumes/apple.trustcache" \
  --bundle "$gpu/graphics/NativeAdrenoMetalV2.bundle" \
  --publish-marker NativeAdrenoMetalV2.publish \
  --out-seed "$MUYU_SEED" --out-trust "$MUYU_TRUST"
```

保留 `NativeAdrenoMetalV2.publish`。缺少该标记可能导致图形插件初始化失败并反复重启 WindowServer。如果制作了新的 `root.img`，需先确认设备已有的系统卷与这套输入匹配。不要将本步骤的主机输出直接写入平板。

## 4. 打包临时镜像

先核对 `MUYU_SEED` 和 `MUYU_TRUST`。以下参数适用于 12 GB 配置。900 秒自动复位是本次临时测试的上限，独立于开机菜单倒计时。

```bash
: "${MUYU_SEED:?指定仅供临时引导的 Data 种子}"
: "${MUYU_TRUST:?指定配套信任缓存}"
out=$(mktemp -d "$MUYU_BUILD/ram.XXXXXXXX")
tools/build boot --profile bringup --page-profile mixed16k \
  --inputs "$MUYU_INPUTS" --output "$out" \
  --memory-map "$MUYU_INPUTS/muyu-memory.json" \
  --dtb "$MUYU_INPUTS/muyu-stock-dtb.dtb" --reset-after 900 \
  --data-seed "$MUYU_SEED" --trust-cache "$MUYU_TRUST" \
  --boot-arg data-persist=0 --boot-arg piano-nvram-log=0
git rev-parse HEAD
shasum -a 256 "$out/boot-16k.img"
```

8 GB 设备须另用本机内存图。保留 16 KiB 页配置，在上述构建命令中追加下列参数，收紧易失磁盘和压缩器预算。此配置关闭视频加速，不能用于视频验收。

```text
--boot-arg data-volatile-mib=1536 --boot-arg data-volatile-reserve-mib=256
--boot-arg vm_compression_limit=98304 --boot-arg piano-video=0
--boot-arg 'k27-deny-exec2=WallpaperAerials*,WallpaperVideo*,WallpaperSonoma*,WallpaperSequoia*,WallpaperDynamic*'
```

## 5. 一次性引导与退出

仅在已确认设备唯一、输入匹配、有可用恢复路径且已保存工作后执行。使用官方 Platform Tools，设备序列号仅在本机指定。WSL2 用户可将核验过的同一文件移到 Windows，再使用原生 fastboot。不要自动重试。

```bash
fastboot devices
fastboot -s "${MUYU_SERIAL:?指定已核对的设备}" boot "$out/boot-16k.img"
```

进入系统后核对 `sysctl -n hw.pagesize` 为 `16384`、有效参数包含 `data-persist=0` 与 `piano-nvram-log=0`。检查根卷来源、可用 Data 空间、显示和输入。只保留脱敏的必要诊断。退出前将需要的文件保存到设备外，重启回原系统。

| 现象 | 先做的检查 |
| --- | --- |
| 构建报内存或 FDT 不匹配 | 回到第 2 步，核对机型、固件、内存图和原厂 DTB |
| 根清单缺失 | 停止尝试，确认是否已具备匹配的 `macos_root` |
| WindowServer 反复退出 | 核对 GPU 插件、发布标记、信任缓存及旧版覆盖路径 |
| 黑屏、卡死、异常复位或无法回到原系统 | 停止测试，使用事先准备的官方恢复流程。不要临时改写引导分区来排障 |

常驻安装有独立的引导包、菜单和持久 Data 约束。参见[引导链与回退条件](BOOT-CHAIN.md)。
