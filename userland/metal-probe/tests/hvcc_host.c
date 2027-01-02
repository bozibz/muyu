// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../../../tools/lab/bench/HvccCheck.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    uint8_t data[23] = {1, 1, [16]=0xfd, [17]=0xf8, [18]=0xf8};
    assert(!muyu_hvcc_matches(muyu_hvcc_header(NULL, sizeof data),8));
    for (size_t n=0; n<sizeof data; ++n)
        assert(!muyu_hvcc_matches(muyu_hvcc_header(data,n),8));
    assert(muyu_hvcc_matches(muyu_hvcc_header(data,sizeof data),8));
    assert(!muyu_hvcc_matches(muyu_hvcc_header(data,sizeof data),10));
    data[1]=0x22;
    data[17]=data[18]=0xfa;
    assert(!muyu_hvcc_matches(muyu_hvcc_header(data,sizeof data),8));
    assert(muyu_hvcc_matches(muyu_hvcc_header(data,sizeof data),10));
    data[16]=0xfe;
    assert(!muyu_hvcc_matches(muyu_hvcc_header(data,sizeof data),10));
    data[16]=0xfd;
    data[18]=0xf8;
    assert(!muyu_hvcc_matches(muyu_hvcc_header(data,sizeof data),10));
    data[18]=0xfa;
    data[0]=0;
    assert(!muyu_hvcc_matches(muyu_hvcc_header(data,sizeof data),10));
    puts("HEVC Main/Main10 header and sample-depth checks passed");
}
