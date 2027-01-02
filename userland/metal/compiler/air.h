// SPDX-License-Identifier: BSD-2-Clause-Patent
// The entry point of an AIR module as its metadata describes it. Nothing else reads that metadata.
#pragma once
#include "../shader_abi.h"

#include <llvm/ADT/MapVector.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Metadata.h>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace compiler {

// Something this compiler does not translate. The text is one sentence that names it, for the application's NSError.
struct Refusal : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// One input or output of the entry point: a kind, then keys, some followed by integers.
class Item {
public:
    explicit Item(const llvm::MDNode *node, unsigned kindAt) : node(node), kindAt(kindAt) {}
    llvm::StringRef kind() const;                              // without its "air." prefix, like every key
    bool has(llvm::StringRef key) const { return position(key) != 0; }
    int64_t integer(unsigned afterKind) const;
    std::optional<int64_t> value(llvm::StringRef key, unsigned nth = 0) const;
    llvm::StringRef text(llvm::StringRef key) const;
    llvm::StringRef semantic() const;                          // the name that connects a varying of the two stages
    struct Member { llvm::StringRef name; uint32_t offset, bytes; };
    std::vector<Member> members(llvm::StringRef key) const;    // of the structure that is described there
    unsigned location() const { return value("location_index").value_or(0); }
    unsigned count() const { return value("location_index", 1).value_or(1); }
    std::string name() const;

private:
    unsigned position(llvm::StringRef key) const;

    const llvm::MDNode *node;
    unsigned kindAt;
};

struct Input : Item {
    Input(const Item &item, llvm::Argument *argument) : Item(item), argument(argument) {}
    llvm::Argument *argument;
};

// What a ray asks about a primitive that it meets. The primitive is a triangle or a box, and the function is from a table or a buffer.
struct IntersectionFunction {
    const llvm::Function *function;
    bool ofBoxes, fromBuffer;
    std::vector<Input> inputs;
    std::vector<std::optional<Item>> outputs;
};

struct MeshType {                                      // mesh<...>, which a mesh function fills
    std::vector<Item> vertex, primitive;               // what it sets of each
    unsigned vertices, primitives;                     // the most of them
    unsigned corners;                                  // of a primitive
};

struct EntryPoint {
    shader::Stage stage;
    llvm::Function *function;
    std::vector<Input> inputs;                         // absent ones left out
    std::vector<std::optional<Item>> outputs;          // by member of the returned structure; empty where absent
    llvm::MapVector<const llvm::Value *, shader::SamplerState> samplers;         // constexpr samplers
    bool earlyFragmentTests = false;
    bool isOpenCL = false;
    uint16_t threads[3] = {};                          // [[required_threads_per_threadgroup]]
    unsigned maxTotalThreads = 0;                      // [[max_total_threads_per_threadgroup]]
    unsigned patchVertices = 0;                        // post-tessellation vertex functions: 3 or 4, of the domain
    MeshType mesh{};                                   // of a mesh function
    std::vector<const llvm::Function *> constructors;  // compute the program-scope constants that nothing folded
    std::vector<const llvm::Function *> linked;        // visible functions, by handleOf
    std::vector<IntersectionFunction> intersections;   // by handleOf too
};

// LIBRARIES as they follow a shader::CompileKey. What a function takes from them is in the module.
std::unique_ptr<llvm::Module> readModule(std::span<const uint8_t> bitcode, std::span<const uint8_t> libraries, llvm::LLVMContext &);
EntryPoint readEntryPoint(llvm::Module &);
uint32_t handleOf(const llvm::Function &);             // the low word of its shader::functionHandle
bool samplesIntegers(llvm::StringRef function);

}  // namespace compiler
