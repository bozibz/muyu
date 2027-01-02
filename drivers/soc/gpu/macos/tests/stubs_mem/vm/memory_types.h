// SPDX-License-Identifier: MIT
// Minimal host-test stub for XNU <vm/memory_types.h> + <arm/memory_types.h> (XNU 27.3 values).
#pragma once

#define VM_MEM_GUARDED                    0x1
#define VM_MEM_COHERENT                   0x2
#define VM_MEM_NOT_CACHEABLE              0x4
#define VM_MEM_WRITE_THROUGH              0x8
#define VM_MEM_INNER                      0x10
#define VM_MEM_RT                         0x10
#define VM_MEM_EARLY_ACK                  0x20

#define VM_WIMG_USE_DEFAULT               0x80
#define VM_WIMG_MASK                      0xFF

#define VM_WIMG_DEFAULT                   (VM_MEM_COHERENT)
#define VM_WIMG_COPYBACK                  (VM_MEM_COHERENT)
#define VM_WIMG_INNERWBACK                (VM_MEM_COHERENT | VM_MEM_INNER)
#define VM_WIMG_IO                        (VM_MEM_COHERENT | VM_MEM_NOT_CACHEABLE | VM_MEM_GUARDED)
#define VM_WIMG_POSTED                    (VM_MEM_COHERENT | VM_MEM_NOT_CACHEABLE | VM_MEM_GUARDED | VM_MEM_EARLY_ACK)
#define VM_WIMG_WTHRU                     (VM_MEM_WRITE_THROUGH | VM_MEM_COHERENT | VM_MEM_GUARDED)
#define VM_WIMG_WCOMB                     (VM_MEM_NOT_CACHEABLE | VM_MEM_COHERENT)
#define VM_WIMG_RT                        (VM_WIMG_WCOMB | VM_MEM_RT)
