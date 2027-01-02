// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which pipelines the Metal driver makes again for coded textures or a larger threadgroup, and what it remembers of those it could not make.
#include "../../userland/metal/driver/PipelineVariants.h"

#include <cstdio>

namespace {

struct Pipeline {};

int failures;
void expect(const char *what, bool right) {
    if (right) return;
    failures++;
    fprintf(stderr, "%s: no\n", what);
}

struct Maker {
    PipelineVariants<const Pipeline *> variants;
    int made = 0;

    std::optional<const Pipeline *> find(uint64_t wanted, std::optional<const Pipeline *> outcome) {
        return variants.find(wanted, [&] { made++; return outcome; });
    }
};

void eachSetIsMadeOnce() {
    Maker maker;
    Pipeline one, other;
    expect("the first", maker.find(1, &one) == &one);
    expect("another set's", maker.find(2, &other) == &other);
    expect("both again", maker.find(1, &other) == &one && maker.find(2, &one) == &other && maker.made == 2);
}

void aRefusalStays() {
    Maker maker;
    Pipeline one;
    expect("refused", maker.find(1, nullptr) == nullptr);
    expect("without asking again", maker.find(1, &one) == nullptr && maker.made == 1);
}

void aLackOfMemoryPasses() {
    Maker maker;
    Pipeline one;
    expect("nothing yet", !maker.find(1, std::nullopt) && !maker.find(1, std::nullopt));
    expect("once there is memory", maker.find(1, &one) == &one);
    expect("and from then on", maker.find(1, std::nullopt) == &one && maker.made == 3);
}

void twoMakeOneAtOnce() {
    Maker maker;
    Pipeline first, second;
    const auto late = maker.variants.find(1, [&]() -> std::optional<const Pipeline *> {
        maker.find(1, &first);
        return &second;
    });
    expect("the one that was there first", late == &first && maker.find(1, &second) == &first);
}

}  // namespace

int main() {
    eachSetIsMadeOnce();
    aRefusalStays();
    aLackOfMemoryPasses();
    twoMakeOneAtOnce();
    return failures != 0;
}
