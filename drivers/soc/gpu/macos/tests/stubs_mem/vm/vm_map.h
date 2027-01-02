// SPDX-License-Identifier: MIT
// Minimal host-test stub for <vm/vm_map.h>.
#pragma once
#include <mach/vm_types.h>
#include <stddef.h>

extern "C" vm_size_t page_size;
extern "C" vm_map_t kernel_map;
extern "C" size_t vm_map_page_size(vm_map_t map);
