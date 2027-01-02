# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compiles AIR with the shader compiler and runs the result on Mesa's software Vulkan driver.

METAL_COMPILER_LAB is the directory build.py filled.
"""
import ctypes as c
import os
from pathlib import Path
import struct

VERTEX, FRAGMENT, COMPUTE, OBJECT, MESH = range(5)


class Refused(Exception):
    pass


class CompileKey(c.Structure):
    _fields_ = [('stage', c.c_uint8), ('samples', c.c_uint8, 4), ('amplification', c.c_uint8, 2), ('meshed', c.c_uint8, 1), ('flipsPointCoord', c.c_uint8, 1), ('threads', c.c_uint16 * 3),
                ('takesCommands', c.c_uint32, 1), ('deeperCalls', c.c_uint32, 6), ('strictMath', c.c_uint32, 1), ('colorCodes', c.c_uint32, 24), ('tessellation', c.c_uint8 * 4), ('codedTextures', c.c_uint64), ('varyings', c.c_uint32 * 32)]


class SamplerState(c.Structure):
    _fields_ = [(n, c.c_uint8) for n in ('minFilter', 'magFilter', 'mipmapMode', 'addressU', 'addressV', 'addressW', 'borderColor',
                                         'compareOp', 'maxAnisotropy', 'unnormalized', 'reduction', 'mipmapped')] + \
               [(n, c.c_float) for n in ('lodMin', 'lodMax', 'lodBias')]


class Arguments(c.Structure):
    _fields_ = [('buffers', c.c_uint32), ('writtenBuffers', c.c_uint32), ('textures', c.c_uint64 * 2), ('writtenTextures', c.c_uint64 * 2),
                ('samplers', c.c_uint32), ('threadgroupBuffers', c.c_uint32), ('readsGrid', c.c_uint16), ('readsPositions', c.c_uint8), ('readsTiles', c.c_uint8), ('tessellated', c.c_uint32), ('codedTextures', c.c_uint64),
                ('strides', c.c_uint32), ('buffersApart', c.c_uint32)]


class CompiledStage(c.Structure):
    _fields_ = [('key', CompileKey), ('arguments', Arguments), ('constantSamplers', c.c_uint32), ('constantSampler', SamplerState * 16),
                ('threadgroupBytes', c.c_uint32), ('imageblockBytes', c.c_uint32), ('threads', c.c_uint16 * 3), ('threadExecutionWidth', c.c_uint16), ('maxTotalThreads', c.c_uint16),
                ('readsAttachments', c.c_uint8), ('writesAttachments', c.c_uint8), ('directTextures', c.c_uint8), ('directSamplers', c.c_uint8),
                ('ordered', c.c_bool), ('testsFirst', c.c_bool), ('corners', c.c_uint8), ('sharesVertices', c.c_bool), ('copiesDraws', c.c_bool), ('doubleThreadsize', c.c_bool),
                ('meshBytes', c.c_uint32), ('vertexAttributes', c.c_uint32), ('floatAttributes', c.c_uint32), ('varyings', c.c_uint32 * 32),
                ('codeBytes', c.c_uint32 * 3)]


class Draw(c.Structure):
    _fields_ = [('constants', c.c_uint64 * 8), ('vertices', c.c_uint32), ('instances', c.c_uint32), ('topology', c.c_uint32),
                ('width', c.c_uint32), ('height', c.c_uint32), ('layers', c.c_uint32), ('samples', c.c_uint32),
                ('colours', c.c_int32 * 8), ('depth', c.c_int32), ('depthCompare', c.c_uint32), ('attributes', c.c_uint32), ('stride', c.c_uint32),
                ('formats', c.c_uint32 * 31), ('offsets', c.c_uint32 * 31), ('vertexData', c.c_void_p), ('vertexBytes', c.c_uint64),
                ('indices', c.c_void_p)]


BUILD = Path(os.environ['METAL_COMPILER_LAB'])
_compiler = c.CDLL(str(BUILD / 'compiler.so'), os.RTLD_LOCAL | os.RTLD_NOW)
_compiler.translate.argtypes = [c.c_char_p, c.c_size_t, c.c_char_p, c.c_size_t, c.POINTER(CompileKey), c.POINTER(CompiledStage), c.c_void_p, c.c_size_t, c.c_char_p]
_compiler.translate.restype = _compiler.meshStep.restype = c.c_int64
_nir = c.create_string_buffer(64 << 20)
_gpu = None


def compile(bitcode, stage, samples=None, amplification=1, threads=(0, 0, 0), tessellation=(0, 0, 0, 0), color_codes=0, coded_textures=0, varyings=(), takes_commands=False, deeper_calls=0, libraries=(), meshed=False):
    """The NIR of a function and the header that says how to call it. libraries: the bitcode of dynamic libraries. A compute function with
    samples is a tile function."""
    if not 0 <= deeper_calls <= 63:
        raise Refused('Call stack depth exceeds Metal limit')
    key = CompileKey(strictMath=os.environ.get('TURNIP_METAL_MATH') == 'strict', stage=stage, samples=int(stage == FRAGMENT) if samples is None else samples, amplification=amplification, threads=(c.c_uint16 * 3)(*threads), tessellation=(c.c_uint8 * 4)(*tessellation),
                     colorCodes=color_codes, codedTextures=coded_textures, takesCommands=takes_commands, deeperCalls=deeper_calls, meshed=meshed, varyings=(c.c_uint32 * 32)(*varyings))
    header, error = CompiledStage(), c.create_string_buffer(512)
    files = [struct.pack('<4s68x2Q', b'MTLB', 88, len(one)) + one for one in libraries]
    rest = b''.join(struct.pack('<I', len(file)) + file for file in files)
    size = _compiler.translate(bitcode, len(bitcode), rest, len(rest), key, header, _nir, len(_nir), error)
    if size < 0:
        raise Refused(error.value.decode())
    return _nir.raw[:size], header


def mesh_step(draws):
    """The NIR of the step in front of object and mesh functions, or of the one that makes DRAWS of what they left."""
    size = _compiler.meshStep(c.c_bool(draws), _nir, c.c_size_t(len(_nir)))
    return _nir.raw[:size]


def shaders(nir):
    """The NIR of each hardware stage by itself, as compile() returns them."""
    while nir:
        size = 8 + struct.unpack_from('<Q', nir)[0]
        yield nir[:size]
        nir = nir[size:]


def gpu():
    global _gpu
    if _gpu is None:
        _gpu = c.CDLL(str(BUILD / 'gpu.so'), os.RTLD_LOCAL | os.RTLD_NOW)
        _gpu.gpu_open()
        _gpu.gpu_texel_buffer.argtypes = [c.c_uint32, c.c_uint32, c.c_char_p, c.c_uint64, c.POINTER(c.c_void_p)]
        _gpu.gpu_sampler.argtypes = [c.c_uint32, c.POINTER(SamplerState)]
        _gpu.gpu_copy.argtypes = [c.c_uint32, c.c_uint32, c.c_uint32, c.c_void_p, c.c_bool]
        _gpu.gpu_dispatch.argtypes = [c.c_char_p, c.c_size_t, c.c_uint64 * 8, c.c_uint32 * 3, c.c_uint32 * 3, c.c_uint32, c.c_uint32]
        _gpu.gpu_draw.argtypes = [c.c_char_p, c.c_size_t, c.c_char_p, c.c_size_t, c.POINTER(Draw)]
        _gpu.gpu_texture(0, 1, 1, 37, 1, 1, 1, 1, 1, 1, 4)                   # what slot zero reads as, a texture nobody bound: zeroes
        _gpu.gpu_copy(0, 0, 0, bytes(4), False)
    return _gpu


class Buffer:
    """Memory the GPU reads and writes, 256 byte aligned."""

    def __init__(self, data):
        self.size = len(data)
        self.memory = c.create_string_buffer(self.size + 256)
        self.address = (c.addressof(self.memory) + 255) & ~255
        c.memmove(self.address, bytes(data), self.size)

    def bytes(self):
        return c.string_at(self.address, self.size)


def function_handle(name):
    """shader::functionHandle."""
    value = 0xcbf29ce484222325
    for byte in name.encode():
        value = (value ^ byte) * 0x100000001b3 % 2**64
    value ^= value >> 32
    return value if value % 2**32 > 2 else value + 3


def function_table(functions, buffers=()):
    """A shader::FunctionTable of the functions of these names, or None."""
    return Buffer(struct.pack(f'<32Q{len(functions)}Q', *buffers, *[0] * (31 - len(buffers)), len(functions), *(function_handle(f) if f else 0 for f in functions)))


class Heap:
    """Slots of textures and samplers, in the order they are asked for. Slot zero is no texture."""

    def __init__(self):
        self.next = 2

    def texture(self, view, fmt, texel_bytes, width, height=1, depth=1, layers=1, levels=1, samples=1):
        slot, self.next = self.next, self.next + 1 + levels
        gpu().gpu_texture(slot, 1, view, fmt, width, height, depth, layers, levels, samples, texel_bytes)
        return slot

    def pool(self, count, fmt, texel_bytes, width, height, levels):
        """Flat textures whose slots to sample lie side by side."""
        first, self.next = self.next, self.next + count * (1 + levels)
        for slot in range(first, first + count):
            gpu().gpu_texture(slot, count, 1, fmt, width, height, 1, 1, levels, 1, texel_bytes)
        return first

    def sampler(self, state):
        slot, self.next = self.next, self.next + 1
        gpu().gpu_sampler(slot, state)
        return slot


def handle(slot, apart=1):
    """The MTLResourceID of a texture."""
    return apart << 32 | slot


def upload(slot, data, level=0, layer=0):
    memory = c.create_string_buffer(bytes(data), len(data))
    gpu().gpu_copy(slot, level, layer, memory, False)


def download(slot, size, level=0, layer=0):
    memory = c.create_string_buffer(size)
    gpu().gpu_copy(slot, level, layer, memory, True)
    return memory.raw


def _bits(mask):
    return [i for i in range(mask.bit_length()) if mask >> i & 1]


IMAGEBLOCK_MEMORY = 31                                 # shader::imageblockMemory


def record(header, heap, buffers=None, textures=None, samplers=None, threadgroup=None, grid=(0,) * 9, codes=None, factors=b'',
           positions=(0x88,) * 8, tiles=(0, 0, 0), strides=None, imageblock=(1, 1)):
    """The argument record of shader_abi.h. threadgroup: bytes by index, or offsets in a tile's; codes: a TextureCodes by index; grid: a Grid; factors and
    positions: TessellationFactors and SamplePositions; tiles: the address of the Tiles and the threads in each; imageblock: its size. Returns it with the
    threadgroup memory a dispatch needs."""
    a, out, total = header.arguments, b'', header.threadgroupBytes
    width, height = imageblock
    sizes = {**(threadgroup or {}), IMAGEBLOCK_MEMORY: width * height * header.imageblockBytes}
    for i in _bits(0 if a.buffersApart else a.buffers):
        out += (buffers or {}).get(i, 0).to_bytes(8, 'little')
    for i in _bits(a.textures[0] | a.textures[1] << 64):
        out += (textures or {}).get(i, 0).to_bytes(4, 'little')
    for i in _bits(a.samplers):
        slot = heap.sampler(header.constantSampler[i - 16]) if i >= 16 else (samplers or {}).get(i, 0)
        out += slot.to_bytes(4, 'little')
    for i in _bits(a.threadgroupBuffers):
        place = sizes[i] if a.readsTiles else total if i < IMAGEBLOCK_MEMORY else total >> 4 | (width - 1) << 11 | (height - 1) << 21
        out += place.to_bytes(4, 'little')
        total += 0 if a.readsTiles else (sizes.get(i, 0) + 15) & ~15
    for i in _bits(0 if a.buffersApart else a.strides):
        out += strides[i].to_bytes(4, 'little')
    for i in _bits(a.codedTextures):
        out += codes[i]
    if a.readsGrid:
        out += b''.join(n.to_bytes(4, 'little') for n in (*grid, *(0,) * 6)[:9])
    if a.tessellated or a.readsPositions or a.readsTiles:
        out += bytes(-len(out) % 8) + (factors if a.tessellated else struct.pack('<QII8B', *tiles, *positions))
    return Buffer(out or bytes(8)), total


def dispatch(nir, header, arguments, groups, threads, simdgroup=4, more=()):
    """MORE push constants follow the address of the record."""
    memory, threadgroup_bytes = arguments
    three = c.c_uint32 * 3
    size = [header.threads[i] or threads[i] for i in range(3)] if header else threads
    gpu().gpu_dispatch(nir, len(nir), (c.c_uint64 * 8)(memory.address, *more), three(*size), three(*groups), threadgroup_bytes, simdgroup)
