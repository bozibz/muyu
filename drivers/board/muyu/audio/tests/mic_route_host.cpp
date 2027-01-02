// SPDX-License-Identifier: BSD-2-Clause-Patent
// No codec, MMIO or DSP execution. Use production packet builders, ring
// copies and channel math, and only synthetic markers in host memory.
#include "capture/MicRouteMuyu.h"
#include "AudioGpr.h"
#include "CaptureQuality.h"
#include "SpeakerMix.h"
#include "output/AudioTap.h"
#include "reach/PianoGpr.h"
#include <cassert>
#include <cstdio>
#include <cstring>

namespace {
using namespace muyucapture::audit;
namespace reg = muyucapture::wcd9395_reg;
using muyuaudio::AudioGpr;

unsigned u16(const uint8_t *p) { return p[0] | unsigned(p[1]) << 8; }

struct Packet {
    uint8_t data[GPR_MAX_PACKET]{};
    uint32_t size = 0;

    const uint8_t *find(uint32_t module, uint32_t param, unsigned minimum) const {
        GprPacket p{};
        if (!size || size > sizeof data || gpr_decode(data, size, &p) != GprOk ||
            p.size != size || p.opcode != AR_OP_SET_CFG || p.payload_bytes < 16 ||
            AudioGpr::word(p.payload+12) != p.payload_bytes-16) return nullptr;
        const uint8_t *match = nullptr;
        for (unsigned i = 16; i < p.payload_bytes; ) {
            if (p.payload_bytes-i < 16) return nullptr;
            const uint8_t *q = p.payload+i;
            const auto n = AudioGpr::word(q+8);
            if (n > p.payload_bytes-i-16) return nullptr;
            if (AudioGpr::word(q) == module && AudioGpr::word(q+4) == param) {
                if (match || n < minimum) return nullptr;
                match = q+16;
            }
            i += 16+n;
        }
        return match;
    }
};

void inputPlan() {
    constexpr auto now = current();
    constexpr auto path = inspect(now);
    static_assert(path.valid && path.adcs == 9 && path.decimators == 3);
    static_assert(path.ports[0] == 9 && !path.ports[1] && !path.ports[2]);
    static_assert(now.lanes[0].amic == 1 && now.lanes[1].amic == 5);
    static_assert(board::tx_lane[board::tx_port_mapping[0]-1] == 1 &&
                  board::tx_sample_interval[board::tx_port_mapping[0]-1] == 1);
    static_assert(board::micbias_mv == 2750);
    static_assert(reg::txAmicMuxReg(now.lanes[0].adc) == 0x3127 &&
                  reg::txAmicMuxReg(now.lanes[1].adc) == 0x3128);
    for (unsigned i = 0; i < now.count; ++i) {
        const auto &p = now.lanes[i];
        const unsigned v = reg::amicMuxCode(p.adc, p.amic) << reg::txAmicMuxShift(p.adc);
        assert(v == (i ? 0x20u : 1u));
    }
    ArMicPlan plan{};
    ar_mic_defaults(&plan);
    assert(matchesCurrent(now, plan));
    for (const Layout &other : {handset, voiceAssist, voip, dualAdc}) {
        assert(inspect(other).valid && !matchesCurrent(other, plan));
    }
    assert(inspect(voiceAssist).adcs == path.adcs && inspect(voiceAssist).decimators == path.decimators);
    assert(inspect(voiceAssist).ports[0] == 0 && inspect(dualAdc).microphones == path.microphones);
    assert(inspect(dualAdc).adcs == 15); // four ADC paths, only two distinct analog inputs
    auto wrong = now;
    wrong.lanes[1].selector = voiceAssist.lanes[1].selector;
    assert(!inspect(wrong).valid); // isolated mixer index substitution
    wrong = now;
    wrong.lanes[1].dec = wrong.lanes[0].dec;
    assert(!inspect(wrong).valid);
    wrong = now;
    wrong.lanes[1].bias = 3;
    assert(!inspect(wrong).valid);
    wrong = now;
    wrong.lanes[1].adc = 0;
    assert(!inspect(wrong).valid);
    wrong = now;
    wrong.lanes[0] = now.lanes[1];
    wrong.lanes[1] = now.lanes[0];
    assert(inspect(wrong).valid && !matchesCurrent(wrong, plan));
    for (unsigned fault = 0; fault != 4; ++fault) {
        auto broken = plan;
        if (fault == 0) broken.stream.channels = 1;
        if (fault == 1) broken.device.bits = 32;
        if (fault == 2) broken.channel_mask = path.adcs;
        if (fault == 3) broken.device.rate = 16000;
        assert(!matchesCurrent(now, broken));
    }

    Packet cmd;
    cmd.size = ar_config_mic_device(cmd.data, sizeof cmd.data, 1, 7, &plan.device, plan.channel_mask);
    const auto *dev = cmd.find(AR_IID_MIC_DMA, 0x08001017, 12);
    const auto *dma = cmd.find(AR_IID_MIC_DMA, 0x08001063, 12);
    assert(dev && AudioGpr::word(dev) == PIANO_AUDIO_RATE && u16(dev+4) == 16 && u16(dev+6) == now.count);
    assert(dma && AudioGpr::word(dma) == 1 && AudioGpr::word(dma+4) == 4 &&
           AudioGpr::word(dma+8) == path.decimators); // RXTX, TX3, DEC0+1
    --cmd.size;
    assert(!cmd.find(AR_IID_MIC_DMA, 0x08001063, 12));

    cmd.size = ar_config_capture_stream(cmd.data, sizeof cmd.data, 1, 8, &plan.stream);
    const auto *mfc = cmd.find(AR_IID_CAP_MFC, 0x08001024, 12);
    assert(mfc && AudioGpr::word(mfc) == PIANO_AUDIO_RATE && u16(mfc+4) == 16 && u16(mfc+6) == 2);
    assert(u16(mfc+8) == AR_CH_FL && u16(mfc+10) == AR_CH_FR);
    for (auto id : {AR_IID_CAP_CNV, AR_IID_CAP_ENC}) {
        const auto *fmt = cmd.find(id, 0x08001008, 30);
        assert(fmt && u16(fmt+12) == 16 && u16(fmt+16) == 16 && u16(fmt+22) == 1);
        assert(u16(fmt+26) == erhai_frontend::inputChannels && fmt[28] == AR_CH_FL && fmt[29] == AR_CH_FR);
    }
}

void syntheticDelivery() {
    // Markers distinguish the HAL's two interleaved channels. Neither
    // these tests nor historical aggregate counts establish physical L/R.
    constexpr unsigned n = PIANO_AUDIO_LEGACY_PERIOD_FRAMES;
    static_assert(n == 240 && erhai_frontend::inputChannels == 2);
    int16_t marker[2*n]{}, ring[2*n]{}, out[2*n]{};
    for (unsigned i = 0; i < n; ++i) {
        marker[2*i] = int16_t(i+1);
        marker[2*i+1] = -int16_t(i+201);
    }
    piano_audio_copy_to_ring(ring, n, n-7, marker, n, 2);
    piano_audio_copy_from_ring(out, ring, n, n-7, n, 2);
    assert(!std::memcmp(out, marker, sizeof marker));
    struct Tap { PianoTapHeader header; int16_t samples[PIANO_TAP_FRAMES*PIANO_TAP_CHANNELS]; };
    static_assert(sizeof(Tap) == PIANO_TAP_BYTES);
    static Tap tap{};
    auto *h = &tap.header;
    audio_tap_init(h);
    h->written = PIANO_TAP_FRAMES*2-11;
    const auto from = h->written;
    audio_tap_write2(h, marker, n, 32767, 0, 1);
    std::memset(out, 0, sizeof out);
    assert(!audio_tap_read(h, from, out, n, 1, 2*n));
    assert(!audio_tap_read(h, from, out, n, 2, 2*n-1));
    assert(audio_tap_read(h, from, out, n, 2, 2*n) && !std::memcmp(out, marker, sizeof marker));
    muyuaudio::StereoMeter pair{}, duplicate{}, missing{};
    assert(pair.add(out, n) && !std::strcmp(pair.signal(), "different"));
    for (unsigned i = 0; i < n; ++i) out[2*i+1] = out[2*i];
    assert(duplicate.add(out, n) && !std::strcmp(duplicate.signal(), "identical"));
    assert(pair.combined().nonzero == duplicate.combined().nonzero);
    for (unsigned i = 0; i < n; ++i) out[2*i+1] = 0;
    assert(missing.add(out, n) && !std::strcmp(missing.signal(), "right-silent"));
}

void playbackPlan() {
    ArSpeakerPlan plan{};
    ar_speaker_defaults(&plan);
    assert(plan.stream.channels == 4 && plan.stream.bits == 16 && plan.stream.rate == PIANO_AUDIO_RATE);
    assert(plan.slots.channels == 4 && plan.slots.bits == 32 && plan.slots.rate == PIANO_AUDIO_RATE);
    Packet cmd;
    cmd.size = ar_config_speaker_tdm(cmd.data, sizeof cmd.data, 1, 9, &plan.tdm, &plan.slots);
    const auto *tdm = cmd.find(AR_IID_SPK_TDM, 0x0800101b, 28);
    assert(tdm && AudioGpr::word(tdm) == 3 && AudioGpr::word(tdm+4) == 0 &&
           AudioGpr::word(tdm+12) == 15 && u16(tdm+16) == 4 && u16(tdm+18) == 32 &&
           u16(tdm+20) == 0 && u16(tdm+24) == 1);
    assert(AR_TDM_BIT_CLOCK == 6144000);
    const int16_t signal[] = {123,-456};
    // Left in BL,TR,TL,BR slot order, independently of amplifier index.
    constexpr unsigned leftMasks[] = {5, 9, 10, 6};
    for (unsigned angle = 0; angle < 360; angle += 90) {
        int16_t dst[4]{};
        muyuaudio::muyu_mix_stereo_to_tdm4(dst, signal, 1, ERHAI_OUTPUT_VOLUME_Q15_ONE, false,
                                          0, 0, angle);
        for (unsigned j = 0; j < 4; ++j)
            assert(dst[j] == signal[(leftMasks[angle/90] & (1u << j)) ? 0 : 1]);
    }
}

// Optional anonymous route descriptions for the XML cross-checker.
void report(const char *name, const Layout &r) {
    std::printf("\"%s\":[", name);
    for (unsigned i = 0; i < r.count; ++i) {
        const auto &p = r.lanes[i];
        std::printf("%s[%u,%u,%u,%u,%u,%u,%u]", i ? "," : "", p.amic,p.adc,p.bias,p.dec,
                    p.din,p.channelBit,p.selector);
    }
    std::printf("]");
}
} // namespace

int main(int argc, char **argv) {
    if (argc > 2 || (argc == 2 && std::strcmp(argv[1], "--json"))) return 2;
    inputPlan();
    syntheticDelivery();
    playbackPlan();
    if (argc == 1) {
        std::puts("Muyu digital routes, channel independence checks and speaker rotation passed");
        return 0;
    }
    std::printf("{");
    report("project", current());
    std::printf(",");
    report("handset-dmic-endfire", handset);
    std::printf(",");
    report("va-mic-dmic", voiceAssist);
    std::printf(",");
    report("speaker-tmic-multi", voip);
    std::printf(",");
    report("handset-stereo-dmic-ef", dualAdc);
    std::puts("}");
    return 0;
}
