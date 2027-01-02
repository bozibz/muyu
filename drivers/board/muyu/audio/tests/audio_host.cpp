// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <vector>

#include "AudioGpr.h"
#include "AudioRecovery.h"
#include "AmpBus.h"
#include "MuyuAudio.h"
#include "MuyuAudioAcf.h"
#include "MuyuSpeakerEq.h"
#include "SpeakerDrc.h"
#include "MuyuMicBoard.h"
#include "MuyuAdspGlink.h"
#include "PlaybackAmps.h"
#include "PlaybackAmpPolicy.h"
#include "SpeakerMix.h"
#include "SpeakerRoute.h"
#include "DpAudioScaffold.h"
#include "output/AudioCapture.h"
#include "output/AudioControl.h"
#include "output/AudioDataSource.h"
#include "output/AudioDeviceControls.h"
#include "output/AudioDriverHost.h"
#include "output/AudioPower.h"
#include "output/AudioTiming.h"
#include "output/OutputVolume.h"
#include "reach/AudioSequence.h"
#include "reach/PianoAudioReach.h"
#include "reach/PianoGpr.h"
#include "reach/StreamMap.h"

#include "SoundWireModel.h"
#define MUYU_CAPTURE_HOST_TEST 1
#include "capture/SoundWire.cpp"
#include "capture/Wcd9395CaptureSeq.h"

namespace {

void testOutputVolume() {
    assert(ERHAI_OUTPUT_VOLUME_FLOOR_DB == -58);
    assert(erhai_output_volume_q15(-5) == 0);
    assert(erhai_output_volume_q15(0) == 0);
    assert(erhai_output_volume_q15(1) == 41);
    assert(erhai_output_volume_q15(20) == 328);
    assert(erhai_output_volume_q15(50) == 2387);
    assert(erhai_output_volume_q15(60) == 4628);
    assert(erhai_output_volume_q15(100) == ERHAI_OUTPUT_VOLUME_Q15_ONE);
    assert(erhai_output_volume_q15(200) == ERHAI_OUTPUT_VOLUME_Q15_ONE);

    int32_t prev = -1;
    for (int i = 0; i <= ERHAI_OUTPUT_VOLUME_STEPS; ++i) {
        const int32_t v = erhai_output_volume_q15(i);
        assert(v > prev);
        prev = v;
    }

    assert(erhai_output_scale_sample(10000, 0) == 0);
    assert(erhai_output_scale_sample(10000, ERHAI_OUTPUT_VOLUME_Q15_ONE) == 10000);
    assert(erhai_output_scale_sample(-10000, ERHAI_OUTPUT_VOLUME_Q15_ONE) == -10000);
}

void testSpeakerMix() {
    using namespace muyuaudio;
    assert(muyu_clamp_atten(0x00) == kMinCoreAudioAtten);
    assert(muyu_clamp_atten(0x17) == kMinCoreAudioAtten);
    assert(muyu_clamp_atten(0x18) == 0x18);
    assert(muyu_clamp_atten(0x40) == 0x40);
    assert(muyu_clamp_atten(0x60) == 0x60);
    assert(kDefaultCoreAudioAtten == 0x18u);
    assert(muyu_clamp_atten(0x180) == 0x180);
    assert(muyu_clamp_atten(0x300) == kMaxCoreAudioAtten);

    const int16_t stereo[4] = {1200, -2400, 30000, -30000};
    int16_t tdm[8] = {};
    muyu_mix_stereo_to_tdm4(tdm, stereo, 2, ERHAI_OUTPUT_VOLUME_Q15_ONE);
    // Landscape verified: slot 0/2 = left (bottom-left, top-left); slot 1/3 = right (top-right, bottom-right)
    assert(tdm[0] == 1200 && tdm[2] == 1200);
    assert(tdm[1] == -2400 && tdm[3] == -2400);
    assert(tdm[4] == 30000 && tdm[6] == 30000);
    assert(tdm[5] == -30000 && tdm[7] == -30000);

    muyu_mix_stereo_to_tdm4(tdm, stereo, 2, ERHAI_OUTPUT_VOLUME_Q15_ONE, true);
    // Swapped L/R: slot 0/2 = right, slot 1/3 = left
    assert(tdm[0] == -2400 && tdm[2] == -2400);
    assert(tdm[1] == 1200 && tdm[3] == 1200);
    assert(tdm[4] == -30000 && tdm[6] == -30000);
    assert(tdm[5] == 30000 && tdm[7] == 30000);

    // 96-frame soft fade-in ramp
    int16_t rampStereo[98 * 2] = {};
    for (unsigned i = 0; i < 98; ++i) {
        rampStereo[2 * i] = 9600;
        rampStereo[2 * i + 1] = -9600;
    }
    int16_t rampTdm[98 * 4] = {};
    muyu_mix_stereo_to_tdm4(rampTdm, rampStereo, 98, ERHAI_OUTPUT_VOLUME_Q15_ONE, false, 0, kSoftRampFrames);
    assert(rampTdm[0] == 0 && rampTdm[1] == 0 && rampTdm[2] == 0 && rampTdm[3] == 0);
    for (unsigned i = 1; i < 96; ++i) {
        assert(rampTdm[4 * i + 0] > rampTdm[4 * (i - 1) + 0]);
        assert(rampTdm[4 * i + 2] > rampTdm[4 * (i - 1) + 2]);
        assert(rampTdm[4 * i + 1] < rampTdm[4 * (i - 1) + 1]);
        assert(rampTdm[4 * i + 3] < rampTdm[4 * (i - 1) + 3]);
    }
    assert(rampTdm[4 * 96 + 0] == 9600 && rampTdm[4 * 96 + 2] == 9600);
    assert(rampTdm[4 * 96 + 1] == -9600 && rampTdm[4 * 96 + 3] == -9600);
    assert(rampTdm[4 * 97 + 0] == 9600 && rampTdm[4 * 97 + 2] == 9600);
    assert(rampTdm[4 * 97 + 1] == -9600 && rampTdm[4 * 97 + 3] == -9600);

    // CoreAudioSessionPolicy deadline and sleep adjustment
    assert(CoreAudioSessionPolicy::nextWorkerDeadline(true, 0, true, false, 500) == 500);
    assert(CoreAudioSessionPolicy::nextWorkerDeadline(true, 0, true, false, 0) == 1);
    assert(CoreAudioSessionPolicy::nextWorkerDeadline(true, 1234, true, false, 500) == 1234);
    assert(CoreAudioSessionPolicy::nextWorkerDeadline(false, 0, true, true, 500) == 500);
    assert(CoreAudioSessionPolicy::nextWorkerDeadline(false, 0, true, false, 500) == 0);
    uint64_t d0 = 0, d1 = 1000;
    CoreAudioSessionPolicy::adjustDeadline(d0, 5000);
    CoreAudioSessionPolicy::adjustDeadline(d1, 5000);
    assert(d0 == 0 && d1 == 6000);

    muyu_mix_stereo_to_tdm4(tdm, stereo, 2, 0);
    for (int16_t s : tdm) assert(s == 0);

    // Channel gain composition (master * channel balance * mute)
    assert(muyu_channel_gain_q15(100, 100, false) == ERHAI_OUTPUT_VOLUME_Q15_ONE);
    assert(muyu_channel_gain_q15(50, 100, false) == 2387);
    assert(muyu_channel_gain_q15(100, 0, false) == 0);
    assert(muyu_channel_gain_q15(100, 100, true) == 0);
    assert(muyu_channel_gain_q15(50, 50, false) == (2387 * 2387) / ERHAI_OUTPUT_VOLUME_Q15_ONE);

    // Smooth gain interpolation: fade-in, mute fade-out, opposing L/R balance ramp, partial period continuity
    int16_t smoothIn[100 * 2] = {};
    for (unsigned i = 0; i < 100; ++i) {
        smoothIn[2 * i] = 9600;
        smoothIn[2 * i + 1] = -9600;
    }
    int16_t smoothOut[100 * 4] = {};
    muyu_mix_stereo_to_tdm4_smooth(smoothOut, smoothIn, 100, 0, ERHAI_OUTPUT_VOLUME_Q15_ONE,
                                   ERHAI_OUTPUT_VOLUME_Q15_ONE, 0, false, kSoftRampFrames);
    // Left ramps 0 -> 1 over 96 frames then holds +9600; Right fades 1 -> 0 then holds 0.
    for (unsigned i = 1; i < kSoftRampFrames; ++i) {
        assert(smoothOut[4 * i + 0] > smoothOut[4 * (i - 1) + 0]);
        assert(smoothOut[4 * i + 2] == smoothOut[4 * i + 0]);
        assert(smoothOut[4 * i + 1] > smoothOut[4 * (i - 1) + 1]);
        assert(smoothOut[4 * i + 3] == smoothOut[4 * i + 1]);
    }
    assert(smoothOut[4 * 96 + 0] == 9600 && smoothOut[4 * 96 + 2] == 9600);
    assert(smoothOut[4 * 96 + 1] == 0 && smoothOut[4 * 96 + 3] == 0);

    // Swapped L/R verification on smooth mixer
    muyu_mix_stereo_to_tdm4_smooth(smoothOut, smoothIn, 100, 0, ERHAI_OUTPUT_VOLUME_Q15_ONE,
                                   ERHAI_OUTPUT_VOLUME_Q15_ONE, 0, true, kSoftRampFrames);
    assert(smoothOut[4 * 96 + 0] == 0 && smoothOut[4 * 96 + 2] == 0);
    assert(smoothOut[4 * 96 + 1] == 9600 && smoothOut[4 * 96 + 3] == 9600);

    // Partial period ramp endpoint continuity
    assert(muyu_ramp_end_gain_q15(1000, 9000, 0, 96) == 1000);
    assert(muyu_ramp_end_gain_q15(1000, 9000, 48, 96) == 5000);
    assert(muyu_ramp_end_gain_q15(1000, 9000, 96, 96) == 9000);
    assert(muyu_ramp_end_gain_q15(1000, 9000, 480, 96) == 9000);
}

void testSlotTest() {
    using namespace muyuaudio;
    int16_t buf[480 * 4] = {};

    // Inaudible stays completely silent even inside tone window.
    assert(muyu_fill_slot_test_period(buf, 20, false) == -1);
    for (int16_t s : buf) assert(s == 0);

    // Warmup, inter-slot gaps, inter-round gap, and tail stay silent.
    const unsigned silentPeriods[] = {0u, 19u, 100u, 139u, 500u, 619u, 1100u, 1109u};
    for (unsigned p : silentPeriods) {
        assert(muyu_fill_slot_test_period(buf, p, true) == -1);
        for (int16_t s : buf) assert(s == 0);
    }

    // Verify smooth fade-in starting at 0 on first sample of first active period.
    assert(muyu_fill_slot_test_period(buf, kSlotTestWarmupPeriods, true) == 0);
    assert(buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 0);

    // Both rounds play slots 0, 1, 2, 3 in sequence with strict channel isolation.
    const unsigned checkPeriods[8] = {25u, 145u, 265u, 385u, 625u, 745u, 865u, 985u};
    for (unsigned idx = 0; idx < 8u; ++idx) {
        const unsigned expectedSlot = idx % 4u;
        assert(muyu_fill_slot_test_period(buf, checkPeriods[idx], true) == int(expectedSlot));
        int maxActive = 0;
        for (unsigned f = 0; f < 480u; ++f) {
            for (unsigned ch = 0; ch < 4u; ++ch) {
                const int v = buf[4u * f + ch];
                if (ch == expectedSlot) {
                    const int av = v < 0 ? -v : v;
                    if (av > maxActive) maxActive = av;
                } else {
                    assert(v == 0);
                }
            }
        }
        assert(maxActive > 5000 && maxActive <= 6144);
    }
}

void testControlAndTiming() {
    assert(piano_audio_control_decode(0, 1, 0) == 0);
    assert(piano_audio_control_decode(0, 1, 55) == 55);
    assert(piano_audio_control_decode(0, 1, 100) == 100);
    assert(piano_audio_control_decode(0, 1, 101) == -1);
    assert(piano_audio_control_decode(0, 2, 0) == 0);
    assert(piano_audio_control_decode(0, 2, 1) == 1);
    assert(piano_audio_control_decode(0, 2, 2) == -1);
    assert(piano_audio_control_decode(0, 3, 0) == 0);
    assert(piano_audio_control_decode(0, 3, 75) == 75);
    assert(piano_audio_control_decode(0, 4, 100) == 100);
    assert(piano_audio_control_decode(0, 4, 101) == -1);
    assert(piano_audio_control_decode(0, 5, 0) == -1);
    assert(piano_audio_control_decode(1, 3, 50) == -1);
    assert(piano_audio_control_decode(1, 4, 50) == -1);

    constexpr unsigned kRing = 8;
    int16_t ring[kRing * 2] = {};
    const int16_t src[6] = {1, 2, 3, 4, 5, 6};
    piano_audio_copy_to_ring(ring, kRing, 6, src, 3, 2);
    assert(ring[12] == 1 && ring[13] == 2);
    assert(ring[14] == 3 && ring[15] == 4);
    assert(ring[0] == 5 && ring[1] == 6);

    int16_t out[6] = {};
    piano_audio_copy_from_ring(out, ring, kRing, 6, 3, 2);
    assert(memcmp(out, src, sizeof src) == 0);

    piano_audio_zero_ring(ring, kRing, 6, 3, 2);
    for (int16_t v : ring) assert(v == 0);
}

void testSurveyAndLookup() {
    using namespace muyuaudio;
    assert(strcmp(kAmps[0].position, "top-left") == 0 && kAmps[0].address == 0x34);
    assert(strcmp(kAmps[1].position, "bottom-left") == 0 && kAmps[1].address == 0x35);
    assert(strcmp(kAmps[2].position, "top-right") == 0 && kAmps[2].address == 0x36);
    assert(strcmp(kAmps[3].position, "bottom-right") == 0 && kAmps[3].address == 0x37);

    struct FakeBus { uint16_t ids[4]; bool ok[4]; };
    FakeBus fb{{0x2113, 0x2113, 0x2113, 0x2113}, {true, true, true, true}};
    auto reader = [](void *ctx, uint8_t addr, uint8_t reg, uint16_t &val) -> bool {
        if (reg != 0 || addr < 0x34 || addr > 0x37) return false;
        const auto *b = static_cast<const FakeBus *>(ctx);
        const unsigned idx = addr - 0x34;
        if (!b->ok[idx]) return false;
        val = b->ids[idx];
        return true;
    };

    const Survey full = survey(&fb, reader);
    assert(full.responded == 0xf && full.matched == 0xf);

    PlaybackAmps amps{};
    amps.ivFaults = 1u << 2;
    for (unsigned i = 0; i < 4; ++i) {
        assert(amps.safeControl(i, 0) == (i == 2 ? 0x4100u : 0u));
        assert(amps.safeControl(i, 0x4103) == 0x4103u);
    }
    assert(!amps.isolateIv(4) && amps.ivFaults == 4);
    Bank bank{};
    bank.summary[0] = 0xc97dd7adu;
    assert(validCalibration(bank, 0) && !validCalibration(bank, 4));
    bank.monitor[0][179] = 1;
    assert(!validCalibration(bank, 0));
    bank.monitor[0][179] = 0;
    bank.profiles[0].registers[56].value = 1;
    assert(!validCalibration(bank, 0));
    for (unsigned ch = 0; ch < 4; ++ch) {
        bank.profiles[ch].channel = uint8_t(ch);
        bank.profiles[ch].id = 0;
    }
    assert(lookup(bank, full, 0, 0) == &bank.profiles[0]);
    assert(lookup(bank, full, 3, 0) == &bank.profiles[3]);
    assert(lookup(bank, full, 4, 0) == nullptr);
    assert(lookup(bank, full, 0, 6) == nullptr);

    fb.ids[2] = 0x1234;
    const Survey mismatch = survey(&fb, reader);
    assert(mismatch.responded == 0xf && mismatch.matched == 0xb);
    assert(lookup(bank, mismatch, 0, 0) == nullptr);

    fb.ok[1] = false;
    const Survey partial = survey(&fb, reader);
    assert(partial.responded == 0xd && partial.matched == 0x9);
}

void testStreamMap() {
    using namespace pianowifi::iova;
    struct MockMmu {
        std::unordered_map<uint32_t, uint32_t> regs;
        uint32_t read(uint32_t off) const {
            auto it = regs.find(off);
            return it == regs.end() ? 0u : it->second;
        }
    } mmu;

    // 16 groups, 80 banks (first S1 = 16), 2 pages (0x2000), OAS = 1 (36-bit)
    mmu.regs[kIdr0] = kIdr0S1ts | 16u;
    mmu.regs[kIdr1] = (16u << 16) | 80u;
    mmu.regs[kIdr2] = kIdr2Ptfs4k | (1u << 4);

    // Firmware masked entry covering 0x1001 and 0x1081 (mask = 0x80) at slot 2, bypass S2CR
    mmu.regs[smrOffset(2)] = 0x80000000u | (0x0080u << 16) | 0x1001u;
    mmu.regs[s2crOffset(2)] = 2u << 16; // bypass
    // Unrelated valid entry at slot 0
    mmu.regs[smrOffset(0)] = 0x80000000u | 0x0400u;
    mmu.regs[s2crOffset(0)] = (0u << 16) | 78u;
    mmu.regs[(2u + 78u) * 4096u] = kSctlrM;

    muyupcm::Match matches[muyupcm::count]{};
    unsigned nMatches = 0, bank = 0, cb = 0, oas = 0;
    const bool ok = muyupcm::findAudioBank(mmu, matches, nMatches, bank, cb, oas);
    assert(ok);
    assert(oas == 1);
    assert(bank == 77); // 78 is used, 79 skipped by b-- > firstS1 (starts at 78) -> 77
    assert(cb == (2u + 77u) * 4096u);
    assert(nMatches == 2); // slot 2 (0x1001|0x1081) + one free slot for 0x1061
    bool sawMasked = false, saw1061 = false;
    for (unsigned i = 0; i < nMatches; ++i) {
        if (matches[i].slot == 2) sawMasked = true;
        if (matches[i].desired == (0x80000000u | 0x1061u)) saw1061 = true;
    }
    assert(sawMasked && saw1061);
}

uint32_t buildGprReply(uint8_t *out, uint32_t opcode, uint32_t srcPort, uint32_t dstPort, uint32_t token,
                       const uint32_t *words, unsigned nWords) {
    const uint32_t total = 24u + nWords * 4u;
    auto put32 = [&](uint32_t off, uint32_t v) {
        out[off + 0] = uint8_t(v);
        out[off + 1] = uint8_t(v >> 8);
        out[off + 2] = uint8_t(v >> 16);
        out[off + 3] = uint8_t(v >> 24);
    };
    put32(0, (GPR_VERSION & 0xfu) | ((GPR_HEADER_BYTES / 4u) << 4) | (total << 8));
    put32(4, GPR_DOMAIN_APPS | (GPR_DOMAIN_ADSP << 8));
    put32(8, srcPort);
    put32(12, dstPort);
    put32(16, token);
    put32(20, opcode);
    for (unsigned i = 0; i < nWords; ++i) put32(24u + i * 4u, words[i]);
    return total;
}

void testSpeakerSequenceAndPump() {
    struct FakeOwner { int onCount = 0, offCount = 0; } owner;
    ArSpeakerPlan plan{};
    ar_speaker_defaults(&plan);
    plan.buffer_phys = 0x10000000u;
    plan.buffer_bytes = 32u * 1024u;
    plan.owner = &owner;
    plan.amps_on = [](void *p) -> int { static_cast<FakeOwner *>(p)->onCount++; return 0; };
    plan.amps_off = [](void *p) -> int { static_cast<FakeOwner *>(p)->offCount++; return 0; };

    unsigned n = 0;
    const ArStep *steps = ar_speaker_steps(&n);
    assert(steps && n > 5);

    ArSeq seq{};
    ar_seq_init(&seq, steps, n, AR_PORT_APM, AR_PORT_PRM, 0x1200u, &plan);

    uint8_t pkt[512] = {};
    uint8_t reply[128] = {};
    for (unsigned guard = 0; guard < 100 && seq.state != ArSeqUp; ++guard) {
        const uint32_t len = ar_seq_next(&seq, pkt, sizeof pkt);
        if (!len) continue;
        assert(seq.state == ArSeqWaiting);
        uint32_t rlen = 0;
        if (seq.pending_answer == ArPrmDone) {
            const uint32_t w[1] = {0};
            rlen = buildGprReply(reply, AR_OP_PRM_REQUEST_DONE, AR_PRM_IID, seq.pending_port, seq.pending_token, w, 1);
        } else if (seq.pending_answer == ArMapped) {
            const uint32_t w[1] = {0xabcdu};
            rlen = buildGprReply(reply, AR_OP_MEM_MAP_DONE, AR_APM_IID, seq.pending_port, seq.pending_token, w, 1);
        } else {
            const uint32_t w[2] = {seq.pending_opcode, 0};
            rlen = buildGprReply(reply, GPR_OP_BASIC_RESULT, AR_APM_IID, seq.pending_port, seq.pending_token, w, 2);
        }
        // A matching token from another domain or module is not our ACK.
        reply[4] = GPR_DOMAIN_MODEM;
        assert(ar_seq_receive(&seq, reply, rlen) == ArSeqIgnored);
        reply[4] = GPR_DOMAIN_APPS;
        reply[8] ^= 0x40;
        assert(ar_seq_receive(&seq, reply, rlen) == ArSeqIgnored && seq.state == ArSeqWaiting);
        reply[8] ^= 0x40;
        assert(ar_seq_receive(&seq, reply, rlen) == ArSeqAdvanced);
    }
    assert(seq.state == ArSeqUp && owner.onCount == 1 && seq.handle == 0xabcdu);

    // Period pump: 8 slots, depth 4, wrap across slots 0..7
    ArPump pump{};
    uint64_t dspAddr = 0;
    assert(ar_dsp_address(plan.buffer_phys, plan.stream_id, &dspAddr) == 0);
    assert(ar_pump_init(&pump, dspAddr, seq.handle, AR_PORT_DATA, 8, 3840, 4, 200) == 0);
    for (unsigned iter = 0; iter < 10; ++iter) {
        const int slot = ar_pump_free_slot(&pump);
        assert(slot == int(iter % 8));
        const uint32_t wlen = ar_pump_write(&pump, pkt, sizeof pkt, 100 + iter * 10);
        assert(wlen > 24);
        const uint64_t at = dspAddr + uint64_t(slot) * 3840u;
        const uint32_t w[4] = {uint32_t(at), uint32_t(at >> 32), seq.handle, 0};
        const uint32_t rlen = buildGprReply(reply, AR_OP_WRITE_DONE, AR_IID_PLAY_SHMEM, AR_PORT_DATA,
                                            pump.token_base + iter, w, 4);
        ArAnswer ans{};
        assert(ar_parse(reply, rlen, &ans) == ArWriteDone);
        GprPacket sent{};
        assert(gpr_decode(pkt, wlen, &sent) == GprOk && sent.token == ans.token);
        if (iter >= 8) {
            auto late = ans;
            late.token -= 8;
            assert(ar_pump_done(&pump, &late) == 0 && pump.in_flight == 1);
        }
        assert(ar_pump_done(&pump, &ans) == 1);
    }
    assert(pump.sent == 10 && pump.returned == 10 && pump.errors == 0 && pump.in_flight == 0);
    assert(pump.stale == 2);

    // Timeout check
    assert(ar_pump_write(&pump, pkt, sizeof pkt, 1000) > 0);
    assert(ar_pump_check(&pump, 1100) == 0);
    assert(ar_pump_check(&pump, 1250) == -1);
    assert(pump.late == 1);

    // Clean stop unwind
    ar_seq_stop(&seq);
    for (unsigned guard = 0; guard < 100 && seq.state != ArSeqDown; ++guard) {
        const uint32_t len = ar_seq_next(&seq, pkt, sizeof pkt);
        if (!len) continue;
        uint32_t rlen = 0;
        if (seq.pending_answer == ArPrmDone) {
            const uint32_t w[1] = {0};
            rlen = buildGprReply(reply, AR_OP_PRM_RELEASE_DONE, AR_PRM_IID, seq.pending_port, seq.pending_token, w, 1);
        } else {
            const uint32_t w[2] = {seq.pending_opcode, 0};
            rlen = buildGprReply(reply, GPR_OP_BASIC_RESULT, AR_APM_IID, seq.pending_port, seq.pending_token, w, 2);
        }
        assert(ar_seq_receive(&seq, reply, rlen) == ArSeqAdvanced);
    }
    assert(seq.state == ArSeqDown && owner.offCount == 1 && seq.undo_errors == 0);

    // Multi-session re-init + mid-startup abort (simulating rapid StopIO/StartIO preemption)
    ar_seq_init(&seq, steps, n, AR_PORT_APM, AR_PORT_PRM, 0x1400u, &plan);
    for (unsigned step = 0; step < 3; ++step) {
        const uint32_t len = ar_seq_next(&seq, pkt, sizeof pkt);
        assert(len > 0 && seq.state == ArSeqWaiting);
        uint32_t rlen = 0;
        if (seq.pending_answer == ArPrmDone) {
            const uint32_t w[1] = {0};
            rlen = buildGprReply(reply, AR_OP_PRM_REQUEST_DONE, AR_PRM_IID, seq.pending_port, seq.pending_token, w, 1);
        } else {
            const uint32_t w[2] = {seq.pending_opcode, 0};
            rlen = buildGprReply(reply, GPR_OP_BASIC_RESULT, AR_APM_IID, seq.pending_port, seq.pending_token, w, 2);
        }
        assert(ar_seq_receive(&seq, reply, rlen) == ArSeqAdvanced);
    }
    ar_seq_abort(&seq, ArSeqErrAbort, 0);
    for (unsigned guard = 0; guard < 100 && seq.state != ArSeqFailed && seq.state != ArSeqDown; ++guard) {
        const uint32_t len = ar_seq_next(&seq, pkt, sizeof pkt);
        if (!len) continue;
        uint32_t rlen = 0;
        if (seq.pending_answer == ArPrmDone) {
            const uint32_t w[1] = {0};
            rlen = buildGprReply(reply, AR_OP_PRM_RELEASE_DONE, AR_PRM_IID, seq.pending_port, seq.pending_token, w, 1);
        } else {
            const uint32_t w[2] = {seq.pending_opcode, 0};
            rlen = buildGprReply(reply, GPR_OP_BASIC_RESULT, AR_APM_IID, seq.pending_port, seq.pending_token, w, 2);
        }
        assert(ar_seq_receive(&seq, reply, rlen) == ArSeqAdvanced);
    }
    assert(seq.state == ArSeqFailed && seq.error == ArSeqErrAbort && seq.undo_errors == 0);
}

void testMicBoardAndWcd9395() {
    assert(muyu::micboard::channels == 2u);
    assert(muyu::micboard::tx_master == 0x06d30000u);
    assert(muyu::micboard::rx_master == 0x06ad0000u);
    assert(muyu::micboard::tx_macro == 0x06ae0000u);
    assert(muyu::micboard::rx_macro == 0x06ac0000u);
    assert(muyu::micboard::va_macro == 0x06d44000u);
    assert(muyu::micboard::lpi == 0x06e80000u);
    assert(muyu::micboard::lpi_reset_pin == 12u);
    assert(muyu::micboard::tx_uid == 3u && muyu::micboard::rx_uid == 4u);
    assert(muyu::micboard::manufacturer == 0x0217u && muyu::micboard::part == 0x010eu);
    assert(muyu::micboard::micbias_mv == 2750u && muyu::micboard::adc_gain == 12u);
    assert(muyu::micboard::paths[0].amic == 1u && muyu::micboard::paths[0].adc == 1u &&
           muyu::micboard::paths[0].bias == 1u && muyu::micboard::paths[0].dec == 0u);
    assert(muyu::micboard::paths[1].amic == 5u && muyu::micboard::paths[1].adc == 4u &&
           muyu::micboard::paths[1].bias == 4u && muyu::micboard::paths[1].dec == 1u);
    assert(strcmp(muyu::micboard::supply_names[0], "bobb1") == 0 && muyu::micboard::supply_mv[0] == 0u);
    assert(strcmp(muyu::micboard::supply_names[1], "ldob7") == 0 && muyu::micboard::supply_mv[1] == 1800u);
    assert(muyu::micboard::ldo_ppids[0] == 0x1e4u && muyu::micboard::ldo_ppids[1] == 0x1c7u);

    MockSdwState hw{};
    hw.devId1 = (uint64_t(muyu::micboard::tx_uid) << 40) | (uint64_t(muyu::micboard::manufacturer) << 24) |
                (uint64_t(muyu::micboard::part) << 8) | 0x05u;
    hw.slaveRegs[0x3405] = 0x03u;
    muyupcm::HostMmioBus mmioBus = {MockSdwState::rd, MockSdwState::wr, &hw};
    muyucapture::SoundWire bus{};
    bus.master.bus = &mmioBus;

    assert(bus.start(muyu::micboard::tx_uid));
    assert(bus.slave == 1u && bus.identifier == hw.devId1);

    assert(bus.stream(true));
    const unsigned activeMaskReg = 0x120u + 0x10u * hw.activeBank;
    assert(hw.slaveRegs[activeMaskReg] == 0x09u); // ADC1 | ADC4 on DP1
    assert((hw.masterDp[hw.activeBank][0] >> 24) == 0x09u);

    assert(bus.stream(false));
    assert(hw.slaveRegs[0x120u + 0x10u * hw.activeBank] == 0u);

    uint8_t dummy = 0xffu;
    hw.irqStatus |= 1u << 4;
    assert(!bus.read(0x3001u, dummy) && (bus.lastIrq & (1u << 4)));
    hw.irqStatus &= ~(1u << 4);
    hw.readFifo.clear();
    bus.readId = 0u;
    hw.readFifo.push_back((14u << 8) | 0x5au);
    assert(!bus.read(0x3001u, dummy));
    hw.readFifo.clear();
    assert(bus.read(0x3001u, dummy));
}

void runCaptureSeqToEnd(ArSeq &seq, bool stop) {
    uint8_t pkt[GPR_MAX_PACKET]{}, reply[GPR_MAX_PACKET]{};
    const int target = stop ? ArSeqDown : ArSeqUp;
    if (stop) ar_seq_stop(&seq);
    for (unsigned guard = 0; guard < 120 && seq.state != target; ++guard) {
        const uint32_t len = ar_seq_next(&seq, pkt, sizeof pkt);
        if (!len) continue;
        assert(seq.state == ArSeqWaiting);
        uint32_t rlen = 0;
        if (seq.pending_answer == ArPrmDone) {
            const uint32_t w[1] = {0};
            const uint32_t op = seq.pending_undo ? AR_OP_PRM_RELEASE_DONE : AR_OP_PRM_REQUEST_DONE;
            rlen = buildGprReply(reply, op, AR_PRM_IID, seq.pending_port, seq.pending_token, w, 1);
        } else if (seq.pending_answer == ArMapped) {
            const uint32_t w[1] = {0x99887766u};
            rlen = buildGprReply(reply, AR_OP_MEM_MAP_DONE, AR_APM_IID, seq.pending_port, seq.pending_token, w, 1);
        } else {
            const uint32_t w[2] = {seq.pending_opcode, 0};
            rlen = buildGprReply(reply, GPR_OP_BASIC_RESULT, AR_APM_IID, seq.pending_port, seq.pending_token, w, 2);
        }
        assert(ar_seq_receive(&seq, reply, rlen) == ArSeqAdvanced);
    }
    assert(seq.state == target && seq.undo_errors == 0);
}

void testCaptureSequenceAndPump() {
    ArMicPlan plan{};
    ar_mic_defaults(&plan);
    plan.buffer_phys = 0x10008000u;
    plan.buffer_bytes = 32768u;

    unsigned nClocks = 0;
    const ArStep *clockSteps = ar_capture_clock_steps(&nClocks);
    assert(nClocks == 4u);
    ArSeq clocks{};
    ar_seq_init(&clocks, clockSteps, nClocks, AR_PORT_APM, AR_PORT_PRM, 0x20000400u, &plan);
    runCaptureSeqToEnd(clocks, false);

    unsigned nGraph = 0;
    const ArStep *graphSteps = ar_capture_graph_steps(&nGraph);
    assert(nGraph > 0u);
    ArSeq graph{};
    ar_seq_init(&graph, graphSteps, nGraph, AR_PORT_APM, AR_PORT_PRM, 0x20000600u, &plan);
    runCaptureSeqToEnd(graph, false);
    assert(graph.handle == 0x99887766u);

    uint64_t dspAddr = 0;
    assert(ar_dsp_address(plan.buffer_phys, plan.stream_id, &dspAddr) == 0);
    ArPump capPump{};
    const uint32_t capPort = AR_PORT_DATA + 1u;
    assert(ar_pump_init_capture(&capPump, dspAddr, graph.handle, capPort, 16u, 960u, 4u, 500u) == 0);
    capPump.token_base = 0x60000010u;

    uint8_t pkt[GPR_MAX_PACKET]{}, reply[GPR_MAX_PACKET]{};
    for (unsigned i = 0; i < 4u; ++i) {
        const int slot = ar_pump_free_slot(&capPump);
        assert(slot == int(i));
        assert(ar_pump_write(&capPump, pkt, sizeof pkt, 100u + i * 5u) > 24u);
    }
    assert(ar_pump_free_slot(&capPump) == -1);
    for (unsigned i = 0; i < 4u; ++i) {
        const uint64_t at = dspAddr + uint64_t(i) * 960u;
        const uint32_t w[14] = {0u, uint32_t(at), uint32_t(at >> 32), graph.handle, 960u};
        const uint32_t rlen = buildGprReply(reply, AR_OP_READ_DONE, AR_IID_CAP_SHMEM, capPort,
                                            capPump.token_base + i, w, 14);
        ArAnswer ans{};
        assert(ar_parse(reply, rlen, &ans) == ArReadDone);
        assert(ans.data_bytes == 960u);
        assert(ar_pump_done(&capPump, &ans) == 1);
    }
    assert(capPump.returned == 4u && capPump.returned_bytes == 3840u && capPump.errors == 0u && capPump.in_flight == 0u);

    assert(ar_pump_write(&capPump, pkt, sizeof pkt, 1000u) > 0u);
    assert(ar_pump_check(&capPump, 1400u) == 0);
    assert(ar_pump_check(&capPump, 1600u) == -1 && capPump.late == 1u);

    runCaptureSeqToEnd(graph, true);
    runCaptureSeqToEnd(clocks, true);

    assert(piano_audio_input_q15(-1) == -1 && piano_audio_input_q15(101) == -1);
    assert(piano_audio_input_q15(0) == 0 && piano_audio_input_q15(100) == 32767);
    int32_t prev = -1;
    for (int i = 0; i <= 100; ++i) {
        const int32_t q = piano_audio_input_q15(i);
        assert(q > prev);
        prev = q;
    }
    AudioCapturePcm pcmStats{};
    for (int16_t s : {int16_t(0), int16_t(1000), int16_t(-32768), int16_t(32767)}) audio_capture_sample(&pcmStats, s);
    assert(pcmStats.frames == 4u && pcmStats.nonzero == 3u && pcmStats.peak == 32768u && pcmStats.clipped == 2u);
}

void testLimitsAndPreflight() {
    using namespace muyuaudio;
    AudioGpr gpr{};
    gpr.state(true, 1000u);
    assert(gpr.deadline == 16000u && gpr.next == 1100u);

    assert(kMinCoreAudioAtten == 0x18u);
    assert(PlaybackAmps::kMinSafeTempC <= -20 && PlaybackAmps::kMaxSafeTempC >= 105);

    // Bitwise GPIO preflight accepts varied pull/drive bits (even with pulse=false),
    // while still rejecting non-149 eGPIO island bits and invalid muxes.
    // On a flat RAM buffer (without open-drain pull-up hardware on bit 0), passing
    // preflight executes drive/restore (changing pins[1] from 3u to 2u) whereas
    // preflight rejection returns before touching pins[1] (leaving pins[1] == 3u).
    uint32_t pins[2048] = {};
    uint32_t resets[4][4] = {};
    auto initValid = [&](uint32_t sdaCtl, uint32_t sclCtl, uint32_t r149Ctl) {
        memset(pins, 0, sizeof pins);
        memset(resets, 0, sizeof resets);
        pins[0] = sdaCtl;
        pins[1] = 3u;
        pins[1024] = sclCtl;
        pins[1025] = 3u;
        resets[0][0] = 0x1u;
        resets[1][0] = r149Ctl;
        resets[2][0] = 0x1u;
        resets[3][0] = 0x1u;
    };
    auto setupBus = [&](AmpBus &b) {
        b = {};
        b.base = pins;
        for (unsigned i = 0; i < 4; ++i) b.reset[i] = resets[i];
    };

    AmpBus bus{};
    Survey sv{};
    initValid(0x201u, 0x205u, 0x803u);
    setupBus(bus);
    (void)bus.probe(sv, [](void *, unsigned) {}, false, false);
    assert(pins[1] == 2u && pins[1025] == 2u);

    initValid(0x203u, 0x203u, 0x801u);
    setupBus(bus);
    (void)bus.probe(sv, [](void *, unsigned) {}, true, false);
    assert(pins[1] == 2u && bus.resetHigh[0] == 2u && bus.resetHigh[1] == 2u);

    // Reject unrelated mux on I2C lines (mux > 1) and eGPIO ownership on non-149 reset pins.
    initValid(0x209u, 0x203u, 0x801u);
    setupBus(bus);
    assert(!bus.probe(sv, [](void *, unsigned) {}, true, false));
    assert(pins[1] == 3u && bus.resetHigh[0] == 0u);

    initValid(0x203u, 0x203u, 0x801u);
    resets[0][0] = 0x801u;
    setupBus(bus);
    assert(!bus.probe(sv, [](void *, unsigned) {}, true, false));
    assert(pins[1] == 3u && bus.resetHigh[0] == 0u);
}

void testCaptureVrmOffSymmetry() {
    // Verify capture supplies (bobb1, ldob7) encode symmetric enable/disable VRM batches.
    static_assert(sizeof(muyu::micboard::supply_names) / sizeof(*muyu::micboard::supply_names) == 2u,
                  "expected bobb1 and ldob7");
    assert(strcmp(muyu::micboard::supply_names[0], "bobb1") == 0);
    assert(strcmp(muyu::micboard::supply_names[1], "ldob7") == 0);
    assert(muyu::micboard::supply_mv[0] == 0u);
    assert(muyu::micboard::supply_mv[1] == 1800u);
    assert(muyu::micboard::lpi_reset_pin == 12u);

    for (unsigned i = 0; i < 2u; ++i) {
        const uint32_t base = 0x40000u + i * 0x100u;
        muyuadsp::VrmBatch en{}, dis{};
        assert(muyuadsp::vrmEncodeEnable(base, muyu::micboard::supply_mv[i], &en));
        assert(muyuadsp::vrmEncodeDisable(base, &dis));
        assert(en.addrs[en.count - 1u] == base + 4u && en.vals[en.count - 1u] == 1u);
        assert(dis.count == 2u && dis.addrs[0] == base + 4u && dis.vals[0] == 0u);
        assert(dis.addrs[1] == base + 8u && dis.vals[1] == 0u);
    }
}

}  // namespace

static void testCaptureClientWantFifoReset() {
    // Mirror MuyuCapture's want/clientWant/tapClients/FIFO state transitions directly.
    struct CapState {
        enum : unsigned { kFifo = 16u };
        bool want = false, clientWant = false;
        uint32_t tapClients = 0, epoch = 0;
        unsigned wr = 0, rd = 0, frames = 0;
        int16_t fifo[kFifo] = {};
        void updateWant() {
            const bool next = clientWant || tapClients > 0u;
            if (want == next) return;
            want = next;
            ++epoch;
            frames = wr = rd = 0;
        }
        void request(bool input) {
            if (clientWant != input) {
                clientWant = input;
                frames = wr = rd = 0;
            }
            updateWant();
        }
        void tapDelta(int d) {
            if (d > 0) ++tapClients;
            else if (d < 0 && tapClients > 0u) --tapClients;
            updateWant();
        }
        void push(int16_t sample) {
            if (!clientWant) return;
            if (frames == kFifo) { rd = (rd + 1u) % kFifo; --frames; }
            fifo[wr] = sample;
            wr = (wr + 1u) % kFifo;
            ++frames;
        }
        unsigned pop(int16_t *out) {
            if (!want || !frames) return 0u;
            *out = fifo[rd];
            rd = (rd + 1u) % kFifo;
            --frames;
            return 1u;
        }
    } cap;

    cap.tapDelta(1);
    assert(cap.want && !cap.clientWant && cap.epoch == 1u);
    cap.request(true);
    assert(cap.want && cap.clientWant && cap.epoch == 1u);
    cap.push(1234);
    cap.push(5678);
    assert(cap.frames == 2u);

    // Stopping clientWant while tapClients keeps want==true must still drop stale FIFO frames.
    cap.request(false);
    assert(cap.want && !cap.clientWant && cap.epoch == 1u && cap.frames == 0u && cap.wr == 0u && cap.rd == 0u);
    int16_t s = 0;
    assert(cap.pop(&s) == 0u);

    // Restarting clientWant delivers only newly captured frames.
    cap.request(true);
    assert(cap.want && cap.clientWant && cap.epoch == 1u && cap.frames == 0u);
    cap.push(4321);
    assert(cap.pop(&s) == 1u && s == 4321);
    cap.tapDelta(-1);
    assert(cap.want && cap.tapClients == 0u);
    cap.request(false);
    assert(!cap.want && cap.epoch == 2u);
}

static void testSpeakerEq() {
    using namespace muyuaudio;
    static_assert(kSpeakerEqStages == 7u, "expected 7-band EQ");
    assert(kSpeakerEqPreGainQ15 == 25566LL);
    assert(kSpeakerEqSoftClipKnee == 28672LL);
    assert(kSpeakerEqSoftClipHeadroom == 4095LL);

    // Coefficient magnitude bound guarantees zero signed int64 overflow with kSpeakerEqStateLimit.
    for (unsigned s = 0; s < kSpeakerEqStages; ++s) {
        const auto &c = kSpeakerEqStagesTable[s];
        const int64_t vals[5] = {c.b0, c.b1, c.b2, c.ma1, c.ma2};
        for (int64_t v : vals) {
            assert(v > -(1LL << 28) && v < (1LL << 28));
        }
    }

    // Soft-clipper: linear up to knee, asymptotic & odd-symmetric above knee, bounded to [-32767, 32767].
    assert(speakerEqSoftClip(0) == 0);
    assert(speakerEqSoftClip(28672) == 28672);
    assert(speakerEqSoftClip(-28672) == -28672);
    assert(speakerEqSoftClip(100000) > 28672 && speakerEqSoftClip(100000) <= 32767);
    assert(speakerEqSoftClip(-100000) < -28672 && speakerEqSoftClip(-100000) >= -32767);
    assert(speakerEqSoftClip(100000) == -speakerEqSoftClip(-100000));

    // Default bypass (enabled = false) is bit-exact pass-through and preserves state.
    SpeakerEq eq;
    int16_t bypassBuf[8] = {0, 1234, -5678, 32767, -32768, 42, -42, 1};
    int16_t origBuf[8];
    memcpy(origBuf, bypassBuf, sizeof(origBuf));
    eq.processStereoInPlace(bypassBuf, 4u, false);
    assert(memcmp(bypassBuf, origBuf, sizeof(origBuf)) == 0);
    for (unsigned ch = 0; ch < 2u; ++ch) {
        for (unsigned s = 0; s < kSpeakerEqStages; ++s) {
            assert(eq.z1[ch][s] == 0 && eq.z2[ch][s] == 0);
        }
    }

    // Impulse response on L channel: non-zero peak, R strictly isolated at 0, decays to exact 0.
    constexpr unsigned kImpulseFrames = 48000u;
    std::vector<int16_t> imp(kImpulseFrames * 2u, 0);
    imp[0] = 30000;
    eq.processStereoInPlace(imp.data(), kImpulseFrames, true);
    int16_t maxAbsL = 0;
    for (unsigned i = 0; i < kImpulseFrames; ++i) {
        const int16_t l = imp[2u * i + 0u];
        const int16_t r = imp[2u * i + 1u];
        assert(r == 0);
        assert(l >= -32767 && l <= 32767);
        const int16_t al = static_cast<int16_t>(l < 0 ? -l : l);
        if (al > maxAbsL) maxAbsL = al;
    }
    assert(maxAbsL > 5000);
    // Tail must be strictly silent (stability + anti-denormal flush).
    for (unsigned i = kImpulseFrames - 256u; i < kImpulseFrames; ++i) {
        assert(imp[2u * i] == 0);
    }
    for (unsigned s = 0; s < kSpeakerEqStages; ++s) {
        assert(eq.z1[0][s] == 0 && eq.z2[0][s] == 0);
    }

    // Extreme full-scale alternating square wave: strictly bounded, zero UB overflow.
    eq.reset();
    std::vector<int16_t> sq(4096u * 2u);
    for (unsigned i = 0; i < 4096u; ++i) {
        sq[2u * i + 0u] = (i & 1u) ? -32768 : 32767;
        sq[2u * i + 1u] = (i & 1u) ? 32767 : -32768;
    }
    eq.processStereoInPlace(sq.data(), 4096u, true);
    for (int16_t v : sq) {
        assert(v >= -32767 && v <= 32767);
    }

    // Saturation guard inside single-stage biquad step with huge adversarial input.
    int64_t z1 = kSpeakerEqStateLimit;
    int64_t z2 = -kSpeakerEqStateLimit;
    const int64_t y = speakerEqBiquadStep(kSpeakerEqStagesTable[0], INT64_MAX / 4, z1, z2);
    assert(y >= -kSpeakerEqStateLimit && y <= kSpeakerEqStateLimit);
    assert(z1 >= -kSpeakerEqStateLimit && z1 <= kSpeakerEqStateLimit);
    assert(z2 >= -kSpeakerEqStateLimit && z2 <= kSpeakerEqStateLimit);

    // reset() guarantees deterministic repeatability.
    eq.reset();
    int16_t a[4] = {12000, -12000, 0, 0};
    int16_t b[4] = {12000, -12000, 0, 0};
    eq.processStereoInPlace(a, 2u, true);
    eq.reset();
    eq.processStereoInPlace(b, 2u, true);
    assert(memcmp(a, b, sizeof(a)) == 0);
}

static void testAcfMultiProfileSelector() {
    using namespace muyuaudio;
    Survey full{};
    full.responded = 0xfu;
    full.matched = 0xfu;
    Survey partial{};
    partial.responded = 0x7u;
    partial.matched = 0x7u;

    Bank bank{};
    const uint8_t pids[3] = {0u, 6u, 10u};
    for (unsigned ch = 0u; ch < 4u; ++ch) {
        for (unsigned k = 0u; k < 3u; ++k) {
            const unsigned slot = ch * 3u + k;
            bank.profiles[slot].channel = static_cast<uint8_t>(ch);
            bank.profiles[slot].id = pids[k];
            bank.profiles[slot].registers[0] = {0x0001u, static_cast<uint16_t>(0x100u + slot)};
        }
    }

    // All 12 valid slots 0..11 resolve directly without fallback.
    for (unsigned slot = 0u; slot < kAcfSlotCount; ++slot) {
        assert(clampAcfSlot(slot) == slot);
        const AcfSlotSelection sel = selectAcfProfileSlot(bank, full, slot);
        assert(sel.valid && !sel.usedFallback);
        assert(sel.profile == &bank.profiles[slot]);
        assert(sel.slot == slot);
        assert(sel.channel == slot / 3u);
        assert(sel.profileId == pids[slot % 3u]);
    }

    // Out-of-bounds slots safely fall back to slot 0.
    for (unsigned badSlot : {12u, 13u, 99u, 0xffffffffu}) {
        assert(clampAcfSlot(badSlot) == 0u);
        const AcfSlotSelection sel = selectAcfProfileSlot(bank, full, badSlot);
        assert(sel.valid && sel.usedFallback);
        assert(sel.profile == &bank.profiles[0] && sel.slot == 0u);
    }

    // Invalid entry (unknown profile ID) triggers fallback; invalid fallback fails closed.
    bank.profiles[5].id = 99u;
    const AcfSlotSelection badEntry = selectAcfProfileSlot(bank, full, 5u, 0u);
    assert(badEntry.valid && badEntry.usedFallback && badEntry.profile == &bank.profiles[0]);
    const AcfSlotSelection badBoth = selectAcfProfileSlot(bank, full, 5u, 5u);
    assert(!badBoth.valid && badBoth.profile == nullptr);

    // Incomplete chip survey always fails closed.
    const AcfSlotSelection noSurvey = selectAcfProfileSlot(bank, partial, 0u);
    assert(!noSurvey.valid && noSurvey.profile == nullptr);

    // Channel + profileId lookup and fallback to profile 0.
    const AcfSlotSelection ch1p6 = selectAcfChannelProfile(bank, full, 1u, 6u);
    assert(ch1p6.valid && !ch1p6.usedFallback && ch1p6.channel == 1u && ch1p6.profileId == 6u);
    const AcfSlotSelection ch1p10 = selectAcfChannelProfile(bank, full, 1u, 10u);
    assert(ch1p10.valid && ch1p10.usedFallback && ch1p10.channel == 1u && ch1p10.profileId == 0u);
    const AcfSlotSelection badCh = selectAcfChannelProfile(bank, full, 4u, 0u);
    assert(!badCh.valid && badCh.profile == nullptr);
}

void testSpeakerDrc() {
    using namespace muyuaudio;
    SpeakerDrc drc{};

    // 1. Bypass is bit-for-bit identity.
    int16_t bypass[4] = {1234, -5678, 32767, -32768};
    int16_t orig[4] = {1234, -5678, 32767, -32768};
    drc.processStereoInPlace(bypass, 2u, false);
    for (size_t i = 0u; i < 4u; ++i) assert(bypass[i] == orig[i]);

    // 2. Silence stays exact zero.
    int16_t zero[16] = {};
    drc.processStereoInPlace(zero, 8u, true);
    for (int16_t s : zero) assert(s == 0);

    // 3. Quiet signal (-24 dBFS, ~2000) gets +6 dB makeup boost (~3990).
    drc.reset();
    int16_t quiet[64];
    for (size_t i = 0u; i < 32u; ++i) {
        quiet[2u * i] = 2000;
        quiet[2u * i + 1u] = -2000;
    }
    drc.processStereoInPlace(quiet, 32u, true);
    assert(quiet[62] > 3800 && quiet[62] < 4100);
    assert(quiet[63] == -quiet[62]);

    // 4. Full-scale transient (INT16_MIN/MAX) never exceeds ceiling (-0.5 dBFS).
    drc.reset();
    int16_t loud[512];
    for (size_t i = 0u; i < 256u; ++i) {
        loud[2u * i] = (i & 1u) ? -32768 : 32767;
        loud[2u * i + 1u] = 1000;
    }
    drc.processStereoInPlace(loud, 256u, true);
    for (size_t i = 0u; i < 256u; ++i) {
        assert(loud[2u * i] <= SpeakerDrc::kCeiling && loud[2u * i] >= -SpeakerDrc::kCeiling);
        assert(loud[2u * i + 1u] <= SpeakerDrc::kCeiling && loud[2u * i + 1u] >= -SpeakerDrc::kCeiling);
    }
    // Stereo linking: quiet right channel is attenuated along with loud left channel.
    assert(SpeakerDrc::absSample(loud[511]) < 1500);

    // 5. Session restart (beginCore): reset() clears stale envelope/gain from a prior loud session.
    assert(drc.env > SpeakerDrc::kThreshold && drc.gainQ15 < SpeakerDrc::kUnityQ15 / 2);
    SpeakerDrc unreset = drc;
    int16_t quietStale[8] = {2000, -2000, 2000, -2000, 2000, -2000, 2000, -2000};
    int16_t quietFresh[8] = {2000, -2000, 2000, -2000, 2000, -2000, 2000, -2000};
    unreset.processStereoInPlace(quietStale, 4u, true);
    drc.reset();
    assert(drc.env == 0 && drc.gainQ15 == SpeakerDrc::kUnityQ15);
    drc.processStereoInPlace(quietFresh, 4u, true);
    // Fresh reset session gets full +6 dB makeup (~3990), while unreset leaks stale compression.
    assert(quietFresh[0] > 3800 && quietFresh[0] < 4100);
    assert(quietStale[0] < quietFresh[0] / 2);
}

void testPrimeAnchorPostUnmuteAccuracy() {
    using namespace muyuaudio;
    constexpr uint64_t kP = 240000ULL;  // 10 ms at 24 MHz mach_absolute_time
    constexpr uint64_t kT0 = 100000000ULL;

    // (a1) Instant unmute (completes before period 5 arrives): anchor = T0 + 4*P, zero offset on period 5.
    PrimeAnchorTracker tr{};
    tr.reset(kP);
    for (uint32_t r = 1u; r <= 3u; ++r) {
        assert(!tr.onPeriodDone(r, kT0 + uint64_t(r) * kP));
        assert(!tr.shouldPull(r));
    }
    assert(tr.onPeriodDone(4u, kT0 + 4ULL * kP));
    assert(!tr.shouldPull(4u));
    const uint64_t anchorInstant = tr.latchPostUnmuteAnchor(kT0 + 4ULL * kP + 5000ULL);
    assert(anchorInstant == kT0 + 4ULL * kP);
    assert(!tr.shouldPull(4u));
    assert(!tr.onPeriodDone(5u, kT0 + 5ULL * kP));
    assert(tr.shouldPull(5u));
    // PianoAudioDevice::pullOutput checks offset = hostTime - (anchor + 1 * P) for first pulled period.
    assert(int64_t(tr.lastRxTime - (anchorInstant + kP)) == 0);

    // (a2) Slow async bit-banged I2C unmute (35 ms = 3.5 periods while GLINK thread keeps pumping):
    // periods 5, 6, 7 complete during unmute; anchor is stamped post-unmute at T0 + 7*P (zero skew!).
    tr.reset(kP);
    for (uint32_t r = 1u; r <= 4u; ++r) {
        const bool fire = tr.onPeriodDone(r, kT0 + uint64_t(r) * kP);
        assert(fire == (r == 4u));
    }
    for (uint32_t r = 5u; r <= 7u; ++r) {
        assert(!tr.onPeriodDone(r, kT0 + uint64_t(r) * kP));
        assert(!tr.shouldPull(r));  // Still silent while unmute runs on async amp worker.
    }
    const uint64_t anchorDelayed = tr.latchPostUnmuteAnchor(kT0 + 7ULL * kP + kP / 2ULL);
    assert(anchorDelayed == kT0 + 7ULL * kP);
    assert(tr.readyReturned == 7u);
    assert(!tr.shouldPull(7u));
    assert(!tr.onPeriodDone(8u, kT0 + 8ULL * kP));
    assert(tr.shouldPull(8u));
    assert(int64_t(tr.lastRxTime - (anchorDelayed + kP)) == 0);

    // (a3) Jittery RX timestamps during priming + unmute: min-base tracking eliminates positive jitter.
    tr.reset(kP);
    assert(!tr.onPeriodDone(1u, kT0 + 1ULL * kP + 48000ULL));  // +2 ms jitter
    assert(!tr.onPeriodDone(2u, kT0 + 2ULL * kP + 36000ULL));
    assert(!tr.onPeriodDone(3u, kT0 + 3ULL * kP + 24000ULL));
    assert(tr.onPeriodDone(4u, kT0 + 4ULL * kP + 12000ULL));
    assert(!tr.onPeriodDone(5u, kT0 + 5ULL * kP + 0ULL));      // zero-jitter completion during unmute
    const uint64_t anchorClean = tr.latchPostUnmuteAnchor(kT0 + 5ULL * kP + 10000ULL);
    assert(anchorClean == kT0 + 5ULL * kP);
    assert(!tr.onPeriodDone(6u, kT0 + 6ULL * kP));
    assert(tr.shouldPull(6u));
    assert(int64_t(tr.lastRxTime - (anchorClean + kP)) == 0);
}

void testAsyncAmpJobQueueOffGlink() {
    using namespace muyuaudio;
    AmpJobQueueState q{};
    AmpJobRequest req{};

    // Non-blocking health submit: kicks worker once, coalesces duplicate requests while pending/in-flight.
    assert(q.submit(AmpJobKind::Health));
    assert(!q.submit(AmpJobKind::Health));
    assert(q.isBusy(AmpJobKind::Health));

    // Attenuation updates coalesce to latest value and take priority over Health.
    assert(!q.submit(AmpJobKind::SetAtten, 0x40u));
    assert(!q.submit(AmpJobKind::SetAtten, 0x24u));
    assert(q.popNext(req) && req.kind == AmpJobKind::SetAtten && req.atten == 0x24u);
    assert(q.finishJob(req, true, AmpHealthStatus::Ok, false, nullptr, nullptr));

    // Next popped job is Health; completes with snapshot without blocking GLINK thread.
    const uint16_t st[4] = {0x11, 0x11, 0x11, 0x11};
    const uint16_t tp[4] = {30, 31, 32, 33};
    assert(q.popNext(req) && req.kind == AmpJobKind::Health);
    assert(q.finishJob(req, true, AmpHealthStatus::Ok, false, st, tp));
    assert(!q.popNext(req));  // Worker goes idle.

    const AmpJobResult res = q.takeCompleted();
    assert(res.attenDone && res.attenOk && res.attenValue == 0x24u);
    assert(res.healthDone && res.healthStatus == AmpHealthStatus::Ok && res.hasReport && res.temp[3] == 33u);

    // Mute preempts pending Unmute/Recover/Health/SetAtten so stop/abort can never unmute afterwards.
    assert(q.submit(AmpJobKind::Unmute));
    assert(!q.submit(AmpJobKind::Health));
    assert(!q.submit(AmpJobKind::Recover, 0x18u, 0u));
    assert(!q.submit(AmpJobKind::Mute));
    assert(q.popNext(req) && req.kind == AmpJobKind::Mute);
    assert(q.finishJob(req, true, AmpHealthStatus::Ok, false, nullptr, nullptr));
    assert(!q.popNext(req));  // Preempted jobs were cleared.

    // Generation fence across drain: stale in-flight completion is silently discarded.
    assert(q.submit(AmpJobKind::Health));
    assert(q.popNext(req) && req.kind == AmpJobKind::Health);
    q.beginDrain();
    assert(!q.finishJob(req, false, AmpHealthStatus::TransientBusError, false, st, tp));
    q.endDrain();
    const AmpJobResult afterDrain = q.takeCompleted();
    assert(!afterDrain.healthDone && !afterDrain.muteDone);
}

void testAmpUnmuteSyncFallbackWhenWorkerUnavailable() {
    using namespace muyuaudio;
    AmpJobQueueState q{};
    unsigned kicks = 0, unmuteCalls = 0, muteCalls = 0, sleepCalls = 0;

    // 1. Worker available: enqueues async Unmute without running sync fallback.
    bool hardFault = false;
    AmpUnmuteDispatch d = dispatchAmpUnmute(
        true, q,
        [&]() { ++kicks; },
        [&]() { ++unmuteCalls; return true; },
        []() { return false; },
        [&](uint32_t) { ++sleepCalls; },
        &hardFault);
    assert(d == AmpUnmuteDispatch::AsyncQueued);
    assert(kicks == 1u && unmuteCalls == 0u && sleepCalls == 0u && !hardFault);
    assert(q.isBusy(AmpJobKind::Unmute));

    // 2. Worker unavailable (!ampLock || !ampCall): synchronous fallback runs (never dropped!),
    //    retries transient failures up to 3 attempts, and latches post-unmute PrimeAnchorTracker.
    AmpJobQueueState emptyQ{};
    kicks = unmuteCalls = sleepCalls = 0;
    PrimeAnchorTracker tr{};
    constexpr uint64_t kP = 240000ULL;
    constexpr uint64_t kT0 = 50000000ULL;
    tr.reset(kP);
    for (uint32_t r = 1u; r <= 4u; ++r) (void)tr.onPeriodDone(r, kT0 + uint64_t(r) * kP);
    d = dispatchAmpUnmute(
        false, emptyQ,
        [&]() { ++kicks; },
        [&]() { return ++unmuteCalls >= 3u; },  // Succeeds on 3rd attempt
        []() { return false; },
        [&](uint32_t us) { assert(us == 2000u); ++sleepCalls; },
        &hardFault);
    assert(d == AmpUnmuteDispatch::SyncSucceeded);
    assert(kicks == 0u && unmuteCalls == 3u && sleepCalls == 2u && !hardFault);
    assert(!emptyQ.isBusy(AmpJobKind::Unmute));
    const uint64_t anchor = tr.latchPostUnmuteAnchor(kT0 + 4ULL * kP + 4000ULL);
    assert(anchor == kT0 + 4ULL * kP && tr.readyNotified);

    // 3. Worker unavailable + HardFault: short-circuits on attempt 1 with zero retries.
    unmuteCalls = sleepCalls = 0;
    d = dispatchAmpUnmute(
        false, emptyQ,
        [&]() { ++kicks; },
        [&]() { ++unmuteCalls; return false; },
        []() { return true; },
        [&](uint32_t) { ++sleepCalls; },
        &hardFault);
    assert(d == AmpUnmuteDispatch::SyncFailed);
    assert(unmuteCalls == 1u && sleepCalls == 0u && hardFault);

    // 4. Worker unavailable + persistent transient failure: exhausts 3 attempts and fails cleanly.
    unmuteCalls = sleepCalls = 0;
    d = dispatchAmpUnmute(
        false, emptyQ,
        [&]() { ++kicks; },
        [&]() { ++unmuteCalls; return false; },
        []() { return false; },
        [&](uint32_t) { ++sleepCalls; },
        &hardFault);
    assert(d == AmpUnmuteDispatch::SyncFailed);
    assert(unmuteCalls == 3u && sleepCalls == 2u && !hardFault);

    // 5. Mute dispatch: synchronous fallback when worker unavailable, async queue when ready.
    assert(dispatchAmpMute(false, emptyQ, [&]() { ++kicks; }, [&]() { ++muteCalls; return true; }));
    assert(muteCalls == 1u && kicks == 0u && !emptyQ.isBusy(AmpJobKind::Mute));
    assert(dispatchAmpMute(true, emptyQ, [&]() { ++kicks; }, [&]() { ++muteCalls; return true; }));
    assert(muteCalls == 1u && kicks == 1u && emptyQ.isBusy(AmpJobKind::Mute));
}

void testAmpHealthPolicyAndTransientTolerance() {
    using namespace muyuaudio;
    AmpHealthPolicy p{};

    // Single and double transient I2C failures MUST NOT trigger AbortGraph (ArSeqErrLocal).
    assert(p.onHealthResult(AmpHealthStatus::TransientBusError) == AmpHealthAction::RetrySoon);
    assert(p.consecutiveFailures == 1u && p.transientFailures == 1u);
    assert(p.onHealthResult(AmpHealthStatus::TransientStatusGlitch) == AmpHealthAction::RetrySoon);
    assert(p.consecutiveFailures == 2u && p.transientFailures == 2u);
    // Healthy check resets consecutive counter; next isolated transient again does NOT abort.
    assert(p.onHealthResult(AmpHealthStatus::Ok) == AmpHealthAction::Continue);
    assert(p.consecutiveFailures == 0u);
    assert(p.onHealthResult(AmpHealthStatus::TransientBusError) == AmpHealthAction::RetrySoon);

    // Reaching consecutive threshold (3) triggers non-destructive amp recovery FIRST, not graph abort.
    assert(p.onHealthResult(AmpHealthStatus::TransientBusError) == AmpHealthAction::RetrySoon);
    assert(p.onHealthResult(AmpHealthStatus::TransientBusError) == AmpHealthAction::RecoverAmps);
    assert(p.recoveriesAttempted == 1u && p.consecutiveFailures == 0u);
    assert(p.onRecoveryResult(true) == AmpHealthAction::Continue);
    assert(p.recoveriesSucceeded == 1u);

    // Second consecutive burst triggers recovery #2; if recovery fails, budget is exhausted -> AbortGraph.
    assert(p.onHealthResult(AmpHealthStatus::TransientBusError) == AmpHealthAction::RetrySoon);
    assert(p.onHealthResult(AmpHealthStatus::TransientBusError) == AmpHealthAction::RetrySoon);
    assert(p.onHealthResult(AmpHealthStatus::TransientBusError) == AmpHealthAction::RecoverAmps);
    assert(p.recoveriesAttempted == 2u);
    assert(p.onRecoveryResult(false, false) == AmpHealthAction::AbortGraph);

    // Confirmed thermal/electrical HardFault aborts immediately for speaker safety.
    p.reset();
    assert(p.onHealthResult(AmpHealthStatus::HardFault) == AmpHealthAction::AbortGraph);

    // Verify PlaybackAmps::checkHealth() distinguishes BusError vs StatusGlitch vs HardFault vs Ok.
    struct SimI2cTarget {
        bool busBusy = false;
        bool nackAddr = false;
        uint16_t regs[4][0x30] = {};
        bool sdaHigh = true, sclHigh = true;
        enum State { Idle, AddrW, Reg, AddrR, ReadHi, ReadLo } st = Idle;
        uint8_t curAddr = 0, curReg = 0, shift = 0, bitIdx = 0;
        uint16_t readVal = 0;
        bool slavePullSdaLow = false;

        void onSda(bool rel) {
            const bool prev = sdaHigh;
            sdaHigh = rel;
            if (sclHigh && prev && !sdaHigh) {
                st = AddrW; bitIdx = 0; shift = 0; slavePullSdaLow = false;
            } else if (sclHigh && !prev && sdaHigh) {
                st = Idle; slavePullSdaLow = false;
            }
        }
        void onScl(bool rel) {
            const bool prev = sclHigh;
            sclHigh = rel;
            if (!prev && sclHigh) {
                // Rising edge: sample master bit on data phases
                if (st == AddrW || st == Reg || st == AddrR) {
                    if (bitIdx < 8) {
                        shift = uint8_t((shift << 1) | (sdaHigh ? 1u : 0u));
                        ++bitIdx;
                    } else {
                        bitIdx = 0;
                    }
                } else if (st == ReadHi || st == ReadLo) {
                    if (bitIdx < 8) ++bitIdx;
                    else bitIdx = 0;
                }
            } else if (prev && !sclHigh) {
                // Falling edge: drive ACK or read bit
                slavePullSdaLow = false;
                if (st == AddrW && bitIdx == 8) {
                    const uint8_t addr = shift >> 1;
                    const bool isRead = (shift & 1u) != 0u;
                    if (!nackAddr && addr >= 0x34u && addr <= 0x37u) {
                        curAddr = uint8_t(addr - 0x34u);
                        slavePullSdaLow = true;  // ACK
                        if (isRead) {
                            readVal = curReg < 0x30u ? regs[curAddr][curReg] : 0u;
                            st = ReadHi;
                        } else {
                            st = Reg;
                        }
                    } else {
                        st = Idle;
                    }
                    bitIdx = 8;
                } else if (st == Reg && bitIdx == 8) {
                    curReg = shift;
                    slavePullSdaLow = true;
                    bitIdx = 8;
                } else if (st == ReadHi && bitIdx == 0) {
                    slavePullSdaLow = ((readVal >> 15) & 1u) == 0u;
                } else if (st == ReadHi && bitIdx > 0 && bitIdx < 8) {
                    slavePullSdaLow = ((readVal >> (15 - bitIdx)) & 1u) == 0u;
                } else if (st == ReadHi && bitIdx == 8) {
                    st = ReadLo;
                } else if (st == ReadLo && bitIdx == 0) {
                    slavePullSdaLow = ((readVal >> 7) & 1u) == 0u;
                } else if (st == ReadLo && bitIdx > 0 && bitIdx < 8) {
                    slavePullSdaLow = ((readVal >> (7 - bitIdx)) & 1u) == 0u;
                } else if (st == ReadLo && bitIdx == 8) {
                    st = Idle;
                }
            }
        }
    } sim{};
    for (unsigned i = 0; i < 4u; ++i) {
        sim.regs[i][1] = 0x11u;
        sim.regs[i][0x22] = 35u;  // 35 C
    }
    PlaybackAmps amps{};
    amps.bus.master.configure(
        {&sim,
         [](void *c, bool r) { static_cast<SimI2cTarget *>(c)->onSda(r); },
         [](void *c, bool r) { static_cast<SimI2cTarget *>(c)->onScl(r); },
         [](void *c) {
             auto *s = static_cast<SimI2cTarget *>(c);
             return !s->busBusy && s->sdaHigh && !s->slavePullSdaLow;
         },
         [](void *c) {
             auto *s = static_cast<SimI2cTarget *>(c);
             return !s->busBusy && s->sclHigh;
         },
         [](void *, unsigned) {}},
        1, 50);

    assert(amps.checkHealth() == PlaybackAmps::HealthResult::Ok);
    assert(amps.healthy());

    // Transient bus busy / NACK -> BusError (NOT HardFault).
    sim.busBusy = true;
    assert(amps.checkHealth() == PlaybackAmps::HealthResult::BusError);
    sim.busBusy = false;
    sim.nackAddr = true;
    assert(amps.checkHealth() == PlaybackAmps::HealthResult::BusError);
    sim.nackAddr = false;

    // Non-fatal SYSST mismatch (e.g. PLL bit 0 cleared) -> StatusGlitch.
    sim.regs[2][1] = 0x10u;
    assert(amps.checkHealth() == PlaybackAmps::HealthResult::StatusGlitch);
    assert(amps.failedChannel == 2u);
    sim.regs[2][1] = 0x11u;

    // Hard fault bit (0x480a) or over-temperature (>105 C) -> HardFault.
    sim.regs[1][1] = 0x0019u;  // bit 3 in 0x480a
    assert(amps.checkHealth() == PlaybackAmps::HealthResult::HardFault);
    sim.regs[1][1] = 0x11u;
    sim.regs[3][0x22] = 110u;
    assert(amps.checkHealth() == PlaybackAmps::HealthResult::HardFault);
    sim.regs[3][0x22] = 35u;
    assert(amps.checkHealth() == PlaybackAmps::HealthResult::Ok);
}

void testAudioRecoveryAndCleanup() {
    using namespace muyuaudio;
    static_assert(kAnswerTimeoutMs == 5000ULL, "AudioReach command timeout must be 5 s");

    DspLink link{};
    DspSession dsp{};
    assert(dsp.observe(link, 0, false) == DspSession::None && dsp.down);
    link.state(true);
    assert(dsp.observe(link, 0, false) == DspSession::Back && !dsp.down);
    // Bounce while worker wasn't watching: Lost | Back in one pass.
    link.state(false);
    link.state(true);
    assert(dsp.observe(link, 0, false) == (DspSession::Lost | DspSession::Back));
    // Fatal report while link stays up requires a down->up cycle before Back.
    assert(dsp.observe(link, 1, true) == DspSession::Lost && dsp.down);
    assert(dsp.observe(link, 1, false) == DspSession::None && dsp.down);
    link.state(false);
    assert(dsp.observe(link, 1, false) == DspSession::None);
    link.state(true);
    assert(dsp.observe(link, 1, false) == DspSession::Back && !dsp.down);

    // GraphLeftovers + ar_seq_init_cleanup: unconfirmed close is cleaned on next open.
    ArSpeakerPlan plan{};
    ar_speaker_defaults(&plan);
    plan.buffer_phys = 0x10000000u;
    plan.buffer_bytes = 32u * 1024u;
    int offCount = 0;
    plan.owner = &offCount;
    plan.amps_on = [](void *) -> int { return 0; };
    plan.amps_off = [](void *p) -> int { ++(*static_cast<int *>(p)); return 0; };
    unsigned n = 0;
    const ArStep *steps = ar_speaker_steps(&n);

    ArSeq s{};
    ar_seq_init(&s, steps, n, AR_PORT_APM, AR_PORT_PRM, 0x1200u, &plan);
    uint8_t pkt[512] = {}, reply[128] = {};
    for (unsigned guard = 0; guard < 100 && s.state != ArSeqUp; ++guard) {
        const uint32_t len = ar_seq_next(&s, pkt, sizeof pkt);
        if (!len) continue;
        uint32_t rlen = 0;
        if (s.pending_answer == ArPrmDone) {
            const uint32_t w[1] = {0};
            rlen = buildGprReply(reply, AR_OP_PRM_REQUEST_DONE, AR_PRM_IID, s.pending_port, s.pending_token, w, 1);
        } else if (s.pending_answer == ArMapped) {
            const uint32_t w[1] = {0x77u};
            rlen = buildGprReply(reply, AR_OP_MEM_MAP_DONE, AR_APM_IID, s.pending_port, s.pending_token, w, 1);
        } else {
            const uint32_t w[2] = {s.pending_opcode, 0};
            rlen = buildGprReply(reply, GPR_OP_BASIC_RESULT, AR_APM_IID, s.pending_port, s.pending_token, w, 2);
        }
        assert(ar_seq_receive(&s, reply, rlen) == ArSeqAdvanced);
    }
    assert(s.state == ArSeqUp && s.handle == 0x77u);

    // Timeout all DSP undo steps on stop -> unconfirmed close.
    ar_seq_stop(&s);
    for (unsigned guard = 0; guard < 100 && s.state != ArSeqDown; ++guard) {
        const uint32_t len = ar_seq_next(&s, pkt, sizeof pkt);
        if (len) ar_seq_timeout(&s);
    }
    assert(s.state == ArSeqDown && s.undo_errors > 0u);
    GraphLeftovers left{};
    Amplifiers ampState{};
    ampState.probed(true);
    left.record(s);
    ampState.closed(s);
    assert(left.uncertain() && left.handle == 0x77u && !ampState.ready);

    // A refusal during cleanup is not an acknowledged release, even without timeouts.
    ArSeq c{};
    ar_seq_init_cleanup(&c, steps, n, AR_PORT_APM, AR_PORT_PRM, 0x1600u, &plan, left.handle);
    c.retry_undos = left.undoMask;
    unsigned unmaps = 0, closes = 0;
    for (unsigned guard = 0; guard < 100 && c.state != ArSeqDown; ++guard) {
        const uint32_t len = ar_seq_next(&c, pkt, sizeof pkt);
        if (!len) continue;
        if (c.pending_opcode == AR_OP_MEM_UNMAP) ++unmaps;
        if (c.pending_opcode == AR_OP_GRAPH_CLOSE) ++closes;
        uint32_t rlen = 0;
        if (c.pending_answer == ArPrmDone) {
            const uint32_t w[1] = {0x9u};
            rlen = buildGprReply(reply, AR_OP_PRM_RELEASE_DONE, AR_PRM_IID, c.pending_port, c.pending_token, w, 1);
        } else {
            const uint32_t w[2] = {c.pending_opcode, 0x9u};
            rlen = buildGprReply(reply, GPR_OP_BASIC_RESULT, AR_APM_IID, c.pending_port, c.pending_token, w, 2);
        }
        (void)ar_seq_receive(&c, reply, rlen);
    }
    assert(c.state == ArSeqDown && unmaps == 1u && closes == 2u && c.timeouts == 0u);
    left.record(c);
    assert(left.uncertain() && left.handle == 0x77u && c.undo_errors > 0);
    ar_seq_init_cleanup(&c, steps, n, AR_PORT_APM, AR_PORT_PRM, 0x1800u, &plan, left.handle);
    c.retry_undos = left.undoMask;
    for (unsigned guard = 0; guard < 100 && c.state != ArSeqDown; ++guard) {
        if (!ar_seq_next(&c, pkt, sizeof pkt)) continue;
        const bool prm = c.pending_answer == ArPrmDone;
        const uint32_t w[] = {prm ? 0u : c.pending_opcode, 0u};
        const auto len = buildGprReply(reply, prm ? AR_OP_PRM_RELEASE_DONE : GPR_OP_BASIC_RESULT,
                                       prm ? AR_PRM_IID : AR_APM_IID, c.pending_port, c.pending_token, w, prm ? 1 : 2);
        assert(ar_seq_receive(&c, reply, len) == ArSeqAdvanced);
    }
    assert(c.state == ArSeqDown && c.undo_errors == 0);
    left.record(c);
    assert(!left.uncertain() && left.handle == 0u);
}

void testInPlaceTdm4SecondHalfMix() {
    using namespace muyuaudio;
    // Verify fillCore's zero-stack second-half TDM4 alias (stereo = dst + 480 * 2) is bit-exact
    // through SpeakerEq + SpeakerDrc + muyu_mix_stereo_to_tdm4_smooth for both full and partial periods.
    for (unsigned n : {480u, 123u}) {
        std::vector<int16_t> refStereo(480u * 2u, 0);
        for (unsigned i = 0; i < n; ++i) {
            refStereo[2u * i] = int16_t(((i * 37u) % 60000u) - 30000);
            refStereo[2u * i + 1u] = int16_t(((i * 53u) % 60000u) - 30000);
        }
        std::vector<int16_t> refTdm(480u * 4u, 0);
        std::vector<int16_t> inPlaceTdm(480u * 4u, 0);
        int16_t *aliasStereo = inPlaceTdm.data() + 480u * 2u;
        memcpy(aliasStereo, refStereo.data(), n * 2u * sizeof(int16_t));

        SpeakerEq eqRef{}, eqAlias{};
        SpeakerDrc drcRef{}, drcAlias{};
        eqRef.processStereoInPlace(refStereo.data(), n, true);
        drcRef.processStereoInPlace(refStereo.data(), n, true);
        muyu_mix_stereo_to_tdm4_smooth(refTdm.data(), refStereo.data(), n, 1000, 28000, 20000, 5000, false, kSoftRampFrames);
        if (n < 480u) memset(refTdm.data() + n * 4u, 0, (480u - n) * 8u);

        eqAlias.processStereoInPlace(aliasStereo, n, true);
        drcAlias.processStereoInPlace(aliasStereo, n, true);
        muyu_mix_stereo_to_tdm4_smooth(inPlaceTdm.data(), aliasStereo, n, 1000, 28000, 20000, 5000, false, kSoftRampFrames);
        if (n < 480u) memset(inPlaceTdm.data() + n * 4u, 0, (480u - n) * 8u);

        assert(refTdm == inPlaceTdm);
    }
}

void testSpeakerRoute4WayRotation() {
    using namespace muyuaudio;
    // Verified muyu TDM4 slot layout: slot 0=BL, slot 1=TR, slot 2=TL, slot 3=BR.
    assert(muyu_speaker_rotation_valid(0u) && muyu_speaker_rotation_valid(90u) &&
           muyu_speaker_rotation_valid(180u) && muyu_speaker_rotation_valid(270u));
    assert(!muyu_speaker_rotation_valid(45u) && !muyu_speaker_rotation_valid(360u));
    assert(muyu_speaker_normalize_rotation(45u) == 0u);
    assert(muyu_speaker_normalize_rotation(270u) == 270u);

    const int16_t L = 12000, R = -8000;
    const int16_t stereo[2] = {L, R};
    int16_t out[4] = {};

    // 0 deg (landscape, camera top): BL=L, TR=R, TL=L, BR=R
    muyu_mix_stereo_to_tdm4(out, stereo, 1u, ERHAI_OUTPUT_VOLUME_Q15_ONE, false,
                            kSoftRampFrames, kSoftRampFrames, 0u);
    assert(out[0] == L && out[1] == R && out[2] == L && out[3] == R);

    // 90 deg (tablet 90 CCW, camera right): L={BL,BR}(0,3), R={TR,TL}(1,2)
    muyu_mix_stereo_to_tdm4(out, stereo, 1u, ERHAI_OUTPUT_VOLUME_Q15_ONE, false,
                            kSoftRampFrames, kSoftRampFrames, 90u);
    assert(out[0] == L && out[1] == R && out[2] == R && out[3] == L);

    // 180 deg (upside-down landscape, camera bottom): L={TR,BR}(1,3), R={BL,TL}(0,2)
    muyu_mix_stereo_to_tdm4(out, stereo, 1u, ERHAI_OUTPUT_VOLUME_Q15_ONE, false,
                            kSoftRampFrames, kSoftRampFrames, 180u);
    assert(out[0] == R && out[1] == L && out[2] == R && out[3] == L);

    // 270 deg (tablet 90 CW, camera left): L={TR,TL}(1,2), R={BL,BR}(0,3)
    muyu_mix_stereo_to_tdm4(out, stereo, 1u, ERHAI_OUTPUT_VOLUME_Q15_ONE, false,
                            kSoftRampFrames, kSoftRampFrames, 270u);
    assert(out[0] == R && out[1] == L && out[2] == L && out[3] == R);

    // Invalid rotation angle falls back to 0 deg.
    muyu_mix_stereo_to_tdm4(out, stereo, 1u, ERHAI_OUTPUT_VOLUME_Q15_ONE, false,
                            kSoftRampFrames, kSoftRampFrames, 135u);
    assert(out[0] == L && out[1] == R && out[2] == L && out[3] == R);

    // swapLR XORs cleanly with 90 deg rotation (swapping L/R at 90 deg yields 270 deg!).
    muyu_mix_stereo_to_tdm4_smooth(out, stereo, 1u, ERHAI_OUTPUT_VOLUME_Q15_ONE, ERHAI_OUTPUT_VOLUME_Q15_ONE,
                                   ERHAI_OUTPUT_VOLUME_Q15_ONE, ERHAI_OUTPUT_VOLUME_Q15_ONE, true, 0u, 90u);
    assert(out[0] == R && out[1] == L && out[2] == L && out[3] == R);
}

void testDpAudioSoftwareScaffolding() {
    using namespace muyuaudio;
    // Live DP audio MUST be hardware-gated OFF by default (待对照 muyu 实时 FDT/厂商模块核实).
    assert(kDpAudioLiveEnabled == false);

    // 1. AudioReach speaker graph packets through ar_speaker match legacy builders byte-for-byte.
    uint8_t legacy[512] = {}, generic[512] = {};
    const ArFormat spkStream = {48000u, 16u, 4u};
    const ArFormat spkSlots = {48000u, 32u, 4u};
    uint32_t n1 = ar_open_speaker_device(legacy, sizeof legacy, AR_PORT_APM, 1u);
    uint32_t n2 = ar_open_playback_device(generic, sizeof generic, AR_PORT_APM, 1u, &ar_speaker);
    assert(n1 > 0u && n1 == n2 && memcmp(legacy, generic, n1) == 0);
    n1 = ar_config_speaker_logger(legacy, sizeof legacy, AR_PORT_APM, 2u);
    n2 = ar_config_device_logger(generic, sizeof generic, AR_PORT_APM, 2u, &ar_speaker);
    assert(n1 > 0u && n1 == n2 && memcmp(legacy, generic, n1) == 0);
    n1 = ar_config_speaker_mfc(legacy, sizeof legacy, AR_PORT_APM, 3u, &spkSlots);
    n2 = ar_config_playback_mfc(generic, sizeof generic, AR_PORT_APM, 3u, &ar_speaker, &spkSlots);
    assert(n1 > 0u && n1 == n2 && memcmp(legacy, generic, n1) == 0);
    n1 = ar_open_playback_stream(legacy, sizeof legacy, AR_PORT_APM, 4u);
    n2 = ar_open_playback_stream_for(generic, sizeof generic, AR_PORT_APM, 4u, &ar_speaker);
    assert(n1 > 0u && n1 == n2 && memcmp(legacy, generic, n1) == 0);
    n1 = ar_config_playback_stream(legacy, sizeof legacy, AR_PORT_APM, 5u, &spkStream);
    n2 = ar_config_playback_stream_for(generic, sizeof generic, AR_PORT_APM, 5u, &ar_speaker, &spkStream);
    assert(n1 > 0u && n1 == n2 && memcmp(legacy, generic, n1) == 0);
    n1 = ar_config_playback_shmem(legacy, sizeof legacy, AR_PORT_APM, 6u, &spkStream);
    n2 = ar_config_playback_shmem_for(generic, sizeof generic, AR_PORT_APM, 6u, &ar_speaker, &spkStream);
    assert(n1 > 0u && n1 == n2 && memcmp(legacy, generic, n1) == 0);
    n1 = ar_write(legacy, sizeof legacy, AR_PORT_DATA, 7u, 0x180000000ULL, 0x42u, 3840u);
    n2 = ar_write_to(generic, sizeof generic, AR_PORT_DATA, 7u, ar_speaker.shmem, 0x180000000ULL, 0x42u, 3840u);
    assert(n1 > 0u && n1 == n2 && memcmp(legacy, generic, n1) == 0);

    // 2. DisplayPort AudioReach pure-software packet builders (24-bit in 32-bit container, 2ch, 48 kHz).
    const ArFormat dpFmt = dpAudioDefaultFormat();
    assert(dpFmt.rate == 48000u && dpFmt.bits == 24u && dpFmt.channels == 2u);
    assert(ar_open_playback_device(generic, sizeof generic, AR_PORT_APM, 10u, &ar_display) > 0u);
    assert(ar_config_device_logger(generic, sizeof generic, AR_PORT_APM, 11u, &ar_display) > 0u);
    assert(ar_config_playback_mfc(generic, sizeof generic, AR_PORT_APM, 12u, &ar_display, &dpFmt) > 0u);
    assert(ar_config_display_sink(generic, sizeof generic, AR_PORT_APM, 13u, &dpFmt) > 0u);
    assert(ar_open_playback_stream_for(generic, sizeof generic, AR_PORT_APM, 14u, &ar_display) > 0u);
    assert(ar_config_playback_stream_for(generic, sizeof generic, AR_PORT_APM, 15u, &ar_display, &dpFmt) > 0u);
    assert(ar_config_playback_logger_for(generic, sizeof generic, AR_PORT_APM, 16u, &ar_display) > 0u);
    assert(ar_config_playback_shmem_for(generic, sizeof generic, AR_PORT_APM, 17u, &ar_display, &dpFmt) > 0u);
    assert(ar_write_to(generic, sizeof generic, AR_PORT_DATA, 18u, ar_display.shmem, 0x180000000ULL, 0x99u, 3840u) > 0u);
    // Reject non-stereo formats on ar_config_display_sink.
    const ArFormat badDpFmt = {48000u, 24u, 4u};
    assert(ar_config_display_sink(generic, sizeof generic, AR_PORT_APM, 19u, &badDpFmt) == 0u);

    // 3. 24-in-32 PCM format packing helpers (high-24 HAL -> low-24 AudioReach, and S16 -> low-24).
    const int32_t hi24[2] = {int32_t(0x7fffff00u), int32_t(0x80000000u)};
    int32_t lo24[2] = {};
    muyu_dp_pack_hi24_to_lo24(lo24, hi24, 2u);
    assert(lo24[0] == 0x007fffff && lo24[1] == -0x00800000);
    const int16_t s16[2] = {0x1234, -0x2345};
    muyu_dp_pack_s16_to_lo24(lo24, s16, 2u);
    assert(lo24[0] == (0x1234 << 8) && lo24[1] == (-0x2345 * 256));

    // 4. DpAudioScaffold lifecycle: fail-closed when liveGateEnabled == false (default),
    //    ordered link-acquire -> graph-start -> graph-close-before-link-release when enabled in test.
    DpAudioScaffold sc{};
    assert(!sc.liveGateEnabled && !sc.canStartLiveStream());
    assert(sc.onDisplayPlug(0x1234u, 0x5678u, "DEL", "Dell U2723QE"));
    assert(sc.display.generation == 1u && strcmp(sc.display.vendor, "DEL") == 0);
    assert(!sc.requestStream(true)); // Fail-closed under default hardware gate!
    assert(sc.phase == DpAudioPhase::AttachedIdle && sc.linkAcquireCount == 0u);

    // Simulate gated-ON software lifecycle (offline test only).
    sc.liveGateEnabled = true;
    assert(sc.requestStream(true) && sc.phase == DpAudioPhase::StartingLink && sc.linkAcquireCount == 1u);
    assert(sc.onLinkAudioGranted(true) && sc.phase == DpAudioPhase::GraphRunning && sc.timestampSeed == 1u);
    // Link drop must wait for graph close BEFORE releasing link audio.
    assert(sc.onLinkGoingDown(false) && sc.phase == DpAudioPhase::StoppingGraph && sc.linkReleaseCount == 0u);
    sc.onGraphClosed();
    assert(sc.phase == DpAudioPhase::AttachedIdle && sc.graphCloseCount == 1u && sc.linkReleaseCount == 1u);
    // Rebuild increments timestampSeed (erhai 0e573eb4).
    assert(sc.requestStream(true) && sc.onLinkAudioGranted(true) && sc.timestampSeed == 2u);
    assert(sc.onLinkGoingDown(true) && !sc.displayPresent);
    sc.onGraphClosed();
    assert(sc.phase == DpAudioPhase::Detached && sc.linkReleaseCount == 2u);
}

static void testZ83AudioSecurityDataSourceAndCaptureRecovery() {
    // 1. P0 TCC bypass guard: both entitlement AND platform binary required.
    assert(!(AudioDriverHost{false, false}).allowed());
    assert(!(AudioDriverHost{true, false}).allowed());   // ad-hoc signed binary with private entitlement MUST fail
    assert(!(AudioDriverHost{false, true}).allowed());
    assert((AudioDriverHost{true, true}).allowed());

    // 2. P0 setProperties guard: level/mute require Console or Root; hog mode open to HAL.
    assert(!audioDeviceControlsAllowed(true, CallerPrivilege::None));
    assert(audioDeviceControlsAllowed(true, CallerPrivilege::Console));
    assert(audioDeviceControlsAllowed(true, CallerPrivilege::Root));
    assert(audioDeviceControlsAllowed(false, CallerPrivilege::None));
    assert(audioDeviceControlsAllowed(false, CallerPrivilege::Console));
    assert(audioDeviceControlsAllowed(false, CallerPrivilege::Root));

    // 3. P1 CoreAudio 27.3 'dsrc' ('imic' / 'ispk') control publication.
    struct MockObj {
        int refs = 1;
        virtual ~MockObj() = default;
        void retain() { ++refs; }
        void release() { if (--refs == 0) delete this; }
    };
    struct MockBool : MockObj { bool v; explicit MockBool(bool b) : v(b) {} };
    struct MockNum : MockObj {
        uint64_t v;
        MockNum(uint64_t x) : v(x) {}
        static MockNum *withNumber(uint64_t x, unsigned) { return new MockNum(x); }
    };
    struct MockStr : MockObj {
        std::string s;
        explicit MockStr(const char *c) : s(c) {}
        static MockStr *withCString(const char *c) { return new MockStr(c); }
    };
    struct MockArr : MockObj {
        std::vector<MockObj *> items;
        ~MockArr() override { for (auto *o : items) o->release(); }
        static MockArr *withCapacity(unsigned) { return new MockArr(); }
        bool setObject(MockObj *o) { o->retain(); items.push_back(o); return true; }
    };
    struct MockDict : MockObj {
        std::vector<std::pair<std::string, MockObj *>> kv;
        ~MockDict() override { for (auto &p : kv) p.second->release(); }
        static MockDict *withCapacity(unsigned) { return new MockDict(); }
        bool setObject(const char *k, MockObj *o) { o->retain(); kv.emplace_back(k, o); return true; }
        MockObj *get(const char *k) const {
            for (const auto &p : kv) if (p.first == k) return p.second;
            return nullptr;
        }
    };
    auto setNum = [](MockDict *d, const char *k, uint32_t v) {
        MockNum *n = MockNum::withNumber(v, 32);
        const bool ok = n && d->setObject(k, n);
        if (n) n->release();
        return ok;
    };
    for (bool isInput : {false, true}) {
        MockArr *arr = MockArr::withCapacity(1);
        MockBool *ro = new MockBool(true);
        piano_audio_add_data_source<MockDict, MockNum, MockStr>(arr, 5u, isInput, ro, setNum);
        assert(arr->items.size() == 1u);
        auto *ctl = static_cast<MockDict *>(arr->items[0]);
        assert(static_cast<MockNum *>(ctl->get("control ID"))->v == 5u);
        assert(static_cast<MockNum *>(ctl->get("base class"))->v == 0x736c6374u); // 'slct'
        assert(static_cast<MockNum *>(ctl->get("class"))->v == 0x64737263u);      // 'dsrc'
        assert(static_cast<MockNum *>(ctl->get("scope"))->v == piano_audio_control_scope(isInput));
        assert(static_cast<MockNum *>(ctl->get("value"))->v == (isInput ? 0x696d6963u : 0x6973706bu));
        assert(static_cast<MockBool *>(ctl->get("read only"))->v == true);
        auto *sels = static_cast<MockArr *>(ctl->get("selectors"));
        assert(sels && sels->items.size() == 1u);
        auto *item = static_cast<MockDict *>(sels->items[0]);
        assert(static_cast<MockStr *>(item->get("name"))->s == (isInput ? "Internal Microphone" : "Internal Speakers"));
        ro->release();
        arr->release();
    }

    // 4. P1 Capture GraphLeftovers + ar_seq_init_cleanup recovery (replaces permanent disabled=true wedge).
    {
        ArMicPlan plan{};
        ar_mic_defaults(&plan);
        plan.buffer_phys = 0x90000000ULL;
        plan.buffer_bytes = 256u * 1024u;
        unsigned gCount = 0, cCount = 0;
        const ArStep *gSteps = ar_capture_graph_steps(&gCount);
        const ArStep *cSteps = ar_capture_clock_steps(&cCount);
        assert(gCount > 0 && cCount > 0);

        muyuaudio::GraphLeftovers graphLeft{}, clocksLeft{};
        ArSeq failedGraph{};
        ar_seq_init_cleanup(&failedGraph, gSteps, gCount, AR_PORT_APM, AR_PORT_PRM, 0x20000200u, &plan, 0x55aa1234u);
        for (unsigned i = 0; i < gCount; ++i)
            if (gSteps[i].undo_opcode == AR_OP_MEM_UNMAP) failedGraph.failed_undos = 1u << i;
        failedGraph.undo_errors = 1u;
        failedGraph.dsp_down = 0;
        graphLeft.record(failedGraph);
        assert(graphLeft.uncertain() && graphLeft.handle == 0x55aa1234u);

        ArSeq failedClocks{};
        failedClocks.failed_undos = 1u;
        failedClocks.undo_errors = 1u;
        failedClocks.dsp_down = 0;
        clocksLeft.record(failedClocks);
        assert(clocksLeft.uncertain() && clocksLeft.handle == 0u);

        // Cleanup pass unwinds leftover graph then clocks; clean completion clears uncertain state.
        ArSeq cleanGraph{};
        ar_seq_init_cleanup(&cleanGraph, gSteps, gCount, AR_PORT_APM, AR_PORT_PRM, 0x20000200u, &plan, graphLeft.handle);
        assert(cleanGraph.handle == 0x55aa1234u && cleanGraph.state == ArSeqUnwinding);
        cleanGraph.timeouts = 0;
        cleanGraph.dsp_down = 0;
        graphLeft.record(cleanGraph);
        assert(!graphLeft.uncertain() && graphLeft.handle == 0u);

        ArSeq cleanClocks{};
        ar_seq_init_cleanup(&cleanClocks, cSteps, cCount, AR_PORT_APM, AR_PORT_PRM, 0x20000000u, &plan, 0u);
        assert(cleanClocks.state == ArSeqUnwinding);
        cleanClocks.failed_undos = 1u;
        cleanClocks.timeouts = 1;
        clocksLeft.record(cleanClocks);
        assert(clocksLeft.uncertain());
        // DspSession::Back reconnect resets both leftovers cleanly.
        clocksLeft.reset();
        graphLeft.reset();
        assert(!clocksLeft.uncertain() && !graphLeft.uncertain());
    }
}

static void testAudio64BitWrapAndSleepCancel() {
    // 1. 64-bit frame-to-ns conversion stays overflow-free past 2^32 frames (~24.85 h) and 5 days.
    assert(piano_audio_frames_to_ns(PIANO_AUDIO_LEGACY_PERIOD_FRAMES) == 5000000ULL);
    assert(piano_audio_frames_to_ns(PIANO_AUDIO_PERIOD_FRAMES) == 10000000ULL);
    const uint64_t fiveDaysSec = 5ULL * 86400ULL;
    const uint64_t fiveDaysFrames = fiveDaysSec * PIANO_AUDIO_RATE + PIANO_AUDIO_LEGACY_PERIOD_FRAMES;
    assert(fiveDaysFrames > (1ULL << 32));
    assert(piano_audio_frames_to_ns(fiveDaysFrames) == fiveDaysSec * 1000000000ULL + 5000000ULL);
    assert(piano_audio_frames_to_ns(fiveDaysFrames + 1ULL) - piano_audio_frames_to_ns(fiveDaysFrames) == 20833ULL);

    // 2. 64-bit ring copy / zero across 2^32 boundary with non-power-of-two ring_frames (7680 = PIANO_AUDIO_RING_FRAMES).
    // Note: 2^32 % 7680 == 4096 != 0, so a 32-bit frame truncation causes an immediate discontinuity at 24.85 h!
    static_assert((1ULL << 32) % PIANO_AUDIO_RING_FRAMES == 4096u, "non-zero 2^32 modulus exercises 64-bit wrap bug");
    std::vector<int16_t> ring(PIANO_AUDIO_RING_FRAMES * 2u, 0);
    std::vector<int16_t> src(480u * 2u, 0);
    std::vector<int16_t> dst(480u * 2u, 0);
    for (uint32_t i = 0; i < 480u * 2u; ++i) {
        src[i] = int16_t(((i * 37u) % 20000u) - 10000);
    }

    // Test frames straddling 2^32, straddling ring end above 2^32, and at 5 days (> 2^34).
    const uint64_t testFrames[] = {
        (1ULL << 32) - 240ULL,
        (1ULL << 32) - 1ULL,
        (1ULL << 32),
        (1ULL << 32) + (PIANO_AUDIO_RING_FRAMES - 4096u) - 120ULL,  // wraps across ring end 7680 -> 0
        fiveDaysFrames + (PIANO_AUDIO_RING_FRAMES - 100u),
    };
    for (uint64_t f : testFrames) {
        std::fill(ring.begin(), ring.end(), int16_t(0x1234));
        piano_audio_copy_to_ring(ring.data(), PIANO_AUDIO_RING_FRAMES, f, src.data(), 480u, 2u);
        for (uint32_t i = 0; i < 480u; ++i) {
            const uint32_t expectedSlot = uint32_t((f + i) % PIANO_AUDIO_RING_FRAMES);
            assert(ring[expectedSlot * 2u + 0u] == src[i * 2u + 0u]);
            assert(ring[expectedSlot * 2u + 1u] == src[i * 2u + 1u]);
        }
        std::fill(dst.begin(), dst.end(), int16_t(0));
        piano_audio_copy_from_ring(dst.data(), ring.data(), PIANO_AUDIO_RING_FRAMES, f, 480u, 2u);
        assert(memcmp(dst.data(), src.data(), src.size() * sizeof(int16_t)) == 0);

        piano_audio_zero_ring(ring.data(), PIANO_AUDIO_RING_FRAMES, f, 480u, 2u);
        for (uint32_t i = 0; i < 480u; ++i) {
            const uint32_t expectedSlot = uint32_t((f + i) % PIANO_AUDIO_RING_FRAMES);
            assert(ring[expectedSlot * 2u + 0u] == 0);
            assert(ring[expectedSlot * 2u + 1u] == 0);
        }
        // Adjacent untouched slot must remain 0x1234.
        const uint32_t afterSlot = uint32_t((f + 480ULL) % PIANO_AUDIO_RING_FRAMES);
        assert(ring[afterSlot * 2u + 0u] == 0x1234 && ring[afterSlot * 2u + 1u] == 0x1234);
    }

    // 3. Sleep-cancel drain safety budgets and cancel-reason contract.
    static_assert(MUYU_AUDIO_SLEEP_DRAIN_MS == 8000u, "bounded sleep drain must be 8s");
    static_assert(MUYU_AUDIO_PM_TIMEOUT_US == 12000000u, "PM async budget must exceed 8s drain");
    assert(muyu_audio_sleep_cancel_reason(0, 0) == nullptr);
    assert(muyu_audio_sleep_cancel_reason(-1, 0) != nullptr);
    assert(muyu_audio_sleep_cancel_reason(0, -1) != nullptr);
    assert(muyu_audio_sleep_cancel_reason(-1, -1) != nullptr);
}

struct WcdTestHarness {
    struct Event {
        enum Kind : uint8_t { RegWrite, PortOn, PortOff, DecOn, DecOff, Delay };
        Kind kind;
        uint16_t reg;
        uint8_t val;
    };

    MockSdwState hw{};
    muyupcm::HostMmioBus mmioBus{MockSdwState::rd, MockSdwState::wr, &hw};
    muyucapture::SoundWire bus{};
    std::vector<Event> log;
    unsigned readCount = 0;
    unsigned writeCount = 0;
    unsigned portOnCount = 0;
    unsigned portOffCount = 0;
    unsigned decOnCount = 0;
    unsigned decOffCount = 0;
    unsigned totalDelayMs = 0;
    uint8_t lastDecGain = 0;
    bool decimatorsActive = false;

    // Optional fault injection hooks
    uint16_t failWriteReg = 0;
    uint8_t failWriteVal = 0;
    bool failWriteMatchVal = false;
    bool failWriteArmed = false;
    uint16_t corruptReadbackReg = 0;
    uint8_t corruptReadbackXor = 0;
    unsigned corruptReadbackSkip = 0;
    bool corruptReadbackArmed = false;
    bool failPortOn = false;
    bool failDecOn = false;

    void resetBus(uint8_t chipId1 = 0x05u, uint8_t earStatus = 0x12u, uint8_t efuse = 0x0au,
                  uint8_t txClkRate = 0x03u) {
        hw = {};
        hw.devId1 = (uint64_t(muyu::micboard::tx_uid) << 40) | (uint64_t(muyu::micboard::manufacturer) << 24) |
                    (uint64_t(muyu::micboard::part) << 8) | 0x05u;
        hw.slaveRegs[muyucapture::wcd9395_reg::kDigChipId1] = chipId1;
        hw.slaveRegs[muyucapture::wcd9395_reg::kAnaEarStatus] = earStatus;
        hw.slaveRegs[muyucapture::wcd9395_reg::kDigEfuseVariant] = efuse;
        hw.slaveRegs[muyucapture::wcd9395_reg::kDigSwrTxClkRate] = txClkRate;
        mmioBus = {MockSdwState::rd, MockSdwState::wr, &hw};
        bus = {};
        bus.master.bus = &mmioBus;
        assert(bus.start(muyu::micboard::tx_uid));
    }

    void clearFaults() {
        failWriteReg = 0;
        failWriteVal = 0;
        failWriteMatchVal = false;
        failWriteArmed = false;
        corruptReadbackReg = 0;
        corruptReadbackXor = 0;
        corruptReadbackSkip = 0;
        corruptReadbackArmed = false;
        failPortOn = false;
        failDecOn = false;
    }

    void clearCounters() {
        log.clear();
        readCount = writeCount = portOnCount = portOffCount = decOnCount = decOffCount = totalDelayMs = 0;
    }

    muyucapture::Wcd9395Io io(bool withDecimators = true) {
        muyucapture::Wcd9395Io out{};
        out.ctx = this;
        out.read = [](void *c, uint16_t reg, uint8_t &val) -> bool {
            auto *h = static_cast<WcdTestHarness *>(c);
            ++h->readCount;
            if (!h->bus.read(reg, val)) return false;
            if (h->corruptReadbackArmed && reg == h->corruptReadbackReg) {
                if (h->corruptReadbackSkip > 0u) {
                    --h->corruptReadbackSkip;
                } else {
                    h->corruptReadbackArmed = false;
                    val ^= h->corruptReadbackXor;
                }
            }
            return true;
        };
        out.write = [](void *c, uint16_t reg, uint8_t val) -> bool {
            auto *h = static_cast<WcdTestHarness *>(c);
            ++h->writeCount;
            if (h->failWriteArmed && reg == h->failWriteReg && (!h->failWriteMatchVal || val == h->failWriteVal)) {
                h->failWriteArmed = false;
                return false;
            }
            if (!h->bus.write(reg, val)) return false;
            h->log.push_back({Event::RegWrite, reg, val});
            return true;
        };
        out.streamPort = [](void *c, bool enable) -> bool {
            auto *h = static_cast<WcdTestHarness *>(c);
            if (enable) {
                ++h->portOnCount;
                if (h->failPortOn) return false;
                if (!h->bus.stream(true)) return false;
                h->log.push_back({Event::PortOn, 0u, 1u});
                return true;
            }
            ++h->portOffCount;
            if (!h->bus.stream(false)) return false;
            h->log.push_back({Event::PortOff, 0u, 0u});
            return true;
        };
        if (withDecimators) {
            out.enableDecimators = [](void *c, uint8_t gain) -> bool {
                auto *h = static_cast<WcdTestHarness *>(c);
                ++h->decOnCount;
                h->lastDecGain = gain;
                h->decimatorsActive = true;
                h->log.push_back({Event::DecOn, 0u, gain});
                return !h->failDecOn;
            };
            out.disableDecimators = [](void *c) {
                auto *h = static_cast<WcdTestHarness *>(c);
                ++h->decOffCount;
                h->decimatorsActive = false;
                h->log.push_back({Event::DecOff, 0u, 0u});
            };
        }
        out.delayMs = [](void *c, unsigned ms) {
            auto *h = static_cast<WcdTestHarness *>(c);
            h->totalDelayMs += ms;
            h->log.push_back({Event::Delay, 0u, uint8_t(ms > 255u ? 255u : ms)});
            IOSleep(ms);
        };
        return out;
    }

    int findEvent(Event::Kind kind, uint16_t reg = 0u, int matchVal = -1, size_t start = 0u) const {
        for (size_t i = start; i < log.size(); ++i) {
            if (log[i].kind != kind) continue;
            if (kind == Event::RegWrite && log[i].reg != reg) continue;
            if (matchVal >= 0 && log[i].val != uint8_t(matchVal)) continue;
            return int(i);
        }
        return -1;
    }
};

static void buildBoardCaptureSpecs(muyucapture::CapturePathSpec out[2]) {
    static_assert(sizeof(muyu::micboard::paths) / sizeof(muyu::micboard::paths[0]) == 2u, "expected dual-mic paths");
    for (unsigned i = 0; i < 2u; ++i) {
        out[i] = {muyu::micboard::paths[i].amic, muyu::micboard::paths[i].adc, muyu::micboard::paths[i].bias,
                  muyu::micboard::paths[i].dec};
    }
}

static void testWcd9395RegisterHelpersAndBoardContract() {
    using namespace muyucapture;
    namespace r = wcd9395_reg;

    // Voltage-to-code mapping (50 mV step, 1000..2850 mV)
    assert(r::micbiasVoutCode(500u) == 0u);
    assert(r::micbiasVoutCode(1000u) == 0u);
    assert(r::micbiasVoutCode(1800u) == 16u);
    assert(r::micbiasVoutCode(muyu::micboard::micbias_mv) == 0x23u); // 2750 mV -> 35 (0x23)
    assert(r::micbiasVoutCode(2850u) == 37u);
    assert(r::micbiasVoutCode(3300u) == 37u);

    assert(r::anaMicbReg(1u) == 0x3022u && r::anaMicbReg(2u) == 0x3023u);
    assert(r::anaMicbReg(3u) == 0x3025u && r::anaMicbReg(4u) == 0x3026u);
    assert(r::anaMicbReg(0u) == 0u && r::anaMicbReg(5u) == 0u);

    assert(r::anaTxChReg(1u) == 0x300eu && r::anaTxChReg(4u) == 0x3011u);
    assert(r::anaTxChReg(0u) == 0u && r::anaTxChReg(5u) == 0u);
    assert(r::anaTxChHpfReg(1u) == 0x300fu && r::anaTxChHpfReg(2u) == 0x300fu);
    assert(r::anaTxChHpfReg(3u) == 0x3011u && r::anaTxChHpfReg(4u) == 0x3011u);
    assert(r::anaTxChHpfBit(1u) == 0x40u && r::anaTxChHpfBit(2u) == 0x20u);
    assert(r::anaTxChHpfBit(3u) == 0x40u && r::anaTxChHpfBit(4u) == 0x20u);
    assert(r::txAmicMuxReg(1u) == 0x3127u && r::txAmicMuxShift(1u) == 0u);
    assert(r::txAmicMuxReg(4u) == 0x3128u && r::txAmicMuxShift(4u) == 3u);
    assert(r::amicMuxCode(1u, 1u) == 1u && r::amicMuxCode(4u, 5u) == 4u);
    assert(r::amicMuxCode(3u, 2u) == 0u && r::amicMuxCode(4u, 2u) == 0u);
    assert(r::txAnaModeReg(1u) == 0x3410u && r::txAnaModeShift(1u) == 0u);
    assert(r::txAnaModeReg(4u) == 0x3411u && r::txAnaModeShift(4u) == 4u);
    assert(r::digTxClkBit(1u) == 0x10u && r::digTxClkBit(4u) == 0x80u);
    assert(r::clampAdcGain(12u) == 12u && r::clampAdcGain(99u) == 31u);
    assert(r::clampDecimatorGain(24u) == 24u && r::clampDecimatorGain(200u) == 84u);

    // Invalid config checks
    WcdTestHarness h{};
    h.resetBus();
    Wcd9395CaptureController ctl{};
    CapturePathSpec boardSpecs[2]{};
    buildBoardCaptureSpecs(boardSpecs);
    const Wcd9395Io nullIo{};
    assert(ctl.powerUp(nullIo, boardSpecs, 2u, 2750u, 12u) == Wcd9395Error::InvalidConfig);
    assert(ctl.powerUp(h.io(), nullptr, 2u, 2750u, 12u) == Wcd9395Error::InvalidConfig);
    assert(ctl.powerUp(h.io(), boardSpecs, 0u, 2750u, 12u) == Wcd9395Error::InvalidConfig);
    const CapturePathSpec dupAdc[2] = {{1u, 1u, 1u, 0u}, {5u, 1u, 4u, 1u}};
    assert(ctl.powerUp(h.io(), dupAdc, 2u, 2750u, 12u) == Wcd9395Error::InvalidConfig);
    const CapturePathSpec badBias[1] = {{1u, 1u, 5u, 0u}};
    assert(ctl.powerUp(h.io(), badBias, 1u, 2750u, 12u) == Wcd9395Error::InvalidConfig);
    const CapturePathSpec badAmic2OnAdc4[1] = {{2u, 4u, 4u, 1u}};
    assert(ctl.powerUp(h.io(), badAmic2OnAdc4, 1u, 2750u, 12u) == Wcd9395Error::InvalidConfig);
    assert(!ctl.anyActive());
}

static void testWcd9395FullPowerUpAndPowerDownSequence() {
    using namespace muyucapture;
    namespace r = wcd9395_reg;

    WcdTestHarness h{};
    h.resetBus(0x05u, 0x24u, 0x0au, 0x03u);
    // Pre-set stale mux/mode/bias values to confirm powerUp programs exact silicon encodings.
    h.hw.slaveRegs[r::kTxAmicMux12] = 0x07u;
    h.hw.slaveRegs[r::kTxAmicMux34] = 0x38u;
    h.hw.slaveRegs[r::kDigCdcTxAnaMode01] = 0x05u;
    h.hw.slaveRegs[r::kDigCdcTxAnaMode23] = 0x50u;
    h.hw.slaveRegs[r::kAnaTxBiasTest] = 0x01u;

    CapturePathSpec specs[2]{};
    buildBoardCaptureSpecs(specs);
    Wcd9395CaptureController ctl{};

    const Wcd9395Error upErr = ctl.powerUp(h.io(), specs, 2u, muyu::micboard::micbias_mv,
                                           muyu::micboard::adc_gain, muyu::micboard::decimator_gain_db);
    assert(upErr == Wcd9395Error::Ok);
    assert(ctl.online && ctl.probed && ctl.codecPrepared && ctl.starts == 1u && ctl.stops == 0u);
    assert(ctl.probeInfo.chipId1 == 0x05u && ctl.probeInfo.earStatus == 0x24u && ctl.probeInfo.variant() == 5u);
    assert(ctl.probeInfo.txClkRate == r::kSwrTxClkRateActive);

    // Verify chronological power-up register ordering against verified WCD9395 silicon sequence:
    // CDC_RST_CTL(0x03) -> ANA_BIAS precharge(0xc0) -> steady(0x80) -> TX clocks(0x3409/0x3408/0x3417/0x3457) ->
    // MICBIAS1/4(0x63) + AMIC mux(0x3127=1, 0x3128=0x20) + HPF init pulse + ADC normal mode(0x3410=1, 0x3411=0x10) +
    // PGA gain(12) -> SWR_TX_CLK_RATE(0x3405=0x00) -> SoundWire DP1 -> decimators.
    const int idxRst = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcRstCtl, r::kDigCdcRstRelease);
    const int idxBiasPre = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaBias, 0xc0);
    const int idxBiasSteady = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaBias, 0x80);
    const int idxDigClk = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcDigClkCtl, 0xf0);
    const int idxAnaClk = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcAnaClkCtl, 0x18);
    const int idxTxBiasClk = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcTxBiasClk, 0x01);
    const int idxReq = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcReqCtl, 0x02);
    const int idxMicb1 = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaMicb1, 0x63);
    const int idxMux1 = h.findEvent(WcdTestHarness::Event::RegWrite, r::kTxAmicMux12, 0x01);
    const int idxHpf1On = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaTxCh2, 0x40);
    const int idxMode1 = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcTxAnaMode01, 0x01);
    const int idxHpf1Off = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaTxCh2, 0x00, size_t(idxHpf1On + 1));
    const int idxGain1 = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaTxCh1, 0x0c);
    const int idxMicb4 = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaMicb4, 0x63);
    const int idxMux4 = h.findEvent(WcdTestHarness::Event::RegWrite, r::kTxAmicMux34, 0x20);
    const int idxHpf4On = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaTxCh4, 0x20);
    const int idxMode4 = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcTxAnaMode23, 0x10);
    const int idxHpf4Off = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaTxCh4, 0x00, size_t(idxHpf4On + 1));
    const int idxGain4 = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaTxCh4, 0x0c);
    const int idxSwrRate = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigSwrTxClkRate, 0x00);
    const int idxPortOn = h.findEvent(WcdTestHarness::Event::PortOn);
    const int idxDecOn = h.findEvent(WcdTestHarness::Event::DecOn, 0u, int(muyu::micboard::decimator_gain_db));

    assert(idxRst >= 0 && idxBiasPre > idxRst && idxBiasSteady > idxBiasPre);
    assert(idxDigClk > idxBiasSteady && idxAnaClk > idxDigClk && idxTxBiasClk > idxAnaClk && idxReq > idxTxBiasClk);
    assert(idxMicb1 > idxReq && idxMux1 > idxMicb1 && idxHpf1On > idxMux1 && idxMode1 > idxHpf1On);
    assert(idxHpf1Off > idxMode1 && idxGain1 > idxHpf1Off);
    assert(idxMicb4 > idxGain1 && idxMux4 > idxMicb4 && idxHpf4On > idxMux4 && idxMode4 > idxHpf4On);
    assert(idxHpf4Off > idxMode4 && idxGain4 > idxHpf4Off);
    assert(idxSwrRate > idxGain4 && idxPortOn > idxSwrRate && idxDecOn > idxPortOn);

    // Final active silicon register state checks
    assert(h.hw.slaveRegs[r::kDigCdcRstCtl] == r::kDigCdcRstRelease);
    assert(h.hw.slaveRegs[r::kAnaBias] == 0x80u);
    assert(h.hw.slaveRegs[r::kAnaTxBiasCtl1] == 0x14u && (h.hw.slaveRegs[r::kAnaTxBiasCtl2] & 0x1fu) == 0x08u);
    assert((h.hw.slaveRegs[r::kAnaTxBiasTest] & 0x01u) == 0x00u);
    for (unsigned i = 0u; i < 4u; ++i) {
        assert((h.hw.slaveRegs[r::kMicbTest1Base + 3u * i] & 0xe0u) == 0xe0u);
        assert((h.hw.slaveRegs[r::kMicbTest2Base + 3u * i] & 0x07u) == 0x01u);
    }
    assert(h.hw.slaveRegs[r::kAnaMicb1] == 0x63u && h.hw.slaveRegs[r::kAnaMicb4] == 0x63u);
    assert((h.hw.slaveRegs[r::kTxAmicMux12] & 0x07u) == 0x01u);
    assert((h.hw.slaveRegs[r::kTxAmicMux34] & 0x38u) == 0x20u);
    assert(h.hw.slaveRegs[r::kDigCdcAnaClkCtl] == 0x18u);
    assert(h.hw.slaveRegs[r::kDigCdcDigClkCtl] == 0xf0u);
    assert((h.hw.slaveRegs[r::kDigCdcTxBiasClk] & 0x01u) == 0x01u);
    assert((h.hw.slaveRegs[r::kDigCdcReqCtl] & 0x03u) == 0x02u);
    assert((h.hw.slaveRegs[r::kDigCdcTxAnaMode01] & 0x0fu) == 0x01u);
    assert((h.hw.slaveRegs[r::kDigCdcTxAnaMode23] & 0xf0u) == 0x10u);
    assert(h.hw.slaveRegs[r::kAnaTxCh1] == 0x0cu && h.hw.slaveRegs[r::kAnaTxCh4] == 0x0cu);
    assert(h.hw.slaveRegs[r::kDigSwrTxClkRate] == 0x00u);
    assert(h.hw.slaveRegs[0x120u + 0x10u * h.hw.activeBank] == 0x09u); // DP1 ADC1 | ADC4
    assert((h.hw.masterDp[h.hw.activeBank][0] >> 24) == 0x09u);
    assert(h.decimatorsActive && h.lastDecGain == 24u);
    assert(h.totalDelayMs >= (r::kBiasPrechargeMs + r::kMicbiasSettleMs));

    // Live analog PGA gain update while online (low 5 bits only, preserves upper bits)
    assert(ctl.updateAdcGain(h.io(), specs, 2u, 20u) == Wcd9395Error::Ok);
    assert(h.hw.slaveRegs[r::kAnaTxCh1] == 0x14u && h.hw.slaveRegs[r::kAnaTxCh4] == 0x14u);

    // Full reverse-order power-down verification
    h.clearCounters();
    assert(ctl.powerDown(h.io()) == Wcd9395Error::Ok);
    assert(!ctl.online && !ctl.anyActive() && ctl.stops == 1u);

    const int idxDecOff = h.findEvent(WcdTestHarness::Event::DecOff);
    const int idxPortOff = h.findEvent(WcdTestHarness::Event::PortOff);
    const int idxMode4Off = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcTxAnaMode23, 0x00);
    const int idxMode1Off = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcTxAnaMode01, 0x00);
    const int idxMux4Off = h.findEvent(WcdTestHarness::Event::RegWrite, r::kTxAmicMux34, 0x00);
    const int idxMux1Off = h.findEvent(WcdTestHarness::Event::RegWrite, r::kTxAmicMux12, 0x00);
    const int idxMicb4Off = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaMicb4, 0x23);
    const int idxMicb1Off = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaMicb1, 0x23);
    const int idxDigClkOff = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcDigClkCtl, 0x00);
    const int idxAnaClkOff = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcAnaClkCtl, 0x00);
    const int idxTxBiasClkOff = h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcTxBiasClk, 0x00);
    const int idxBiasOff = h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaBias, 0x00);

    assert(idxDecOff >= 0 && idxPortOff > idxDecOff);
    assert(idxMode4Off > idxPortOff && idxMode1Off > idxMode4Off);
    assert(idxMux4Off > idxMode1Off && idxMux1Off > idxMux4Off);
    assert(idxMicb4Off > idxMux1Off && idxMicb1Off > idxMicb4Off);
    assert(idxDigClkOff > idxMicb1Off && idxAnaClkOff > idxDigClkOff && idxTxBiasClkOff > idxAnaClkOff);
    assert(idxBiasOff > idxTxBiasClkOff);

    assert(!h.decimatorsActive);
    assert(h.hw.slaveRegs[0x120u + 0x10u * h.hw.activeBank] == 0x00u);
    assert(h.hw.slaveRegs[r::kDigCdcTxAnaMode01] == 0x00u && h.hw.slaveRegs[r::kDigCdcTxAnaMode23] == 0x00u);
    assert(h.hw.slaveRegs[r::kTxAmicMux12] == 0x00u && h.hw.slaveRegs[r::kTxAmicMux34] == 0x00u);
    assert(h.hw.slaveRegs[r::kAnaTxCh1] == 0x00u && h.hw.slaveRegs[r::kAnaTxCh4] == 0x00u);
    assert(h.hw.slaveRegs[r::kDigCdcDigClkCtl] == 0x00u && h.hw.slaveRegs[r::kDigCdcAnaClkCtl] == 0x00u);
    assert(h.hw.slaveRegs[r::kDigCdcTxBiasClk] == 0x00u);
    assert((h.hw.slaveRegs[r::kAnaMicb1] & r::kMicbModeMask) == 0x00u);
    assert((h.hw.slaveRegs[r::kAnaMicb4] & r::kMicbModeMask) == 0x00u);
    assert(h.hw.slaveRegs[r::kAnaBias] == 0x00u);
}

static void testMicIsolationHardware() {
    using namespace muyucapture;
    namespace r = wcd9395_reg;
    CapturePathSpec specs[2]{};
    buildBoardCaptureSpecs(specs);
    for (unsigned ch = 0; ch < 2; ++ch) {
        WcdTestHarness h{};
        h.resetBus();
        Wcd9395CaptureController ctl{};
        assert(ctl.powerUp(h.io(), &specs[ch], 1, 2750, 12, 24) == Wcd9395Error::Ok);
        assert(ctl.activeAdcMask == dualmic::adcMask(1u << ch));
        assert(ctl.activeBiasMask == (ch ? 8u : 1u) && ctl.decimatorsOn);
        assert(h.bus.verifiedBank == h.hw.activeBank && h.bus.verifiedMask == 9u);
        assert(dualmic::unusedPathsOff(1u << ch, h.bus));
        const auto &other = specs[1u - ch];
        for (unsigned reg : {r::txAmicMuxReg(other.adc), r::txAnaModeReg(other.adc), r::anaMicbReg(other.bias)}) {
            const uint8_t before = h.hw.slaveRegs[reg];
            h.hw.slaveRegs[reg] = 255;
            assert(!dualmic::unusedPathsOff(1u << ch, h.bus));
            h.hw.slaveRegs[reg] = before;
        }
        assert(ctl.powerDown(h.io()) == Wcd9395Error::Ok && h.bus.verifiedMask == 0u);
    }
    // Corrupt one setting *after* the switch, or drop its completion. This
    // used to leave the active bank driving both microphones on a failed open.
    for (unsigned bank : {0u, 1u}) {
        for (unsigned fault : {0x120u, 0x122u, 0x124u, 0x128u, 0xe0u, 0x1224u, 0x1228u, 0xffffu}) {
            WcdTestHarness h{};
            h.resetBus();
            h.hw.activeBank = bank;
            h.hw.latchFault = fault;
            Wcd9395CaptureController ctl{};
            assert(ctl.powerUp(h.io(), specs, 2, 2750, 12, 24) == Wcd9395Error::PortFailed);
            assert(!ctl.anyActive() && ctl.rollbacks == 1 && h.portOffCount == 1 && !h.decOnCount);
            assert(h.hw.slaveRegs[0x120u + 16u * h.hw.activeBank] == 0u);
            assert((h.hw.masterDp[h.hw.activeBank][0] >> 24) == 0u);
            assert(h.bus.verifiedMask == 0u && (h.bus.faultRegister || fault == 0xffffu));
            assert(ctl.powerUp(h.io(), specs, 2, 2750, 12, 24) == Wcd9395Error::Ok);
            assert(ctl.powerDown(h.io()) == Wcd9395Error::Ok);
        }
    }
    for (unsigned badOn = 0; badOn < 3; ++badOn) {
        for (unsigned badOff = 0; badOff < 4; ++badOff) {
            dualmic::Supplies s{};
            unsigned active = 0, calls[2] = {};
            auto index = [](const char *name) { return !strcmp(name, "bobb1") ? 0u : 1u; };
            auto enable = [&](const char *name, unsigned mv) {
                const unsigned i = index(name);
                assert(mv == (i ? 1800u : 0u));
                assert(!(active & (1u << i)));
                if (i == badOn) return -5;
                active |= 1u << i;
                return 0;
            };
            auto disable = [&](const char *name) {
                const unsigned i = index(name);
                ++calls[i];
                assert(active & (1u << i));
                if (badOff & (1u << i)) return -16;
                active &= ~(1u << i);
                return 0;
            };
            assert(s.acquire(enable, disable) == (badOn == 2 ? 0 : -5));
            if (badOn == 2) assert(s.release(disable) == (badOff ? -16 : 0));
            const unsigned outstanding = ((1u << badOn) - 1u) & badOff;
            assert(s.held == outstanding && s.held == active);
            assert(s.release([&](const char *name) {
                const unsigned i = index(name);
                assert(calls[i] == 1u && (active & (1u << i)));
                active &= ~(1u << i);
                return 0;
            }) == 0);
            assert(s.held == 0 && active == 0 && s.release(disable) == 0);
        }
    }
    puts("dual mic: two isolated analogue routes, 16 after-latch faults, 12 supply rollbacks passed");
}

static void testWcd9395IdempotencyAndMidSequenceRollback() {
    using namespace muyucapture;
    namespace r = wcd9395_reg;

    WcdTestHarness h{};
    CapturePathSpec specs[2]{};
    buildBoardCaptureSpecs(specs);
    Wcd9395CaptureController ctl{};

    auto assertNoHardwareLeaks = [&]() {
        assert(!ctl.online && !ctl.anyActive());
        assert(!h.decimatorsActive);
        assert(h.hw.slaveRegs[r::kAnaBias] == 0x00u);
        assert((h.hw.slaveRegs[r::kAnaMicb1] & r::kMicbModeMask) == 0x00u);
        assert((h.hw.slaveRegs[r::kAnaMicb4] & r::kMicbModeMask) == 0x00u);
        assert(h.hw.slaveRegs[r::kTxAmicMux12] == 0x00u);
        assert(h.hw.slaveRegs[r::kTxAmicMux34] == 0x00u);
        assert(h.hw.slaveRegs[r::kDigCdcTxAnaMode01] == 0x00u);
        assert(h.hw.slaveRegs[r::kDigCdcTxAnaMode23] == 0x00u);
        assert(h.hw.slaveRegs[r::kAnaTxCh1] == 0x00u);
        assert(h.hw.slaveRegs[r::kAnaTxCh4] == 0x00u);
        assert((h.hw.slaveRegs[r::kDigCdcAnaClkCtl] & r::kAnaTxClkMask) == 0x00u);
        assert((h.hw.slaveRegs[r::kDigCdcDigClkCtl] & r::kDigTxClkAllMask) == 0x00u);
        assert((h.hw.slaveRegs[r::kDigCdcTxBiasClk] & r::kDigCdcTxBiasClkEn) == 0x00u);
        assert(h.hw.slaveRegs[0x120u + 0x10u * h.hw.activeBank] == 0x00u);
    };

    // 1. Idempotent double-on and double-off
    h.resetBus();
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::Ok);
    h.clearCounters();
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::Ok);
    assert(h.readCount == 0u && h.writeCount == 0u && h.portOnCount == 0u && h.decOnCount == 0u);
    assert(ctl.starts == 1u);

    assert(ctl.powerDown(h.io()) == Wcd9395Error::Ok);
    assertNoHardwareLeaks();
    h.clearCounters();
    assert(ctl.powerDown(h.io()) == Wcd9395Error::Ok);
    assert(h.readCount == 0u && h.writeCount == 0u && h.portOffCount == 0u && h.decOffCount == 0u);
    assert(ctl.stops == 1u);

    // 2. Bus-float chip ID rejection (0xff)
    h.resetBus(0xffu);
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::ProbeFailed);
    assertNoHardwareLeaks();

    // 3. Failure mid-ANA_BIAS (steady write fails after precharge enabled) -> rolls back 0x3001
    h.resetBus();
    h.failWriteArmed = true;
    h.failWriteReg = r::kAnaBias;
    h.failWriteVal = 0x80u;
    h.failWriteMatchVal = true;
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::BusIo);
    assertNoHardwareLeaks();
    assert(ctl.rollbacks == 1u);

    // 4. Failure on MICBIAS4 enable AFTER ADC1/MICBIAS1 enabled -> NO stuck MICBIAS1 or ADC1!
    h.resetBus();
    h.clearFaults();
    h.failWriteArmed = true;
    h.failWriteReg = r::kAnaMicb4;
    h.failWriteVal = 0x63u;
    h.failWriteMatchVal = true;
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::BusIo);
    assertNoHardwareLeaks();
    assert(ctl.rollbacks == 2u);

    // 5. Readback verify mismatch on MICBIAS4 -> rolls back BOTH paths cleanly
    h.resetBus();
    h.clearFaults();
    h.corruptReadbackArmed = true;
    h.corruptReadbackReg = r::kAnaMicb4;
    h.corruptReadbackXor = 0x01u;
    h.corruptReadbackSkip = 2u; // skip baseline + enable updateReg reads; corrupt verifyReg read
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::VerifyFailed);
    assertNoHardwareLeaks();
    assert(ctl.rollbacks == 3u);

    // 6. Failure enabling ADC4 mode AFTER ADC1 enabled -> rolls back ADC1, mux, clocks, MICBIAS1/4, ANA_BIAS
    h.resetBus();
    h.clearFaults();
    h.failWriteArmed = true;
    h.failWriteReg = r::kDigCdcTxAnaMode23;
    h.failWriteVal = 0x10u;
    h.failWriteMatchVal = true;
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::BusIo);
    assertNoHardwareLeaks();
    assert(ctl.rollbacks == 4u);

    // 7. Readback verify mismatch on SWR TX clock rate -> rolls back all stages cleanly
    h.resetBus();
    h.clearFaults();
    h.corruptReadbackArmed = true;
    h.corruptReadbackReg = r::kDigSwrTxClkRate;
    h.corruptReadbackXor = 0x03u;
    h.corruptReadbackSkip = 2u; // skip probeCodec + updateReg reads; corrupt verifyReg read
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::VerifyFailed);
    assertNoHardwareLeaks();
    assert(ctl.rollbacks == 5u);

    // 8. SoundWire TX DP1 port enable failure -> rolls back ADCs, mux, clocks, MICBIAS1/4, ANA_BIAS
    h.resetBus();
    h.clearFaults();
    h.failPortOn = true;
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::PortFailed);
    assertNoHardwareLeaks();
    assert(ctl.rollbacks == 6u);

    // 9. LPASS decimator readback failure -> rolls back decimators AND releases SoundWire DP1 port + MICBIAS!
    h.resetBus();
    h.clearFaults();
    h.failDecOn = true;
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::DecimatorFailed);
    assert(h.decOffCount >= 1u && h.portOffCount >= 1u);
    assertNoHardwareLeaks();
    assert(ctl.rollbacks == 7u);

    // 10. Clean retry after rollbacks succeeds with zero leftover state
    h.clearFaults();
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::Ok);
    assert(ctl.online && h.hw.slaveRegs[0x120u + 0x10u * h.hw.activeBank] == 0x09u);
    assert(ctl.powerDown(h.io()) == Wcd9395Error::Ok);
    assertNoHardwareLeaks();
}

static void testWcd9395DspReconnectAndDisableGate() {
    using namespace muyucapture;
    namespace r = wcd9395_reg;

    WcdTestHarness h{};
    h.resetBus();
    CapturePathSpec specs[2]{};
    buildBoardCaptureSpecs(specs);
    Wcd9395CaptureController ctl{};

    // 1. Boot-arg escape hatch: muyu-audio-capture-hw=0 skips ALL hardware I/O fail-closed
    ctl.setEnabled(false);
    assert(!ctl.isEnabled());
    h.clearCounters();
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::Disabled);
    assert(int(Wcd9395Error::Disabled) == -19);
    assert(h.readCount == 0u && h.writeCount == 0u && h.portOnCount == 0u && h.decOnCount == 0u && h.totalDelayMs == 0u);
    assert(!ctl.online && !ctl.anyActive());
    // Subsequent powerDown while disabled is also a zero-touch no-op
    assert(ctl.powerDown(h.io()) == Wcd9395Error::Ok);
    assert(h.readCount == 0u && h.writeCount == 0u && h.portOffCount == 0u && h.decOffCount == 0u);

    // 2. Re-enable hardware capture (default muyu-audio-capture-hw=1) and run ADSP SSR reconnect cycle
    ctl.setEnabled(true);
    assert(ctl.isEnabled());
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::Ok);
    assert(ctl.online && ctl.starts == 1u);

    // Simulate ADSP SSR via DspLink + DspSession (same state machine as MuyuAudioBackend::tick)
    muyuaudio::DspLink link{};
    muyuaudio::DspSession session{};
    link.state(true);
    assert(session.observe(link, 0u, false) == muyuaudio::DspSession::Back);
    link.state(false);
    assert(session.observe(link, 1u, true) == muyuaudio::DspSession::Lost);
    link.state(true);
    assert(session.observe(link, 1u, false) == muyuaudio::DspSession::Back);

    // MuyuCapture::reconnect() invokes captureHardwareOnDspReconnect -> ctl.onDspReconnect()
    // Simulate cold silicon reset where codec returns to power-on default (0x3405 = 0x03).
    ctl.onDspReconnect();
    assert(ctl.dspReconnects == 1u && !ctl.online && !ctl.codecPrepared && !ctl.anyActive());
    h.resetBus(0x05u, 0x24u, 0x0au, 0x03u);
    h.clearCounters();

    // Post-SSR bring-up must perform a full cold sequence (0x3406=0x03, bias precharge, AMIC mux, ADC mode=1, 0x3405=0x00)
    assert(ctl.powerUp(h.io(), specs, 2u, 2750u, 12u, 24u) == Wcd9395Error::Ok);
    assert(ctl.online && ctl.starts == 2u && ctl.probeInfo.txClkRate == r::kSwrTxClkRateActive);
    assert(h.hw.slaveRegs[r::kDigSwrTxClkRate] == r::kSwrTxClkRateActive);
    assert(h.hw.slaveRegs[r::kDigCdcRstCtl] == r::kDigCdcRstRelease);
    assert(h.findEvent(WcdTestHarness::Event::RegWrite, r::kDigCdcRstCtl, r::kDigCdcRstRelease) >= 0);
    assert(h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaBias, 0xc0) >= 0);
    assert(h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaMicb1, 0x63) >= 0);
    assert(h.findEvent(WcdTestHarness::Event::RegWrite, r::kAnaMicb4, 0x63) >= 0);
    assert((h.hw.slaveRegs[r::kTxAmicMux12] & 0x07u) == 0x01u);
    assert((h.hw.slaveRegs[r::kTxAmicMux34] & 0x38u) == 0x20u);
    assert((h.hw.slaveRegs[r::kDigCdcTxAnaMode01] & 0x0fu) == 0x01u);
    assert((h.hw.slaveRegs[r::kDigCdcTxAnaMode23] & 0xf0u) == 0x10u);
    assert(h.hw.slaveRegs[0x120u + 0x10u * h.hw.activeBank] == 0x09u);

    assert(ctl.powerDown(h.io()) == Wcd9395Error::Ok);
    assert(!ctl.online && !ctl.anyActive() && ctl.stops == 1u);
}

int main() {
    testOutputVolume();
    testSpeakerMix();
    testLimitsAndPreflight();
    testSlotTest();
    testControlAndTiming();
    testSurveyAndLookup();
    testStreamMap();
    testSpeakerSequenceAndPump();
    testMicBoardAndWcd9395();
    testMicIsolationHardware();
    testCaptureSequenceAndPump();
    testCaptureVrmOffSymmetry();
    testCaptureClientWantFifoReset();
    testSpeakerEq();
    testSpeakerDrc();
    testAcfMultiProfileSelector();
    testPrimeAnchorPostUnmuteAccuracy();
    testAsyncAmpJobQueueOffGlink();
    testAmpUnmuteSyncFallbackWhenWorkerUnavailable();
    testAmpHealthPolicyAndTransientTolerance();
    testAudioRecoveryAndCleanup();
    testInPlaceTdm4SecondHalfMix();
    testSpeakerRoute4WayRotation();
    testDpAudioSoftwareScaffolding();
    testZ83AudioSecurityDataSourceAndCaptureRecovery();
    testAudio64BitWrapAndSleepCancel();
    testWcd9395RegisterHelpersAndBoardContract();
    testWcd9395FullPowerUpAndPowerDownSequence();
    testWcd9395IdempotencyAndMidSequenceRollback();
    testWcd9395DspReconnectAndDisableGate();
    printf("muyu audio_host: all 29 test suites passed\n");
    return 0;
}
