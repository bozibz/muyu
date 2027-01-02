// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioChannel.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace muyuadsp;

static int opens, ups;
static const AudioClient client = {
    [] { ++opens; },
    [](int up) { assert(opens == 1); ups += up; },
    [](const uint8_t *, uint32_t) {},
    [] {},
    [](uint64_t, uint64_t dl, uint64_t) { return dl; },
    [](void (*)()) {},
};

int main()
{
    for (bool late : {false, true}) {
        opens = ups = 0;
        AudioBinding binding;
        AudioClient incomplete{};
        assert(!binding.publish(nullptr));
        assert(!binding.publish(&incomplete));
        if (late) assert(!binding.attach(true));
        assert(binding.publish(&client));
        assert(!binding.publish(&client));
        auto *active = binding.attach(late);
        assert(active == &client && opens == 1 && ups == int(late));
        if (!late) active->state(1);
        assert(binding.attach(true) == active && opens == 1 && ups == 1);
    }
    puts("Audio GLINK early/late registration passed");
}
