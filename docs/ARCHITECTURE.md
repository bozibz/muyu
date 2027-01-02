<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Architecture

`xiaomipad7pro-macos` targets **Xiaomi Pad 7 Pro (`muyu`, Qualcomm SM8635 / `cliffs`, Adreno 735)** running macOS 27.3 / XNU `12377.121.6` (default **`mixed16k` / 16 KiB** CPU page size with 4 KiB peripheral SMMU/DMA granules; `--page-profile 4k` remains available as an explicit fallback). Unverified SM8635 hardware details remain marked `待对照 muyu 实时 FDT/厂商模块核实`.

## Three-Layer Ownership (`layers.toml`)

Every git-tracked file belongs to exactly one layer validated by `python3 -B tools/checks/check-layers.py --strict` against [`layers.toml`](../layers.toml):

| Layer | Responsibility | Key Paths |
| --- | --- | --- |
| **L0** | Upstream-derived code pinned to specific commits, with optional local patch queues | `kernel/patches/`, `kernel/config/`, `boot/patches/`, `image/patches/`, `drivers/common/{crypto,network,platform,block-io,boot-mailbox,include,log,policy,privilege,ramblock,smmu}/`, `drivers/soc/gpu/{drivers/Adreno740,core,kits/ArmSmmu4K,gpu_abi.h,GpuFrame.h}/`, `drivers/soc/usb/host/PianoDwc3/`, `userland/metal/`, `userland/native-metal-v2/`, `tools/{k27,k273}/`, `pins/` |
| **L1** | SM8635 SoC shared layer (drivers, boot handoff, UEFI/firmware glue) | `drivers/soc/`, `drivers/common/{hid,power}/`, `boot/{adt,darwin,diagnostic,guard,menu,stage0}/`, `firmware/{boot-manager,diagnostic,ufs-loader}/` |
| **L2** | `muyu` device-specific layer, board configs, volume builders, docs, tests, and local build tools | `boards/muyu/`, `drivers/board/muyu/`, `drivers/common/{MuyuDevProxy,config}/`, `firmware/muyu/`, `image/`, `userland/` (other services), `tools/`, `tests/`, `docs/`, `LICENSES/`, root metadata |

Reference-only upstreams tracked in `layers.toml` (`Ath12kWifi`, `QcaBluetooth`, `UniXNU-sheng`) are used strictly for design comparison and selective cherry-picking, never as drop-in replacements.

## Graphics Stacks

The repository maintains two userland Metal implementations alongside the shared Adreno 735 kernel stack — see [`GRAPHICS.md`](GRAPHICS.md) for full details:

- **TurnipMetal (`userland/metal/`, default)**: Ported from `erhai` (`v0.15.0` `c5dee36`), built natively via [`userland/metal/build-macos.py`](../userland/metal/build-macos.py) against pinned Mesa `410402205e` ([MIT patch series](../userland/metal/mesa/series)) and LLVM `21.1.8`, paired with `drivers/soc/gpu/core/` and `drivers/soc/gpu/package/MuyuGpuTurnipBridge.{h,cpp}`.
- **NativeMetal V2 (`userland/native-metal-v2/`, fallback / comparison)**: Patch queue (NativeMetal and Mesa `ir3` patches) built via [`tools/build-native-metal-v2.py`](../tools/build-native-metal-v2.py) for `AIR -> NIR -> IR3 -> PM4` zero-Vulkan comparison and historical validation.

## Historical Naming Prefixes

Several driver directories and headers retain upstream origin prefixes intentionally so source file paths and build descriptors remain stable (no mass renames):

| Prefix | Origin | Examples in This Tree |
| --- | --- | --- |
| `Piano*` | Imported from `lenzhang/UniXNU-xiaomipad8pro` (SM8750, codename `piano`) | `PianoDwc3`, `PianoUsbHost`, `PianoXhciHost`, `PianoWifi`, `PianoVideo`, `PianoInput`, `PianoNullEthernet`, `PianoGpuQualificationDisplay.h` |
| `Sm8750*` | Shared SM8750/SM8635 platform contracts & drivers from `erhai` / `piano` lineage | `Sm8750Policy`, `Sm8750Bluetooth`, `Sm8750PowerContract.h`, `Sm8750ScmLock.h`, `Sm8750Spmi.h`, `Sm8750SmmuLock.*` |
| `Sheng*` | Derived from `UniXNU/UniXNU-sheng` (SM8550, codename `sheng`) | `ShengGmu.*`, `ShengGmuCommandDb.*`, `ShengGmuVotes.*` |
| `Erhai*` | Ported from `yzddmr6/onepluspad-2pro-macos` (codename `erhai`) | `ErhaiBootMailbox`, `ErhaiBtHciShim.h`, `ErhaiBtUartIrq.h` |
| `Muyu*` | Native Xiaomi Pad 7 Pro (`muyu` / SM8635) implementations and board glue | `MuyuAudio`, `MuyuBacklight`, `MuyuKeyboard`, `MuyuSensors`, `MuyuTouch`, `MuyuDevProxy`, `MuyuGpuGovernor.h`, `MuyuGpuTurnipBridge.*` |

## Active Board Profile (`boards/muyu/profiles/`)

| Profile | Boot-args Size | Console | `piano-sleep-max` | Notes |
| --- | --- | --- | --- | --- |
| `daily-quiet.plist` | See `tools/checks/check-bootargs-len.py` | quiet | `86400` | Default `mixed16k` quiet daily profile (`muyu-gpu-turnip=1`, `data-persist=2`); checked by `tools/checks/check-bootargs-len.py` & `test_project_links.py` |

## Related Documents

- [`BOOT-CHAIN.md`](BOOT-CHAIN.md) — UEFI, Stage 0 mailbox, and Darwin handoff
- [`GRAPHICS.md`](GRAPHICS.md) — TurnipMetal vs NativeMetal V2 and GPU/display boundaries
- [`BUILDING.md`](BUILDING.md) / [`INSTALL.md`](INSTALL.md) — Offline build and pure-RAM boot workflow
- [`boot-args.md`](boot-args.md) — Boot argument defaults and length budgets
- [`known-issues.md`](known-issues.md) — Current known issues and hardware verification boundaries
