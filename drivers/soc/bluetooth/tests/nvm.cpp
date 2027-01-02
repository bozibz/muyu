// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "QcaCodec.h"
#include <cassert>
#include <cstdio>
int main(){
    uint8_t frame[32]={};
    // Type 2 with an empty list, or a list ending inside a tag header.
    frame[0]=2;assert(!sm8750bt::patchNvm(frame,4,0x11,0,0).ok);
    for(unsigned n=1;n<12;++n){frame[1]=n;assert(!sm8750bt::patchNvm(frame,4+n,0x11,0,0).ok);}
    frame[1]=12;assert(sm8750bt::patchNvm(frame,16,0x11,0,0).ok);
    // An envelope's declared extent must equal the complete input.
    frame[0]=4;frame[1]=16;frame[4]=2;frame[5]=12;
    assert(sm8750bt::patchNvm(frame,20,0x11,0,0).ok);
    frame[1]=15;assert(!sm8750bt::patchNvm(frame,20,0x11,0,0).ok);
    frame[1]=17;assert(!sm8750bt::patchNvm(frame,20,0x11,0,0).ok);

    // WCN7850 Tag 27 (kTagDeepSleep, 12 bytes): data[0] = deep sleep, data[1] = SIBS enable.
    uint8_t tag27[4 + 12 + 12] = {};
    tag27[0] = 2; tag27[1] = 24;
    tag27[4] = 27; tag27[6] = 12;
    tag27[16] = 0x01; tag27[17] = 0x01;
    auto info = sm8750bt::patchNvm(tag27, sizeof(tag27), 0x11, 0, 0);
    assert(info.ok && info.sleep && info.sibs);
    assert(info.sleepBefore == 0x01 && info.sleepAfter == 0x00);
    assert(info.sibsBefore == 0x01 && info.sibsAfter == 0x00);
    assert(tag27[16] == 0x00 && tag27[17] == 0x00);

    info = sm8750bt::patchNvm(tag27, sizeof(tag27), 0x11, 1, 1);
    assert(info.ok && info.sleep && info.sibs);
    assert(info.sleepBefore == 0x00 && info.sleepAfter == 0x01);
    assert(info.sibsBefore == 0x00 && info.sibsAfter == 0x01);
    assert(tag27[16] == 0x01 && tag27[17] == 0x01);

    tag27[16] = 0x02; tag27[17] = 0x03;
    info = sm8750bt::patchNvm(tag27, sizeof(tag27), 0x11, -1, -1);
    assert(info.ok && tag27[16] == 0x02 && tag27[17] == 0x03);

    // Legacy 1-byte Tag 27 must not touch past data[0].
    uint8_t tag27Short[4 + 12 + 1] = {};
    tag27Short[0] = 2; tag27Short[1] = 13;
    tag27Short[4] = 27; tag27Short[6] = 1;
    tag27Short[16] = 0x01;
    info = sm8750bt::patchNvm(tag27Short, sizeof(tag27Short), 0x11, 0, 0);
    assert(info.ok && info.sleep && !info.sibs && tag27Short[16] == 0x00);

    puts("NVM empty, truncated tag, envelope bounds and Tag 27 SIBS PASS");
}
