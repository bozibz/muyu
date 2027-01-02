// SPDX-License-Identifier: BSD-2-Clause-Patent
// LLVM IR as Metal's compiler service hands it over, into NIR. LLVM's blocks become NIR gotos, pointers become derefs, and Mesa
// restructures and lowers both. Functions are inlined where they are called.
#pragma once
#include "air.h"
#include "simdgroups.h"

#include <llvm/IR/DataLayout.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/MathExtras.h>
#include <map>
#include <unordered_map>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

namespace compiler {

// A scalar, vector or pointer in def, an aggregate's members in members. A pointer to memory of the shader itself is a 32-bit
// deref or offset, one to a buffer a 64-bit deref or address; a texture or sampler is its MTLResourceID.
struct Value {
    nir_def *def = nullptr;
    std::vector<Value> members;
};

inline unsigned heldBits(unsigned bits) { return bits == 1 ? 1 : std::max(8u, unsigned(llvm::PowerOf2Ceil(bits))); }     // of an integer's width

// An 8x8 matrix is a vector of 64 lanes, of which a thread holds the first two: matrix.cpp says which elements those are.
inline bool isMatrix(const llvm::Type *t) {
    auto *v = llvm::dyn_cast<llvm::FixedVectorType>(t);
    auto *lane = v && v->getNumElements() == 64 ? v->getElementType() : nullptr;
    return lane && (lane->isFloatTy() || lane->isHalfTy() || lane->isBFloatTy() || lane->isIntegerTy(1));
}

enum AddressSpace { Private = 0, Device = 1, Constant = 2, Threadgroup = 3, Imageblock = 4, RayData = 5, ObjectData = 6, Resources = 8 };

// An integer that is known, though the front end left it to functions without arguments.
std::optional<uint64_t> constantOf(const llvm::Value *);

uint64_t tensorBytes(unsigned rank);                   // of the description of a tensor in private memory

// So many words of a stage's argument record, more bytes past offset.
nir_def *loadRecord(nir_builder *, shader::Stage, uint32_t offset, unsigned words, nir_def *more = nullptr);

nir_def *pushConstant(nir_builder *, uint32_t offset, unsigned words);
// The first vertex or instance, with what a command adds to it from that push constant.
nir_def *addPushed(nir_builder *, const shader::CompileKey &, nir_def *base, uint32_t offset);
nir_def *loadPushed(nir_builder *, uint32_t constant, uint32_t offset, unsigned words);       // of memory whose address is that push constant
nir_def *loadArguments(nir_builder *, nir_def *address, uint32_t offset, unsigned words, nir_def *more = nullptr);         // of any other
nir_def *tileWords(nir_builder *, const shader::Arguments &, uint32_t offset, unsigned words);         // of the pass's shader::Tiles

nir_def *loadInstance(nir_builder *, nir_def *base);   // Metal's instance_id, which counts from the base instance

// What precedes a post-tessellation vertex function, in tessellation.cpp: Vulkan's vertex and control stages. They hand it the patch
// and the instance it belongs to at patchLocation.
std::vector<nir_shader *> patchStages(const shader::CompileKey &, const shader::Arguments &, const nir_shader_compiler_options *);
constexpr unsigned patchLocation = VARYING_SLOT_PATCH0;

void placeRayQueries(nir_shader *, nir_function_impl *, unsigned count, unsigned levels);

// What a mesh function sets of a vertex or a primitive, one field behind the other in memory. What nobody reads is left out.
struct MeshPart {
    struct Field {
        const Item *item;
        llvm::Type *type;
        uint32_t offset;
    };
    std::vector<Field> fields;
    uint32_t bytes = 0;

    uint32_t units(unsigned count) const;              // shader::meshUnitBytes that so many take
    const Field *find(llvm::StringRef name, int64_t data) const;
};

struct Translation {
    std::vector<nir_shader *> stages;                  // the caller frees them with ralloc_free
    nir_shader *vertices = nullptr;                    // of a mesh function: draws what it made
    shader::CompiledStage stage;                       // all but codeBytes and threadExecutionWidth
};

class Translator {
public:
    Translator(const EntryPoint &, const llvm::Module &, const shader::CompileKey &, const nir_shader_compiler_options *);
    ~Translator();
    Translation run();

    // What builtin emitters use.
    nir_builder b{};
    const EntryPoint &entry;
    const shader::CompileKey &key;
    const llvm::DataLayout &layout;
    shader::CompiledStage stage{};                     // a kernel that takes commands has to be told its threadgroupBytes

    Value get(const llvm::Value *);
    nir_def *def(const llvm::Value *value) { return get(value).def; }
    Value zero(llvm::Type *type) { return filled(type, true); }
    nir_def *fit(nir_def *, llvm::Type *, bool isSigned = false);        // to the type's width, and the number of its components

    // memory.cpp
    const glsl_type *type(llvm::Type *);
    const glsl_type *stored(llvm::Type *);             // as memory holds it
    // What a render pass keeps for its tiles is in buffers, unlike the variables in the threadgroup memory of its tile functions.
    bool inBuffers(unsigned space) const {
        return space == Device || space == Constant || space == ObjectData || space == Resources || (inPass() && (space == Threadgroup || space == Imageblock));
    }
    unsigned pointerBits(const llvm::Type *t) const { return inBuffers(t->getPointerAddressSpace()) ? 64 : 32; }
    nir_deref_instr *deref(const llvm::Value *pointer, llvm::Type *pointee, unsigned align = 0);
    unsigned access(const llvm::Value *pointer, uint64_t bytes);          // what is known of all memory it leads to
    Value load(nir_deref_instr *, llvm::Type *, unsigned access);
    void store(nir_deref_instr *, llvm::Type *, const Value &, unsigned access);
    void copy(const llvm::Value *to, const llvm::Value *from, const llvm::Value *bytes, unsigned toAlign, unsigned fromAlign, bool overlapping);
    void fill(const llvm::Value *to, uint8_t byte, uint64_t bytes, unsigned align);

    // stage_io.cpp
    nir_def *heapSlot(const llvm::Value *resource) { return nir_unpack_64_2x32_split_x(&b, def(resource)); }
    nir_def *writableSlot(const llvm::Value *texture, nir_def *level = nullptr);         // null: the first
    nir_def *recordWords(uint32_t offset, unsigned words) { return loadRecord(&b, entry.stage, offset, words); }
    nir_def *bufferWords(uint32_t offset, unsigned words);
    nir_def *systemValue(llvm::StringRef kind);        // null when no such kind exists in this stage
    nir_def *attachment(unsigned index, llvm::Type *);
    nir_alu_type numberOf(unsigned attachment, const llvm::Type *) const;                       // without its size
    nir_def *encoded(unsigned attachment, nir_def *color);                // as the attachment holds it, see shader::ColorCode
    nir_def *decoded(unsigned attachment, nir_def *texel);
    std::optional<unsigned> codedTexture(const llvm::Value *);            // its index, for one that TextureCodes describes
    nir_def *samplerSlot(const llvm::Value *sampler, bool integers);      // for a texture of integers or not
    nir_def *plainSampler(VkFilter);                                      // one that assignArguments foresaw
    nir_def *samplePosition(nir_def *sample);          // from the pixel's corner
    nir_def *interpolate(nir_def *interpolant, unsigned components, bool perspective, llvm::function_ref<nir_def *(nir_deref_instr *)> at);
    void when(nir_def *condition, llvm::function_ref<void()> then);
    void repeat(nir_def *count, llvm::function_ref<void(nir_def *)>);
    void repeatWhile(llvm::function_ref<nir_def *()> condition, llvm::function_ref<void()> body);
    Value choose(nir_def *condition, llvm::Type *, llvm::function_ref<Value()> then, const Value &otherwise);
    nir_def *choose(nir_def *condition, llvm::function_ref<nir_def *()> then, nir_def *otherwise);       // of 32 or 64 bits

    unsigned newRayQuery(unsigned levels) { rayLevels = std::max(rayLevels, levels); return ++rayQueries; }      // its number, see raytracing.cpp
    std::map<unsigned, nir_def *> hitFunctions;        // which of a buffer the hit of a query had, for an intersection_result_ref

    Value call(const llvm::Function &, std::vector<Value> arguments);

    bool isTile() const { return entry.stage == shader::Stage::Compute && key.samples; }          // a function that a render pass dispatches

    // imageblock.cpp
    bool inPass() const { return isTile() || entry.stage == shader::Stage::Fragment; }
    nir_def *tileThread();                             // thread_index_in_threadgroup of a tile function
    nir_def *tileWords(uint32_t offset, unsigned words);                  // of the pass's shader::Tiles
    nir_def *pixel();                                  // of the pass, a fragment's own
    nir_def *tile();                                   // of the pass, that the function runs in
    nir_def *tileMemory(nir_def *offset);              // the address of threadgroup memory that the tile keeps

    // mesh.cpp
    void launch(nir_def *threadgroups);
    void setPrimitives(nir_def *count);
    void setCorners(nir_def *first, nir_def *vertices);
    void setMesh(llvm::StringRef name, int64_t data, nir_def *element, nir_def *number, const llvm::Value *);

    // calls.cpp
    // Emits then for each of functions, sorted by handleOf, where it is the one that handle names. The handle has to be one of theirs.
    void dispatch(llvm::ArrayRef<const llvm::Function *> functions, nir_def *handle, llvm::function_ref<void(const llvm::Function &)> then);

private:
    using Frame = std::unordered_map<const llvm::Value *, Value>;
    using Leaves = std::vector<nir_variable *>;

    // translator.cpp
    Value filled(llvm::Type *, bool zero);
    Value constant(const llvm::Constant *);
    Value variableArguments(const llvm::CallInst &, unsigned first);
    Value invoke(const llvm::CallInst &);
    Value instruction(const llvm::Instruction &);
    Value emit(const llvm::Instruction &);
    void branch(const llvm::Instruction *terminator, std::unordered_map<const llvm::BasicBlock *, nir_block *> &, nir_block *after);
    nir_def *compare(const llvm::CmpInst &, nir_def *x, nir_def *y);
    Value select(nir_def *condition, const Value &, const Value &, llvm::Type *);
    nir_block *block();
    void addLeaves(llvm::Type *, bool inShader, Leaves &);
    void put(const Value &, const Leaves &, unsigned &at);
    Value take(llvm::Type *, const Leaves &, unsigned &at);
    void finish();

    // calls.cpp
    Value callThroughTable(const llvm::CallInst &);

    // memory.cpp
    nir_def *global(const llvm::GlobalVariable *);
    nir_variable *variableOf(const llvm::GlobalVariable *);
    nir_def *address(const llvm::GEPOperator &);
    nir_def *bytes(const llvm::Value *index, uint64_t stride);
    bool inShader(const llvm::Value *pointer);         // whether it leads to the shader's own memory
    nir_def *amongBuffers(nir_def *pointer);
    nir_variable_mode mode(const llvm::Value *pointer);
    nir_constant *initializer(const llvm::Constant *);
    void lowerMemory();
    const glsl_type *sizedByFunction(const llvm::Value *bytes);            // tensor.cpp: only descriptions of tensors are
    bool readTable(nir_builder *, nir_intrinsic_instr *);

    // stage_io.cpp
    void assignArguments();
    Value argument(const Input &);
    std::optional<unsigned> varying(const Item &);
    nir_def *patchInput(unsigned lane);
    Value slots(const Input &, llvm::Type *, unsigned index);
    nir_def *boundMemory(unsigned index);
    void readCommandGrids();
    void placeTiles();                                 // imageblock.cpp
    void eachOfPixel(const Item &, llvm::Type *, llvm::function_ref<void(unsigned member, llvm::Type *, nir_deref_instr *)>);
    void placeView();
    uint32_t recordOffset(const Input &, unsigned index);
    std::optional<unsigned> tableElement(nir_def *slot);
    nir_variable *inputVariable(unsigned location, bool isFloat, unsigned components, const Item *, bool isHalf = false);
    nir_def *shaderInput(unsigned location, llvm::Type *, const Item *);
    void keepFree(unsigned first, const char *what);
    nir_def *meshPrimitive();
    nir_def *vertexWeights(bool perspective);
    void numberVertex();
    void output(const Item &, const Value &, llvm::Type *);
    void outputVariable(unsigned location, glsl_base_type, nir_def *, unsigned index = 0);
    nir_def *constantSampler(const shader::SamplerState &);                // one that assignArguments foresaw

    // mesh.cpp
    bool asksPrimitives() const { return key.varyings[shader::primitiveNumberVarying] == shader::primitiveNumbers; }       // the fragment function
    bool asksVertices() const { return key.varyings[shader::vertexNumberVarying] == shader::vertexNumbers; }
    bool sharesVertices() const { return primitivePart.fields.empty() && !asksPrimitives(); }
    MeshPart arrange(const std::vector<Item> &, uint32_t start);
    nir_def *drawWords(uint32_t offset, unsigned words);
    nir_def *drawAddress(uint32_t offset);
    nir_def *isFirstThread();
    nir_def *launchingObject(nir_def *grids, nir_def *objects);
    void beginThreadgroup();
    void endMesh();
    nir_shader *meshVertices(const nir_shader_compiler_options *);

    const llvm::Module &module;
    nir_shader *shader = nullptr;
    nir_variable *patch = nullptr;
    std::vector<nir_variable *> interpolants;          // the value of an interpolant<T> is its place here, for a program may choose one
    nir_function_impl *impl = nullptr;
    Frame *frame = nullptr;
    std::vector<const llvm::Function *> calls;         // the functions being inlined
    unsigned throughTables = 0;                        // how many of them are

    unsigned rayQueries = 0, rayLevels = 0;            // of instances that one goes through
    std::unordered_map<const llvm::GlobalVariable *, nir_variable *> globals;
    std::unordered_map<const nir_def *, uint64_t> readable;                // bytes from there on, whether or not the program gets to the load
    unsigned tableBytes = 16;                          // of the constant tables so far; none is at zero, the null pointer
    bool addressesInTables = false, tablesAmongBuffers = false;            // whether tables have addresses, and pointers may lead to either
    std::unordered_map<const llvm::Type *, const glsl_type *> types;
    std::unordered_map<const nir_def *, std::optional<unsigned>> textureArguments;    // with the index of a coded one
    struct Table { uint32_t offset; unsigned first; bool addresses; };
    std::unordered_map<const nir_variable *, Table> tables;               // resource arrays, which stay in the record: variables of nir_var_uniform
    bool privateResources = false;                     // whether pointers to resources may lead to the function's own memory
    const Table *tableOf(nir_deref_instr *);
    const Table *tableOf(nir_def *place) { return nir_def_instr(place)->type == nir_instr_type_deref ? tableOf(nir_def_as_deref(place)) : nullptr; }
    nir_def *tableEntry(nir_builder *, const Table &, nir_def *at);
    nir_def *tableAddress(nir_def *place);
    nir_def *kept(nir_def *pointer, llvm::Type *);     // a pointer as memory holds it
    nir_def *readResource(nir_def *address);

    // of object and mesh functions
    nir_def *threadgroup = nullptr;                    // its number
    nir_def *payload = nullptr, *grid = nullptr;       // addresses: the object threadgroup's payload and MeshGrid
    nir_def *launchedGrid = nullptr, *launchedAt = nullptr;                // of a mesh threadgroup that an object threadgroup launched
    MeshPart vertexPart, primitivePart;
    uint32_t primitivesAt = 0;                         // in threadgroup memory
    nir_variable *verticesSet = nullptr;               // by this thread: one more than the highest
};

}  // namespace compiler
