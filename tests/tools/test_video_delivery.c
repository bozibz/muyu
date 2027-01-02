// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the exact per-run accounting and ordering used by the VT callback.
#include "tools/lab/bench/DecodeDelivery.h"
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>

static const MuyuOutputSpec format = {3840, 2160, 1};

static void deliver(MuyuDelivery *d, size_t i, uint64_t ns, unsigned flags) {
    MuyuOutputSlot *slot = muyu_delivery_claim(d, i);
    assert(slot);
    slot->completeNs = ns;
    assert(muyu_delivery_release(slot, flags));
    assert(!muyu_delivery_release(slot, 0));
}

static void complete_run(void) {
    MuyuDelivery d;
    assert(!muyu_delivery_init(&d, 0, format));
    assert(muyu_delivery_init(&d, 7200, format));
    for (size_t i = 0; i < d.count; ++i) {
        muyu_delivery_submit(&d, i, (i+2)*1000000);
        deliver(&d, i, (i+10)*1000000, 0);
    }
    MuyuDeliveryStats s = muyu_delivery_stats(&d, 120);
    assert(s.complete && !s.errors && !s.drops && !s.reordered);
    assert(s.delivered == 7200 && s.submitted == 7200 && s.callbacks == 7200 && s.measured == 7080);
    assert(s.firstMs == 8 && s.lastMs == 7207 && s.seconds == 7.08 && fabs(s.fps-1000) < 1e-9);
    assert(s.frameP50 == 1 && s.frameP95 == 1 && s.frameMax == 1 && s.latencyP95 == 8);
    MuyuDeliveryStats cold = muyu_delivery_stats(&d, 0);
    assert(cold.complete && cold.measured == 7200 && cold.seconds == 7.207 && cold.frameMax == 8);
    assert(!muyu_delivery_stats(&d, 7199).complete);
    assert(!muyu_delivery_stats(&d, 7200).complete);
    // A later frame can arrive before the callback for the previous index.
    uint64_t last = d.slots[7199].completeNs;
    d.slots[7199].completeNs = d.slots[7198].completeNs;
    d.slots[7198].completeNs = last;
    s = muyu_delivery_stats(&d, 120);
    assert(s.complete && s.reordered == 1 && s.seconds == 7.08 && s.frameMax == 1 && s.latencyMax == 9);
    d.slots[7199].completeNs = d.slots[7199].submitNs;
    s = muyu_delivery_stats(&d, 120);
    assert(!s.complete && s.badTimestamps == 1 && s.delivered == 7199 && s.errors == 1 && !s.fps);
    free(d.slots);
}

static void bad_outputs(void) {
    MuyuDelivery d;
    assert(muyu_delivery_init(&d, 10, format));
    const unsigned failures[] = {0, MUYU_NO_IMAGE, MUYU_NO_SURFACE, MUYU_BAD_FORMAT,
        MUYU_BAD_SIZE | MUYU_BAD_PLANES, MUYU_CB_ERROR, MUYU_DROPPED};
    for (size_t i = 0; i < 9; ++i) {
        muyu_delivery_submit(&d, i, 100+i);
        if (i < 7) deliver(&d, i, 200+i, failures[i]);
    }
    // Synchronous and callback reports describe one failed or dropped frame.
    assert(!muyu_delivery_release(&d.slots[5], MUYU_SYNC_ERROR));
    assert(!muyu_delivery_release(&d.slots[6], MUYU_DROPPED));
    assert(muyu_delivery_release(&d.slots[7], MUYU_DROPPED));
    assert(muyu_delivery_claim(&d, 7));
    assert(!muyu_delivery_release(&d.slots[7], MUYU_DROPPED));
    assert(!muyu_delivery_claim(&d, 0));
    assert(!muyu_delivery_claim(&d, 9));
    assert(!muyu_delivery_claim(&d, UINTPTR_MAX));
    assert(muyu_delivery_release(&d.slots[9], MUYU_SYNC_ERROR));
    MuyuDeliveryStats s = muyu_delivery_stats(&d, 1);
    assert(!s.complete && s.errors == 10 && s.drops == 2 && s.delivered == 1 && s.missing == 1);
    assert(s.uniqueCallbacks == 8 && s.callbacks == 11 && s.submitted == 9);
    assert(s.nullImages == 1 && s.noSurface == 1 && s.wrongFormat == 1 && s.wrongSize == 1 && s.wrongPlanes == 1);
    assert(s.invalidIndices == 1 && s.duplicates == 1 && s.notSubmitted == 1 && s.callbackErrors == 1);
    assert(s.syncErrors == 2 && !s.measured && !s.fps);
    assert(!muyu_delivery_shape(format, format));
    assert(muyu_delivery_shape(format, (MuyuOutputSpec){3840, 2176, 2}) == (MUYU_BAD_SIZE | MUYU_BAD_FORMAT));
    free(d.slots);
}

static void *compete(void *context) {
    MuyuOutputSlot *slot = muyu_delivery_claim(context, 0);
    if (slot) {
        slot->completeNs = 120;
        assert(muyu_delivery_release(slot, 0));
    }
    return NULL;
}

static void competing_callbacks(void) {
    MuyuDelivery d;
    assert(muyu_delivery_init(&d, 1, format));
    muyu_delivery_submit(&d, 0, 10);
    pthread_t thread[16];
    for (size_t i = 0; i < 16; ++i) assert(!pthread_create(&thread[i], NULL, compete, &d));
    for (size_t i = 0; i < 16; ++i) assert(!pthread_join(thread[i], NULL));
    MuyuDeliveryStats s = muyu_delivery_stats(&d, 0);
    assert(!s.complete && s.delivered == 1 && s.callbacks == 16 && s.duplicates == 15 && s.errors == 15);
    free(d.slots);
}

int main(void) {
    complete_run();
    bad_outputs();
    competing_callbacks();
    puts("VT delivery: 7200/7080, reorder, timestamp, metadata, error aggregation and 16-way duplicate checks passed");
}
