// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "MuyuGpuSuspend.h"

namespace muyu_gpu_suspend {

// Run under the existing IOPM mutex. A request may have taken effect even
// when its acknowledgment times out. Both ordinary resume and abort must
// finish the corresponding wake before cold-start can rewrite the sequencer.
struct RsccTransition {
    using Delay = void (*)(void *, uint32_t);
    static constexpr uint32_t kTimeoutUs = 100000;
    static constexpr uint32_t kPollUs = 50;
    bool pending = false;
    uint32_t sleeps = 0, wakes = 0, failures = 0;
    uint32_t general9 = 0, status = 0, ack = 0, busy = 0, idle = 0;

    bool sleep(const Ops &ops, void *ctx, Delay delay) {
        if (pending || !usable(ops, delay)) return fail();
        const uint32_t req = gmuRegByte(kGmuRegRscRequest);
        uint32_t prior = 0;
        if (!read(ops, ctx, WinGmu, req, prior) || prior != 0 ||
            !poll(ops, ctx, delay, WinGmu, gmuRegByte(kGmuRegIdleCheck), 1u << 30, 0, idle) ||
            !poll(ops, ctx, delay, WinRscc, kRsccRegSeqBusyDrv0 * 4u, ~0u, 0, busy) ||
            !read(ops, ctx, WinRscc, kRsccRegStatus0Drv0 * 4u, status) ||
            (status & kRsccStatusSleepBit)) return fail();

        if (!write(ops, ctx, gmuRegByte(kGmuRegCm3SysReset), 1) ||
            !read(ops, ctx, WinGmu, gmuRegByte(kGmuRegGeneral9), general9)) return fail();
        pending = true;
        const bool reached = write(ops, ctx, req, 1) &&
            poll(ops, ctx, delay, WinRscc, kRsccRegStatus0Drv0 * 4u,
                 kRsccStatusSleepBit, kRsccStatusSleepBit, status);
        if (!write(ops, ctx, req, 0) || !reached) return fail();
        ++sleeps;
        return true;
    }

    bool wake(const Ops &ops, void *ctx, Delay delay) {
        if (!pending) return true;
        if (!usable(ops, delay)) return fail();
        const uint32_t req = gmuRegByte(kGmuRegRscRequest);
        const uint32_t ackOff = gmuRegByte(kGmuRegRscAck);
        uint32_t prior = 0;
        // Do not accept a stale ACK or overlap an in-flight sequence.
        if (!read(ops, ctx, WinGmu, req, prior) || prior ||
            !read(ops, ctx, WinGmu, ackOff, ack) || (ack & 2u)) return fail();
        const bool reached = write(ops, ctx, req, 2) &&
            poll(ops, ctx, delay, WinGmu, ackOff, 2, 2, ack) &&
            poll(ops, ctx, delay, WinRscc, kRsccRegSeqBusyDrv0 * 4u, ~0u, 0, busy);
        if (!write(ops, ctx, req, 0) || !reached) return fail();
        pending = false;
        ++wakes;
        return true;
    }

 private:
    bool fail() { ++failures; return false; }
    static bool usable(const Ops &ops, Delay delay) {
        return ops.readReg && ops.writeReg && ops.barrier && ops.nowUs && delay;
    }
    static bool read(const Ops &ops, void *ctx, RegWin win, uint32_t off, uint32_t &out) {
        return ops.readReg(ctx, win, off, &out) == 0 && out != ~0u;
    }
    static bool write(const Ops &ops, void *ctx, uint32_t off, uint32_t value) {
        const bool ok = ops.writeReg(ctx, WinGmu, off, value) == 0;
        ops.barrier(ctx);
        return ok;
    }
    static bool poll(const Ops &ops, void *ctx, Delay delay, RegWin win, uint32_t off,
                     uint32_t mask, uint32_t expected, uint32_t &last) {
        const uint64_t start = ops.nowUs(ctx);
        for (uint32_t i = 0; ; ++i) {
            if (!read(ops, ctx, win, off, last)) return false;
            if ((last & mask) == expected) return true;
            if (i >= kTimeoutUs / kPollUs || ops.nowUs(ctx) - start >= kTimeoutUs) return false;
            delay(ctx, kPollUs);
        }
    }
};

}  // namespace muyu_gpu_suspend
