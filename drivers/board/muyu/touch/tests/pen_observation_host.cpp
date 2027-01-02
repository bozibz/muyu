// SPDX-License-Identifier: BSD-2-Clause-Patent
// Capture/replay with the production observation code. Inputs are synthetic
// unless a completed MPN2 archive is explicitly passed on the command line.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "PenObservation.h"
#include "PenPairing.h"

using namespace muyutouch::stylus;
using Bytes = std::vector<uint8_t>;

static Bytes makeFrame(size_t size, uint16_t counter, uint8_t outer, uint8_t inner)
{
    Bytes frame(size);
    auto *h = frame.data() + NVT_THP_HEADER_LEN;
    storeWord(h + 2, counter, 2);
    storeWord(h + 4, 0x892b, 2);
    storeWord(h + 12, 0x76d4, 2);
    storeWord(h + 8, 0x509, 4);
    storeWord(h + 16, ~0x509u, 4);
    h[24] = outer;
    h[NVT_THP_DATA_TYPE] = inner;
    return frame;
}

static void testEvidence()
{
    constexpr Firmware fw{0x1234, 0x56, 0x78};
    assert(validArm(0) && validArm(1) && validArm(8) && validArm(264));
    assert(!validArm(9) && !validArm(256) && !validArm(265) && !validArm(~0u));
    assert(penCandidate(17, 0) && penCandidate(29, 0) && penCandidate(2, 17) && penCandidate(4, 29));
    assert(!penCandidate(4, 0) && !penCandidate(2, 3));
    for (const size_t size : {4217u, 5417u, 5433u, unsigned(NVT_READ_MAX)}) {
        auto frame = makeFrame(size, 0xffff, 17, 29);
        auto *header = frame.data() + NVT_THP_HEADER_LEN;
        assert(classify(frame.data(), size - 1, nullptr, 0, size) == Observation::invalid);
        assert(classify(frame.data(), size + 1, nullptr, 0, size) == Observation::invalid);
        if (size != NVT_THP_FRAME_LEN)
            assert(classify(frame.data(), size, nullptr, 0) == Observation::invalid);
        Bytes peek(header, header + NVT_THP_PEEK_LEN);
        MuyuPenSpiCapture cap{}, replayed{};
        Archive archive{};
        startArchive(archive, 1, 4);
        muyu_pen_capture_arm(&cap, 8);
        auto capture = [&](uint64_t ns, const Bytes &data, const Bytes &prior) {
            return observe(cap, &archive, fw, ns, data.data(), data.size(),
                           prior.empty() ? nullptr : prior.data(), prior.size(), size);
        };
        assert(!observe(cap, &archive, fw, 1, frame.data(), NVT_READ_MAX + 1u, nullptr, 0));
        assert(!observe(cap, &archive, fw, 1, frame.data(), NVT_THP_MATRIX_OFFSET, nullptr, 0));
        assert(!observe(cap, &archive, fw, 1, frame.data(), size, peek.data(), peek.size() - 1));
        header[12] ^= 1;
        assert(!capture(1, frame, peek)); // damaged complement
        header[12] ^= 1;
        assert(cap.invalid == 4 && !cap.count && !archive.used);
        auto followingFinger = makeFrame(size, 0, 4, 0);
        assert(!capture(1, followingFinger, peek));
        storeWord(followingFinger.data() + NVT_THP_HEADER_LEN + 2, 0xffff, 2);
        assert(!capture(2, followingFinger, peek)); // same counter, new type
        peek[24] ^= 1;
        assert(!capture(3, frame, peek));
        peek[24] ^= 1;
        assert(cap.changed == 3 && !cap.count && !archive.used);
        assert(!capture(4, followingFinger, {}));
        for (unsigned i = 0; i < 8; ++i) {
            storeWord(header + 2, uint16_t(i - 1), 2); // wrap to zero
            frame[1] = (i & 1) ? 10 : 0;
            frame[1 + 65] = uint8_t(0xa0 + i);
            frame[1 + 79] = uint8_t(0xe0 + i);
            frame[NVT_THP_MATRIX_OFFSET + 7] = (i & 2) ? 9 : 0;
            peek.assign(header, header + NVT_THP_PEEK_LEN);
            assert(capture(10 + i, frame, i & 4 ? peek : Bytes{}));
            const auto &f = cap.frames[i];
            assert(f.event_len == 80 && f.event[65] == 0xa0 + i && f.event[79] == 0xe0 + i);
            assert(f.payload[7] == ((i & 2) ? 9 : 0) && f.fw_pid == fw.pid && f.timestamp_ns == 10 + i);
        }
        const auto used = archive.used;
        assert(!cap.armed && !capture(18, frame, peek) && archive.used == used);
        assert(replay(archive.bytes, used, replayed, size));
        assert(!memcmp(cap.frames, replayed.frames, sizeof cap.frames));
        char text[MUYU_PEN_CAPTURE_DUMP_BYTES];
        assert(muyu_pen_capture_format(&cap, text, sizeof text) < sizeof(text) - 1);
        assert(strstr(text, "#8 c=6 t=17") && strstr(text, "pid=1234 fw=56 event="));
        // A coherent header cannot cover a changed inner payload. Test both
        // envelope integrity and independent length/counter checks.
        assert(!replay(archive.bytes, used - 1, replayed, size));
        assert(!replay(archive.bytes, used + 1, replayed, size));
        assert(!replay(archive.bytes, kRecordHeader + size, replayed, size)); // cut at record boundary
        for (auto offset : {size_t(0), size_t(4), size_t(8), size_t(28), size_t(40), used - 1}) {
            archive.bytes[offset] ^= 1;
            assert(!replay(archive.bytes, used, replayed, size));
            archive.bytes[offset] ^= 1;
        }
        archive.bytes[28] ^= 1;
        storeWord(archive.bytes + 4, recordSum(archive.bytes + 8, kRecordHeader + size - 8), 4);
        assert(!replay(archive.bytes, used, replayed, size));
        archive.bytes[28] ^= 1;
        storeWord(archive.bytes + 4, recordSum(archive.bytes + 8, kRecordHeader + size - 8), 4);
        for (auto claimed : {size - 1, size + 1, size_t(0xffffffffu)}) {
            storeWord(archive.bytes + 16, claimed, 4);
            assert(!replay(archive.bytes, used, replayed, size));
        }
        muyu_pen_capture_arm(&cap, 1);
        cap.include_controls = 1;
        startArchive(archive, 1, 5);
        assert(capture(1, followingFinger, {}));
        assert(replay(archive.bytes, archive.used, replayed, size));
        assert(replayed.frames[0].nonzero_count == 0 && replayed.frames[0].data_type == 0);
        assert(!replay(nullptr, 0, replayed, size));
        assert(!replay(archive.bytes, kArchiveBytes + 1, replayed, size));
    }
}

static void testArmBarriers()
{
    CaptureGate gate{};
    const auto boot = gate.generation;
    assert(!gate.mayArm(boot, false, false));
    gate.controllerReady();
    assert(!gate.mayArm(boot, false, false));
    const auto beforeClose = gate.generation;
    assert(gate.mayArm(beforeClose, false, false));
    assert(gate.lid(true));
    const auto closed = gate.generation;
    assert(!gate.mayArm(beforeClose, false, false));
    assert(!gate.mayArm(closed, false, false)); // still lit with lid down
    assert(!gate.lid(true));
    assert(gate.lid(false));
    assert(!gate.mayArm(closed, false, false));
    assert(!gate.mayArm(beforeClose, false, false)); // close + open while allocating
    const auto reopened = gate.generation;
    assert(gate.mayArm(reopened, false, false));
    assert(!gate.mayArm(reopened, true, false) && !gate.mayArm(reopened, false, true));
    gate.interrupt(true);
    const auto duringReset = gate.generation;
    assert(!gate.mayArm(reopened, false, false));
    assert(!gate.mayArm(duringReset, false, false));
    gate.controllerReady();
    assert(!gate.mayArm(duringReset, false, false));
    assert(gate.mayArm(gate.generation, false, false));
    const auto beforeClear = gate.generation;
    gate.interrupt(false);
    assert(!gate.mayArm(beforeClear, false, false));
    assert(!gate.mayChange(beforeClear,false,false,false)); // stale clear after a concurrent arm
    assert(gate.mayChange(gate.generation,false,true,true));
    assert(!gate.mayChange(gate.generation,true,true,true));
}

static void testCaptureIsolation()
{
    constexpr Firmware fw{0x598f, 17, 1};
    const size_t width = NVT_THP_FRAME_LEN + kRecordHeader;
    MuyuPenSpiCapture cap{}, out{};
    Archive a{}, b{};
    auto record = [&](Archive &archive, uint64_t ns, Firmware firmware, uint16_t seq) {
        const auto frame = makeFrame(NVT_THP_FRAME_LEN, seq, 4, 29);
        return observe(cap, &archive, firmware, ns, frame.data(), frame.size(), nullptr, 0);
    };
    auto arm = [&](Archive &archive, uint64_t ns, unsigned epoch) {
        muyu_pen_capture_arm(&cap, 2);
        startArchive(archive, ns, epoch);
    };
    arm(a, 1, 21);
    assert(record(a, 10, fw, 1) && record(a, 20, fw, 2));
    interruptCapture(cap, &a); // sealed pre-sleep window remains readable
    assert(replay(a.bytes, a.used, out));
    for (auto changed : {Firmware{0x598e, 17, 1}, Firmware{0x598f, 18, 1}, Firmware{0x598f, 17, 2}}) {
        arm(b, 1, 22);
        assert(record(b, 12, fw, 1) && !record(b, 31, changed, 2));
        assert(!cap.armed && !cap.count && !b.used);
    }
    arm(b, 1, 23);
    assert(record(b, 20, fw, 1));
    interruptCapture(cap, &b);
    assert(!b.used && !cap.armed && !record(b, 21, fw, 2));
    arm(b, 21, 24);
    assert(!record(b, 20, fw, 1));
    arm(b, 1, 25);
    assert(record(b, 11, fw, 1) && record(b, 21, fw, 2));
    assert(replay(b.bytes, b.used, out));
    // The two halves are individually intact with plausible counter and time.
    memcpy(b.bytes, a.bytes, width);
    assert(!replay(b.bytes, b.used, out) && !out.count);
    auto *second = b.bytes + width;
    auto recheck = [&] {
        storeWord(second + 4, recordSum(second + 8, width - 8), 4);
        assert(!replay(b.bytes, b.used, out) && !out.count);
    };
    storeWord(second + 40, 21, 4);
    recheck(); // reused ID but different preceding record
    memcpy(second, a.bytes + width, width);
    second[23] ^= 1;
    recheck(); // firmware type mismatch even with valid checksum
    memcpy(second, a.bytes + width, width);
    storeWord(second + 32, 2, 8);
    recheck(); // different arm timestamps
    memcpy(second, a.bytes + width, width);
    b.bytes[3] = '1';
    assert(!replay(b.bytes, b.used, out)); // old unbound capture
}

static void testReports()
{
    for (uint8_t n : {2, 14}) {
        const PressureReport descriptor{5, n}; // synthetic, no live wire-layout claim
        uint16_t value = 900;
        uint8_t bare[14]{5, 1};
        uint8_t withId[15]{5, 5, 1};
        assert(pressureLE(descriptor, 5, bare, n, MUYU_PEN_MODEL_M80P, value) && value == 261);
        assert(pressureLE(descriptor, 5, withId, n + 1, MUYU_PEN_MODEL_M80P, value) && value == 261);
        assert(!pressureLE(descriptor, 6, bare, n, MUYU_PEN_MODEL_M80P, value));
        assert(!pressureLE(descriptor, 5, bare, n - 1, MUYU_PEN_MODEL_M80P, value));
        withId[0] = 4;
        assert(!pressureLE(descriptor, 5, withId, n + 1, MUYU_PEN_MODEL_M80P, value));
        bare[1] = 0x20;
        assert(!pressureLE(descriptor, 5, bare, n, MUYU_PEN_MODEL_M80P, value));
        assert(pressureLE(descriptor, 5, bare, n, MUYU_PEN_MODEL_P81C, value) && value == 8197);
    }
}

static void testPairing()
{
    constexpr uint64_t ms = 1000000;
    for (const auto model : {MUYU_PEN_MODEL_M80P, MUYU_PEN_MODEL_P81C}) {
        for (auto rotation : {0u, 90u, 180u, 270u}) {
            for (unsigned limit : {0u, 8u}) {
                PenPairing state;
                PenTracker tracker;
                std::vector<PenEvent> events;
                MuyuPenSpiCapture diag{};
                muyu_pen_capture_arm(&diag, limit);
                uint64_t now = 5 * ms;
                auto record = [&](PenEvent e) { events.push_back(e); };
                auto move = [&](PenSample sample) { tracker.frame(mapPen(sample, rotation), now / ms, 400, record); };
                auto leave = [&]() { tracker.leave(record); };
                assert(!state.begin(0, 77, model, 80 * ms));
                assert(state.begin(4, 77, model, 80 * ms));
                assert(!state.pressure(3, 77, now, now, 50, move)); // retired generation
                assert(!state.pressure(4, 78, now, now, 50, move)); // duplicate collection
                assert(!state.pressure(4, 77, now + 1, now, 50, move));
                assert(!state.pressure(4, 77, 1, now, uint16_t(pressureMax(model) + 1), move));
                uint16_t seq = 0xfffc;
                for (int x : {0, kXMax}) for (int y : {0, kYMax}) {
                    now += ms;
                    assert(state.position(4, now, now, ++seq, true, true, false,
                                          {{x, y}, {0, 0, 0, 0}}, move, leave));
                    assert(!tracker.isDown() && events.back().sample.point.x == x && events.back().sample.point.y == y);
                }
                for (unsigned i = 1; i <= 12; ++i) {
                    auto frame = makeFrame(5417, i, 29, 29);
                    now += 4 * ms;
                    // The qualified-coordinate fixture is independent of untrusted raw observation.
                    assert(observe(diag, nullptr, {}, now, frame.data(), frame.size(), nullptr, 0) == (i <= limit));
                    const uint16_t p = i == 1 ? 1 : uint16_t(pressureMax(model));
                    assert(state.pressure(4, 77, now - ms, now, p, move));
                    assert(!state.pressure(4, 77, now - ms, now, 0, move));
                    auto point = PenSample{{int32_t(1000 + i), 2000}, {kBarrel, 0, 10, -20}};
                    assert(state.position(4, now, now, ++seq, true, true, true, point, move, leave));
                    assert(events.back().right && events.back().kind == (i == 1 ? PenEvent::Down : PenEvent::Drag));
                    assert(events.back().sample.axes.pressure == (i == 1 ? (model == MUYU_PEN_MODEL_M80P ? 2 : 1) : kPressureMax));
                    assert(events.back().sample.axes.tiltX == mapPen(point, rotation).axes.tiltX);
                    assert(!state.position(4, now + 1, now + 1, seq, true, true, true, point, move, leave));
                }
                assert(diag.count == limit && tracker.isDown());
                assert(!state.begin(5, 100, model, 80 * ms)); // require a clean disconnect
                assert(!state.position(4, now + 1, now + 1, uint16_t(seq - 1), true, true, true, {}, move, leave));
                assert(!state.position(4, now + 1, now + 1, uint16_t(seq + 1), true, true, true,
                                       {{-1, 0}, {}}, move, leave));
                now += ms;
                assert(!state.position(4, now, now, ++seq, false, true, true, {}, move, leave));
                assert(tracker.isDown()); // one invalid sample doesn't move or release
                assert(state.pressure(4, 77, now, now, 0, move));
                assert(!tracker.isDown() && events.back().kind == PenEvent::Up &&
                       events.back().sample.point.x == 1012 && !events.back().sample.axes.pressure);
                state.expire(now + kPenGoneMs * ms, leave);
                assert(events.back().kind == PenEvent::Leave && !tracker.isNear());
                const size_t prior = events.size();
                state.expire(now + 1000 * ms, leave);
                assert(events.size() == prior);
                now += 1100 * ms;
                assert(!state.pressure(4, 77, now - 80 * ms, now, 500, move));
                assert(state.pressure(4, 77, now, now, 500, move));
                assert(state.position(4, now, now, ++seq, true, true, true, {}, move, leave));
                assert(tracker.isDown());
                state.expire(now + 80 * ms, leave);
                assert(events.back().kind == PenEvent::Leave && events[events.size() - 2].kind == PenEvent::Up);
                now += 120 * ms;
                assert(state.begin(5, 100, model, 80 * ms));
                assert(!state.pressure(4, 77, now, now, 800, move));
                assert(state.position(5, now, now, ++seq, true, true, true, {}, move, leave));
                assert(!tracker.isDown());
                assert(state.pressure(5, 100, now, now, 800, move));
                now += ms;
                assert(state.position(5, now, now, ++seq, true, true, true, {}, move, leave));
                assert(tracker.isDown());
                state.leave(now, leave); // lid, link teardown, reset, panel blank
                state.reset();
                assert(!state.position(5, now, now, 0, true, true, true, {}, move, leave));
                assert(!tracker.isNear());
            }
        }
    }
}

int main(int argc, char **argv)
{
    if (argc == 2 || (argc == 3 && !strcmp(argv[2], "--raw"))) {
        const int fd = open(argv[1], O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) { perror("open MPN2"); return 2; }
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (st.st_mode & (S_IRWXG | S_IRWXO)) ||
            st.st_uid != geteuid() || st.st_size <= 0 || uint64_t(st.st_size) > kArchiveBytes) {
            close(fd);
            fprintf(stderr, "Expected a bounded, private MPN2 regular file owned by this user\n");
            return 2;
        }
        FILE *file = fdopen(fd, "rb");
        if (!file) { close(fd); return 2; }
        Bytes bytes(kArchiveBytes + 1);
        size_t got = fread(bytes.data(), 1, bytes.size(), file);
        bool complete = !ferror(file) && feof(file) && got == size_t(st.st_size);
        fclose(file);
        MuyuPenSpiCapture capture{};
        if (!complete || !replay(bytes.data(), got, capture)) {
            fprintf(stderr, "Invalid or incomplete MPN2 capture\n");
            return 1;
        }
        if (argc == 3) {
            char summary[MUYU_PEN_CAPTURE_DUMP_BYTES];
            muyu_pen_capture_format(&capture, summary, sizeof summary);
            puts(summary);
        } else {
            printf("MPN2 complete: frames=%u controls=%u bytes=%zu. Payload hidden.\n",
                   unsigned(capture.count), unsigned(capture.include_controls), got);
        }
        return 0;
    }
    if (argc != 1) return 2;
    testEvidence();
    testCaptureIsolation();
    testArmBarriers();
    testReports();
    testPairing();
    puts("pen_observation_host: MPN2 integrity, same-frame capture, BLE timing, stroke and release PASS (synthetic)");
}
