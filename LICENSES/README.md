<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# LICENSES Index

This directory collects verbatim copies of standard license texts used by components in this repository, corresponding to [`NOTICE`](../NOTICE). The repository's default license remains [`LICENSE`](../LICENSE) (`BSD-2-Clause-Patent`).

| File | SPDX Identifier | Scope |
| --- | --- | --- |
| [`BSD-2-Clause-Patent.txt`](BSD-2-Clause-Patent.txt) | `BSD-2-Clause-Patent` | Repository default ([`LICENSE`](../LICENSE)) |
| [`BSD-2-Clause.txt`](BSD-2-Clause.txt) | `BSD-2-Clause` | [`drivers/soc/ufs/LICENSE`](../drivers/soc/ufs/LICENSE) and compatible components |
| [`BSD-3-Clause.txt`](BSD-3-Clause.txt) | `BSD-3-Clause` | RNNoise and compatible third-party code |
| [`MIT.txt`](MIT.txt) | `MIT` | Metal probes, Mesa patches, and compatible components |
| [`Apache-2.0.txt`](Apache-2.0.txt) | `Apache-2.0` | [`drivers/board/muyu/touch/LICENSE`](../drivers/board/muyu/touch/LICENSE) and compatible components |
| [`APSL-1.1.txt`](APSL-1.1.txt) | `APSL-1.1` | Apple headers under `drivers/common/network/include/` and matching sidecars |
| [`APSL-2.0.txt`](APSL-2.0.txt) | `APSL-2.0` | XNU patch queue and Apple-derived kernel/driver code |
| [`GPL-2.0-only.txt`](GPL-2.0-only.txt) | `GPL-2.0-only` | `image/apfs_vm.py` and `drivers/board/muyu/audio/capture/Wcd9395.cpp` (decoupled) |
| [`GPL-2.0-or-later.txt`](GPL-2.0-or-later.txt) | `GPL-2.0-or-later` | `image/packed_ramdisk.py.license` and `image/patches/*.license` |
| [`OFL-1.1.txt`](OFL-1.1.txt) | `OFL-1.1` | Embedded font glyph data in `firmware/boot-manager/generated/PickerAssets.h` |

Per-component `LICENSE`, `ORIGIN.toml`, and `.license` sidecars remain authoritative. External build-time inputs (not vendored) are pinned in [`pins/mesa.lock.toml`](../pins/mesa.lock.toml) (`MIT`), [`pins/metal-compiler.lock.toml`](../pins/metal-compiler.lock.toml) (`Apache-2.0 WITH LLVM-exception`), and [`pins/native-metal-v2.lock.toml`](../pins/native-metal-v2.lock.toml).
