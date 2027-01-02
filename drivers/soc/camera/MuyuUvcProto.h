// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuUvcProto.h - Pure-kernel UVC 1.1 Bulk-IN protocol descriptors, port ordering,
// control request handling, and payload packetization for SM8635 (muyu).
//
// Front camera is enumerated on Port 2 (after Rear on Port 1) so IOKit LIFO discovery
// matches Front first and selects it as macOS's default systemPreferredCamera.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "MuyuCameraBoard.h"

namespace muyu_uvc {

using muyu_cam::kCamRear;
using muyu_cam::kCamFront;
using muyu_cam::kCamCount;

constexpr uint16_t kUsbVendorId      = 0x2717U; // Xiaomi
constexpr uint16_t kUsbProductFront  = 0x8550U;
constexpr uint16_t kUsbProductRear   = 0x8551U;

constexpr uint32_t kFrameWidth       = 1280U;
constexpr uint32_t kFrameHeight      = 720U;
constexpr uint32_t kFrameBytes       = kFrameWidth * kFrameHeight * 2U; // 1,843,200 B YUY2
constexpr uint32_t kMaxPayloadBytes  = 65536U;
constexpr uint32_t kFrameInterval100 = 333333U;   // 30 fps in 100 ns units
constexpr uint32_t kClockHz          = 48000000U; // 48 MHz UVC clock
constexpr uint32_t kHeaderBytes      = 12U;

struct __attribute__((packed)) UsbSetupPacket {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
};
static_assert(sizeof(UsbSetupPacket) == 8, "USB setup packet size");

struct __attribute__((packed)) UvcProbeCommit {
    uint16_t bmHint;
    uint8_t  bFormatIndex;
    uint8_t  bFrameIndex;
    uint32_t dwFrameInterval;
    uint16_t wKeyFrameRate;
    uint16_t wPFrameRate;
    uint16_t wCompQuality;
    uint16_t wCompWindowSize;
    uint16_t wDelay;
    uint32_t dwMaxVideoFrameSize;
    uint32_t dwMaxPayloadTransferSize;
    // UVC 1.1 extra 8 bytes (34 bytes total)
    uint32_t dwClockFrequency;
    uint8_t  bmFramingInfo;
    uint8_t  bPreferedVersion;
    uint8_t  bMinVersion;
    uint8_t  bMaxVersion;
};
static_assert(sizeof(UvcProbeCommit) == 34, "UVC 1.1 Probe/Commit struct size");

// Standard USB 2.0 Device Descriptor template (idProduct patched per camera).
inline constexpr uint8_t kDeviceDescTemplate[18] = {
    18,         // bLength
    0x01,       // bDescriptorType = DEVICE
    0x00, 0x02, // bcdUSB = 2.00
    0xEF,       // bDeviceClass = Misc (IAD)
    0x02,       // bDeviceSubClass = Common
    0x01,       // bDeviceProtocol = IAD
    64,         // bMaxPacketSize0
    0x17, 0x27, // idVendor = 0x2717 (Xiaomi)
    0x51, 0x85, // idProduct = 0x8551 (Rear) / 0x8550 (Front)
    0x00, 0x01, // bcdDevice = 1.00
    1,          // iManufacturer
    2,          // iProduct
    3,          // iSerialNumber
    1,          // bNumConfigurations
};

inline constexpr uint8_t kDeviceQualDesc[10] = {
    10, 0x06, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 1, 0
};

// Complete UVC 1.1 Bulk-IN Configuration Descriptor (182 bytes exact):
//   Config(9) + IAD(8)
//   + VC Ifc0(9) + VC_HEADER(13) + VC_INPUT_TERM(18) + VC_PROC_UNIT(11) + VC_OUT_TERM(9)
//     + EP 0x82 Intr(7) + CS_EP Intr(5)
//   + VS Ifc1 alt0(9) + VS_INPUT_HDR(14) + VS_FMT_UNCOMP YUY2(27) + VS_FRAME 1280x720(30)
//     + VS_COLORFORMAT(6) + EP 0x81 Bulk(7)
//   VC CS total = 13 + 18 + 11 + 9 = 51 (0x33)
//   VS CS total = 14 + 27 + 30 + 6 = 77 (0x4D)
//   Total       = 17 + 72 + 93 = 182 (0x00B6)
inline constexpr uint8_t kConfigDesc[182] = {
    // Configuration Descriptor (9)
    9, 0x02, 182, 0,
    2,          // bNumInterfaces
    1,          // bConfigurationValue
    0,          // iConfiguration
    0x80,       // bmAttributes (bus powered)
    250,        // bMaxPower (500 mA)

    // Interface Association Descriptor (8)
    8, 0x0B,
    0,          // bFirstInterface
    2,          // bInterfaceCount
    0x0E,       // bFunctionClass = CC_VIDEO
    0x03,       // bFunctionSubClass = SC_VIDEO_INTERFACE_COLLECTION
    0x00,       // bFunctionProtocol
    2,          // iFunction

    // --- Interface 0: VideoControl (VC) ---
    9, 0x04, 0, 0, 1, 0x0E, 0x01, 0x00, 2,

    // CS_INTERFACE: VC_HEADER (13), wTotalLength = 51 (0x0033)
    13, 0x24, 0x01,
    0x10, 0x01,             // bcdUVC = 1.10
    51, 0x00,               // wTotalLength = 51
    0x00, 0x6C, 0xDC, 0x02, // dwClockFrequency = 48,000,000 Hz
    1,                      // bInCollection
    1,                      // baInterfaceNr(1) = 1

    // CS_INTERFACE: VC_INPUT_TERMINAL (Camera Terminal, 18)
    18, 0x24, 0x02,
    1,          // bTerminalID = 1
    0x01, 0x02, // wTerminalType = ITT_CAMERA (0x0201)
    0,          // bAssocTerminal
    0,          // iTerminal
    0x00, 0x00, // wObjectiveFocalLengthMin
    0x00, 0x00, // wObjectiveFocalLengthMax
    0x00, 0x00, // wOcularFocalLength
    3,          // bControlSize
    0x00, 0x00, 0x00,

    // CS_INTERFACE: VC_PROCESSING_UNIT (11)
    11, 0x24, 0x05,
    2,          // bUnitID = 2
    1,          // bSourceID = 1
    0x00, 0x00, // wMaxMultiplier
    2,          // bControlSize
    0x00, 0x00, // bmControls
    0,          // iProcessing

    // CS_INTERFACE: VC_OUTPUT_TERMINAL (9)
    9, 0x24, 0x03,
    3,          // bTerminalID = 3
    0x01, 0x01, // wTerminalType = TT_STREAMING (0x0101)
    0,          // bAssocTerminal
    2,          // bSourceID = 2
    0,          // iTerminal

    // Standard Interrupt-IN Endpoint Descriptor EP 0x82 (7)
    7, 0x05, 0x82, 0x03, 16, 0x00, 8,

    // CS_ENDPOINT: EP_INTERRUPT (5)
    5, 0x25, 0x03, 16, 0x00,

    // --- Interface 1: VideoStreaming (VS) Bulk-IN ---
    9, 0x04, 1, 0, 1, 0x0E, 0x02, 0x00, 0,

    // CS_INTERFACE: VS_INPUT_HEADER (14), wTotalLength = 77 (0x004D)
    14, 0x24, 0x01,
    1,          // bNumFormats = 1
    77, 0x00,   // wTotalLength = 77
    0x81,       // bEndpointAddress = 0x81 (Bulk-IN)
    0x00,       // bmInfo
    3,          // bTerminalLink = 3
    0x00,       // bStillCaptureMethod
    0x00,       // bTriggerSupport
    0x00,       // bTriggerUsage
    1,          // bControlSize
    0x00,       // bmaControls(1)

    // CS_INTERFACE: VS_FORMAT_UNCOMPRESSED YUY2 (27)
    27, 0x24, 0x04,
    1,          // bFormatIndex = 1
    1,          // bNumFrameDescriptors = 1
    // GUID YUY2: 32595559-0000-0010-8000-00AA00389B71
    0x59, 0x55, 0x59, 0x32, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
    16,         // bBitsPerPixel = 16
    1,          // bDefaultFrameIndex = 1
    16, 9,      // bAspectRatioX, bAspectRatioY
    0x00,       // bmInterlaceFlags
    0x00,       // bCopyProtect

    // CS_INTERFACE: VS_FRAME_UNCOMPRESSED 1280x720 @ 30fps (30)
    30, 0x24, 0x05,
    1,                      // bFrameIndex = 1
    0x00,                   // bmCapabilities
    0x00, 0x05,             // wWidth = 1280 (0x0500)
    0xD0, 0x02,             // wHeight = 720 (0x02D0)
    0x00, 0x00, 0x5E, 0x1A, // dwMinBitRate = 442,368,000 bps
    0x00, 0x00, 0x5E, 0x1A, // dwMaxBitRate = 442,368,000 bps
    0x00, 0x20, 0x1C, 0x00, // dwMaxVideoFrameBufferSize = 1,843,200 (0x001C2000)
    0x15, 0x16, 0x05, 0x00, // dwDefaultFrameInterval = 333,333 (0x00051615)
    1,                      // bFrameIntervalType = 1 discrete interval
    0x15, 0x16, 0x05, 0x00, // dwFrameInterval(1) = 333,333

    // CS_INTERFACE: VS_COLORFORMAT (6) - matches BT.601 coefficients in MuyuCameraIsp
    6, 0x24, 0x0D,
    1,          // bColorPrimaries = BT.709 / sRGB
    1,          // bTransferCharacteristics = BT.709
    4,          // bMatrixCoefficients = SMPTE 170M / BT.601

    // Standard Bulk-IN Endpoint Descriptor EP 0x81 (7)
    7, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00, // wMaxPacketSize = 512, Bulk
};

// Enumerate Rear FIRST (Port 1, PID 0x8551) and Front SECOND (Port 2, PID 0x8550) so Front
// is the most-recently-attached device (IOKit LIFO selects Front as default camera).
struct PortAssignment {
    uint32_t portNum; // 1-based USB port number
    uint32_t camIdx;  // kCamRear or kCamFront
    uint32_t locId;   // USB locationID
};

inline uint32_t computePortAssignments(bool rearProbed, bool frontProbed,
                                       PortAssignment out[kCamCount])
{
    uint32_t n = 0U;
    if (rearProbed) {
        const uint32_t portNum = n + 1U;
        out[n++] = PortAssignment{portNum, kCamRear, 0x05100000U + (portNum << 16)};
    }
    if (frontProbed) {
        const uint32_t portNum = n + 1U;
        out[n++] = PortAssignment{portNum, kCamFront, 0x05100000U + (portNum << 16)};
    }
    return n;
}

inline uint32_t buildDeviceDesc(uint32_t camIdx, uint8_t out[18])
{
    memcpy(out, kDeviceDescTemplate, sizeof(kDeviceDescTemplate));
    const uint16_t pid = (camIdx == kCamFront) ? kUsbProductFront : kUsbProductRear;
    out[10] = static_cast<uint8_t>(pid & 0xFFU);
    out[11] = static_cast<uint8_t>(pid >> 8);
    return sizeof(kDeviceDescTemplate);
}

inline uint32_t buildStringDesc(uint8_t idx, uint32_t camIdx, uint8_t *out, uint32_t cap)
{
    if (!out || cap == 0U) return 0U;
    if (idx == 0U) {
        if (cap < 4U) return 0U;
        out[0] = 4U;
        out[1] = 0x03U;
        out[2] = 0x09U;
        out[3] = 0x04U; // en-US
        return 4U;
    }
    const char *s = nullptr;
    if (idx == 1U)      s = "Xiaomi";
    else if (idx == 2U) s = (camIdx == kCamRear) ? "Xiaomi Pad 7 Pro Rear Camera"
                                                 : "Xiaomi Pad 7 Pro Front Camera";
    else if (idx == 3U) s = (camIdx == kCamRear) ? "MUYU-CAM-REAR"
                                                 : "MUYU-CAM-FRONT";
    else return 0U;

    const size_t len = strlen(s);
    uint32_t total = static_cast<uint32_t>(2U + len * 2U);
    if (total > 254U) total = 254U;
    if (total > cap) total = cap;
    if (total < 2U) return 0U;
    out[0] = static_cast<uint8_t>(2U + len * 2U);
    out[1] = 0x03U;
    for (size_t i = 0U; i < len && (2U + i * 2U + 1U) < total; ++i) {
        out[2U + i * 2U]     = static_cast<uint8_t>(s[i]);
        out[2U + i * 2U + 1U] = 0U;
    }
    return total;
}

inline UvcProbeCommit defaultProbeCommit()
{
    UvcProbeCommit p{};
    p.bmHint = 1U;
    p.bFormatIndex = 1U;
    p.bFrameIndex = 1U;
    p.dwFrameInterval = kFrameInterval100;
    p.wDelay = 33U;
    p.dwMaxVideoFrameSize = kFrameBytes;
    p.dwMaxPayloadTransferSize = kMaxPayloadBytes;
    p.dwClockFrequency = kClockHz;
    p.bmFramingInfo = 0x03U; // FID + EOF
    p.bPreferedVersion = 1U;
    p.bMinVersion = 1U;
    p.bMaxVersion = 1U;
    return p;
}

enum class CtrlStatus : int32_t {
    kOk            = 0,
    kUnsupported   = -1,
    kNotResponding = -2,
    kBadArg        = -3,
};

struct UvcDeviceProtoState {
    UvcProbeCommit probeState[kCamCount]{};
    UvcProbeCommit commitState[kCamCount]{};
    uint8_t        cfgVal[kCamCount]{};
    uint32_t       probeReqs = 0U;
    uint32_t       commitReqs = 0U;

    void reset() {
        for (uint32_t i = 0U; i < kCamCount; ++i) {
            probeState[i] = defaultProbeCommit();
            commitState[i] = defaultProbeCommit();
            cfgVal[i] = 0U;
        }
        probeReqs = 0U;
        commitReqs = 0U;
    }
};

// Pure-kernel USB standard + UVC 1.1 class control request handler.
// Caller supplies inData/inLen for OUT requests and resp/respCap for IN responses.
inline CtrlStatus handleControlRequest(UvcDeviceProtoState &state, uint32_t camIdx,
                                       const UsbSetupPacket &s,
                                       const uint8_t *inData, uint32_t inLen,
                                       uint8_t *resp, uint32_t respCap,
                                       uint32_t &outLen)
{
    outLen = 0U;
    if (camIdx >= kCamCount) return CtrlStatus::kBadArg;

    const bool isIn = (s.bmRequestType & 0x80U) != 0U;
    const uint8_t reqType = static_cast<uint8_t>((s.bmRequestType >> 5) & 0x03U);
    const uint8_t recip   = static_cast<uint8_t>(s.bmRequestType & 0x1FU);

    if (reqType == 0U) {
        switch (s.bRequest) {
        case 0x06U: { // GET_DESCRIPTOR
            const uint8_t dType = static_cast<uint8_t>(s.wValue >> 8);
            const uint8_t dIdx  = static_cast<uint8_t>(s.wValue & 0xFFU);
            if (!resp) return CtrlStatus::kBadArg;
            if (dType == 0x01U) {
                uint8_t tmp[18]{};
                const uint32_t n = buildDeviceDesc(camIdx, tmp);
                outLen = (n < respCap) ? n : respCap;
                memcpy(resp, tmp, outLen);
                return CtrlStatus::kOk;
            }
            if (dType == 0x02U) {
                const uint32_t n = static_cast<uint32_t>(sizeof(kConfigDesc));
                outLen = (n < respCap) ? n : respCap;
                memcpy(resp, kConfigDesc, outLen);
                return CtrlStatus::kOk;
            }
            if (dType == 0x06U) {
                const uint32_t n = static_cast<uint32_t>(sizeof(kDeviceQualDesc));
                outLen = (n < respCap) ? n : respCap;
                memcpy(resp, kDeviceQualDesc, outLen);
                return CtrlStatus::kOk;
            }
            if (dType == 0x03U) {
                const uint32_t n = buildStringDesc(dIdx, camIdx, resp, respCap);
                if (n == 0U) return CtrlStatus::kNotResponding;
                outLen = n;
                return CtrlStatus::kOk;
            }
            return CtrlStatus::kUnsupported;
        }
        case 0x05U: // SET_ADDRESS
        case 0x0BU: // SET_INTERFACE
        case 0x01U: // CLEAR_FEATURE
        case 0x03U: // SET_FEATURE
            return CtrlStatus::kOk;
        case 0x09U: // SET_CONFIGURATION
            state.cfgVal[camIdx] = static_cast<uint8_t>(s.wValue & 0xFFU);
            return CtrlStatus::kOk;
        case 0x08U: // GET_CONFIGURATION
            if (!resp || respCap < 1U) return CtrlStatus::kBadArg;
            resp[0] = state.cfgVal[camIdx];
            outLen = 1U;
            return CtrlStatus::kOk;
        case 0x0AU: // GET_INTERFACE
            if (!resp || respCap < 1U) return CtrlStatus::kBadArg;
            resp[0] = 0U;
            outLen = 1U;
            return CtrlStatus::kOk;
        case 0x00U: // GET_STATUS
            if (!resp || respCap < 2U) return CtrlStatus::kBadArg;
            resp[0] = 0U;
            resp[1] = 0U;
            outLen = 2U;
            return CtrlStatus::kOk;
        default:
            return CtrlStatus::kUnsupported;
        }
    }

    if (reqType == 1U && recip == 1U) {
        const uint8_t iface = static_cast<uint8_t>(s.wIndex & 0xFFU);
        const uint8_t cs    = static_cast<uint8_t>(s.wValue >> 8);
        const uint8_t bReq  = s.bRequest;

        if (iface == 1U && (cs == 0x01U || cs == 0x02U)) {
            UvcProbeCommit &st = (cs == 0x01U) ? state.probeState[camIdx]
                                               : state.commitState[camIdx];
            if (cs == 0x01U) state.probeReqs++;
            else             state.commitReqs++;

            if (bReq == 0x01U && !isIn) { // SET_CUR
                UvcProbeCommit incoming = defaultProbeCommit();
                if (inData && inLen >= 26U) {
                    const uint32_t n = (inLen < sizeof(UvcProbeCommit))
                                           ? inLen
                                           : static_cast<uint32_t>(sizeof(UvcProbeCommit));
                    memcpy(&incoming, inData, n);
                }
                st = defaultProbeCommit();
                st.bmHint = incoming.bmHint;
                if (cs == 0x02U) state.probeState[camIdx] = st;
                outLen = inLen;
                return CtrlStatus::kOk;
            }
            if (isIn && (bReq == 0x81U || bReq == 0x82U || bReq == 0x83U || bReq == 0x87U)) {
                if (!resp) return CtrlStatus::kBadArg;
                const UvcProbeCommit out = (bReq == 0x81U) ? st : defaultProbeCommit();
                uint32_t n = (respCap >= 34U) ? 34U : ((respCap >= 26U) ? 26U : respCap);
                if (s.wLength > 0U && s.wLength < n) n = s.wLength;
                memcpy(resp, &out, n);
                outLen = n;
                return CtrlStatus::kOk;
            }
            if (isIn && bReq == 0x85U) { // GET_LEN
                if (!resp || respCap < 2U) return CtrlStatus::kBadArg;
                resp[0] = 34U;
                resp[1] = 0U;
                outLen = 2U;
                return CtrlStatus::kOk;
            }
            if (isIn && bReq == 0x86U) { // GET_INFO
                if (!resp || respCap < 1U) return CtrlStatus::kBadArg;
                resp[0] = 0x03U;
                outLen = 1U;
                return CtrlStatus::kOk;
            }
            return CtrlStatus::kUnsupported;
        }
        if (iface == 0U) {
            if (isIn && bReq == 0x81U) {
                if (!resp || respCap < 1U) return CtrlStatus::kBadArg;
                uint32_t n = (s.wLength > 0U && s.wLength <= 4U) ? s.wLength : 1U;
                if (n > respCap) n = respCap;
                memset(resp, 0, n);
                outLen = n;
                return CtrlStatus::kOk;
            }
            if (isIn && bReq == 0x86U) {
                if (!resp || respCap < 1U) return CtrlStatus::kBadArg;
                resp[0] = 0x01U;
                outLen = 1U;
                return CtrlStatus::kOk;
            }
            if (!isIn && bReq == 0x01U) {
                outLen = inLen;
                return CtrlStatus::kOk;
            }
            return CtrlStatus::kUnsupported;
        }
        return CtrlStatus::kUnsupported;
    }

    return CtrlStatus::kUnsupported;
}

inline uint32_t computeChunkSize(uint32_t frameOff, uint32_t reqLen, bool *isEof)
{
    const uint32_t maxChunk = (reqLen > kHeaderBytes) ? (reqLen - kHeaderBytes) : 0U;
    const uint32_t rem = (frameOff < kFrameBytes) ? (kFrameBytes - frameOff) : 0U;
    const uint32_t payload = (rem < maxChunk) ? rem : maxChunk;
    if (isEof) *isEof = (frameOff + payload >= kFrameBytes);
    return payload;
}

inline void buildPayloadHeader(uint8_t hdr[12], uint8_t fid, bool isEof,
                               uint32_t framePts, uint16_t sof)
{
    hdr[0] = static_cast<uint8_t>(kHeaderBytes);
    hdr[1] = static_cast<uint8_t>((fid & 1U) | 0x80U | 0x04U | 0x08U | (isEof ? 0x02U : 0x00U));
    memcpy(hdr + 2, &framePts, 4);
    memcpy(hdr + 6, &framePts, 4);
    memcpy(hdr + 10, &sof, 2);
}

// Packetize one chunk from frameBuf[frameOff..kFrameBytes) into pktBuf[0..pktCap).
// Returns total bytes written (header + payload), or 0 if pktCap < kHeaderBytes.
inline uint32_t packetizeChunk(const uint8_t *frameBuf, uint32_t frameOff,
                               uint8_t *pktBuf, uint32_t pktCap,
                               uint8_t fid, uint32_t framePts, uint16_t sof,
                               uint32_t *outPayloadBytes, bool *outIsEof)
{
    if (!frameBuf || !pktBuf || pktCap < kHeaderBytes) {
        if (outPayloadBytes) *outPayloadBytes = 0U;
        if (outIsEof) *outIsEof = false;
        return 0U;
    }
    bool isEof = false;
    const uint32_t payload = computeChunkSize(frameOff, pktCap, &isEof);
    uint8_t hdr[12]{};
    buildPayloadHeader(hdr, fid, isEof, framePts, sof);
    memcpy(pktBuf, hdr, kHeaderBytes);
    if (payload > 0U) {
        memcpy(pktBuf + kHeaderBytes, frameBuf + frameOff, payload);
    }
    if (outPayloadBytes) *outPayloadBytes = payload;
    if (outIsEof) *outIsEof = isEof;
    return kHeaderBytes + payload;
}

} // namespace muyu_uvc
