#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The Metal driver against the macOS it is loaded into: every method that a protocol of its objects requires is one the driver
implements, one its base class answers, or one the driver refuses by name (REFUSED in Device.h), and so is every optional one that is
not in UNANSWERED below; every method has the argument types the system calls it with; and everything the driver imports is there.

  driver_contract.py SHARED_CACHE_DIRECTORY NATIVE_ADRENO_METAL [--list]

NATIVE_ADRENO_METAL is what tools/build-support/metal_driver.py links, with its symbols."""
from collections import Counter
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from objc_images import LinkedImage, SharedCache  # noqa: E402

METAL, TOOLS = 'Metal.framework/Versions/A/Metal', 'MetalTools.framework/Versions/A/MetalTools'

# The driver's class, the class of Metal.framework it derives from, and the protocols it stands for, with a space between two.
OBJECTS = {
    'AdrenoDevice': ('_MTLDevice', 'MTLDeviceSPI'),
    'AdrenoQueue': ('_MTLCommandQueue', 'MTLCommandQueueSPI'),
    'AdrenoCommandBuffer': ('_MTLCommandBuffer', 'MTLCommandBufferSPI'),
    'AdrenoRenderEncoder': ('_MTLCommandEncoder', 'MTLRenderCommandEncoderSPI'),
    'AdrenoParallelRenderEncoder': ('_MTLParallelRenderCommandEncoder', 'MTLParallelRenderCommandEncoderSPI'),
    'AdrenoComputeEncoder': ('_MTLCommandEncoder', 'MTLComputeCommandEncoderSPI'),
    'AdrenoBlitEncoder': ('_MTLCommandEncoder', 'MTLBlitCommandEncoderSPI'),
    'AdrenoAccelerationEncoder': ('_MTLCommandEncoder', 'MTLAccelerationStructureCommandEncoderSPI'),
    'AdrenoAccelerationStructure': ('_MTLResource', 'MTLAccelerationStructureSPI'),
    'AdrenoResourceStateEncoder': ('_MTLCommandEncoder', 'MTLResourceStateCommandEncoderSPI'),
    'AdrenoBuffer': ('_MTLResource', 'MTLBufferSPI'),
    'AdrenoTexture': ('_MTLResource', 'MTLTextureSPI'),
    'AdrenoTensor': ('_MTLResource', 'MTLTensorSPI'),
    'AdrenoHeap': ('_MTLHeap', 'MTLHeapSPI'),
    'AdrenoSampler': ('_MTLSamplerState', 'MTLSamplerStateSPI'),
    'AdrenoDepthStencil': ('_MTLDepthStencilState', 'MTLDepthStencilStateSPI'),
    'AdrenoRateMap': ('_MTLRasterizationRateMap', 'MTLRasterizationRateMapSPI'),
    'AdrenoRenderPipeline': ('_MTLRenderPipelineState', 'MTLRenderPipelineStateSPI'),
    'AdrenoComputePipeline': ('_MTLComputePipelineState', 'MTLComputePipelineStateSPI'),
    'AdrenoFunctionHandle': ('_MTLFunctionHandle', 'MTLFunctionHandleSPI'),
    # Metal's own class has not all of the SPI either.
    'AdrenoDynamicLibrary': ('_MTLDynamicLibrary', 'MTLDynamicLibrary'),
    'AdrenoFunctionTable': ('_MTLResource', 'MTLVisibleFunctionTableSPI MTLIntersectionFunctionTableSPI'),
    'AdrenoArgumentEncoder': ('_MTLIndirectArgumentEncoder', 'MTLArgumentEncoder'),
    'AdrenoEvent': ('_MTLObjectWithLabel', 'MTLSharedEventSPI'),
    'AdrenoFence': ('_MTLFence', 'MTLFenceSPI'),
    'AdrenoCounterSampleBuffer': ('_MTLObjectWithLabel', 'MTLCounterSampleBuffer'),
    'AdrenoResidencySet': ('_MTLObjectWithLabel', 'MTLResidencySetSPI'),
    'AdrenoIndirectCommands': ('_MTLResource', 'MTLIndirectCommandBufferSPI'),
    # Their SPI reads a command back, which only debuggers do.
    'AdrenoIndirectRenderCommand': ('_MTLIndirectRenderCommand', 'MTLIndirectRenderCommand'),
    'AdrenoIndirectComputeCommand': ('_MTLIndirectComputeCommand', 'MTLIndirectComputeCommand'),
    'AdrenoQueue4': ('_MTL4CommandQueue', 'MTL4CommandQueueSPI'),
    'AdrenoCommandAllocator': ('_MTL4CommandAllocator', 'MTL4CommandAllocatorSPI'),
    'AdrenoCommandBuffer4': ('_MTL4CommandBuffer', 'MTL4CommandBufferSPI'),
    'AdrenoRenderEncoder4': ('_MTL4RenderCommandEncoder', 'MTL4RenderCommandEncoderSPI'),
    'AdrenoComputeEncoder4': ('_MTL4ComputeCommandEncoder', 'MTL4ComputeCommandEncoderSPI'),
    'AdrenoNetworkEncoder4': ('_MTL4MachineLearningCommandEncoder', 'MTL4MachineLearningCommandEncoder'),
    'AdrenoArgumentTable': ('_MTL4ArgumentTable', 'MTL4ArgumentTableSPI'),
    'AdrenoCounterHeap': ('NSObject', 'MTL4CounterHeap'),
    'AdrenoTextureViewPool': ('_MTLTextureViewPool', 'MTLTextureViewPoolSPI'),
    'AdrenoCompiler4': ('_MTL4Compiler', 'MTL4CompilerSPI'),
    'AdrenoArchive4': ('_MTLObjectWithLabel', 'MTL4Archive'),
    'AdrenoBinaryFunction': ('_MTL4BinaryFunction', 'MTL4BinaryFunctionSPI'),
}
# Optional methods that are left out. A client that asks respondsToSelector: takes its other way, which a refusal would keep it from, and
# neither a framework of the desktop nor its OpenGL sends one of these to a driver's object without asking: only wrappers, which pass on what
# they are sent.
UNANSWERED = {
    # Resource groups, fixed addresses, captures, and shaders from compiled graphs.
    'AdrenoDevice': """
        indirectArgumentBufferDecodingData isSystemDefaultDevice
        mapShaderSampleBufferWithBuffer:capacity:size: newBufferWithBytes:length:options:gpuAddress:
        newBufferWithBytesNoCopy:length:options:gpuAddress:deallocator: newBufferWithDescriptor: newBufferWithLength:options:gpuAddress:
        newIndirectArgumentEncoderWithArguments: newLibraryWithCIFiltersForComputePipeline:imageFilterFunctionInfo:error:
        newLibraryWithGraphs:functions:error: newLibraryWithGraphsSPI:functions:error: newMotionEstimationPipelineWithDescriptor:
        newRenderPipelineStateWithTileDescriptor:completionHandler: newRenderPipelineStateWithTileDescriptor:error:
        newResourceGroupFromResources:count: newTextureLayoutWithDescriptor:isHeapOrBufferBacked: reserveGPUAddressRange:
        reserveResourceIndicesForResourceType:indices:indexCount: resourcePatchingTypeForResourceType:
        setIndirectArgumentBufferDecodingData: setupMPSFunctionTable: tileSizeWithSparsePageSize:textureType:pixelFormat:sampleCount:
        unmapShaderSampleBuffer""",
    'AdrenoQueue': 'availableCountersAndDict getRequestedCounters',
    'AdrenoCommandBuffer': """
        computeCommandEncoderWithDispatchType:substreamCount: doCorruptCBSPI: dropResourceGroups:count:
        encodeCacheHintFinalize:resourceGroups:count: encodeCacheHintTag:resourceGroups:count: setResourceGroups:count:
        videoCommandEncoder""",
    # What OpenGL has and Metal does not, which its renderer asks for first or sends only to the GPUs it knows, and tile functions.
    'AdrenoRenderEncoder': """
        dispatchThreadsPerTile:inRegion:withRenderTargetArrayIndex:
        dispatchThreadsPerTile:inRegion:withRenderTargetArrayIndex:withCondition: dispatchThreadsPerTile:withCondition:
        enableNullBufferBinds: resetTileCondition setAlphaTestReferenceValue: setClipPlane:p2:p3:p4:atIndex:
        setColorResolveTexture:slice:depthPlane:level:atIndex: setColorResolveTexture:slice:depthPlane:level:yInvert:atIndex:
        setCommandDataCorruptModeSPI: setDepthResolveTexture:slice:depthPlane:level:
        setDepthResolveTexture:slice:depthPlane:level:yInvert: setFragmentSamplerState:lodMinClamp:lodMaxClamp:lodBias:atIndex:
        setPointSize: setPrimitiveRestartEnabled: setPrimitiveRestartEnabled:index: setProvokingVertexMode:
        setStencilResolveTexture:slice:depthPlane:level: setStencilResolveTexture:slice:depthPlane:level:yInvert:
        setTransformFeedbackState: setTriangleFrontFillMode:backFillMode: setVertexSamplerState:lodMinClamp:lodMaxClamp:lodBias:atIndex:
        setViewportTransformEnabled: useResourceGroup:usage:stages:""",
    'AdrenoComputeEncoder': """
        beginVirtualSubstream dispatchThreadsWithIndirectBuffer:indirectBufferOffset: enableNullBufferBinds:
        encodeEndDoWhile:offset:comparison:referenceValue: encodeStartDoWhile encodeStartElse endVirtualSubstream
        insertCompressedTextureReinterpretationFlush insertUncompressedToCompressedFlush nextVirtualSubstream setSubstream:
        signalProgress: useResourceGroup:usage: waitForProgress: waitForVirtualSubstream:""",
    'AdrenoAccelerationStructure': 'descriptor setDescriptor:',
    'AdrenoResourceStateEncoder': 'copyMappingStateFromTexture:mipLevel:slice:toBuffer:offset:numTiles:',
    'AdrenoBuffer': """
        detachBacking parentGPUAddress parentGPUSize replaceBackingWithBytesNoCopy:length:deallocator: replaceBackingWithRanges:readOnly:
        resourceIndex setParentGPUAddress: setParentGPUSize:""",
    # gpuAddress: a texture's layout is the driver's own.
    'AdrenoTexture': """
        canGenerateMipmapLevels generateMipmapLevel:slice: gpuAddress newCompressedTextureViewWithPixelFormat:textureType:level:slice:
        newTextureViewWithPixelFormat:resourceIndex: newTextureViewWithPixelFormat:textureType:levels:slices:resourceIndex:
        newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:resourceIndex: resourceIndex writeAccessPattern""",
    'AdrenoHeap': 'detachBacking replaceBackingWithRanges:readOnly:',
    'AdrenoFunctionTable': 'globalBuffer globalBufferOffset resourceIndex setGlobalBuffer: setGlobalBufferOffset: uniqueIdentifier',
    'AdrenoResidencySet': 'currentGeneration expiredGeneration generationForAllocation: setCurrentGeneration: setExpiredGeneration:',
    'AdrenoIndirectCommands': 'gpuAddress resourceIndex',
}
# What the base class only raises for although no protocol names it.
UNNAMED = {
    'AdrenoQueue4': 'commitBlock:',
    'AdrenoCommandBuffer4': 'encodeSignalEvent:value: encodeWaitForEvent:value: encodeWaitForEvent:value:timeout:',
}
# What the driver sends to objects of the system's own classes that no header has.
SENT = {
    'MTLCounterInternal': 'initWithName:description:',
    'MTLCounterSetInternal': 'initWithName:description:counters:',
    **dict.fromkeys((f'MTL{kind}PassSampleBufferAttachmentDescriptorArrayInternal' for kind in ('Blit', 'Compute', 'Render', 'ResourceState')), '_descriptorAtIndex:'),
}
PARENTS = {**dict.fromkeys(('AdrenoAccelerationStructure', 'AdrenoBuffer', 'AdrenoTexture', 'AdrenoTensor', 'AdrenoIndirectCommands'), 'AdrenoResource'), 'AdrenoFunctionTable': 'AdrenoBuffer'}
SUBCLASSES = {'AdrenoCompiler': 'MTLCompiler'}


class Contract:
    def __init__(self, cache):
        self.cache = cache
        metal = cache.image(METAL)
        self.protocols = {**cache.protocols(cache.image(TOOLS)), **cache.protocols(metal)}
        self.classes = {name: (parent, methods) for name, parent, methods in cache.classes(metal)}

    def ancestry(self, name):
        """A protocol and the ones it inherits, but NSObject's."""
        pending, found = name.split(), []
        while pending:
            name = pending.pop()
            if name in self.protocols and name != 'NSObject' and name not in found:
                found.append(name)
                pending += self.protocols[name][0]
        return found

    def methods(self, name):
        """{selector: encoding} of a protocol and the ones it inherits: what is required, and what is optional."""
        required, optional = {}, {}
        for one in self.ancestry(name):
            required.update({selector: encoding for selector, encoding, _ in self.protocols[one][1]})
            optional.update({selector: encoding for selector, encoding, _ in self.protocols[one][2]})
        return required, {selector: encoding for selector, encoding in optional.items() if selector not in required}

    def base_methods(self, name):
        """{selector: (encoding, implementation)} of a class and its ancestors in Metal.framework."""
        found = {}
        while name in self.classes:
            parent, methods = self.classes[name]
            for selector, encoding, implementation in methods:
                found.setdefault(selector, (encoding, implementation))
            name = self.cache.class_at(parent)[0] if parent else None
        return found

    def raises(self, implementation):
        """Whether a method does nothing but complain that it is not implemented."""
        for i in range(40):
            word = self.cache.word(implementation + 4 * i)
            if word & 0x7c000000 == 0x14000000:        # b, bl
                offset = ((word & 0x3ffffff) ^ 1 << 25) - (1 << 25)
                if self.cache.message_sent(implementation + 4 * (i + offset)) == 'doesNotRecognizeSelector:':
                    return True
                if word >> 31 == 0:
                    return False
            if word in (0xd65f03c0, 0xd65f0fff):       # ret, retab
                return False
        return False


def driver_methods(image):
    """{class: {selector: whether it is refused}}, by the names the compiler gives methods and the section REFUSED puts them in."""
    listing = subprocess.run(['llvm-nm', '-m', str(image)], check=True, capture_output=True, text=True).stdout
    found = {}
    for section, owner, selector in re.findall(r'\(__TEXT,(\w+)\) .*-\[(\w+)(?:\(\w+\))? ([\w:]+)\]', listing):
        found.setdefault(owner, {})[selector] = section == '__refused'
    return found


def with_parents(owner, driver):
    """The methods of a class of the driver and of those of the driver's that it derives from."""
    return {**(with_parents(PARENTS[owner], driver) if owner in PARENTS else {}), **driver.get(owner, {})}


def normalized(encoding):
    # The names of classes and structures and const do not change how an argument is passed.
    return re.sub(r'"[^"]*"|(?<=[\^{])\w+(?==)|r', '', encoding).replace('{=', '{?=')


def coverage(contract, driver, listing):
    problems = []
    for owner, (base, protocol) in OBJECTS.items():
        own = with_parents(owner, driver)
        inherited = contract.base_methods(base)
        required, optional = contract.methods(protocol)
        if not required:
            problems.append(f'{owner}: the system has no protocol {protocol}')
        unanswered = set(UNANSWERED.get(owner, '').split())
        problems += [f'{owner}: {selector} need not be in UNANSWERED' for selector in sorted(unanswered - optional.keys() | unanswered & own.keys())]
        counts = Counter()
        for selector in sorted({*required, *optional, *UNNAMED.get(owner, '').split()}):
            if selector in own:
                kind = 'refused' if own[selector] else 'implemented'
            elif selector in inherited and not contract.raises(inherited[selector][1]):
                kind = 'inherited'
            elif selector in unanswered:
                kind = 'unanswered'
            else:
                kind = 'missing'
                problems.append(f'{owner}: {selector} is {"left raising" if selector in inherited else "missing"}')
            counts[kind] += 1
            if listing:
                print(f'{owner}\t{kind}\t{selector}')
        print(f'{owner}: ' + ', '.join(f'{count} {kind}' for kind, count in sorted(counts.items())), file=sys.stderr)
    return problems


def encodings(contract, image):
    problems = []
    for owner, own in LinkedImage(image).methods_by_class().items():
        base, protocol = OBJECTS.get(owner, (SUBCLASSES.get(owner), None))
        if not base:
            continue
        system = {selector: encoding for selector, (encoding, _) in contract.base_methods(base).items()}
        for methods in contract.methods(protocol) if protocol else ():
            system.update(methods)
        for selector, encoding in own.items():
            if selector in system and normalized(encoding) != normalized(system[selector]):
                problems.append(f'-[{owner} {selector}] is {encoding}, the system has {system[selector]}')
    return problems


def sent(contract):
    return [f'the system has no -[{owner} {selector}]' for owner, selector in SENT.items() if selector not in contract.base_methods(owner)]


def imports(cache, image):
    dump = subprocess.run(['llvm-nm', '-m', '--undefined-only', str(image)], check=True, capture_output=True, text=True).stdout
    libraries = subprocess.run(['llvm-objdump', '--macho', '--dylibs-used', str(image)], check=True, capture_output=True, text=True).stdout
    paths = re.findall(r'^\t(\S+) \(compat', libraries, re.M)
    problems = [f'the system has no library {path}' for path in paths if path not in cache.images]
    available = set().union(*(cache.exports(path) for path in paths if path in cache.images))
    wanted = [line.split('external ')[1].split()[0] for line in dump.splitlines() if '(from' in line]
    return problems + [f'the system does not export {name}' for name in wanted if name not in available]


def main():
    arguments = [argument for argument in sys.argv[1:] if argument != '--list']
    if len(arguments) != 2:
        raise SystemExit(__doc__)
    cache, image = SharedCache(arguments[0]), Path(arguments[1])
    contract = Contract(cache)
    problems = coverage(contract, driver_methods(image), '--list' in sys.argv) + encodings(contract, image) + sent(contract) + imports(cache, image)
    for problem in problems:
        print(problem, file=sys.stderr)
    return bool(problems)


if __name__ == '__main__':
    sys.exit(main())
