// SPDX-License-Identifier: BSD-2-Clause-Patent
// Metal's intermediate representation of one shader stage into Adreno machine code.
#pragma once
#include "../shader_abi.h"

#include <memory>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace compiler {

class Compiler {
public:
    static std::unique_ptr<Compiler> create(std::string &error);
    ~Compiler();

    // One vertex, fragment or kernel function, specialized and linked but for the dynamic libraries, which are as they follow the key.
    // Returns a shader::CompiledStage with the code after it, or one sentence on what is not supported.
    std::variant<std::vector<uint8_t>, std::string> compile(std::span<const uint8_t> bitcode, const shader::CompileKey &,
                                                            std::span<const uint8_t> libraries);

private:
    struct State;
    explicit Compiler(std::unique_ptr<State>);
    std::unique_ptr<State> state;
};

}  // namespace compiler
