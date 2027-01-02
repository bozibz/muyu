/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef TEST_MACH_TIME_H
#define TEST_MACH_TIME_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t, *mach_timebase_info_t;
uint64_t mach_absolute_time(void);
int mach_timebase_info(mach_timebase_info_t);
#ifdef __cplusplus
}
#endif
#endif
