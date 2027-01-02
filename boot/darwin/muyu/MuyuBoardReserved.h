// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MUYU_BOARD_RESERVED_H
#define MUYU_BOARD_RESERVED_H
#include "MuyuMemoryFdt.h"

#define MUYU_RAMOOPS_BASE 0xa7000000ULL
#define MUYU_RAMOOPS_SIZE 0x100000ULL
#define MUYU_BOARD_RESERVED_COUNT 5U

static const struct mm_range kMuyuBoardReserved[MUYU_BOARD_RESERVED_COUNT] = {
    {0x80000000ULL, 0x80e00000ULL},
    {0xe3940000ULL, 0xe6440000ULL},
    {0xff800000ULL, 0xffb80000ULL},
    {0xa7000000ULL, 0xa7100000ULL},
    {0xa7100000ULL, 0xa7400000ULL}
};
#endif
