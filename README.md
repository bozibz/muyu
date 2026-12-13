# Skyward · 小米平板7（uke）

[English](README.en.md) | [上游项目 kirklin/skyward](https://github.com/kirklin/skyward) | [移植笔记](docs/uke.md) | [下载](../../releases)

这是 [kirklin/skyward](https://github.com/kirklin/skyward)（用 Rust 从零写的 recovery）的 fork，
在对它做**小米平板7**（`uke`，骁龙 7+ Gen 3 / SM7675）的适配与维护。

上游那份 codebase 本身就能认平板：布局在 `w > h && 宽 ≥ 840dp && 高 ≥ 520dp` 时自动切双栏，
uke 的 3200×2136 屏正好命中。这个 fork 补的是这台机器特有的几件事。

## 状态

| 功能 | 状态 | 说明 |
|---|---|---|
| 显示 | ✅ | 3200×2136，120Hz 扫描（144Hz 带宽不够，见下） |
| 触摸 | ✅ | Novatek NT36532，走小米自己的 touchfeature 服务解 THP 原始帧，270° 轴向映射；该服务与依赖库已打进镜像（`/skyward/touch`），不依赖 `/odm` 挂载 |
| 息屏 / 唤醒 | ✅ | 电源键正常；显示链路不关，只关背光 |
| WLAN | ✅ | QCA6750 / icnss2，可扫描并连接；MAC 用 persist 里的出厂值，与安卓一致 |
| 双系统 | ✅ | 槽位 B 的 Windows（Mu UEFI + esp/win）会在双系统页列出，可切槽位 |
| 分区 / 备份 / 安装 ROM | ✅ | 上游功能 |
| ADB / fastbootd / MTP | ✅ | 上游功能 |

## 刷入

前置：**已解锁 bootloader**。解锁后设备处于 orange 状态，bootloader 不校验 recovery 的 AVB
——几年前的老 TWRP 照样能启动，所以不存在"版本回滚被拒"。镜像是基于 `OS4.0.4.0.XOZCNXM` 的
recovery 分区做的，系统差太多时触摸、WLAN 等依赖厂商文件的部分可能失配，建议同版本或相近版本。

```
fastboot flash recovery_a skyward-uke-20261213.img
fastboot reboot recovery
```

只写 `recovery_a`，不动 `boot` / `init_boot` / `vbmeta` / `super` / userdata —— 安卓启动和
装在槽位 B 的 Windows 都不受影响。回滚就把官方包里那份 `recovery.img` 刷回 `recovery_a`。

进 recovery：`adb reboot recovery`，或关机后 **电源 + 音量上**。

## 已知限制

- **144Hz 不能开**：线性（未压缩）帧缓冲在 144Hz 需要约 3.9GB/s，面板每帧欠载，只出顶部一条。
  已限制到面板首选的 120Hz。
- **WLAN 依赖装机分区**：配置读自 `/vendor/etc/wifi/qca6750/WCNSS_qcom_cfg.ini`，系统版本不同要改。
- **槽位 B 进不了 recovery**：bootloader 在 B 槽只启 UEFI 载荷、不看 recovery 分区。从 Windows
  回来要用 Windows 侧的工具，或 `fastboot set_active a`。
- 别用「安装第二系统」去装 Windows：那套会写 boot 分区，会和 Mu 双系统布局打架。

## 这台机器要了什么

见 [docs/uke.md](docs/uke.md)，逐项写了每个配置为什么这么设、怎么排查出来的：
显示带宽、面板低功耗模式、触摸服务与 ICU 库、WLAN 的四步启动（WPSS、固件路径、驱动配置、冷启动）、
以及双系统识别为什么要绕开上游的写入路径。

## 构建

需要 Rust 1.100 与 Android NDK；`skyward-pack` 依赖 unix 调用，要在 Linux 上跑。

```
cargo ndk -t arm64-v8a --platform 30 build --release -p skyward

skyward-pack recovery \
  --stock recovery.img \
  --binary target/aarch64-linux-android/release/skyward \
  --system-init target/system-init/aarch64-linux-android/release/system-init \
  --config devices/uke.toml \
  --font MiSansVF.ttf --mono KirkMono-Regular.ttf --mono-license KirkMono-OFL.txt \
  --add libandroidicu.so:system/lib64/libandroidicu.so \
  --add libicui18n.so:system/lib64/libicui18n.so \
  --add libicuuc.so:system/lib64/libicuuc.so \
  --add libxml2.so:system/lib64/libxml2.so \
  --out skyward-uke.img
```

`--add` 的那四个库是小米触摸服务（`libxml2` → ICU）依赖的，recovery 自带的 ramdisk 没有，
本机也只存在 recovery 不挂载的 apex 里，所以从同一台机器的系统分区取。

## 与上游的关系

- 只维护 `uke` 分支，不向上游提 PR。
- `devices/uke.toml` 是设备配置；`docs/uke.md` 是移植笔记。
- 上游的英文说明保留在 [README.en.md](README.en.md)，上游的中文说明在 [README.zh-CN.md](README.zh-CN.md)。
- 同步上游：`git fetch origin main && git merge origin/main`。

## 许可

与上游一致（AGPL-3.0）。镜像里含从本机系统分区取的 ICU / libxml2 库与小米字体，分发时请留意各自的许可。
