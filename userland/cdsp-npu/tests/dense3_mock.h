// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "muyu_dense3.h"
#include "muyu_cdsprpc.h"
#ifndef MUYU_CDSP_HOST_MOCK
#error "Offline transport only"
#endif

void dense3_mock_begin(void);
void dense3_mock_fault(int code);
void dense3_mock_vtcm(unsigned bytes);
unsigned dense3_mock_invocations(void);
unsigned dense3_mock_weight_bytes(void);
unsigned dense3_mock_maps(void);
void dense3_mock_end(void);
