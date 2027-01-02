// SPDX-License-Identifier: BSD-2-Clause-Patent
// The compiler for the tests: bitcode and key to the header of a compiled stage and the NIR of its hardware stages, and of the vertex
// function that a mesh function comes with, each serialized behind its size. The GPU's own code, which nothing here can run, has to come out as well.
#include "../../../userland/metal/compiler/compiler.h"
#include "../../../userland/metal/compiler/machine_code.h"
#include "../../../userland/metal/nir_commands.h"

#include <cstring>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_serialize.h"
#include "util/blob.h"

bool tu_nir_lower_ray_queries(nir_shader *);

// Consumes the shaders.
static int64_t write(const std::vector<nir_shader *> &shaders, void *nir, size_t capacity) {
    auto *to = static_cast<uint8_t *>(nir);
    size_t written = 0;
    for (auto *s : shaders) {
        blob bytes;
        blob_init(&bytes);
        nir_serialize(&bytes, s, false);
        ralloc_free(s);
        const uint64_t length = bytes.size;
        if (written + sizeof length + length > capacity) throw compiler::Refusal("The NIR does not fit");
        memcpy(to + written, &length, sizeof length);
        memcpy(to + written + sizeof length, bytes.data, length);
        written += sizeof length + length;
        blob_finish(&bytes);
    }
    return written;
}

// What the GPU does in front of object and mesh functions and behind them: the NIR of shader::makeMeshRoom and of shader::makeMeshletDraw.
extern "C" __attribute__((visibility("default"))) int64_t meshStep(bool draws, void *nir, size_t capacity) {
    static compiler::CodeGenerator generator;
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, generator.options(), "step");
    b.shader->info.workgroup_size_variable = true;
    nir_def *record = nir_pack_64_2x32(&b, compiler::pushConstant(&b, 0, 2));
    if (draws) shader::makeMeshletDraw(&b, record, nir_channel(&b, nir_load_workgroup_id(&b), 0));
    else shader::makeMeshRoom(&b, record);
    nir_shader_gather_info(b.shader, b.impl);
    return write({b.shader}, nir, capacity);
}

// Returns the NIR's size, or -1 with a sentence in error.
extern "C" __attribute__((visibility("default"))) int64_t translate(const void *bitcode, size_t size, const void *libraries, size_t libraryBytes, const shader::CompileKey *key, shader::CompiledStage *stage, void *nir, size_t capacity, char error[512]) try {
    static compiler::CodeGenerator generator;
    static std::string problem;
    static auto whole = compiler::Compiler::create(problem);
    const std::span function(static_cast<const uint8_t *>(bitcode), size), more(static_cast<const uint8_t *>(libraries), libraryBytes);
    auto code = whole->compile(function, *key, more);
    if (auto *why = std::get_if<std::string>(&code)) throw compiler::Refusal(*why);
    llvm::LLVMContext context;
    const auto module = compiler::readModule(function, more, context);
    const auto entry = compiler::readEntryPoint(*module);
    memcpy(stage, std::get<0>(code).data(), sizeof *stage);
    compiler::Translator translator(entry, *module, *key, generator.options());
    translator.stage.threadgroupBytes = stage->threadgroupBytes;
    auto result = translator.run();
    if (result.vertices) result.stages.push_back(result.vertices);
    for (auto *s : result.stages) {
        nir_shader_gather_info(s, nir_shader_get_entrypoint(s));
        if (!s->info.ray_queries) continue;
        nir_opt_ray_queries(s);                        // as tu_shader.cc does
        nir_opt_ray_query_ranges(s);
        tu_nir_lower_ray_queries(s);
    }
    return write(result.stages, nir, capacity);
} catch (const std::exception &e) {
    snprintf(error, 512, "%s", e.what());
    return -1;
}
