// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../DpuRscMode2.h"
#include <cassert>
#include <cstdio>
#include <map>

using namespace pianodpu;
namespace m = pianodpu::rscmode2;
constexpr uint32_t data[rscprobe::kProgramWords] = {12, 16, 20, 88};

struct Io {
  std::map<uint64_t, uint32_t> cc = {
      {kGcc + kGccDispAhb, 1}, {kDispCc + 0xc00c, 1}, {kDispCc + 0xc008, 1},
      {m::kGdsc, 0xf822f800}, {kDispCc + 0x9004, 0x4070000}};
  std::map<uint32_t, uint32_t> d = {
      {0, 0x30200}, {12, 0x80000002}, {0x20, 0x4520}, {0x24, 0x4510},
      {0x28, 0x4514}, {0x2c, 1}, {m::kModes, 1}};
  std::map<uint32_t, uint32_t> w = {{m::kOverride, 0x120}, {m::kCtrl2, 0xc}};
  unsigned writes = 0, loads = 0, pulses = 0, us = 0;
  bool stuckEntry = false, stuckExit = false, corrupt = false, hungSequencer = false;
  bool clockConfigured = false, stuckClock = false;
  unsigned overrideBits = 0x20;
  uint32_t highMask = 0xffffff;
  uint32_t rd(uint64_t pa) { assert(cc.count(pa)); return cc[pa]; }
  uint32_t drv(uint32_t off) { assert(!(w[m::kPower] & m::kDown)); return d[off]; }
  uint32_t wrap(uint32_t off) { return w[off]; }
  bool setGdsc(uint32_t g) {
    assert(clockConfigured && w[m::kCtrl2] == 8 && (w[m::kOverride] & 0x101) == 0x100);
    ++writes;
    cc[m::kGdsc] = g;
    return true;
  }
  void delayUs(unsigned n) { us += n; }
  bool putDrv(uint32_t off, uint32_t value)
  {
    assert(m::drvAllowed(off) && off < 0x1c00 && !(w[m::kPower] & m::kDown));
    ++writes;
    if (off >= 0x550 && off < 0x594) {
      assert(!d[m::kBusy] && d[m::kModes] == 1);
      ++loads;
      if (corrupt) value ^= 1;
    }
    if (off == 0xc08) assert(value == ~0u);
    d[off] = off == 0xc08 ? value & highMask : value;
    return true;
  }
  bool putWrap(uint32_t off, uint32_t value)
  {
    assert(m::wrapAllowed(off) && off < rscprobe::kWrapperBytes && off != m::kPower);
    if (off == m::kOverride && value == 0x201) {
      assert(w[m::kOverride] == 3 && w[m::kCtrl] == 9 && w[m::kCtrl2] == 0);
      assert((cc[m::kGdsc] & 3u) == 2 && d[m::kModes] == 7 && loads == 17);
      assert(w[0x3024] == ~0u && w[0x3020] == ~0u && w[0x302c] == 1);
      if (hungSequencer) {
        w[m::kPower] = 0x06000000;
        d[m::kPc] = 0x1c;
        d[m::kBusy] = 1;
        d[0xc2c] = 2;
      } else if (!stuckEntry) w[m::kPower] = m::kDown;
      ++pulses;
    }
    if (off == m::kCtrl && value == 1) {
      assert(!w[0x3020] && !w[0x3024]);
      if (!stuckExit && !hungSequencer) w[m::kPower] = 0;
    }
    if (off == m::kOverride && w[m::kCtrl2] == 8 && !(value & 0x101)) clockConfigured = true;
    if (off == m::kCtrl2 && value == 8 && stuckClock) return true;
    ++writes;
    w[off] = off == m::kOverride && value == 0x100 ? value | overrideBits : value;
    return true;
  }
};

int main()
{
  assert(!m::drvAllowed(0x1c20) && !m::drvAllowed(0x551) && !m::drvAllowed(0x594));
  assert(!m::wrapAllowed(0x24) && !m::wrapAllowed(0x2000) && !m::drvAllowed(0x404));
  for (int i = 0; i < 10; ++i) {
    m::Session st;
    Io io;
    switch (i) {
      case 0: io.d[0] = 0x30100; break;
      case 1: io.d[m::kBusy] = 1; break;
      case 2: io.cc[kDispCc + 0xc008] = ~0u; break;
      case 3: io.w[m::kPower] = m::kDown; break;
      case 4: io.d[0x550] = data[0]; break;
      case 5: io.d[0x1c2c] = 1; break;
      case 6: io.cc[m::kGdsc] |= 2; break;
      case 7: io.w[m::kOverride] = 0; break;
      case 8: io.d[0x28] = 0; break;
      case 9: io.d[0xc68] = 0x10; break;
    }
    assert(!st.enter(io, data) && st.exit(io) && !io.writes && st.errors == 1);
  }
  {
    m::Session st;
    Io io;
    for (unsigned n = 1; n <= 3; ++n) {
      assert(st.enter(io, data) && st.armed && st.entries == n && st.down == m::kDown);
      io.cc[m::kGdsc] |= 1;
      assert(st.exit(io) && !st.armed && st.exits == n && !st.up);
      io.cc[m::kGdsc] &= ~3u;
      assert(st.exit(io) && !st.errors && io.pulses == n && io.loads == 17);
      assert(io.w[m::kOverride] == 0x120 && io.d[m::kModes] == 1 && !io.w[0x302c]);
    }
    io.d[0xc68] ^= 4;
    assert(!st.enter(io, data) && st.mismatch == 0xc68 && !st.armed && io.pulses == 3);
  }
  {
    m::Session st;
    Io io;
    io.stuckClock = true;
    assert(!st.enter(io, data) && !io.pulses && st.mismatch == 0x10040);
    assert(st.exit(io) && !st.armed);
  }
  {
    m::Session st;
    Io io;
    io.highMask = ~0u;
    assert(!st.enter(io, data) && st.rejected == 0x80 && st.mismatch == 0xc08);
    assert(!io.pulses && st.exit(io));
  }
  {
    m::Session st;
    Io io;
    io.overrideBits = 0x40;
    assert(!st.enter(io, data) && !io.pulses && !io.loads && st.mismatch == 0x10004);
    assert(st.exit(io) && !st.armed);
  }
  {
    m::Session st;
    Io io;
    io.overrideBits = 0;
    io.corrupt = true;
    assert(!st.enter(io, data) && st.mismatch == 0x550 && !io.pulses);
    assert(st.exit(io) && !st.armed && !st.exits && !io.w[0x302c]);
    assert(!st.enter(io, data) && !io.pulses);
  }
  {
    m::Session st;
    Io io;
    io.stuckEntry = true;
    assert(!st.enter(io, data) && io.us == 25001 && io.pulses == 1);
    assert(st.exit(io) && !st.armed && !st.exits && !st.entries && st.errors == 1);
  }
  {
    m::Session st;
    Io io;
    // Captured sdem2c failure. The lack of a power-down bit alone must
    // not release the guard while the controller is still running.
    io.hungSequencer = true;
    assert(!st.enter(io, data) && st.pc == 0x1c && st.busy == 1 && st.mode == 2);
    assert(!st.exit(io) && st.armed && st.errors == 2 && !st.entries && !st.exits);
    assert(st.up == 0x6000000 && st.down == st.up && io.us == 50001);
    const unsigned writes = io.writes;
    assert(!st.enter(io, data) && io.writes == writes && io.pulses == 1);
  }
  {
    m::Session st;
    Io io;
    io.stuckExit = true;
    assert(st.enter(io, data) && !st.exit(io) && st.armed && !st.exits);
    assert(io.us == 25001 && io.pulses == 1 && io.d[m::kModes] == 7);
  }
  puts("muyu display RSC: preconditions, retained program, rollback and timeouts passed");
}
