// SPDX-License-Identifier: BSD-2-Clause-Patent
// The backend's own compute functions, which run between a client's commands. Each works on a grid of threads by a record in memory.
#pragma once
#include <stdint.h>

namespace adreno {

enum class Step : uint8_t {
    Decode,                                            // fills the texture of CodedRows from their codes, a thread per texel
    Encode,                                            // stores its colours there as codes
    Copy,                                              // CopiedRows, a thread per word
    Nanoseconds,                                       // CopiedRows of timestamps, a thread for each: see nanoseconds()
    PickSample,                                        // of DepthSamples, a thread per pixel, the layers below each other
    WriteDispatch,                                     // of WrittenDispatch, a single thread
    Instances,                                         // of an acceleration structure, InstanceRows, a thread for each
    MakeMeshRoom,                                      // of shader::MeshRoom, a whole threadgroup
    MakeMeshletDraws,                                  // of shader::MeshDraw, a whole threadgroup for each draw
    Count
};

// The rows of a surface that hold colours as codes, and a texture of the colours themselves to draw to in their place: blending the codes of
// an extended range would blend the 384 that black is, too, and no attachment lies in two planes.
struct CodedRows {
    enum class Layout : uint32_t {
        Packed,                                        // red, green and blue in 10 bits each; alpha is a byte in the second plane, if there is one
        Words,                                         // blue, green, red and alpha in the high bits of 16 each
        Planes,                                        // green in a byte, blue and red in two of the second plane; no extended range
    };
    uint64_t first, second;                            // addresses of the planes' first texels, or none
    uint32_t firstBytesPerRow, secondBytesPerRow;
    Layout layout;
    uint32_t srgb;                                     // the codes are of colours encoded with sRGB's curve, see shader::TextureCodes
    uint32_t texture;                                  // its slot, with one level to write
};
// Rows of words to copy to other rows.
struct CopiedRows {
    uint64_t from, to;                                 // addresses of the first words
    uint32_t bytesPerRowFrom, bytesPerRowTo;           // zero to copy one row over and over
    uint32_t bytesPerWordFrom = 4;                     // more to have a column for a row
};
// The samples of a depth texture and maybe of a stencil. For each pixel the first with the least or the greatest depth is written to rows.
struct DepthSamples {
    uint64_t depth, stencil;                           // addresses of the first pixels, of depthBytes and of a byte each; zero for none
    uint32_t depthBytesPerRow, stencilBytesPerRow;
    uint32_t depthBytes;                               // 2 for normalized integers, 4 for floats
    uint32_t rows;                                     // in a layer
    uint32_t samples;                                  // 2, 4 or 8
    uint32_t greatest;                                 // or the least
    uint32_t depthTexture, stencilTexture;             // the slots of arrays of layers
};
// An MTLDispatchThreadsIndirectArguments, for the shader::DispatchCommand at TO to dispatch.
struct WrittenDispatch {
    uint64_t from, to;
};
// Metal's descriptors of instances, to be turned into those that Turnip's builder reads. It has 8 and 24 bits for some of what is 32 in
// Metal. That goes to the instances of the structure itself, which the build then leaves alone.
struct InstanceRows {
    uint64_t descriptors;                              // address of Metal's
    uint64_t structures;                               // of the addresses that a descriptor has an index of; zero when it has one itself
    uint64_t count;                                    // of a word that says how many there are; zero for all of MOST
    uint64_t instances;                                // of the VkAccelerationStructureInstanceKHR to write
    uint64_t structure;                                // to be built from them
    uint32_t bytesPerDescriptor, most;
    uint32_t first;                                    // instance that a thread does
    uint32_t userWord;                                 // of a descriptor, the one with its user ID; zero when it has none
    uint32_t rowMajor;                                 // matrices are three rows of four, and not four columns of three
};

constexpr uint32_t stepThreads = 8;                    // in a row and in a column of a threadgroup
constexpr uint32_t mostStepThreads = 65535 * stepThreads;              // in a row and in a column of the grid: Turnip's max_workgroup_count

}  // namespace adreno
