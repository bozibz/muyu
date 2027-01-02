<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Graphics Stack Overview

The [performance baseline](perf-history/README.md) lists the measurement units and conditions for comparing builds.

Xiaomi Pad 7 Pro (`muyu`) pairs a Qualcomm **Adreno 735** GPU (`chip_id = 0x43030b00`, `gen7_11_0`) with a dual-DSI DSC **DPU** display pipeline (`3200×2136`). Unverified SM8635 hardware details remain marked `待对照 muyu 实时 FDT/厂商模块核实`.

## Userland Metal Implementations

| Stack | Path | Role | Pinned Inputs & Patches | Build Entry |
| --- | --- | --- | --- | --- |
| **TurnipMetal** | [`userland/metal/`](../userland/metal/) | **Default** userland Metal driver (`TurnipMetal.bundle` + `libAdrenoCompiler.dylib`, enabled via `muyu-gpu-turnip=1` in `daily-quiet.plist`), ported from `erhai` `v0.15.0` (`c5dee36`) | Mesa `410402205e` ([`pins/mesa.lock.toml`](../pins/mesa.lock.toml), MIT patches in `userland/metal/mesa/series`) + LLVM `21.1.8` ([`pins/metal-compiler.lock.toml`](../pins/metal-compiler.lock.toml)) | [`userland/metal/build-macos.py`](../userland/metal/build-macos.py) |
| **NativeMetal V2** | [`userland/native-metal-v2/`](../userland/native-metal-v2/) | **Fallback / comparison** zero-Vulkan `AIR -> NIR -> IR3 -> PM4` patch queue | `UniXNU/NativeMetal` `7b8620cb` + Mesa `85fda3b3` ([`pins/native-metal-v2.lock.toml`](../pins/native-metal-v2.lock.toml), NativeMetal and Mesa `ir3` patches) | [`tools/build-native-metal-v2.py`](../tools/build-native-metal-v2.py) |

## NativeMetal build options

The NativeMetal V2 builder keeps the Rust pointer-authentication boundary outside ThinLTO. The optional mimalloc allocator has no pinned offline input. The builder rejects it to avoid introducing an unverified allocator into WindowServer. Keep the default allocator.

## Kernel & Shared Contracts

- **Shared ABI contracts (L0, frozen from `erhai` `c5dee36`)**: [`drivers/soc/gpu/gpu_abi.h`](../drivers/soc/gpu/gpu_abi.h), [`drivers/soc/gpu/GpuFrame.h`](../drivers/soc/gpu/GpuFrame.h), and [`drivers/common/include/SurfacePixels.h`](../drivers/common/include/SurfacePixels.h).
- **TurnipMetal userland & compiler**: MIT Mesa patches (including A735 GMEM tile budget, scoped dispatch WFI, multi-use two-const FMAD guard, loop uniform FP ALU VALU offload, and parallel PSO compilation), paired with `SurfaceLru` orphan leak fix, `64 MiB` `BoCache` with TTL, and Private texture allocation zero-init (`Z80`).
- **TurnipMetal kernel bridge & core**: `drivers/soc/gpu/core/`, `drivers/soc/gpu/kits/ArmSmmu4K/`, `drivers/soc/gpu/package/MuyuGpuGovernor.h`, and `drivers/soc/gpu/package/MuyuGpuTurnipBridge.{h,cpp}` (plus `MuyuGpuTurnipRings.h`), paired with 6-slice SM8635 LLCC (`MMUHWT` SCID 18 + `WRCACHE` SCID 31), Performance-profile `1100 MHz` active burst floor, and post-ACD GX MHz telemetry (`sheng-gpu-acd=1` safe default). Kernel-level `muyu-gpu-turnip` defaults to `0` (`NativeMetal V2` fallback); `daily-quiet.plist` sets `muyu-gpu-turnip=1`.
- **Adreno740 KMD fork (for NativeMetal V2 / dual-ring sync)**: `drivers/soc/gpu/drivers/Adreno740/` (upstream provenance in [`ORIGIN.toml`](../drivers/soc/gpu/drivers/Adreno740/ORIGIN.toml)).
- **Display & scanout**: `drivers/soc/display/NativeGopDisplay/` and `drivers/soc/display/PianoDpu/` (default `120 Hz` with `60 Hz` / `120 Hz` picker support; `piano-dpu-cursor` defaults to `1`, pass `=0` for software fallback).

## IR3 spill regression check

The current series uses patch 0057. Historical patch 0036 stores next-use distances for live values at block boundaries and
reuses one scratch array across blocks. This reduces compiler memory pressure
when register allocation spills on large shaders. Shader ABI and cache identity
are unchanged.

Only with a historical 36-patch TurnipMetal build on Apple Silicon, run the [comparison](../tools/bench/ir3/compare_ir3_spill.py)
with the same build directory used by `build-macos.py`.

```sh
python3 tools/bench/ir3/compare_ir3_spill.py build/turnip-metal-a735 --blocks 5700
```

The harness reverses patch 0036 in a temporary copy for the dense baseline.
It compares live-in, live-out and instruction distances across a diamond,
a loop with phi nodes, a parallel copy, a wide live set and a long chain.
The default 1024-block case uses less memory.

## Related Documents

- [`ARCHITECTURE.md`](ARCHITECTURE.md) — Three-layer repo map and naming prefixes
- [`known-issues.md`](known-issues.md) — Current display, UBWC4, and cursor caveats

## Validation

For indexed geometry, compare the same workload, shader, resolution, driver and thermal state. Verify finite color constants independently of the gradient, where quantization can move a sample by one unit. Preserve the reference image and tolerance used for each comparison.

For screen-on idle comparisons use the [screen sampler](../tools/lab/bench/screen-idle.sh) and its [checker](../tools/lab/bench/check-screen-idle.py). Compare 120 and 60 Hz only at a matched brightness and supply state. The optional `piano-dpu-idle-refresh=1` policy also requires `piano-dpu-dyn-idle=1` when dynamic refresh is active. Keep panel refresh and DDR bandwidth changes separate.
