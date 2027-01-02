// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for drivers/board/muyu/audio/output/OutputVolume.h:
// verifies rounding-to-nearest (symmetric across signs), full-scale identity,
// INT16_MIN/MAX overflow safety, RMS quantization error vs truncation, and
// IOAudio2 range map transfer function (5 = 2Over1).
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "OutputVolume.h"

namespace {

struct Array {
    int refs = 1;
    std::vector<void *> items;
    ~Array();
    static Array *withCapacity(size_t) { return new Array(); }
    void retain() { ++refs; }
    void setObject(void *o);
    void release() { if (--refs == 0) delete this; }
};

struct Dictionary {
    int refs = 1;
    std::map<std::string, uint64_t> numbers;
    Array *rangeMap = nullptr;
    ~Dictionary() { if (rangeMap) rangeMap->release(); }
    static Dictionary *withCapacity(size_t) { return new Dictionary(); }
    void retain() { ++refs; }
    void setObject(const char *k, Array *a) {
        if (std::string(k) == "range map") {
            if (rangeMap) rangeMap->release();
            rangeMap = a;
            if (rangeMap) rangeMap->retain();
        }
    }
    void release() { if (--refs == 0) delete this; }
};

Array::~Array()
{
    for (void *p : items) static_cast<Dictionary *>(p)->release();
}

void Array::setObject(void *o)
{
    static_cast<Dictionary *>(o)->retain();
    items.push_back(o);
}

void setNumber(Dictionary *d, const char *k, uint64_t v, unsigned)
{
    d->numbers[k] = v;
}

}  // namespace

int main()
{
    assert(ERHAI_OUTPUT_VOLUME_FLOOR_DB == -58);
    assert(ERHAI_OUTPUT_VOLUME_TRANSFER == 0);
    assert(erhai_output_volume_q15(-1) == 0);
    assert(erhai_output_volume_q15(0) == 0);
    assert(erhai_output_volume_q15(1) == 41);
    assert(erhai_output_volume_q15(20) == 328);
    assert(erhai_output_volume_q15(50) == 2387);
    assert(erhai_output_volume_q15(60) == 4628);
    assert(erhai_output_volume_q15(100) == ERHAI_OUTPUT_VOLUME_Q15_ONE);
    assert(erhai_output_volume_q15(101) == ERHAI_OUTPUT_VOLUME_Q15_ONE);

    // Sign symmetry and rounding at percent=50 (gain=2387): 7*2387/32767 = 0.5099 -> rounds to 1 (was 0).
    assert(erhai_output_scale_sample(6, erhai_output_volume_q15(50)) == 0);
    assert(erhai_output_scale_sample(-6, erhai_output_volume_q15(50)) == 0);
    assert(erhai_output_scale_sample(7, erhai_output_volume_q15(50)) == 1);
    assert(erhai_output_scale_sample(-7, erhai_output_volume_q15(50)) == -1);
    assert(erhai_output_scale_sample(34, erhai_output_volume_q15(50)) == 2);
    assert(erhai_output_scale_sample(-34, erhai_output_volume_q15(50)) == -2);

    // Overflow safety and full-scale identity for every int16_t sample.
    for (int32_t s = INT16_MIN; s <= INT16_MAX; ++s) {
        assert(erhai_output_scale_sample(int16_t(s), ERHAI_OUTPUT_VOLUME_Q15_ONE) == int16_t(s));
        assert(erhai_output_scale_sample(int16_t(s), 0) == 0);
    }

    // Verify RMS error drops materially compared to truncation toward zero.
    double sqRound = 0.0, sqTrunc = 0.0;
    size_t count = 0;
    for (int pct = 1; pct < 100; pct += 7) {
        const int32_t g = erhai_output_volume_q15(pct);
        for (int32_t s = -4096; s <= 4096; s += 17) {
            const double exact = double(s) * double(g) / double(ERHAI_OUTPUT_VOLUME_Q15_ONE);
            const double r = double(erhai_output_scale_sample(int16_t(s), g));
            const double t = double(int16_t((s * g) / ERHAI_OUTPUT_VOLUME_Q15_ONE));
            sqRound += (r - exact) * (r - exact);
            sqTrunc += (t - exact) * (t - exact);
            ++count;
        }
    }
    const double rmsRound = std::sqrt(sqRound / double(count));
    const double rmsTrunc = std::sqrt(sqTrunc / double(count));
    assert(rmsRound < 0.31 && rmsRound < rmsTrunc * 0.6);

    // Verify IOAudio2 level dictionary publishes transfer function 0 (linear) and -58 dB floor.
    Dictionary *dict = Dictionary::withCapacity(8);
    assert((erhai_output_level_dictionary<Dictionary, Array>(dict, 50u, setNumber, 2u)));
    assert(dict->numbers["minimum value"] == 0);
    assert(dict->numbers["maximum value"] == 100);
    assert(dict->numbers["transfer function"] == 0);
    assert(dict->numbers["left value"] == 50);
    assert(dict->numbers["center value"] == 50);
    assert(dict->numbers["right value"] == 50);
    assert(dict->rangeMap != nullptr && dict->rangeMap->items.size() == 1);
    auto *range = static_cast<Dictionary *>(dict->rangeMap->items[0]);
    assert(range->numbers["start int value"] == 0);
    assert(range->numbers["start db value"] == (uint64_t(int64_t(-58)) << 32));
    assert(range->numbers["integer steps"] == 100);
    dict->release();

    std::printf("output_volume_host: PASS (rmsRound=%.3f vs rmsTrunc=%.3f)\n", rmsRound, rmsTrunc);
    return 0;
}
