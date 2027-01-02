// SPDX-License-Identifier: BSD-2-Clause-Patent
// Capture happens before finger filtering. No capture byte authorizes HID dispatch.
#pragma once

#include "MuyuPenCore.h"
extern "C" {
#include "NvtProtocol.h"
}

namespace muyutouch::stylus {

enum class PenMode { off, diagnostic, input };

// The decoder flag alone must never start a pen service or enable scanning.
constexpr PenMode bootMode(uint32_t pen, uint32_t decode) {
    if (pen != 1u) return PenMode::off;
    return decode == 1u ? PenMode::input : PenMode::diagnostic;
}

// Decoding must not implicitly arm diagnostic samples. Without a live
// session, input mode should retain the normal short finger transaction.
constexpr unsigned bootCaptureFrames(PenMode mode) {
    return mode == PenMode::diagnostic ? MUYU_PEN_CAPTURE_MAX_FRAMES : 0u;
}

constexpr size_t frameBytes(bool longAvailable, bool capture, bool liveSession) {
    return longAvailable && (capture || liveSession) ? NVT_THP_PEN_FRAME_LEN : NVT_THP_FRAME_LEN;
}

constexpr unsigned kControls = 0x100u; // explicit, privileged opt-in to include ordinary frames
constexpr size_t kRecordHeader = 48;
constexpr size_t kArchiveBytes = MUYU_PEN_CAPTURE_MAX_FRAMES * (kRecordHeader + NVT_THP_PEEK_LEN + NVT_READ_MAX);
static_assert(MUYU_PEN_CAPTURE_EVENT_BYTES + 1 <= NVT_THP_HEADER_LEN);
static_assert(NVT_THP_MATRIX_OFFSET == NVT_THP_HEADER_LEN + NVT_THP_PEEK_LEN);

struct Firmware {
    uint16_t pid;
    uint8_t version;
    uint8_t type;
};

// All state transitions are serialized by penCaptureLock. Ticket spans the
// unlocked user copy/allocation interval, never the lifetime of a kernel lock.
struct CaptureGate {
    uint64_t generation = 1;
    bool closed = false;
    bool ready = false;

    void interrupt(bool resetting) {
        ++generation;
        if (resetting) ready = false;
    }
    void controllerReady() { ++generation; ready = true; }
    bool lid(bool next) {
        if (next == closed) return false;
        ++generation;
        closed = next;
        return true;
    }
    bool mayArm(uint64_t ticket, bool displayOff, bool wakePending) const {
        return ready && !closed && !displayOff && !wakePending && ticket == generation;
    }
    bool mayChange(uint64_t ticket, bool arm, bool displayOff, bool wakePending) const {
        return arm ? mayArm(ticket,displayOff,wakePending) : ticket == generation;
    }
};

inline bool validArm(unsigned request)
{
    const unsigned frames = request & ~kControls;
    return !request || (frames > 0 && frames <= MUYU_PEN_CAPTURE_MAX_FRAMES);
}

// Only the inner 0x1d has an O81 pen decoder. Keep the historical candidate
// tags solely for diagnostics, never to choose a bus transfer length.
inline bool penCandidate(unsigned outer, unsigned inner)
{
    return nvt_data_type_is_aux(inner) || inner == 17u || outer == 17u || outer == 29u;
}

enum class Observation { invalid, changed, candidate, control };

inline Observation classify(const uint8_t *frame, size_t size, const uint8_t *peek, size_t peekBytes,
                            size_t expectedBytes = NVT_THP_FRAME_LEN)
{
    if (!frame || size != expectedBytes || size <= NVT_THP_MATRIX_OFFSET || size > NVT_READ_MAX || frame[0] ||
        !nvt_frame_header_valid(frame)) return Observation::invalid;
    if (peek || peekBytes) {
        if (!peek || peekBytes != NVT_THP_PEEK_LEN || !nvt_peek_valid(peek)) return Observation::invalid;
        if (memcmp(peek, frame + NVT_THP_HEADER_LEN, NVT_THP_PEEK_LEN)) return Observation::changed;
    }
    return penCandidate(nvt_frame_type(frame), nvt_frame_data_type(frame))
        ? Observation::candidate : Observation::control;
}

// MPN2 records are self-delimiting and little endian. The checksum detects
// accidental changes to exported data. It is NOT an inferred panel checksum.
// The controller marker is preserved verbatim, never used as a DMA bound.
inline uint32_t recordSum(const uint8_t *p, size_t n)
{
    uint32_t sum = 2166136261u;
    for (size_t i = 0; i < n; ++i) sum = (sum ^ p[i]) * 16777619u;
    return sum;
}

inline void storeWord(uint8_t *p, uint64_t word, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i) p[i] = uint8_t(word >> (8u * i));
}

inline uint64_t loadWord(const uint8_t *p, unsigned bytes)
{
    uint64_t word = 0;
    for (unsigned i = 0; i < bytes; ++i) word |= uint64_t(p[i]) << (8u * i);
    return word;
}

struct Archive {
    uint64_t armedNs;
    uint32_t epoch;
    uint32_t previous;
    size_t used;
    uint8_t bytes[kArchiveBytes];
};

// The arm time and epoch identify one capture on this boot. Chain
// records to detect accidental splices, not to authenticate the sender.
inline void startArchive(Archive &archive, uint64_t armedNs, uint32_t epoch)
{
    archive.used = 0;
    archive.armedNs = armedNs;
    archive.epoch = epoch;
    archive.previous = 0;
}

inline void interruptCapture(MuyuPenSpiCapture &capture, Archive *archive)
{
    if (!capture.armed) return; // leave an already complete archive readable
    if (archive) startArchive(*archive, 0, 0);
    muyu_pen_capture_reset(&capture);
    ++capture.invalid;
}

inline bool observe(MuyuPenSpiCapture &capture, Archive *archive, Firmware fw, uint64_t ns,
                    const uint8_t *frame, size_t size, const uint8_t *peek, size_t peekBytes,
                    size_t expectedBytes = NVT_THP_FRAME_LEN)
{
    if (!muyu_pen_capture_wants_frame(&capture)) return false;
    const auto kind = classify(frame, size, peek, peekBytes, expectedBytes);
    if (kind == Observation::invalid || !ns) { ++capture.invalid; return false; }
    if (kind == Observation::changed) { ++capture.changed; return false; }
    if (kind == Observation::control && !capture.include_controls) return false;
    const size_t bytes = kRecordHeader + peekBytes + size;
    if (archive && (!archive->armedNs || !archive->epoch || ns < archive->armedNs ||
                    !fw.pid || fw.pid == UINT16_MAX || archive->used > kArchiveBytes - bytes)) {
        interruptCapture(capture, archive);
        return false;
    }
    if (capture.count) {
        const auto &prev = capture.frames[capture.count - 1];
        if (prev.fw_pid != fw.pid || prev.fw_ver != fw.version || prev.fw_type != fw.type ||
            prev.timestamp_ns >= ns) {
            interruptCapture(capture, archive);
            return false;
        }
        if (prev.frame_counter == nvt_frame_counter(frame)) {
            ++capture.invalid;
            return false;
        }
    }
    const unsigned counter = nvt_frame_counter(frame);
    const unsigned type = nvt_frame_type(frame), data = nvt_frame_data_type(frame);
    if (!muyu_pen_capture_append(&capture, uint16_t(counter), uint8_t(type), uint8_t(data),
                                frame + NVT_THP_MATRIX_OFFSET - MUYU_PEN_CAPTURE_HDR_BYTES,
                                MUYU_PEN_CAPTURE_HDR_BYTES, frame + NVT_THP_MATRIX_OFFSET,
                                size - NVT_THP_MATRIX_OFFSET, 1)) return false;
    auto &slot = capture.frames[capture.count - 1];
    memcpy(slot.event, frame + 1, sizeof slot.event);
    slot.event_len = sizeof slot.event;
    slot.fw_pid = fw.pid;
    slot.fw_ver = fw.version;
    slot.fw_type = fw.type;
    slot.timestamp_ns = ns;
    if (archive) {
        uint8_t *p = archive->bytes + archive->used;
        memcpy(p, "MPN2", 4);
        storeWord(p + 8, ns, 8);
        storeWord(p + 16, size, 4);
        storeWord(p + 20, fw.pid, 2);
        p[22] = fw.version;
        p[23] = fw.type;
        p[24] = capture.count;
        p[25] = capture.limit;
        p[26] = uint8_t(peekBytes);
        p[27] = capture.include_controls;
        storeWord(p + 28, counter, 2);
        p[30] = uint8_t(type);
        p[31] = uint8_t(data);
        storeWord(p + 32, archive->armedNs, 8);
        storeWord(p + 40, archive->epoch, 4);
        storeWord(p + 44, archive->previous, 4);
        if (peek) memcpy(p + kRecordHeader, peek, peekBytes);
        memcpy(p + kRecordHeader + peekBytes, frame, size);
        archive->previous = recordSum(p + 8, bytes - 8);
        storeWord(p + 4, archive->previous, 4);
        archive->used += bytes;
    }
    return true;
}

// Userspace replay accepts only complete captures. The caller supplies physically
// available bytes; no unchecked declared length is ever used to fetch data.
inline bool replay(const uint8_t *p, size_t available, MuyuPenSpiCapture &result,
                   size_t expectedBytes = 0)
{
    muyu_pen_capture_reset(&result);
    MuyuPenSpiCapture out{}; // publish only after checking the entire window
    if (!p || available < kRecordHeader || available > kArchiveBytes ||
        !p[25] || p[25] > MUYU_PEN_CAPTURE_MAX_FRAMES || p[27] > 1) return false;
    if (!expectedBytes) {
        expectedBytes = size_t(loadWord(p + 16, 4));
        if (expectedBytes != NVT_THP_FRAME_LEN && expectedBytes != NVT_THP_PEN_FRAME_LEN) return false;
    }
    muyu_pen_capture_arm(&out, p[25]);
    out.include_controls = p[27];
    const uint64_t armedNs = loadWord(p + 32, 8);
    const uint32_t epoch = uint32_t(loadWord(p + 40, 4));
    const uint64_t pid = loadWord(p + 20, 2);
    if (!armedNs || !epoch || !pid || pid == UINT16_MAX) return false;
    uint32_t previous = 0;
    uint64_t last = armedNs - 1;
    while (available) {
        if (available < kRecordHeader || memcmp(p, "MPN2", 4) || p[24] != out.count + 1 ||
            p[25] != out.limit || p[27] != out.include_controls ||
            loadWord(p + 32, 8) != armedNs || loadWord(p + 40, 4) != epoch ||
            loadWord(p + 44, 4) != previous) return false;
        const uint64_t ns = loadWord(p + 8, 8);
        const size_t size = size_t(loadWord(p + 16, 4)), peekBytes = p[26];
        if (ns <= last || size != expectedBytes || size <= NVT_THP_MATRIX_OFFSET || size > NVT_READ_MAX ||
            (peekBytes && peekBytes != NVT_THP_PEEK_LEN)) return false;
        const size_t n = kRecordHeader + peekBytes + size;
        if (n > available || recordSum(p + 8, n - 8) != loadWord(p + 4, 4)) return false;
        const uint8_t *frame = p + kRecordHeader + peekBytes;
        const Firmware fw{uint16_t(loadWord(p + 20, 2)), p[22], p[23]};
        if (loadWord(p + 28, 2) != nvt_frame_counter(frame) || p[30] != nvt_frame_type(frame) ||
            p[31] != nvt_frame_data_type(frame) ||
            !observe(out, nullptr, fw, ns, frame, size, peekBytes ? p + kRecordHeader : nullptr, peekBytes, expectedBytes))
            return false;
        previous = uint32_t(loadWord(p + 4, 4));
        available -= n;
        p += n;
        last = ns;
    }
    if (out.count != out.limit) return false;
    result = out;
    return true;
}

} // namespace muyutouch::stylus
