<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# UniXNU muyu

[简体中文](README.zh-CN.md) · [Documentation](docs/README.md) · [Known issues](docs/known-issues.md)

An independent [UniXNU](https://github.com/UniXNU/UniXNU) port that runs **macOS 27.3** (`26C5035r`) natively on the **Xiaomi Pad 7 Pro** (`muyu`).

The 12 GB model reaches the desktop via a temporary boot or from internal storage, with the existing macOS / Android boot menu intact. The 8 GB model remains unverified.

## Hardware support

| Component | Status | Notes |
| --- | --- | --- |
| CPU | ✅ Working | Snapdragon 8s Gen 3 (SM8635), eight cores, 16 KiB system pages |
| [GPU and Metal](docs/GRAPHICS.md) | ✅ Working | Adreno 735, TurnipMetal, 4 KiB GPU base pages |
| Storage | ✅ Working | UFS with persistent APFS Data |
| Display and touch | ✅ Working | 3200 × 2136 at 60 or 120 Hz, multitouch and rotation |
| [Hardware decoding](docs/muyu-decode-check.md) | ✅ Single stream | Zero-copy 4K HEVC Main / Main10, VP9 and AV1 |
| [Speakers](docs/muyu-audio-quality.md) | ✅ Working | Stereo playback |
| USB-C and OTG | ✅ Working† | USB networking and peripherals |
| [Wi-Fi](docs/muyu-wifi-transfer.md) | ✅ Working† | WCN7850. AirDrop remains unverified |
| [Bluetooth](docs/muyu-bt-voice.md) | ✅ Working† | Basic connectivity. Two-way calls remain unverified |
| Battery and charging | ✅ Working† | Battery level reporting and Xiaomi 67 W fast charging |
| Hardware encoding | 🟡 Partial | Short 4K HEVC Main10 round-trip test passed |
| Microphones | 🟡 Partial | Each mic passed a short capture test |
| Sensors | 🟡 Partial | Ambient light and motion data. Automatic brightness remains unverified |
| [Sleep and wake](docs/muyu-sleep-wake.md) | 🧪 Experimental | Waking may cause a black screen or reboot |
| [Hexagon NPU](docs/muyu-npu.md) | 🧪 Experimental | HMX self-test passed. Off by default |
| Input accessories | ⚪ Untested | [Keyboard cover and trackpad](docs/muyu-keyboard-android.md) and [stylus](docs/muyu-pen-vendor-evidence.md) are off by default |
| Cameras and external display | ❌ Unavailable | [Front and rear cameras](docs/muyu-camera.md), [USB-C DisplayPort](docs/muyu-displayport.md) |

† These features have not been tested in depth. Actual peak charging power remains unverified.

## Build and boot

[Build guide](docs/BUILDING.md) · [Temporary boot and recovery](docs/INSTALL.md) · [Installed boot chain and fallback](docs/BOOT-CHAIN.md)

This source-only project requires your own system image and vendor firmware. Reaching the desktop requires a matching `macos_root` volume on the tablet. Back up your data and confirm you can restore the stock OS first.

Thanks to the contributors to [UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng), `yehua123-oos/UniXNU-muyu`, [erhai](https://github.com/yzddmr6/onepluspad-2pro-macos) and Project Silicium.

[BSD-2-Clause-Patent](LICENSE) · [Component licenses](NOTICE) · [Credits and provenance](PROVENANCE.md)
