// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace muyuadsp {
// One boot-lifetime client. All callbacks and send run on the GLINK worker.
// Registration and wake may run on other threads. No FIFO ownership crosses kexts.
struct AudioClient {
  void (*opened)();
  void (*state)(int up);
  void (*receive)(const uint8_t *, uint32_t);
  void (*tick)();
  uint64_t (*deadline)(uint64_t now, uint64_t current, uint64_t slept);
  void (*shutdown)(void (*service)());
};

// Registration can precede or follow the remote OPEN. Only the worker calls
// attach(), before polling the FIFO, so a late client gets exactly one UP.
class AudioBinding {
  const AudioClient *published = nullptr;
  const AudioClient *active = nullptr;

 public:
  bool publish(const AudioClient *client)
  {
    const AudioClient *expected = nullptr;
    return client && client->opened && client->state && client->receive && client->tick &&
           client->deadline && client->shutdown &&
           __atomic_compare_exchange_n(&published, &expected, client, false,
                                       __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }

  const AudioClient *attach(bool up)
  {
    if (active) return active;
    active = __atomic_load_n(&published, __ATOMIC_ACQUIRE);
    if (active) {
      active->opened();
      if (up) active->state(1);
    }
    return active;
  }
};

bool registerAudio(const AudioClient *);
void wakeAudio();
bool audioStopping();
bool audioStarted();
int sendAudio(const void *, uint32_t);
bool audioUp();
bool pmicUp();
bool linkBroken();
uint32_t slaveBits();
}  // namespace muyuadsp
