// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../WifiTransferWindow.h"
#include <cassert>
#include <cstdio>
#include <string>

namespace {
struct Mock {
  pianowifi::TransferWindow state;
  uint64_t visible = 0;
  bool allowStart = true, allowOpen = true, allowClose = true, allowPublish = true;
  bool started = false, capacity = false;
  std::string calls;

  void step(bool want, const char *expected)
  {
    calls.clear();
    state.reconcile(want, [&](bool on) {
      assert(!visible);
      calls += on ? '+' : '-';
      if (on ? !allowOpen : !allowClose) return false;
      capacity = on;
      return true;
    }, [&] {
      calls += 'S';
      assert(capacity && !started && !visible);
      return started = allowStart;
    }, [&] {
      assert(!visible);
      calls += 'F';
      started = false;
    }, [&] {
      calls += 'C';
      visible = 0;
    }, [&](uint64_t epoch) {
      assert(started && state.running && !visible && epoch);
      calls += 'P';
      if (allowPublish) visible = epoch;
    });
    assert(calls == expected);
    assert(started == state.running && (!visible || visible == state.epoch));
    assert(!visible || (started && capacity));
  }
};
}

int main()
{
  Mock m;
  m.step(false, "");
  m.allowOpen = false;
  m.step(true, "C+-F");
  assert(!m.state.epoch && !m.capacity);
  m.allowOpen = true;
  m.allowStart = false;
  m.step(true, "C+S-F");
  assert(!m.state.epoch && !m.capacity);
  m.allowStart = true;
  m.step(true, "C+SP");
  assert(m.visible == 1);
  m.step(true, "");
  m.allowClose = false;
  m.step(false, "C-F");
  assert(m.state.pendingCapacityReset && !m.visible && !m.started);
  m.step(true, "C-F");
  assert(m.state.pendingCapacityReset && !m.started);
  m.allowClose = true;
  m.step(true, "C-F+SP");
  assert(!m.state.pendingCapacityReset && m.visible == 2);
  m.step(false, "C-F");
  m.allowPublish = false;
  m.step(true, "C+SP");
  assert(!m.visible && m.state.epoch == 3 && m.started);
  m.allowPublish = true;
  for (unsigned i = 0; i < 1000; ++i) {
    m.step(false, "C-F");
    m.step(false, "");
    m.step(true, "C+SP");
    m.step(true, "");
    assert(m.visible == i + 4);
  }
  m.step(false, "C-F");
  m.state.epoch = UINT64_MAX - 1;
  m.step(true, "C+SP");
  assert(m.visible == UINT64_MAX);
  m.step(false, "C-F");
  m.step(true, "C+S");
  assert(!m.visible && m.started && m.state.epoch == UINT64_MAX);
  m.step(false, "C-F");
  std::puts("Wi-Fi work loop: capacity, start, rollback, retry, publication, 1000 restarts and saturation passed");
}
