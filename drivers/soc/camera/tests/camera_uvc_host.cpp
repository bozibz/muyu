// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host unit tests for MuyuUvcProto.h: UVC 1.1 descriptor TLV integrity, device/string
// descriptors, Port 2 front default LIFO ordering, probe/commit & standard control
// requests, and full 720p YUY2 Bulk-IN frame packetization.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "MuyuUvcProto.h"

using namespace muyu_uvc;

static uint16_t rdLe16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

static uint32_t rdLe32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static void testConfigAndDeviceDescriptors()
{
    static_assert(sizeof(kConfigDesc) == 182, "UVC config descriptor length");
    assert(kConfigDesc[0] == 9U && kConfigDesc[1] == 0x02U);
    assert(rdLe16(kConfigDesc + 2) == sizeof(kConfigDesc));
    assert(kConfigDesc[4] == 2U); // VC + VS

    // Walk every TLV descriptor and confirm exact length sum & key fields.
    size_t off = 0U;
    size_t count = 0U;
    bool sawVcHeader = false, sawVsHeader = false, sawYuy2 = false, sawFrame720p = false;
    bool sawEpIntr = false, sawEpBulk = false;

    while (off < sizeof(kConfigDesc)) {
        const uint8_t len = kConfigDesc[off];
        const uint8_t type = kConfigDesc[off + 1U];
        assert(len >= 2U && off + len <= sizeof(kConfigDesc));
        if (type == 0x24U && len == 13U && kConfigDesc[off + 2U] == 0x01U) {
            sawVcHeader = true;
            assert(rdLe16(kConfigDesc + off + 3U) == 0x0110U); // UVC 1.10
            assert(rdLe16(kConfigDesc + off + 5U) == 51U);
            assert(rdLe32(kConfigDesc + off + 7U) == kClockHz);
        } else if (type == 0x24U && len == 14U && kConfigDesc[off + 2U] == 0x01U) {
            sawVsHeader = true;
            assert(rdLe16(kConfigDesc + off + 4U) == 77U);
            assert(kConfigDesc[off + 6U] == 0x81U);
        } else if (type == 0x24U && kConfigDesc[off + 2U] == 0x04U) {
            sawYuy2 = true;
            static constexpr uint8_t kYuy2Guid[16] = {
                0x59, 0x55, 0x59, 0x32, 0x00, 0x00, 0x10, 0x00,
                0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
            };
            assert(memcmp(kConfigDesc + off + 5U, kYuy2Guid, 16) == 0);
            assert(kConfigDesc[off + 21U] == 16U); // bpp
        } else if (type == 0x24U && len == 30U && kConfigDesc[off + 2U] == 0x05U) {
            sawFrame720p = true;
            assert(rdLe16(kConfigDesc + off + 5U) == kFrameWidth);
            assert(rdLe16(kConfigDesc + off + 7U) == kFrameHeight);
            assert(rdLe32(kConfigDesc + off + 17U) == kFrameBytes);
            assert(rdLe32(kConfigDesc + off + 21U) == kFrameInterval100);
            assert(rdLe32(kConfigDesc + off + 26U) == kFrameInterval100);
        } else if (type == 0x05U) {
            if (kConfigDesc[off + 2U] == 0x82U) sawEpIntr = true;
            if (kConfigDesc[off + 2U] == 0x81U) sawEpBulk = true;
        }
        off += len;
        ++count;
    }
    assert(off == sizeof(kConfigDesc));
    assert(count == 15U);
    assert(sawVcHeader && sawVsHeader && sawYuy2 && sawFrame720p && sawEpIntr && sawEpBulk);

    // Device descriptor PID patching
    uint8_t devRear[18]{}, devFront[18]{};
    assert(buildDeviceDesc(kCamRear, devRear) == 18U);
    assert(buildDeviceDesc(kCamFront, devFront) == 18U);
    assert(rdLe16(devRear + 8) == kUsbVendorId);
    assert(rdLe16(devRear + 10) == kUsbProductRear);
    assert(rdLe16(devFront + 8) == kUsbVendorId);
    assert(rdLe16(devFront + 10) == kUsbProductFront);

    // String descriptors
    uint8_t str[128]{};
    assert(buildStringDesc(0U, kCamFront, str, sizeof(str)) == 4U);
    assert(str[2] == 0x09U && str[3] == 0x04U);
    assert(buildStringDesc(1U, kCamRear, str, sizeof(str)) > 2U);
    assert(buildStringDesc(2U, kCamFront, str, sizeof(str)) > 2U);
    assert(buildStringDesc(3U, kCamFront, str, sizeof(str)) > 2U);
    assert(buildStringDesc(99U, kCamFront, str, sizeof(str)) == 0U);
    assert(buildStringDesc(1U, kCamRear, str, 1U) == 0U); // short buffer guard
}

static void testPort2FrontOrdering()
{
    PortAssignment out[kCamCount]{};

    // Both probed -> Rear on Port 1, Front on Port 2 (LIFO picks Front first!)
    uint32_t n = computePortAssignments(true, true, out);
    assert(n == 2U);
    assert(out[0].portNum == 1U && out[0].camIdx == kCamRear);
    assert(out[1].portNum == 2U && out[1].camIdx == kCamFront);
    assert(out[1].locId > out[0].locId);

    // Front only -> Port 1
    n = computePortAssignments(false, true, out);
    assert(n == 1U && out[0].portNum == 1U && out[0].camIdx == kCamFront);

    // Rear only -> Port 1
    n = computePortAssignments(true, false, out);
    assert(n == 1U && out[0].portNum == 1U && out[0].camIdx == kCamRear);

    // Neither -> 0 ports (no ghost UVC devices)
    n = computePortAssignments(false, false, out);
    assert(n == 0U);
}

static void testControlRequestsAndProbeCommit()
{
    UvcDeviceProtoState st{};
    st.reset();
    uint8_t resp[256]{};
    uint32_t outLen = 0U;

    // GET_DESCRIPTOR (Device) for Front camera
    UsbSetupPacket s{ 0x80U, 0x06U, 0x0100U, 0U, 18U };
    assert(handleControlRequest(st, kCamFront, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    assert(outLen == 18U && rdLe16(resp + 10) == kUsbProductFront);

    // GET_DESCRIPTOR (Config)
    s = UsbSetupPacket{ 0x80U, 0x06U, 0x0200U, 0U, 182U };
    assert(handleControlRequest(st, kCamFront, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    assert(outLen == 182U && memcmp(resp, kConfigDesc, 182) == 0);

    // GET_DESCRIPTOR (Device Qualifier)
    s = UsbSetupPacket{ 0x80U, 0x06U, 0x0600U, 0U, 10U };
    assert(handleControlRequest(st, kCamFront, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    assert(outLen == 10U);

    // SET_CONFIGURATION / GET_CONFIGURATION
    s = UsbSetupPacket{ 0x00U, 0x09U, 1U, 0U, 0U };
    assert(handleControlRequest(st, kCamFront, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    s = UsbSetupPacket{ 0x80U, 0x08U, 0U, 0U, 1U };
    assert(handleControlRequest(st, kCamFront, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    assert(outLen == 1U && resp[0] == 1U);

    // GET_INTERFACE / GET_STATUS
    s = UsbSetupPacket{ 0x81U, 0x0AU, 0U, 1U, 1U };
    assert(handleControlRequest(st, kCamFront, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    assert(outLen == 1U && resp[0] == 0U);
    s = UsbSetupPacket{ 0x80U, 0x00U, 0U, 0U, 2U };
    assert(handleControlRequest(st, kCamFront, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    assert(outLen == 2U && resp[0] == 0U && resp[1] == 0U);

    // UVC VS_PROBE_CONTROL SET_CUR -> GET_CUR preserves bmHint while clamping format/size
    UvcProbeCommit req = defaultProbeCommit();
    req.bmHint = 0x05U;
    req.dwMaxVideoFrameSize = 999U; // Attempt bogus size; controller clamps back to kFrameBytes
    s = UsbSetupPacket{ 0x21U, 0x01U, 0x0100U, 1U, 34U };
    assert(handleControlRequest(st, kCamFront, s, reinterpret_cast<const uint8_t *>(&req), 34U,
                                resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    assert(st.probeReqs == 1U);

    s = UsbSetupPacket{ 0xA1U, 0x81U, 0x0100U, 1U, 34U };
    assert(handleControlRequest(st, kCamFront, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    assert(outLen == 34U);
    UvcProbeCommit got{};
    memcpy(&got, resp, sizeof(got));
    assert(got.bmHint == 0x05U);
    assert(got.dwMaxVideoFrameSize == kFrameBytes);
    assert(got.dwFrameInterval == kFrameInterval100);
    assert(got.dwMaxPayloadTransferSize == kMaxPayloadBytes);

    // UVC VS_COMMIT_CONTROL SET_CUR updates both commitState and probeState
    req.bmHint = 0x03U;
    s = UsbSetupPacket{ 0x21U, 0x01U, 0x0200U, 1U, 34U };
    assert(handleControlRequest(st, kCamFront, s, reinterpret_cast<const uint8_t *>(&req), 34U,
                                resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    assert(st.commitReqs == 1U);
    assert(st.commitState[kCamFront].bmHint == 0x03U);
    assert(st.probeState[kCamFront].bmHint == 0x03U);

    // GET_LEN / GET_INFO on VS_PROBE_CONTROL
    s = UsbSetupPacket{ 0xA1U, 0x85U, 0x0100U, 1U, 2U };
    assert(handleControlRequest(st, kCamFront, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    assert(outLen == 2U && rdLe16(resp) == 34U);
    s = UsbSetupPacket{ 0xA1U, 0x86U, 0x0100U, 1U, 1U };
    assert(handleControlRequest(st, kCamFront, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kOk);
    assert(outLen == 1U && resp[0] == 0x03U);

    // Unsupported request & bad camIdx rejected
    s = UsbSetupPacket{ 0x80U, 0xFFU, 0U, 0U, 0U };
    assert(handleControlRequest(st, kCamFront, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kUnsupported);
    assert(handleControlRequest(st, 99U, s, nullptr, 0U, resp, sizeof(resp), outLen) == CtrlStatus::kBadArg);
}

static void testFramePacketization()
{
    std::vector<uint8_t> frame(kFrameBytes);
    for (size_t i = 0U; i < frame.size(); ++i) {
        frame[i] = static_cast<uint8_t>((i * 131U + 17U) & 0xFFU);
    }

    std::vector<uint8_t> pkt(kMaxPayloadBytes);
    std::vector<uint8_t> rebuilt;
    rebuilt.reserve(kFrameBytes);

    uint32_t frameOff = 0U;
    uint32_t chunks = 0U;
    uint32_t eofCount = 0U;
    const uint32_t pts = 0x12345678U;
    const uint16_t sof = 0x03ABU;

    while (frameOff < kFrameBytes) {
        uint32_t payload = 0U;
        bool isEof = false;
        const uint32_t total = packetizeChunk(frame.data(), frameOff, pkt.data(),
                                              static_cast<uint32_t>(pkt.size()),
                                              1U, pts, sof, &payload, &isEof);
        assert(total == kHeaderBytes + payload);
        assert(pkt[0] == kHeaderBytes);
        assert((pkt[1] & 0x01U) == 1U); // FID == 1
        assert((pkt[1] & 0x80U) != 0U); // EOH
        assert(rdLe32(pkt.data() + 2U) == pts);
        assert(rdLe32(pkt.data() + 6U) == pts);
        assert(rdLe16(pkt.data() + 10U) == sof);
        if (isEof) {
            assert((pkt[1] & 0x02U) != 0U);
            eofCount++;
        } else {
            assert((pkt[1] & 0x02U) == 0U);
        }
        rebuilt.insert(rebuilt.end(), pkt.data() + kHeaderBytes, pkt.data() + total);
        frameOff += payload;
        chunks++;
    }

    assert(eofCount == 1U);
    assert(chunks == 29U); // ceil(1,843,200 / (65,536 - 12)) = 29
    assert(rebuilt == frame);

    // Tiny packet buffer (< header) fails safely
    uint32_t payload = 99U;
    bool isEof = true;
    assert(packetizeChunk(frame.data(), 0U, pkt.data(), 8U, 0U, 0U, 0U, &payload, &isEof) == 0U);
    assert(payload == 0U && !isEof);
}

int main()
{
    testConfigAndDeviceDescriptors();
    testPort2FrontOrdering();
    testControlRequestsAndProbeCommit();
    testFramePacketization();
    printf("camera_uvc_host: PASS\n");
    return 0;
}
