// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../DpuRscProbe.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace pianodpu;

int main()
{
  for (unsigned trial = 0; trial < 9; ++trial) {
    unsigned local = 0, drv = 0, wrap = 0;
    auto read = [&](uint64_t pa) -> uint32_t {
      ++local;
      if (pa == kGcc + kGccDispAhb) return trial == 1 ? ~0u : 0x88000003;
      if (pa == kDispCc + kCcMdssGdsc) return trial == 2 ? 1 : 0x80000000;
      if (pa == kDispCc + cold::kCcMdssGdscCfg) return trial == 3 ? 0x8000 : 0x10000;
      if (pa == kDispCc + 0xc00c) return trial == 4 ? 0x80000000 : 1;
      if (pa == kDispCc + 0xc008) return 1;
      assert(pa >= cold::kDispRsc && pa < cold::kDispRsc + coldio::kDispRscMapBytes && !(pa & 3));
      ++drv;
      const uint32_t off = uint32_t(pa - cold::kDispRsc);
      if (off == 0) return trial == 5 ? ~0u : 0x30002;
      if (off == 12) return trial == 6 ? 0x80000008 : 0x80000002;
      if (off == 0x404) return trial == 7 ? 1 : 0;
      return off;
    };
    auto wrapper = [&](uint32_t off) {
      assert(off < rscprobe::kWrapperBytes && !(off & 3u));
      ++wrap;
      return trial == 8 ? ~0u : off;
    };
    rscprobe::Snapshot s{};
    const char *result = rscprobe::capture(read, wrapper, s);
    if (trial == 0) {
      assert(!strcmp(result, "captured"));
      assert(s.program[0] == 0x550 && s.program[16] == 0x590 && s.wrapper[9] == 0x1044);
    } else {
      assert(strcmp(result, "captured") != 0);
      if (trial == 1) assert(local == 1);
      if (trial <= 4) assert(!drv);
      if (trial < 8) assert(!wrap);
      else assert(wrap == 1);
    }
  }
  puts("Display RSC probe: verified gates, table bounds and read-only paths");
}
