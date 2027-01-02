// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../compiler/compiler.h"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <cstring>
int main(int argc, char **argv) {
    if (argc != 2) return 64;
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<uint8_t> code(std::istreambuf_iterator<char>(in), {});
    std::string error;
    auto compiler = compiler::Compiler::create(error);
    if (!compiler) {
        fprintf(stderr, "compiler: %s\n", error.c_str());
        return 1;
    }
    for (unsigned fixed : {0u, 32u}) {
        shader::CompileKey key{};
        key.stage = shader::Stage::Compute;
        if (fixed) {
            key.threads[0] = fixed;
            key.threads[1] = key.threads[2] = 1;
        }
        auto result = compiler->compile(code, key);
        if (auto *why = std::get_if<std::string>(&result)) {
            fprintf(stderr, "compile: %s\n", why->c_str());
            return 2;
        }
        auto &v = std::get<std::vector<uint8_t>>(result);
        shader::CompiledStage stage{};
        if (v.size() <= sizeof stage) return 3;
        memcpy(&stage, v.data(), sizeof stage);
        printf("FD735 projection group=%u code=%u lanes=%u\n", fixed, (unsigned)stage.codeBytes[0],
               (unsigned)stage.threadExecutionWidth);
        if (!stage.codeBytes[0] || !stage.threadExecutionWidth ||
            sizeof(stage) + stage.codeBytes[0] != v.size())
            return 4;
    }
}
