// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Hazards.h"
#import "Memory.h"

NS_ASSUME_NONNULL_BEGIN

using Hazards = HazardTracker<AdrenoMemory>;
using Accesses = AccessTable<AdrenoMemory>;

constexpr MTLRenderStages stagesOfMeshes = MTLRenderStageObject | MTLRenderStageMesh;          // which run in front of a pass, see MeshDraws.h
Units unitsOf(MTLRenderStages stages);
Units everyUnitOf(MTLStages stages);                   // that runs in them, as Metal 4's barriers and fences name them
constexpr Units aliasUnitOf(MTL4VisibilityOptions options) { return options & MTL4VisibilityOptionResourceAlias ? bit(UnitMemory) : 0; }
void record(VkCommandBuffer, const Barrier &, VkDependencyFlags = 0);

NS_ASSUME_NONNULL_END
