// SPDX-License-Identifier: BSD-2-Clause-Patent
// O81 CSOT / NT36532E THP input format. Offsets are relative to the
// controller's THP header, never to the Android shared-memory prefix.
// The optional SPI read offset byte and event region precede this header.
#pragma once

#include "PenObservation.h"

namespace muyutouch::stylus::o81 {

constexpr size_t kHeader = 64;
constexpr size_t kPenMeta = 36;
constexpr size_t kPlaneSamples = 480;
constexpr size_t kPlaneBytes = kPlaneSamples * 2;
constexpr size_t kPlaneStart = kHeader + kPenMeta;
constexpr size_t kReserved = 20;
constexpr size_t kQuarterStart = kPlaneStart + 4 * kPlaneBytes + kReserved;
constexpr size_t kQuarterBytes = 1200;
constexpr size_t kTail = kQuarterStart + kQuarterBytes;
constexpr size_t kPayload = kTail + 16;
constexpr size_t kWire = NVT_THP_HEADER_LEN + kPayload;
constexpr uint32_t kStylusWords = 0x509;
constexpr uint32_t kFingerWords = 0x4bf;
constexpr size_t kFingerPayload = 20 + 4 * kFingerWords;
static_assert(kPayload == 5176 && kWire == NVT_THP_PEN_FRAME_LEN && kWire <= NVT_READ_MAX);
static_assert(kQuarterStart == 3960 && kPayload == 20 + 4 * kStylusWords);
static_assert(kTail + NVT_THP_HEADER_LEN == NVT_THP_FRAME_LEN);
static_assert(kQuarterBytes * 4 == 2 * NVT_MATRIX_NODES);

inline bool knownFirmware(Firmware fw) {
    return fw.pid == MUYU_PEN_NVT_PID_LIVE && fw.version == MUYU_PEN_NVT_FW_VER_LIVE &&
           fw.type == MUYU_PEN_NVT_FW_TYPE_LIVE;
}

inline uint16_t u16(const uint8_t *p) { return uint16_t(p[0] | unsigned(p[1]) << 8); }
inline int32_t s16(const uint8_t *p) {
    const uint32_t v = u16(p);
    return int32_t(v) - ((v & 0x8000u) ? 65536 : 0);
}

enum class Result : uint8_t {
    pen, other, unsupportedFirmware, badLength, badHeader, changed, badChecksum, badShape, badQuarter
};
enum class Plane : uint8_t { tipX, tipY, ringX, ringY };

// A validated view borrows the SPI buffer. Never retain the view across
// reads. The first/third planes are 40 rows by 12 lanes. The other two
// have 8 lanes by 60 columns. The controller already reversed its scan rows.
struct Packet {
    const uint8_t *header = nullptr;
    uint16_t counter = 0, frameNumber = 0;
    uint16_t dropNumber = 0, penNumber = 0;
    uint16_t tipFrequency = 0, tipNoise = 0, ringFrequency = 0, ringNoise = 0;
    uint8_t quarter = 0, mode = 0, packedFrequency = 0;
    bool hover = false;
    bool sample(Plane plane, unsigned row, unsigned col, int32_t &value) const {
        const unsigned i = unsigned(plane);
        const unsigned rows = i & 1u ? 8u : 40u;
        const unsigned cols = i & 1u ? 60u : 12u;
        if (!header || i >= 4u || row >= rows || col >= cols) return false;
        value = s16(header + kPlaneStart + i * kPlaneBytes + 2u * (row * cols + col));
        return true;
    }
};

// Mirrors the on-wire additive integrity rule, distinct from the MPN2
// archive checksum. The word count excludes the first 20 header bytes.
// A short ordinary finger frame may also arrive in a padded transfer.
inline Result decodeHeader(Firmware fw, const uint8_t *h, size_t bytes, Packet &out,
                           const uint8_t *peek = nullptr, size_t peekBytes = 0) {
    out = {};
    if (!knownFirmware(fw)) return Result::unsupportedFirmware;
    if (!h || (bytes != kPayload && bytes != kFingerPayload)) return Result::badLength;
    if (h[0] == 0xff || !nvt_peek_valid(h)) return Result::badHeader;
    if (peek || peekBytes) {
        if (!peek || peekBytes != kHeader) return Result::badLength;
        if (memcmp(peek, h, kHeader)) return Result::changed;
    }
    const auto words = uint32_t(loadWord(h + 8, 4));
    if (words != kStylusWords && words != kFingerWords) return Result::badLength;
    const bool stylus = h[NVT_THP_DATA_TYPE] == NVT_DATA_TYPE_AUX;
    if (words > (bytes - 20u) / 4u || (stylus && words != kStylusWords)) return Result::badLength;
    uint32_t sum = u16(h + 4);
    for (unsigned i = 0; i < words * 2u; ++i) sum += u16(h + 20u + 2u*i);
    if (uint16_t(sum)) return Result::badChecksum;
    if (!stylus) return Result::other;
    const uint8_t *p = h + kHeader;
    if (p[7] != 12 || p[8] != 40 || p[9] != 60 || p[10] != 8)
        return Result::badShape;
    if (!p[11] || p[11] > 4 || u16(p+12) != kQuarterBytes) return Result::badQuarter;
    out.header = h;
    out.counter = u16(h+2);
    out.frameNumber = u16(h+28);
    out.mode = h[24];
    out.dropNumber = u16(p);
    out.penNumber = u16(p+2);
    out.quarter = p[11];
    out.hover = p[16] != 0;
    out.packedFrequency = p[17];
    out.tipFrequency = u16(p+20);
    out.tipNoise = u16(p+22);
    out.ringFrequency = u16(p+26);
    out.ringNoise = u16(p+28);
    return Result::pen;
}

inline Result decode(Firmware fw, const uint8_t *frame, size_t bytes, Packet &out,
                     const uint8_t *peek = nullptr, size_t peekBytes = 0) {
    out = {};
    if (!frame || bytes < NVT_THP_HEADER_LEN || bytes > kWire) return Result::badLength;
    if (frame[0]) return Result::badHeader;
    return decodeHeader(fw, frame + NVT_THP_HEADER_LEN, bytes - NVT_THP_HEADER_LEN, out, peek, peekBytes);
}

// Never route a long pen packet with a damaged type byte to finger touch.
// Both known CSOT finger variants have 4880 valid bytes, regardless of
// whether the physical transfer also contained trailing padding.
inline bool ordinaryFinger(Firmware fw, const uint8_t *frame, size_t bytes,
                           const uint8_t *peek = nullptr, size_t peekBytes = 0) {
    if (!frame || bytes < NVT_THP_HEADER_LEN + kFingerPayload || bytes > kWire || frame[0])
        return false;
    const auto *h = frame + NVT_THP_HEADER_LEN;
    const unsigned type = h[NVT_THP_DATA_TYPE];
    if ((type != 3 && type != 14) || !nvt_frame_type_valid(h[24]) || loadWord(h+8,4) != kFingerWords)
        return false;
    Packet ignored{};
    return decodeHeader(fw,h,kFingerPayload,ignored,peek,peekBytes) == Result::other;
}

// Optional offline reconstruction of the *separate* 40x60 finger matrix.
// Require ordered 1,2,3,4, never infer completeness from the sum of indices.
// The caller must reset on a gap, malformed packet or controller restart.
class FingerQuarters {
    unsigned next = 1;
    uint16_t previous = 0, firstFrame = 0;
    int16_t *destination = nullptr;
public:
    void reset() { next = 1; previous = firstFrame = 0; destination = nullptr; }
    bool append(const Packet &frame, int16_t *matrix, size_t nodes) {
        if (frame.quarter == 1) reset();
        if (!frame.header || !matrix || nodes != NVT_MATRIX_NODES || frame.quarter != next ||
            (next != 1 && (matrix != destination || uint16_t(frame.counter - previous) != 1)) ||
            (next == 4 && frame.frameNumber != firstFrame)) {
            reset();
            return false;
        }
        if (next == 1) firstFrame = frame.frameNumber; // echoed by the buffered fourth quarter
        destination = matrix;
        const uint8_t *data = frame.header + kQuarterStart;
        const unsigned offset = (next - 1) * (kQuarterBytes / 2);
        for (unsigned i = 0; i < kQuarterBytes / 2; ++i) matrix[offset+i] = int16_t(s16(data+2*i));
        previous = frame.counter;
        if (++next != 5) return false;
        reset();
        return true;
    }
};

} // namespace muyutouch::stylus::o81
