// SPDX-License-Identifier: BSD-2-Clause-Patent
// The functions AIR leaves to the back end, air.* and llvm.*. One table names them all; a call that is not in it is refused.
#pragma once
#include "translator.h"

namespace compiler {

struct Call {
    Translator &t;
    const llvm::CallInst &call;
    llvm::StringRef name;                              // without its "air."

    nir_builder *b() const { return &t.b; }
    unsigned count() const { return call.arg_size(); }
    const llvm::Value *operand(unsigned i) const { return call.getArgOperand(i); }
    nir_def *def(unsigned i) const { return t.def(operand(i)); }
    std::optional<uint64_t> constant(unsigned i) const;
    uint64_t immediate(unsigned i) const;              // refuses what is not constant
    // The GPU's 64-bit atomics are exchanges alone. The others become a loop around one, which would keep a helper thread, whose exchanges
    // do nothing, for ever.
    nir_def *atomic64(llvm::function_ref<nir_def *()> then) const;
    [[noreturn]] void refuse(const std::string &why = "is not supported") const;
};

Value emitBuiltin(Translator &, const llvm::CallInst &, llvm::StringRef name);

// from and to: 'u', 's' or 'f'. A one-bit integer is a NIR boolean.
nir_def *convertNumber(nir_builder *, nir_def *, char from, char to, unsigned bits);
nir_def *convertFloat(nir_builder *, nir_def *, const llvm::Type *from, const llvm::Type *to, bool precise = true, bool preserveTiny = false);        // bfloat is 16 bits of integer

nir_def *srgbColour(nir_builder *, nir_def *, nir_def *(*curve)(nir_builder *, nir_def *));             // through the curve, but for alpha

// texture.cpp
Value emitTexture(const Call &);

// tensor.cpp
Value emitTensor(const Call &);

// matrix.cpp
Value loadMatrix(const Call &);
Value storeMatrix(const Call &);
Value filledMatrix(const Call &);
Value diagonalMatrix(const Call &);
Value elementsPerThread(const Call &);
Value elementCoordinates(const Call &);
Value multiplyAccumulate(const Call &);
Value multiplyAccumulate4(const Call &);
Value multiplyAccumulate16(const Call &);
Value multiplyIntegers(const Call &);

// calls.cpp
Value tableFunction(const Call &);
Value tableSize(const Call &);
Value tableBuffer(const Call &);
Value setTableBuffer(const Call &);

// raytracing.cpp
Value emitRayTracing(const Call &);

// commands.cpp
Value resetDraw(const Call &);
Value setDrawPipeline(const Call &);
Value setCommandVertexBuffer(const Call &);
Value setCommandFragmentBuffer(const Call &);
Value drawFromCommand(const Call &);
Value drawIndexedFromCommand(const Call &);
Value drawPatchesFromCommand(const Call &);
Value drawIndexedPatchesFromCommand(const Call &);
Value resetDispatch(const Call &);
Value setCommandPipeline(const Call &);
Value setCommandKernelBuffer(const Call &);
Value setCommandThreadgroupMemory(const Call &);
Value setCommandRegion(const Call &);
Value setCommandBarrier(const Call &);
Value clearCommandBarrier(const Call &);
Value dispatchThreadgroupsFromCommand(const Call &);
Value dispatchThreadsFromCommand(const Call &);
Value commandCount(const Call &);
Value copyDraw(const Call &);
Value copyDispatch(const Call &);

// imageblock.cpp
Value loadImageblock(const Call &);
Value storeImageblock(const Call &);
Value imageblockData(const Call &);
Value imageblockSize(const Call &);
struct PixelBlock {                                    // with an explicit layout, that of the function; in a fragment function, of all the pass
    nir_def *start, *size[2], *pixelBytes, *rowBytes;
    nir_variable_mode mode;
    explicit PixelBlock(Translator &);
    nir_def *at(nir_builder *, nir_def *x, nir_def *y) const;           // the address of that pixel
};

// mesh.cpp
Value setMeshThreadgroups(const Call &);
Value setPrimitiveCount(const Call &);
Value setIndices(const Call &);
Value setMeshOutput(const Call &);

}  // namespace compiler
