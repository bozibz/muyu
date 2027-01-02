// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline O81 transport and signal tests. Build inputs independently of the
// decoder, in SPI buffer order. No vendor binaries, saved traces or hardware.
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>
#include "PenSignal.h"

namespace {
using namespace muyutouch::stylus::o81;
using muyutouch::stylus::Firmware;
using Frame = std::array<uint8_t, 5433>;
using Matrix = std::array<int16_t, 2400>;
constexpr Firmware csot{0x598f, 0x11, 1};
constexpr unsigned prefix = 257; // offset byte, then 256-byte event region
constexpr unsigned starts[] = {100, 1060, 2020, 2980};
constexpr Plane planes[] = {Plane::tipX, Plane::tipY, Plane::ringX, Plane::ringY};
static_assert(NVT_THP_FRAME_LEN == 5417 && NVT_THP_PEN_FRAME_LEN == 5433);

void put16(uint8_t *dst, uint16_t n) {
    dst[0] = uint8_t(n);
    dst[1] = uint8_t(n >> 8);
}

void put32(uint8_t *dst, uint32_t n) {
    put16(dst, uint16_t(n));
    put16(dst + 2, uint16_t(n >> 16));
}

void seal(Frame &f, unsigned words = 0x509) {
    auto *h = f.data() + prefix;
    assert(words <= 0x509);
    uint16_t check = 0;
    for (unsigned i = 20; i < 20 + words * 4; ++i)
        check = uint16_t(check - (uint32_t(h[i]) << (8 * (i % 2))));
    put32(h + 4, check);
    put32(h + 8, words);
    put32(h + 12, ~uint32_t(check));
    put32(h + 16, ~words);
}

Frame makeFrame(uint16_t count = 0x53a9, unsigned q = 1) {
    Frame f{};
    std::fill(f.begin() + 1, f.begin() + prefix, uint8_t(0x17));
    auto *h = f.data() + prefix;
    put16(h + 2, count);
    h[21] = 0x3f;
    h[24] = 4;
    h[25] = 2;
    put16(h + 28, 0x7531);
    put16(h + 44, 5176);
    put16(h + 46, 5176);
    put16(h + 52, 240);
    h[56] = 29;
    auto *p = h + 64;
    put16(p, 0x6111);
    put16(p + 2, 0xbb88);
    p[7] = 12;
    p[8] = 40;
    p[9] = 60;
    p[10] = 8;
    p[11] = uint8_t(q);
    put16(p + 12, 1200);
    p[15] = 0xff;
    p[16] = 1;
    p[17] = 0x20;
    put16(p + 18, 2);
    put16(p + 20, 285);
    put16(p + 22, 701);
    put16(p + 26, 174);
    put16(p + 28, 602);
    for (unsigned i = 0; i < 600; ++i)
        put16(h + 3960 + 2*i, uint16_t(int(q * 600 + i) - 2000));
    auto *tail = h + 5160;
    tail[7] = p[17];
    put16(tail + 8, 285);
    put16(tail + 10, 174);
    seal(f);
    return f;
}

Packet parse(const Frame &f) {
    Packet p;
    assert(decode(csot, f.data(), f.size(), p) == Result::pen);
    assert(p.header == f.data() + prefix);
    return p;
}

void expect(const Frame &f, Result expected, size_t bytes = 5433, Firmware fw = csot) {
    Packet out{};
    out.header = f.data();
    out.quarter = 4;
    assert(decode(fw, f.data(), bytes, out) == expected);
    if (expected != Result::pen) assert(!out.header && !out.quarter && !estimate(out, MUYU_PEN_MODEL_M80P).inRange());
}

void wireLayout() {
    Frame f = makeFrame();
    auto *h = f.data() + prefix;
    Packet p = parse(f);
    assert(p.counter == 0x53a9 && p.frameNumber == 0x7531 && p.mode == 4);
    assert(p.dropNumber == 0x6111 && p.penNumber == 0xbb88 && p.quarter == 1);
    assert(p.tipFrequency == 285 && p.tipNoise == 701 && p.ringFrequency == 174 && p.ringNoise == 602);
    assert(p.packedFrequency == 0x20 && p.hover);
    assert(decodeHeader(csot, h, 5176, p) == Result::pen);
    assert(decodeHeader(csot, nullptr, 5176, p) == Result::badLength && !p.header);
    assert(decode(csot, nullptr, 5433, p) == Result::badLength);
    for (const auto fw : {Firmware{0x5990,0x11,1}, Firmware{0x598f,0x10,1}, Firmware{0x598f,0x11,0}, Firmware{}})
        expect(f, Result::unsupportedFirmware, f.size(), fw);

    // The legacy 5417 transfer is missing 16 protected bytes. Even a
    // single missing byte must be rejected before any access past the end.
    for (size_t size : {size_t(0),size_t(1),size_t(257),size_t(4217),size_t(5137),
                        size_t(5417),size_t(5432),size_t(5434),SIZE_MAX})
        expect(f, Result::badLength, size);
    std::vector<uint8_t> shortBuffer(f.begin(), f.end() - 1);
    assert(decode(csot, shortBuffer.data(), shortBuffer.size(), p) == Result::badLength);
    std::array<uint8_t,64> peek{};
    std::copy_n(h,64,peek.begin());
    assert(decode(csot, f.data(), f.size(), p, peek.data(), 64) == Result::pen);
    assert(decode(csot, f.data(), f.size(), p, peek.data(), 63) == Result::badLength);
    assert(decode(csot, f.data(), f.size(), p, nullptr, 64) == Result::badLength);
    for (unsigned i = 0; i < 64; ++i) {
        peek[i] ^= 1;
        assert(decode(csot, f.data(), f.size(), p, peek.data(), 64) == Result::changed);
        peek[i] ^= 1;
    }
    f[0] = 1;
    expect(f, Result::badHeader);
    f[0] = 0;
    h[0] = 0xff; // kernel recovery sentinel, never a stylus observation
    expect(f, Result::badHeader);
    h[0] = 0;
    for (unsigned i : {4u,5u,8u,9u,10u,11u,12u,13u,16u,17u,18u,19u}) {
        h[i] ^= 1;
        expect(f, Result::badHeader);
        h[i] ^= 1;
    }
    for (uint32_t marker : {1u, 0x3d5u, 0x4bfu, 0x508u, 0x50au, 0x40000509u, 0xfffffffeu}) {
        put32(h + 8, marker);
        put32(h + 16, ~marker);
        expect(f, Result::badLength);
    }
    for (uint32_t marker : {0u, UINT32_MAX}) {
        put32(h + 8, marker);
        put32(h + 16, ~marker);
        expect(f, Result::badHeader);
    }
    for (unsigned i : {7u, 8u, 9u, 10u, 11u, 12u, 13u}) {
        f = makeFrame();
        h[64+i] = 0;
        seal(f);
        expect(f, i < 11 ? Result::badShape : Result::badQuarter);
    }
    for (uint8_t q : {5, 255}) {
        f = makeFrame(11,q);
        expect(f, Result::badQuarter);
    }
    f = makeFrame();
    h[24] = 29;
    for (unsigned inner = 0; inner <= 255; ++inner) {
        h[56] = uint8_t(inner);
        seal(f);
        if (inner == 29) expect(f, Result::pen);
        else expect(f, Result::other);
    }
    // A genuine finger transfer can be short or padded. The finger-data
    // checksum stops at byte 4880, regardless of the transport padding.
    h[24] = 4;
    h[56] = 3;
    seal(f,0x4bf);
    expect(f, Result::other,5137);
    expect(f, Result::other);
    for (size_t size : {5137u,5417u,5433u})
        assert(ordinaryFinger(csot,f.data(),size,h,64));
    for (unsigned type=0;type<256;++type) {
        h[56]=uint8_t(type);
        seal(f,0x4bf);
        assert(ordinaryFinger(csot,f.data(),f.size())==(type==3 || type==14));
    }
    h[56] = 3;
    seal(f,0x4bf);
    h[4880] ^= 1;
    expect(f, Result::other);
    assert(ordinaryFinger(csot,f.data(),f.size()));
    h[4879] ^= 1;
    expect(f, Result::badChecksum);
    assert(!ordinaryFinger(csot,f.data(),f.size()));
    f = makeFrame();
    h[56] ^= 1;
    assert(!ordinaryFinger(csot,f.data(),f.size()));
    h[56] = 3;
    seal(f);
    assert(!ordinaryFinger(csot,f.data(),f.size())); // wrong length even with a valid sum
    seal(f,0x4bf);
    h[0] = 0xff;
    assert(!ordinaryFinger(csot,f.data(),f.size()));
}

void verifySamples() {
    auto f = makeFrame();
    for (unsigned plane = 0; plane < 4; ++plane) {
        auto *data = f.data() + prefix + starts[plane];
        for (unsigned i = 0; i < 480; ++i)
            put16(data + 2*i, uint16_t(int(1000*plane + i) - 1800));
    }
    seal(f);
    Packet p = parse(f);
    int32_t value = 0;
    for (unsigned plane = 0; plane < 4; ++plane) {
        const unsigned cols = plane % 2 ? 60 : 12, rows = 480/cols;
        for (unsigned i = 0; i < 480; ++i) {
            assert(p.sample(planes[plane],i/cols,i%cols,value));
            assert(value == int(1000*plane + i) - 1800);
        }
        assert(!p.sample(planes[plane],rows,0,value) && !p.sample(planes[plane],0,cols,value));
        assert(!p.sample(planes[plane],UINT32_MAX,UINT32_MAX,value));
        auto *data = f.data() + prefix + starts[plane];
        put16(data, 0x8000);
        put16(data + 958, 0x7fff);
        seal(f);
        p = parse(f);
        assert(p.sample(planes[plane],0,0,value) && value == -32768);
        assert(p.sample(planes[plane],rows-1,cols-1,value) && value == 32767);
    }
    assert(!p.sample(Plane(4),0,0,value) && !Packet{}.sample(Plane::tipX,0,0,value));
}

void quarterAssembly() {
    Matrix a{}, b{};
    FingerQuarters quarters;
    auto append = [&](unsigned q, unsigned stamp, int16_t *dst, unsigned n = 2400) {
        const auto f = makeFrame(uint16_t(stamp),q);
        return quarters.append(parse(f), dst, n);
    };
    for (const unsigned start : {0u, 123u, 65534u}) {
        for (unsigned q = 1; q <= 4; ++q)
            assert(append(q,start+q-1,a.data()) == (q == 4));
        for (unsigned i = 0; i < a.size(); ++i) assert(a[i] == int(i) - 1400);
    }
    // Firmware freezes the fourth quarter and its frame number at Q1.
    // The intervening live frame numbers may move independently.
    for (bool stale : {true,false}) {
        quarters.reset();
        for (unsigned q = 1; q <= 4; ++q) {
            auto f = makeFrame(uint16_t(q),q);
            const uint16_t number = (q == 1 || (q == 4 && !stale)) ? 0xffff : uint16_t(q-2);
            put16(f.data()+prefix+28,number);
            seal(f);
            assert(quarters.append(parse(f),a.data(),a.size()) == (!stale && q == 4));
        }
    }
    // Every permutation has index sum 10; only one can emit a matrix.
    std::array<unsigned,4> order{1,2,3,4};
    do {
        quarters.reset();
        for (unsigned i = 0; i < order.size(); ++i)
            assert(append(order[i],i,a.data()) == (i == 3 && std::is_sorted(order.begin(),order.end())));
    } while (std::next_permutation(order.begin(),order.end()));
    for (unsigned bad : {0u, 1u, 3u, 32767u}) {
        assert(!append(1,1,a.data()) && !append(2,bad,a.data()));
        assert(!append(3,3,a.data()) && !append(4,4,a.data()));
    }
    assert(!append(1,1,nullptr) && !append(1,1,b.data(),2399));
    assert(!append(1,1,a.data()) && !append(2,2,b.data()));
    assert(!append(3,3,b.data()) && !append(4,4,b.data()));
    assert(!append(1,1,a.data()) && !append(2,2,a.data()));
    quarters.reset();
    assert(!append(3,3,a.data()) && !append(4,4,a.data()));
    assert(!append(1,1,b.data()) && !append(2,2,b.data()));
    assert(!append(2,3,b.data()) && !append(3,4,b.data()) && !append(4,5,b.data()));
}

// Place a sample by physical node and lane, independently of Packet::sample.
void sample(Frame &f, unsigned i, unsigned node, unsigned lane, int value) {
    assert(i < 4 && value >= -32768 && value <= 32767);
    const unsigned at = (i % 2) ? 60*lane + node : 12*node + lane;
    assert(at < 480);
    put16(f.data() + prefix + starts[i] + 2*at, uint16_t(value));
}

void peak(Frame &f, unsigned i, unsigned node, unsigned lane) {
    const unsigned n = (i % 2) ? 60 : 40;
    sample(f,i,node,lane,3000);
    if (node) sample(f,i,node-1,lane,150);
    if (node+1 < n) sample(f,i,node+1,lane,150);
}

Estimate position(Frame &f, MuyuPenModel model = MUYU_PEN_MODEL_M80P) {
    seal(f);
    return estimate(parse(f), model);
}

void projection() {
    Frame f = makeFrame();
    auto e = position(f);
    assert(!e.inRange() && !e.hasRing()); // flags and a valid finger quarter alone
    peak(f,2,20,5);
    peak(f,3,30,3);
    assert(!position(f).inRange());
    peak(f,0,17,4);
    assert(!position(f).inRange());
    peak(f,1,27,2);
    e = position(f);
    assert(e.inRange() && e.hasRing());
    assert(e.x.position == 9350 && e.y.position == 14670);
    assert(e.ringX.position == 10940 && e.ringY.position == 16260);

    // An event-prefix change, a different finger quarter, or a ring-plane
    // change must not move either tip axis.
    f[65] ^= 0xff;
    for (unsigned i = 3960; i < 5160; ++i) f[prefix+i] ^= 0x5a;
    std::fill_n(f.data()+prefix+2020,1920,uint8_t(0));
    auto independent = position(f);
    assert(independent.inRange() && !independent.hasRing());
    assert(independent.x.position == e.x.position && independent.y.position == e.y.position);

    // Traverse the whole sensor grid for each pen profile. Interior symmetric
    // peaks retain their node centre. Check both edges and all lane indices.
    for (auto model : {MUYU_PEN_MODEL_M80P, MUYU_PEN_MODEL_P81C}) {
        int32_t lastX = -1;
        for (unsigned x = 0; x < 40; ++x) {
            int32_t lastY = -1;
            for (unsigned y = 0; y < 60; ++y) {
                f = makeFrame();
                peak(f,0,x,y%12);
                peak(f,1,y,x%8);
                auto pos = position(f,model);
                assert(pos.inRange() && !pos.hasRing());
                assert(pos.x.node == x && pos.x.lane == y%12 && pos.y.node == y && pos.y.lane == x%8);
                assert(pos.x.position >= 0 && pos.x.position < 21360 && pos.y.position >= 0 && pos.y.position < 32000);
                if (x && x < 39) assert(pos.x.position == nvt_touch_row_center(int(x)) * 10);
                else if (!x) assert(pos.x.position < 270);
                else assert(pos.x.position > 21090);
                if (y && y < 59) assert(pos.y.position == nvt_touch_column_center(int(y)) * 10);
                else if (!y) assert(pos.y.position < 270);
                else assert(pos.y.position > 31730);
                if (!y) {
                    assert(pos.x.position > lastX);
                    lastX = pos.x.position;
                } else assert(pos.x.position == lastX);
                assert(pos.y.position > lastY);
                lastY = pos.y.position;
            }
        }
    }
    // Vary the sub-pitch slope without moving the highest node.
    for (auto model : {MUYU_PEN_MODEL_M80P, MUYU_PEN_MODEL_P81C}) {
        int32_t previous = -1;
        for (int delta = -600; delta <= 600; delta += 50) {
            f = makeFrame();
            peak(f,0,17,4);
            peak(f,1,27,2);
            sample(f,0,16,4,900-delta);
            sample(f,0,18,4,900+delta);
            const auto pos = position(f,model);
            assert(pos.inRange() && pos.x.position > previous && pos.y.position == 14670);
            assert(pos.x.position >= 9085 && pos.x.position <= 9615);
            previous = pos.x.position;
        }
    }
}

void interference() {
    auto f = makeFrame();
    peak(f,1,12,0);
    sample(f,0,4,2,199);
    assert(!position(f).inRange());
    sample(f,0,4,2,200);
    assert(position(f).inRange());
    // Distinct, equally strong peaks cannot identify a unique position,
    // including when a secondary peak is outside the selected lane.
    for (unsigned lane : {2u,8u}) {
        f = makeFrame();
        peak(f,1,12,0);
        peak(f,0,4,2);
        peak(f,0,22,lane);
        assert(!position(f).inRange());
    }
    f = makeFrame();
    peak(f,1,12,0);
    peak(f,0,4,2);
    peak(f,0,4,3);
    assert(position(f).inRange()); // same point split over adjacent lanes
    for (int pedestal : {-32768,-2000,0,2000,32767}) {
        f = makeFrame();
        for (unsigned i = 0; i < 480; ++i)
            put16(f.data()+prefix+100+2*i,uint16_t(pedestal));
        peak(f,1,12,0);
        assert(!position(f).inRange());
    }
    // With a negative pedestal, a corrected neighbour may already exceed
    // the uncorrected peak. Compare both samples in the same domain.
    f = makeFrame();
    for (unsigned i = 0; i < 40; ++i) sample(f,0,i,11,-2000);
    sample(f,0,10,11,900);
    sample(f,0,11,11,1000);
    peak(f,1,59,7);
    const auto corrected = position(f);
    assert(corrected.inRange() && corrected.x.node == 11);
}

void boundedInput() {
    Frame f = makeFrame();
    std::mt19937 random(36532);
    // Single-bit errors anywhere in the checked payload are visible. The
    // leading 20 bytes have a separate complement and peek contract.
    for (unsigned i = 20; i < 5176; ++i) {
        const uint8_t mask = uint8_t(1u << (random() & 7));
        f[prefix+i] ^= mask;
        expect(f, Result::badChecksum);
        f[prefix+i] ^= mask;
    }
    for (unsigned n = 0; n < 512; ++n) {
        for (unsigned i = 100; i < 3940; i += 2) put16(f.data()+prefix+i,uint16_t(random()));
        for (auto model : {MUYU_PEN_MODEL_M80P, MUYU_PEN_MODEL_P81C}) {
            const auto e = position(f,model);
            if (e.x.valid) assert(e.x.node < 40 && e.x.lane < 12 && e.x.position >= 0 && e.x.position < 21360);
            if (e.y.valid) assert(e.y.node < 60 && e.y.lane < 8 && e.y.position >= 0 && e.y.position < 32000);
            if (e.hasRing()) assert(e.ringX.position >= 0 && e.ringX.position <= 21359 &&
                                    e.ringY.position >= 0 && e.ringY.position <= 31999);
        }
    }
}
} // namespace

int main() {
    wireLayout();
    verifySamples();
    quarterAssembly();
    projection();
    interference();
    boundedInput();
    std::puts("pen_packet_host: synthetic O81 SPI, 4 planes, 24 permutations, 4800 grid points, 5156 byte flips PASS");
}
