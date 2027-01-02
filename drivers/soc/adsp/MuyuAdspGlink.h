// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <Sm8750AdspContract.h>

class IOService;

namespace muyuadsp {

enum MuyuAdspStage : int32_t {
  MuyuAdspIdle = 0,
  MuyuAdspMapped = 1,
  MuyuAdspSurveyed = 2,
  MuyuAdspFirmware = 3,
  MuyuAdspSmp2p = 4,
  MuyuAdspDoorbells = 5,
  MuyuAdspLoadState = 6,
  MuyuAdspRails = 7,
  MuyuAdspDtbMeta = 8,
  MuyuAdspDtbInit = 9,
  MuyuAdspDtbSetup = 10,
  MuyuAdspDtbLoad = 11,
  MuyuAdspDtbAuth = 12,
  MuyuAdspMeta = 13,
  MuyuAdspInit = 14,
  MuyuAdspSetup = 15,
  MuyuAdspLoad = 16,
  MuyuAdspAuth = 17,
  MuyuAdspReady = 18,
  MuyuAdspGlink = 19,
  MuyuAdspChannelUp = 20,
};

struct MuyuAdspConfig {
  uint32_t stopStep = 0;
  uint32_t qmp = 1;
  uint32_t rpmh = 1;
  uint32_t mapMode = 0;   // 0 write-combined, 1 Device-nGnRE, 2 Device-nGnRnE
  uint32_t trace = 0;
  char fwDir[80] = {};
};

struct MuyuAdspSurvey {
  int32_t mapped = 0;      // 0 ok, else 1..5 (SMEM, Mutex, IPCC, AOSS, RSC)
  int32_t partition = 0;
  int32_t slave = -1;
  uint32_t items = 0;
  uint32_t aoss = 0;
  uint32_t rscId = 0;
  char crash[80] = {};
};

struct MuyuAdspStatus {
  int32_t stage = MuyuAdspIdle;   // negative = failed step
  int32_t error = 0;
  int32_t slave = -1;
  uint32_t doorbells = 0;
  uint32_t readyMs = 0;
  uint32_t adspKib = 0;
  uint32_t fatalReports = 0;
  uint32_t glinkIn = 0;
  uint32_t glinkOut = 0;
  uint32_t versionAgreed = 0;
  uint32_t broken = 0;
  uint32_t unknownOpens = 0;
  uint32_t irqAttached = 0;
  int64_t scmX0 = 0;
  uint64_t scmX1 = 0;
  char text[96] = {};
  char crash[80] = {};
};

struct MuyuAdspSensorsStatus {
  int32_t enabled = 0;            // 1 iff muyu-sensors=1
  int32_t paused = 0;             // 1 while s2idle power-paused
  int32_t qrtrStage = 0;          // 0 off, 1 registered, 2 link up, 3 hello rx, <0 err
  int32_t qrtrStats[16] = {};     // mirrors UniXNU-sheng native_qrtr_stats layout
  char qrtrText[96] = {};         // announced remote services ("svc:inst ...")
  uint32_t servlocAnswered = 0;
  int32_t fastrpcStats[16] = {};  // [0]=st [1]=err [2]=bank [3]=att [4]=calls [5]=opens [6]=miss [7]=reads [8]=KiB [9]=heap [10]=ch_up [11]=frame [12]=inits [13]=rel [14]=pack [15]=on
  uint16_t fastrpcSidA = 0x1005u;
  uint16_t fastrpcSidB = 0x1045u;
  uint32_t fastrpcPdType = 2u;
  char fastrpcNote[80] = {};
  char fastrpcPack[128] = {};
  char fastrpcLastLine[160] = {};
  char fastrpcLog[1024] = {};
};

struct VrmBatch {
  uint32_t addrs[3] = {};
  uint32_t vals[3] = {};
  unsigned count = 0;
};

// Symmetric RPMh VRM batch encoders (offsets: +0 voltage mV, +4 enable, +8 mode).
inline bool vrmEncodeEnable(uint32_t baseAddr, uint32_t millivolts, VrmBatch *out)
{
  if (!baseAddr || !out) return false;
  *out = VrmBatch{};
  if (millivolts > 0) {
    out->addrs[0] = baseAddr;
    out->vals[0] = millivolts;
    out->addrs[1] = baseAddr + 8u;
    out->vals[1] = 7u;
    out->addrs[2] = baseAddr + 4u;
    out->vals[2] = 1u;
    out->count = 3u;
  } else {
    out->addrs[0] = baseAddr + 8u;
    out->vals[0] = 7u;
    out->addrs[1] = baseAddr + 4u;
    out->vals[1] = 1u;
    out->count = 2u;
  }
  return true;
}

inline bool vrmEncodeDisable(uint32_t baseAddr, VrmBatch *out)
{
  if (!baseAddr || !out) return false;
  *out = VrmBatch{};
  // Disable before clearing mode so the regulator never switches mode while enabled.
  out->addrs[0] = baseAddr + 4u;
  out->vals[0] = 0u;
  out->addrs[1] = baseAddr + 8u;
  out->vals[1] = 0u;
  out->count = 2u;
  return true;
}

// Validate and NUL-terminate an AOSS QMP payload (max QCOM_QMP_MESSAGE - 1 = 99 bytes).
// Accepts len == 0 (C-string), len == strlen(msg), or len == strlen(msg) + 1 (trailing NUL).
// Returns copied byte count (> 0) on success, -3 if too long, or -22 on invalid input.
inline int qmpCopyMessage(const char *msg, uint32_t len, char *out, size_t cap)
{
  constexpr uint32_t kQmpMaxPayload = 0x64u;  // QCOM_QMP_MESSAGE
  if (!msg || !out || cap < kQmpMaxPayload) return -22;
  uint32_t n = 0u;
  if (len == 0u) {
    while (n < kQmpMaxPayload && msg[n] != '\0') ++n;
    if (n == 0u) return -22;
    if (n >= kQmpMaxPayload) return -3;
  } else {
    if (len > kQmpMaxPayload) return -3;
    n = len;
    if (msg[n - 1u] == '\0') --n;
    if (n == 0u) return -22;
    if (n >= kQmpMaxPayload) return -3;
    for (uint32_t i = 0u; i < n; ++i) {
      if (msg[i] == '\0') return -22;
    }
  }
  for (uint32_t i = 0u; i < n; ++i) out[i] = msg[i];
  out[n] = '\0';
  return static_cast<int>(n);
}

const char *muyu_adsp_stage_name(int stage);
int muyu_adsp_survey(MuyuAdspSurvey *out);
// Source compatibility for the Stage 2 power client. USB no longer owns audio.
inline void muyu_adsp_bind_audio_owner(IOService *) {}
bool adspClientRequested();
void muyu_adsp_start();
void muyu_adsp_request_stop(void);
void muyu_adsp_snapshot(MuyuAdspStatus *st);

}  // namespace muyuadsp

extern "C" int muyu_adsp_vrm_enable(const char *resource, uint32_t millivolts);
extern "C" int muyu_adsp_vrm_disable(const char *resource);

// Lock-free, IRQ-safe shared IPCC SPI 229 (INTID 261) client demux table.
// Allows co-resident subsystems sharing qcom,ipcc@406000 (e.g., CDSP client 6,
// signals 0=GLINK & 2=SMP2P) to receive doorbells without being masked by ADSP's
// primary IRQ handler, while keeping ADSP (client 3) and AOP (client 0) untouched.
typedef void (*MuyuAdspIpccClientFn)(void *context, uint32_t client, uint32_t signal);

namespace muyuadsp {

constexpr uint32_t kIpccClientAop = 0u;
constexpr uint32_t kIpccClientLpass = 3u;
constexpr uint32_t kIpccClientCdsp = 6u;
constexpr uint32_t kIpccDemuxMaxSlots = 8u;

struct IpccDemuxSlot {
  volatile uint32_t state = 0u;   // 0=empty, 1=registering, 2=active, 3=removing
  volatile uint32_t active = 0u;  // in-flight IRQ/poll callback count
  uint32_t client = 0u;
  uint32_t signalMask = 0u;
  MuyuAdspIpccClientFn fn = nullptr;
  void *ctx = nullptr;
};

struct IpccDemuxTable {
  volatile uint32_t mutLock = 0u;
  IpccDemuxSlot slots[kIpccDemuxMaxSlots];

  static inline uint32_t makeId(uint32_t client, uint32_t signal)
  {
    return (client << 16) | (signal & 0xffffu);
  }

  static inline bool clientReserved(uint32_t client)
  {
    return client == kIpccClientAop || client == kIpccClientLpass;
  }

  int registerClient(uint32_t client, uint32_t signalMask, MuyuAdspIpccClientFn fn, void *ctx)
  {
    if (!fn || !signalMask || client > 0xffffu || clientReserved(client)) return -22;
    if (__atomic_exchange_n(&mutLock, 1u, __ATOMIC_ACQUIRE) != 0u) return -16;
    int freeIdx = -1;
    int rc = 0;
    for (uint32_t i = 0u; i < kIpccDemuxMaxSlots; ++i) {
      const uint32_t st = __atomic_load_n(&slots[i].state, __ATOMIC_ACQUIRE);
      if (st == 0u) {
        if (freeIdx < 0) freeIdx = static_cast<int>(i);
        continue;
      }
      if (slots[i].client == client && (slots[i].signalMask & signalMask) != 0u) {
        rc = -17;  // overlapping client+signal registration
        break;
      }
    }
    if (rc == 0) {
      if (freeIdx < 0) {
        rc = -12;
      } else {
        IpccDemuxSlot &s = slots[freeIdx];
        __atomic_store_n(&s.state, 1u, __ATOMIC_RELAXED);
        s.client = client;
        s.signalMask = signalMask;
        s.fn = fn;
        s.ctx = ctx;
        __atomic_store_n(&s.active, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&s.state, 2u, __ATOMIC_RELEASE);
      }
    }
    __atomic_store_n(&mutLock, 0u, __ATOMIC_RELEASE);
    return rc;
  }

  int beginUnregister(uint32_t client, uint32_t signalMask, int *slotOut)
  {
    if (!signalMask || client > 0xffffu || clientReserved(client) || !slotOut) return -22;
    if (__atomic_exchange_n(&mutLock, 1u, __ATOMIC_ACQUIRE) != 0u) return -16;
    int found = -1;
    for (uint32_t i = 0u; i < kIpccDemuxMaxSlots; ++i) {
      if (__atomic_load_n(&slots[i].state, __ATOMIC_ACQUIRE) == 2u &&
          slots[i].client == client && slots[i].signalMask == signalMask) {
        __atomic_store_n(&slots[i].state, 3u, __ATOMIC_SEQ_CST);
        found = static_cast<int>(i);
        break;
      }
    }
    __atomic_store_n(&mutLock, 0u, __ATOMIC_RELEASE);
    if (found < 0) return -2;
    *slotOut = found;
    return 0;
  }

  bool isDrained(int slot) const
  {
    if (slot < 0 || static_cast<uint32_t>(slot) >= kIpccDemuxMaxSlots) return true;
    return __atomic_load_n(&slots[slot].active, __ATOMIC_SEQ_CST) == 0u;
  }

  void finishUnregister(int slot)
  {
    if (slot < 0 || static_cast<uint32_t>(slot) >= kIpccDemuxMaxSlots) return;
    IpccDemuxSlot &s = slots[slot];
    s.client = 0u;
    s.signalMask = 0u;
    s.fn = nullptr;
    s.ctx = nullptr;
    __atomic_store_n(&s.state, 0u, __ATOMIC_RELEASE);
  }

  // Lock-free, IRQ-safe membership check (no locks, no allocations).
  bool hasHandler(uint32_t rawId) const
  {
    const uint32_t client = (rawId >> 16) & 0xffffu;
    const uint32_t sig = rawId & 0xffffu;
    if (sig >= 32u) return false;
    const uint32_t bit = 1u << sig;
    for (uint32_t i = 0u; i < kIpccDemuxMaxSlots; ++i) {
      if (__atomic_load_n(&slots[i].state, __ATOMIC_ACQUIRE) != 2u) continue;
      if (slots[i].client == client && (slots[i].signalMask & bit) != 0u) return true;
    }
    return false;
  }

  // Lock-free, IRQ-safe dispatch: returns true iff a registered client handled rawId.
  bool dispatch(uint32_t rawId)
  {
    const uint32_t client = (rawId >> 16) & 0xffffu;
    const uint32_t sig = rawId & 0xffffu;
    if (sig >= 32u) return false;
    const uint32_t bit = 1u << sig;
    for (uint32_t i = 0u; i < kIpccDemuxMaxSlots; ++i) {
      IpccDemuxSlot &s = slots[i];
      if (__atomic_load_n(&s.state, __ATOMIC_ACQUIRE) != 2u) continue;
      __atomic_add_fetch(&s.active, 1u, __ATOMIC_SEQ_CST);
      if (__atomic_load_n(&s.state, __ATOMIC_SEQ_CST) == 2u &&
          s.client == client && (s.signalMask & bit) != 0u && s.fn != nullptr) {
        s.fn(s.ctx, client, sig);
        __atomic_sub_fetch(&s.active, 1u, __ATOMIC_SEQ_CST);
        return true;
      }
      __atomic_sub_fetch(&s.active, 1u, __ATOMIC_SEQ_CST);
    }
    return false;
  }

  template <typename F>
  void forEachRegisteredSignal(F &&cb) const
  {
    for (uint32_t i = 0u; i < kIpccDemuxMaxSlots; ++i) {
      if (__atomic_load_n(&slots[i].state, __ATOMIC_ACQUIRE) != 2u) continue;
      const uint32_t client = slots[i].client;
      const uint32_t mask = slots[i].signalMask;
      for (uint32_t sig = 0u; sig < 32u; ++sig) {
        if (mask & (1u << sig)) cb(makeId(client, sig));
      }
    }
  }
};

}  // namespace muyuadsp

// Shared SPI 229 IPCC client demux C ABI (e.g., client=6 CDSP, signal_mask=(1u<<0)|(1u<<2)).
extern "C" int muyu_adsp_ipcc_register_client(uint32_t client, uint32_t signal_mask,
                                              MuyuAdspIpccClientFn handler, void *context);
extern "C" int muyu_adsp_ipcc_unregister_client(uint32_t client, uint32_t signal_mask);
extern "C" int muyu_adsp_ipcc_send(uint32_t client, uint32_t signal);

// Lock-safe shared AOSS QMP mailbox send (reuses MuyuAdspCore's initialized 0x0c300000 QMP
// channel, e.g. "{class: image, res: load_state, name: cdsp, val: on}").
// Returns 0 on AOP ack, -19 if ADSP QMP/doorbells not ready, -22/-3 on bad msg, -60 on timeout.
extern "C" int muyu_adsp_qmp_send(const char *msg, uint32_t len);

// Opt-in sensors transport ABI (muyu-sensors=1, default 0). Zero side effects when disabled.
typedef void (*MuyuAdspQrtrRxFn)(void *context, uint32_t port, uint32_t node, uint32_t from_port,
                                 const uint8_t *data, uint32_t length);
typedef void (*MuyuAdspQrtrSvcFn)(void *context, uint32_t service, uint32_t instance,
                                  uint32_t node, uint32_t port, int added);

extern "C" int muyu_adsp_sensors_enabled(void);
extern "C" int muyu_adsp_qrtr_register_port(uint32_t service, uint32_t instance, uint32_t port,
                                            MuyuAdspQrtrRxFn receive, void *context);
extern "C" int muyu_adsp_qrtr_unregister_port(uint32_t port);
extern "C" int muyu_adsp_qrtr_send_data(uint32_t from_port, uint32_t node, uint32_t port,
                                        const uint8_t *data, uint32_t length);
extern "C" int muyu_adsp_qrtr_find_remote(uint32_t service, uint32_t *node_out, uint32_t *port_out);
extern "C" void muyu_adsp_qrtr_set_service_hook(MuyuAdspQrtrSvcFn hook, void *context);
extern "C" void muyu_adsp_qrtr_set_data_hook(MuyuAdspQrtrRxFn hook, void *context);
extern "C" uint32_t muyu_adsp_qrtr_servloc_answered(void);
extern "C" void muyu_adsp_sensors_set_power_paused(int paused);
extern "C" void muyu_adsp_sensors_get_status(muyuadsp::MuyuAdspSensorsStatus *out);
