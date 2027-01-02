// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Private kernel boundary, not a user ABI. The descriptor and WC view name the
// same V4 arena ledger entry; neither the CPU pointer nor the IOVA is a PA.
#pragma once
#include <stdint.h>
class IOMemoryDescriptor;
namespace pianovideo { namespace stream { struct DecoderLease; } }
namespace pianovideo { namespace codec { struct Config; } namespace native {
struct Layout {
  uint32_t width = 320, height = 240, cropX = 0, cropY = 0, stride = 384, scanlines = 256;
  uint32_t yOffset = 0, uvOffset = 98304, bytes = 147456;
  uint32_t format = 0x34323076, bitdepth = 8; // 420v/420f/x420/xf20
  uint32_t colorInfo = 0; // HFI_PROP_SIGNAL_COLOR_INFO (0x03000155) from decoder PSC
  uint32_t codedWidth = 0, codedHeight = 0; // post-PSC coded dimensions for Dpba padding refresh
};
struct Frame {
  IOMemoryDescriptor *memory = nullptr; // retained until frameRelease
  const volatile uint8_t *cpu = nullptr; // borrowed WC mapping, valid until release
  uint32_t length = 0, iova = 0;
  uint64_t token = 0;
  uint32_t index = ~0u;
  int32_t zcSlot = -1;
  bool noOutput = false; // explicit HFI_PROP_NO_OUTPUT (0x0300016a) or hidden VP9/AV1 completion
  Layout layout;
};
struct EncConfig {
  uint32_t codec = 1; // 1 = Avc, 3 = Hevc
  uint32_t width = 1280, height = 720, bitrate = 4000000, fps = 30, gop = 60;
  bool realTime = true;
  bool tenBit = false; // HEVC Main10 (x420 / P010)
  bool lowLatencyRc = false; // erhai 28042d8d: EnableLowLatencyRateControl (RC_OFF + explicit QP/LTR)
  uint32_t ltrCount = 0;
  uint32_t layers = 0;
};
struct EncPacket {
  const uint8_t *bytes = nullptr;
  uint32_t size = 0;
  uint32_t index = ~0u;
  uint64_t token = 0;
  bool isKey = false;
};
} }
extern "C" {
bool piano_video_native_ready(void);
int32_t piano_video_native_quarantine_reason(void);
bool piano_video_native_dma_coherent(void);
bool piano_video_native_zc_enabled(void);
bool piano_video_native_enc_enabled(void);
bool piano_video_native_enc10_enabled(void);
bool piano_video_native_vp9_enabled(void);
bool piano_video_native_av1_enabled(void);
bool piano_video_native_hevc10_enabled(void);
bool piano_video_native_av1_10bit_enabled(void);
unsigned piano_video_native_active_sessions(void);
uint64_t piano_video_native_active_pixels(void);
uint64_t piano_video_native_active_wired_bytes(void);
bool piano_video_native_zc_slot_busy(uint32_t session, uint32_t slot);
unsigned piano_video_native_zc_queued_count(uint32_t session);
uint32_t piano_video_native_direct_mode(void);
uint64_t piano_video_native_irq_gen(void);
bool piano_video_native_irq_active(void);
uint32_t piano_video_native_opp_mhz(void);
bool piano_video_native_irq_wait(uint64_t seenGen, uint32_t timeoutMs);
void piano_video_native_irq_kick(void);
bool piano_video_native_last_ebd(uint32_t session, uint64_t *token, uint64_t *us);
// Reserve a multi-session decoder slot (shared V3 core) or return -12910 when over budget.
int piano_video_native_open(uint32_t *session);
int piano_video_native_open_budget(uint32_t *session, const pianovideo::codec::Config *format, bool directOutput);
bool piano_video_native_mark_idle(uint32_t session, bool idleDrained, pianovideo::stream::DecoderLease *owner);
// Prepare V3 firmware and SMMU bank for a decode format before submitting frames or mapping ZC surfaces.
int piano_video_native_prepare(uint32_t session, const pianovideo::codec::Config *format);
int piano_video_native_zc_map(uint32_t session, uint32_t slot, IOMemoryDescriptor *mem, uint64_t byteOffset, uint32_t bytes);
int piano_video_native_zc_unmap(uint32_t session, uint32_t slot);
int piano_video_native_zc_queue(uint32_t session, uint32_t slot, uint32_t bytes);
int piano_video_native_zc_fallback(uint32_t session);
// Worker-only. First submit prepares V3 once (if not yet prepared) and starts the persistent session;
// subsequent submissions return 1 for input back-pressure, without mutation.
int piano_video_native_submit(uint32_t session, const uint8_t *bytes, uint32_t size, uint64_t token,
                              const pianovideo::codec::Config *format);
int piano_video_native_submit_ex(uint32_t session, const uint8_t *bytes, uint32_t size, uint64_t token,
                                 const pianovideo::codec::Config *format, bool shown);
bool piano_video_native_layout(uint32_t session, pianovideo::native::Layout *layout);
// Pump HFI even while the guest owes Dbuf/Demt. A budget eviction is
// reported separately from 0=picture, 1=none and actual native failures.
int piano_video_native_poll(uint32_t session, pianovideo::native::Frame *frame,
                            const pianovideo::stream::DecoderLease *owner, bool *retired);
int piano_video_native_frame_release(uint32_t session, pianovideo::native::Frame *frame);
void piano_video_native_cancel(uint32_t session, pianovideo::stream::DecoderLease *owner);
int piano_video_native_drain(uint32_t session);
// 1=ACK+LAST and inputs returned, 0=pending, negative=error. Explicit no-output
// tokens are returned individually only after the ACK/LAST fence.
int piano_video_native_drain_status(uint32_t session, uint64_t *noOutputToken);
// Always attempts STOP/CLOSE and PAS/routes/TLB teardown. On unconfirmed quiesce
// all DMA and dependencies remain retained and subsequent opens are refused.
int piano_video_native_close(uint32_t session, pianovideo::stream::DecoderLease *owner);
// Joined worker only. True transfers the session to quarantine, including
// the case where recovery completes before this function returns.
bool piano_video_native_defer_joined(pianovideo::stream::DecoderLease *owner, void *session, void (*dispose)(void *));

// Hardware video encode API (shares exclusive VPU core reservation with decoder).
int piano_video_native_enc_open(uint32_t *session);
int piano_video_native_enc_submit(uint32_t session, const uint8_t *yPlane, uint32_t yStride,
                                  const uint8_t *uvPlane, uint32_t uvStride,
                                  uint32_t width, uint32_t height, uint64_t token,
                                  const pianovideo::native::EncConfig *cfg, bool forceKey);
int piano_video_native_enc_poll(uint32_t session, pianovideo::native::EncPacket *pkt);
int piano_video_native_enc_release(uint32_t session, uint32_t index);
int piano_video_native_enc_drain(uint32_t session);
int piano_video_native_enc_drain_status(uint32_t session);
int piano_video_native_enc_close(uint32_t session);
}
