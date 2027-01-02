/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Verified from muyu live-fdt.dts /soc/kgsl-smmu@3da0000 and /soc/qcom,kgsl-iommu@3da0000. */
#include <stdint.h>
#define SHENG_GPU_SMMU_BASE UINT64_C(0x3da0000)
#define SHENG_GPU_SMMU_BYTES 0x40000u
#define SHENG_GPU_SMMU_GPU_STREAMS 1u
#define SHENG_GPU_SMMU_ACTLR 0x32bu
#define SHENG_GPU_SMMU_GMU_SID 5u
static const uint16_t sheng_gpu_smmu_sids[1] = {0};
