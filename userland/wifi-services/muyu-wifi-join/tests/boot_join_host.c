// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for BootJoin.h state machine under ASan/UBSan.
#include "../BootJoin.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct fake_boot_join {
    int ready_at;       // 0-indexed attempt where ready() returns ready_result
    int ready_result;   // 1 = ready, -1 = skipped, 0 = never
    int assoc_result;   // 1 = ok, 0 = fail, -1 = skipped
    uint32_t receipt_initial;
    uint32_t receipt_values[40];
    unsigned receipt_len;
    unsigned ready_calls;
    unsigned assoc_calls;
    unsigned receipt_calls;
    unsigned pause_calls;
};

static int fake_ready(void *ctx)
{
    struct fake_boot_join *f = (struct fake_boot_join *)ctx;
    int idx = (int)f->ready_calls++;
    if (f->ready_result == 0)
        return 0;
    return idx >= f->ready_at ? f->ready_result : 0;
}

static uint32_t fake_receipt(void *ctx)
{
    struct fake_boot_join *f = (struct fake_boot_join *)ctx;
    unsigned idx = f->receipt_calls++;
    if (idx == 0)
        return f->receipt_initial;
    unsigned poll_idx = idx - 1;
    if (poll_idx < f->receipt_len)
        return f->receipt_values[poll_idx];
    return f->receipt_len ? f->receipt_values[f->receipt_len - 1] : f->receipt_initial;
}

static int fake_associate(void *ctx)
{
    struct fake_boot_join *f = (struct fake_boot_join *)ctx;
    f->assoc_calls++;
    return f->assoc_result;
}

static void fake_pause(void *ctx)
{
    struct fake_boot_join *f = (struct fake_boot_join *)ctx;
    f->pause_calls++;
}

static struct muyu_boot_join_transport make_transport(struct fake_boot_join *f)
{
    struct muyu_boot_join_transport t = {
        .context = f,
        .ready = fake_ready,
        .receipt = fake_receipt,
        .associate = fake_associate,
        .pause = fake_pause,
    };
    return t;
}

int main(void)
{
    // 1. Null transport / missing callbacks fail safely.
    assert(muyu_boot_join(NULL, 5) == MuyuBootJoinNotReady);
    struct muyu_boot_join_transport empty = {0};
    assert(muyu_boot_join(&empty, 5) == MuyuBootJoinNotReady);

    // 2. Limit == 0 never calls ready or associate.
    {
        struct fake_boot_join f = { .ready_at = 0, .ready_result = 1, .assoc_result = 1 };
        struct muyu_boot_join_transport t = make_transport(&f);
        assert(muyu_boot_join(&t, 0) == MuyuBootJoinNotReady);
        assert(f.ready_calls == 0 && f.assoc_calls == 0 && f.pause_calls == 0);
    }

    // 3. Never becomes ready -> returns MuyuBootJoinNotReady without associating.
    {
        struct fake_boot_join f = { .ready_result = 0, .assoc_result = 1 };
        struct muyu_boot_join_transport t = make_transport(&f);
        assert(muyu_boot_join(&t, 5) == MuyuBootJoinNotReady);
        assert(f.ready_calls == 5 && f.pause_calls == 5 && f.assoc_calls == 0);
    }

    // 4. Ready returns < 0 (e.g. radio off or native join already present) -> Skipped.
    {
        struct fake_boot_join f = { .ready_at = 2, .ready_result = -1, .assoc_result = 1 };
        struct muyu_boot_join_transport t = make_transport(&f);
        assert(muyu_boot_join(&t, 10) == MuyuBootJoinSkipped);
        assert(f.ready_calls == 3 && f.pause_calls == 2 && f.assoc_calls == 0);
    }

    // 5. Associate returns < 0 -> Skipped (exactly one associate attempt).
    {
        struct fake_boot_join f = { .ready_at = 1, .ready_result = 1, .assoc_result = -1 };
        struct muyu_boot_join_transport t = make_transport(&f);
        assert(muyu_boot_join(&t, 10) == MuyuBootJoinSkipped);
        assert(f.ready_calls == 2 && f.assoc_calls == 1 && f.receipt_calls == 1);
    }

    // 6. Associate fails (0) -> returns MuyuBootJoinAssociateFail, never retries.
    {
        struct fake_boot_join f = { .ready_at = 0, .ready_result = 1, .assoc_result = 0 };
        struct muyu_boot_join_transport t = make_transport(&f);
        assert(muyu_boot_join(&t, 10) == MuyuBootJoinAssociateFail);
        assert(f.assoc_calls == 1 && f.receipt_calls == 1);
    }

    // 7. Associate succeeds, receipt stays unchanged or drops to 0 -> fails after 30 polls.
    {
        struct fake_boot_join f = {
            .ready_at = 0, .ready_result = 1, .assoc_result = 1,
            .receipt_initial = 7,
            .receipt_values = { 7, 0, 7, 0 },
            .receipt_len = 4,
        };
        struct muyu_boot_join_transport t = make_transport(&f);
        assert(muyu_boot_join(&t, 10) == MuyuBootJoinNoReceipt);
        assert(f.assoc_calls == 1);
        assert(f.receipt_calls == 31); // 1 before + 30 after
        assert(f.pause_calls == 30);
    }

    // 8. Associate succeeds, receipt advances from 0 -> 1 on first poll -> Ok.
    {
        struct fake_boot_join f = {
            .ready_at = 3, .ready_result = 1, .assoc_result = 1,
            .receipt_initial = 0,
            .receipt_values = { 1 },
            .receipt_len = 1,
        };
        struct muyu_boot_join_transport t = make_transport(&f);
        assert(muyu_boot_join(&t, 10) == MuyuBootJoinOk);
        assert(f.ready_calls == 4 && f.assoc_calls == 1 && f.receipt_calls == 2);
        assert(f.pause_calls == 3); // only readiness pauses; receipt matched immediately
    }

    // 9. Associate succeeds, receipt unchanged for 4 polls then zero then advances -> Ok.
    {
        struct fake_boot_join f = {
            .ready_at = 0, .ready_result = 1, .assoc_result = 1,
            .receipt_initial = 4,
            .receipt_values = { 4, 4, 0, 4, 5 },
            .receipt_len = 5,
        };
        struct muyu_boot_join_transport t = make_transport(&f);
        assert(muyu_boot_join(&t, 10) == MuyuBootJoinOk);
        assert(f.assoc_calls == 1 && f.receipt_calls == 6 && f.pause_calls == 4);
    }

    puts("muyu boot join: readiness, skip, single-associate, SET20 receipt transitions passed");
    return 0;
}
