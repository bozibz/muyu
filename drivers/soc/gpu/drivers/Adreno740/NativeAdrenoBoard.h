/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_BOARD_H
#define NATIVE_ADRENO_BOARD_H
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>

/* Device-tree memory-window parsing for an Adreno platform node. Cells are
 * big-endian 32-bit as stored in the flattened device tree; the caller passes
 * the raw property bytes and the node's own #address-cells/#size-cells.
 * Only 1 or 2 cells per value are accepted, zero-length windows and any
 * address/size overflow are refused, and the output count is the exact number
 * of complete windows. This parses only; it does not map, claim, power or
 * validate that the addresses belong to a GPU. */
struct NativeAdrenoWindow {
    uint64_t base;
    uint64_t bytes;
};
enum { NativeAdrenoMaxWindows = 8 };
class NativeAdrenoBoard final {
    NativeAdrenoBoard()=delete;
public:
    static uint32_t be32(const uint8_t *p);
    /* Parse a device's `iommus` property. Each entry is one phandle cell
     * followed by #iommu-cells specifier cells; the first specifier cell is the
     * stream ID on this platform. Output keeps property order and never writes
     * on failure. Only the SID is extracted, never a guessed context bank. */
    static IOReturn parseIommus(const uint8_t *cells,size_t length,
        uint32_t cells_per_entry,uint16_t *stream_ids,size_t capacity,size_t *count);
    static IOReturn parseReg(const uint8_t *cells,size_t length,uint32_t address_cells,
        uint32_t size_cells,NativeAdrenoWindow *windows,size_t capacity,size_t *count);
    /* Find an exact entry in a device's NUL-separated `reg-names` property.
     * The index is the position of the name, so it selects the matching range
     * parsed by parseReg. A missing name is kIOReturnNotFound; malformed input
     * (empty, unterminated or a name longer than 63 bytes) is refused. */
    static IOReturn findRegName(const uint8_t *names,size_t length,const char *name,
        size_t *index);
};
#endif
