// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AdspPowerClients.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

using Power = muyuadsp::AdspPowerClients;

static void set32(uint8_t *p, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8u * i));
}

int main()
{
  uint8_t data[0x930 + 1] = {};
  uint8_t *p = data + 1;  // GLINK byte payloads need not be naturally aligned.
  Power::Report r{};
  set32(p, 0x930);
  set32(p + 4, 2);
  set32(p + 8, 1);
  assert(Power::frame(p, 0x930, 1));
  set32(p + 4, 0);
  assert(!Power::frame(p, 0x930, 1));
  set32(p + 4, 3);
  assert(!Power::frame(p, 0x930, 1));
  set32(p + 4, 2);
  assert(!Power::decode(p, 0x930, 2, r));
  set32(p + 8, 2);
  set32(p + 24, 0xabcdef);
  set32(p + 28, 1);
  set32(p + 0x900, 1);
  set32(p + 0x904, 16);
  set32(p + 0x908, 2);
  set32(p + 0x8b0, 120000000);
  set32(p + 0x8b8, 900000000);
  uint8_t *c = p + 32 + 15 * 136;
  memset(c, 'a', 24);
  set32(c + 24, 42);
  c[40] = 1;
  set32(c + 44, 1);
  set32(c + 64, 500000000);
  set32(c + 68, 1);
  set32(c + 72, 100);
  memcpy(c + 84, "A B\n", 4);
  set32(c + 104, 8);
  assert(Power::decode(p, 0x930, 2, r));
  assert(r.count == 16 && r.ticks == 0x100abcdefULL && r.format == 2);
  assert(r.ab == 120000000 && r.ib == 900000000 && !r.snocIb);
  const auto &last = r.list[15];
  assert(strlen(last.name) == 24 && !strcmp(last.process, "A_B_") && last.id == 42);
  assert(last.valid && last.power && last.island == 8 && last.percent == 100);
  assert(last.requested == 4294967296ULL + 500000000);
  for (unsigned n = 0; n <= 0x930; ++n) {
    if (n != 0x930) assert(!Power::decode(p, n, 2, r) && !r.count);
  }
  assert(!Power::decode(nullptr, 0x930, 2, r));
  assert(!Power::decode(p, 0x930, 1, r));
  set32(p + 4, 0);  // Actual feature 2 response after the version 2 announcement.
  assert(!Power::decode(p, 0x930, 0, r));
  assert(!Power::decode(p, 0x930, 1, r));
  assert(Power::decode(p, 0x930, 2, r) && r.count == 16);
  set32(p + 4, 3);
  assert(!Power::decode(p, 0x930, 3, r));
  set32(p + 4, 2);
  set32(p + 0x904, 17);
  assert(!Power::decode(p, 0x930, 2, r));
  set32(p + 0x904, 0);
  assert(Power::decode(p, 0x930, 2, r) && !r.count);
  set32(p + 0x900, 2);
  assert(!Power::decode(p, 0x930, 2, r));
  set32(p + 0x900, 1);
  set32(p, 0x92f);
  assert(!Power::decode(p, 0x930, 2, r));
  puts("ADSP power client framing, bounds and 64-bit bandwidth passed");
}
