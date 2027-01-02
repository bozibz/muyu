// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for unified macos_nvram layout (nvram_layout.h) and
// one-shot trial-boot state machine (trial_boot.h).
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../../boot/guard/boot_guard.h"
#include "../../boot/guard/nvram_layout.h"
#include "../../boot/guard/trial_boot.h"

struct sim {
    trial_u8 partition[NVRAM_LAYOUT_TOTAL_BYTES];
    unsigned writes;
    int      last_slot;
    int      fail_read[TRIAL_BOOT_SLOTS];
    int      fail_write;
};

static trial_u8 *slot_ptr(struct sim *s, unsigned slot)
{
    assert(slot < TRIAL_BOOT_SLOTS);
    return s->partition + (NVRAM_LAYOUT_TRIAL_LBA_START + slot) * NVRAM_LAYOUT_BLOCK_BYTES;
}

static int sim_read(void *ctx, unsigned slot, trial_u8 record[TRIAL_BOOT_RECORD_BYTES])
{
    struct sim *s = ctx;
    assert(slot < TRIAL_BOOT_SLOTS);
    if (s->fail_read[slot]) return -1;
    memcpy(record, slot_ptr(s, slot), TRIAL_BOOT_RECORD_BYTES);
    return 0;
}

static int sim_write(void *ctx, unsigned slot, const trial_u8 record[TRIAL_BOOT_RECORD_BYTES])
{
    struct sim *s = ctx;
    assert(slot < TRIAL_BOOT_SLOTS);
    if (s->fail_write) return -1;
    /* Simulate full 4 KiB FUA slot write (record + zero padding). */
    memset(slot_ptr(s, slot), 0, TRIAL_BOOT_SLOT_BYTES);
    memcpy(slot_ptr(s, slot), record, TRIAL_BOOT_RECORD_BYTES);
    s->writes++;
    s->last_slot = (int)slot;
    return 0;
}

static void assert_guard_untouched(const struct sim *s, const trial_u8 expected[BOOT_GUARD_RECORD_BYTES])
{
    assert(memcmp(s->partition + NVRAM_LAYOUT_GUARD_BYTE_OFF, expected, BOOT_GUARD_RECORD_BYTES) == 0);
}

static void assert_dbgc_untouched(const struct sim *s, trial_u8 fill)
{
    for (unsigned i = 0; i < NVRAM_LAYOUT_DBGC_BYTES; ++i) {
        assert(s->partition[NVRAM_LAYOUT_DBGC_BYTE_OFF + i] == fill);
    }
}

static void test_nvram_layout_bounds_and_disjoint(void)
{
    /* Compile-time proofs already ran in nvram_layout.h; double-check runtime helpers. */
    assert(NVRAM_LAYOUT_TOTAL_BYTES == 8u * 1024u * 1024u);
    assert(NVRAM_LAYOUT_TOTAL_LBAS == 2048u);
    assert(NVRAM_LAYOUT_GUARD_LBA_START == 0u && NVRAM_LAYOUT_GUARD_LBA_END == 2u);
    assert(NVRAM_LAYOUT_TRIAL_LBA_START == 2u && NVRAM_LAYOUT_TRIAL_LBA_END == 4u);
    assert(NVRAM_LAYOUT_DBGC_LBA_START == 4u && NVRAM_LAYOUT_DBGC_LBA_END == 1028u);
    assert(NVRAM_LAYOUT_RSVD_LBA_START == 1028u && NVRAM_LAYOUT_RSVD_LBA_END == 2048u);

    /* boot_guard write helper: single-LBA only inside 0..1. */
    assert(nvram_layout_is_guard_write(0u, 1u));
    assert(nvram_layout_is_guard_write(1u, 1u));
    assert(!nvram_layout_is_guard_write(0u, 2u));
    assert(!nvram_layout_is_guard_write(2u, 1u));
    assert(!nvram_layout_is_guard_write(4u, 1u));

    /* trial_boot write helper: single-LBA only inside 2..3. */
    assert(!nvram_layout_is_trial_write(1u, 1u));
    assert(nvram_layout_is_trial_write(2u, 1u));
    assert(nvram_layout_is_trial_write(3u, 1u));
    assert(!nvram_layout_is_trial_write(2u, 2u));
    assert(!nvram_layout_is_trial_write(4u, 1u));

    /* dbgc_log write helper: strictly inside 4..1027, never touches guard, trial, or reserved. */
    assert(!nvram_layout_is_dbgc_write(0u, 1u));
    assert(!nvram_layout_is_dbgc_write(2u, 1u));
    assert(!nvram_layout_is_dbgc_write(3u, 2u));
    assert(nvram_layout_is_dbgc_write(4u, 1u));
    assert(nvram_layout_is_dbgc_write(4u, 1024u));
    assert(!nvram_layout_is_dbgc_write(4u, 1025u));
    assert(!nvram_layout_is_dbgc_write(1027u, 2u));
    assert(!nvram_layout_is_dbgc_write(1028u, 1u));
    assert(!nvram_layout_is_dbgc_write(4u, 0u));

    /* Overflow safety on extreme LBA inputs. */
    assert(!nvram_layout_is_dbgc_write(~0ULL, 1u));
    assert(!nvram_layout_is_guard_write(~0ULL, 1u));
    assert(!nvram_layout_is_trial_write(~0ULL, 1u));
    assert(!nvram_layout_range_within(4u, 0xffffffffu, 4u, 1024u));
}

static void test_record_encoding_and_bitflips(void)
{
    const trial_u8 digest[TRIAL_BOOT_SHA256_PREFIX_BYTES] = {
        0xde, 0xad, 0xbe, 0xef, 0x11, 0x22, 0x33, 0x44
    };
    struct trial_boot_record rec;
    trial_boot_zero(&rec);
    rec.state = (trial_u8)TRIAL_STATE_PENDING;
    rec.pending = 1u;
    memcpy(rec.sha256_prefix, digest, sizeof(digest));
    rec.bundle_bytes = 0x06123456u;

    trial_u8 raw[TRIAL_BOOT_RECORD_BYTES];
    trial_boot_encode(&rec, 0x01020304u, raw);
    assert(memcmp(raw, "TRLB", 4) == 0);
    assert(raw[4] == 1 && raw[5] == 0 && raw[6] == 0 && raw[7] == 0);
    assert(raw[8] == 4 && raw[9] == 3 && raw[10] == 2 && raw[11] == 1);
    assert(raw[12] == TRIAL_STATE_PENDING);
    assert(raw[13] == 1u);
    assert(raw[14] == 0u && raw[15] == 0u);
    assert(memcmp(raw + 16, digest, sizeof(digest)) == 0);
    assert(trial_boot_get32(raw + 24) == 0x06123456u);
    for (unsigned i = 28; i < TRIAL_BOOT_RECORD_BODY; ++i)
        assert(raw[i] == 0u);
    assert(trial_boot_get32(raw + 60) == trial_boot_crc32(raw, 60));

    /* Every single-bit flip must be rejected. */
    for (unsigned byte = 0; byte < TRIAL_BOOT_RECORD_BYTES; ++byte) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            trial_u8 bad[TRIAL_BOOT_RECORD_BYTES];
            struct trial_boot_record out;
            trial_u32 seq = 0;
            memcpy(bad, raw, sizeof(bad));
            bad[byte] ^= (trial_u8)(1u << bit);
            assert(!trial_boot_decode(bad, &out, &seq));
        }
    }

    /* Even with recomputed CRC, inconsistent state/pending or dirty reserved fails decode. */
    trial_u8 bad[TRIAL_BOOT_RECORD_BYTES];
    struct trial_boot_record out;
    trial_u32 seq = 0;

    memcpy(bad, raw, sizeof(bad));
    bad[13] = 0u; /* state=PENDING but pending=0 */
    trial_boot_put32(bad + 60, trial_boot_crc32(bad, 60));
    assert(!trial_boot_decode(bad, &out, &seq));

    memcpy(bad, raw, sizeof(bad));
    bad[12] = TRIAL_STATE_CONSUMED; /* state=CONSUMED but pending=1 */
    trial_boot_put32(bad + 60, trial_boot_crc32(bad, 60));
    assert(!trial_boot_decode(bad, &out, &seq));

    memcpy(bad, raw, sizeof(bad));
    bad[12] = 99u; /* invalid state enum */
    trial_boot_put32(bad + 60, trial_boot_crc32(bad, 60));
    assert(!trial_boot_decode(bad, &out, &seq));

    memcpy(bad, raw, sizeof(bad));
    bad[32] = 0x42u; /* non-zero reserved byte */
    trial_boot_put32(bad + 60, trial_boot_crc32(bad, 60));
    assert(!trial_boot_decode(bad, &out, &seq));
}

static void test_arm_consume_once_promote(void)
{
    static struct sim s;
    memset(&s, 0, sizeof(s));
    /* Seed boot_guard and dbgc_log regions to prove zero cross-region corruption. */
    trial_u8 guard_seed[BOOT_GUARD_RECORD_BYTES];
    struct boot_guard g = { 1, 0, 0, 0 };
    boot_guard_encode(&g, 7u, guard_seed);
    memcpy(s.partition + NVRAM_LAYOUT_GUARD_BYTE_OFF, guard_seed, sizeof(guard_seed));
    memset(s.partition + NVRAM_LAYOUT_DBGC_BYTE_OFF, 0xA5, NVRAM_LAYOUT_DBGC_BYTES);

    struct trial_boot_io io = { sim_read, sim_write, &s };
    struct trial_boot_state st;
    struct trial_boot_record consumed;
    const trial_u8 digest[TRIAL_BOOT_SHA256_PREFIX_BYTES] = {
        0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80
    };
    const trial_u8 wrong_digest[TRIAL_BOOT_SHA256_PREFIX_BYTES] = {
        0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x81
    };

    /* Fresh/zeroed partition -> USE_PRIMARY, zero writes. */
    assert(trial_boot_peek(&io, &st) == TRIAL_BOOT_USE_PRIMARY);
    assert(st.slot == -1 && s.writes == 0);
    assert(trial_boot_consume_on_boot(&io, &consumed) == TRIAL_BOOT_USE_PRIMARY);
    assert(s.writes == 0);
    assert(trial_boot_promote(&io, digest) == -1);

    /* Reject bad arm args. */
    assert(trial_boot_arm(&io, NULL, 1234u) == -1);
    assert(trial_boot_arm(&io, digest, 0u) == -1);
    assert(s.writes == 0);

    /* Arm -> writes slot 0, seq=1, pending=1. */
    assert(trial_boot_arm(&io, digest, 98765432u) == 0);
    assert(s.writes == 1 && s.last_slot == 0);
    assert(trial_boot_peek(&io, &st) == TRIAL_BOOT_USE_NEXT);
    assert(st.slot == 0 && st.sequence == 1u && st.rec.pending == 1u);
    /* Cannot promote before consuming at least once. */
    assert(trial_boot_promote(&io, digest) == -1);

    /* Consume once -> writes slot 1, seq=2, pending=0, state=CONSUMED, returns USE_NEXT. */
    memset(&consumed, 0, sizeof(consumed));
    assert(trial_boot_consume_on_boot(&io, &consumed) == TRIAL_BOOT_USE_NEXT);
    assert(s.writes == 2 && s.last_slot == 1);
    assert(consumed.state == TRIAL_STATE_CONSUMED && consumed.pending == 0u);
    assert(consumed.bundle_bytes == 98765432u);
    assert(memcmp(consumed.sha256_prefix, digest, sizeof(digest)) == 0);

    /* Second boot immediately sees pending=0 -> USE_PRIMARY with NO extra write. */
    assert(trial_boot_consume_on_boot(&io, &consumed) == TRIAL_BOOT_USE_PRIMARY);
    assert(s.writes == 2);

    /* Promote rejects wrong SHA-256 prefix. */
    assert(trial_boot_promote(&io, wrong_digest) == -1);
    assert(s.writes == 2);

    /* Promote with matching prefix -> writes slot 0, seq=3, state=PROMOTED. */
    assert(trial_boot_promote(&io, digest) == 0);
    assert(s.writes == 3 && s.last_slot == 0);
    trial_boot_load(&io, &st);
    assert(st.slot == 0 && st.sequence == 3u && st.rec.state == TRIAL_STATE_PROMOTED && st.rec.pending == 0u);

    /* Double-promote refused. */
    assert(trial_boot_promote(&io, digest) == -1);
    assert(s.writes == 3);

    /* Neighboring regions are completely untouched. */
    assert_guard_untouched(&s, guard_seed);
    assert_dbgc_untouched(&s, 0xA5);
}

static void test_crash_before_healthy_and_abort(void)
{
    static struct sim s;
    memset(&s, 0, sizeof(s));
    struct trial_boot_io io = { sim_read, sim_write, &s };
    const trial_u8 d1[TRIAL_BOOT_SHA256_PREFIX_BYTES] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    const trial_u8 d2[TRIAL_BOOT_SHA256_PREFIX_BYTES] = { 9, 8, 7, 6, 5, 4, 3, 2 };

    /* Arm, consume (boot BOOT.NEXT.BIN), then simulate kernel panic before boot-healthy. */
    assert(trial_boot_arm(&io, d1, 4096u) == 0);
    assert(trial_boot_consume_on_boot(&io, NULL) == TRIAL_BOOT_USE_NEXT);

    /* Next cold boot automatically falls back to BOOT.BIN (no loop!). */
    assert(trial_boot_peek(&io, NULL) == TRIAL_BOOT_USE_PRIMARY);
    assert(trial_boot_consume_on_boot(&io, NULL) == TRIAL_BOOT_USE_PRIMARY);

    /* Re-arm with a new candidate, then explicitly abort (e.g. SHA-256 mismatch). */
    assert(trial_boot_arm(&io, d2, 8192u) == 0);
    assert(trial_boot_abort(&io) == 0);
    struct trial_boot_state st;
    trial_boot_load(&io, &st);
    assert(st.rec.state == TRIAL_STATE_ABORTED && st.rec.pending == 0u);
    assert(trial_boot_consume_on_boot(&io, NULL) == TRIAL_BOOT_USE_PRIMARY);
    assert(trial_boot_promote(&io, d2) == -1);

    /* Idempotent abort does not trigger redundant flash wear. */
    unsigned writes_before = s.writes;
    assert(trial_boot_abort(&io) == 0 && s.writes == writes_before);

    /* Failed FUA write on consume_on_boot MUST fail closed to USE_PRIMARY. */
    assert(trial_boot_arm(&io, d2, 8192u) == 0);
    s.fail_write = 1;
    assert(trial_boot_consume_on_boot(&io, NULL) == TRIAL_BOOT_USE_PRIMARY);
    s.fail_write = 0;
    /* Slot was not overwritten, so pending is still safely intact for retry. */
    assert(trial_boot_peek(&io, NULL) == TRIAL_BOOT_USE_NEXT);
    assert(trial_boot_consume_on_boot(&io, NULL) == TRIAL_BOOT_USE_NEXT);
}

static void test_corrupt_slots_and_seq_wrap(void)
{
    static struct sim s;
    memset(&s, 0, sizeof(s));
    struct trial_boot_io io = { sim_read, sim_write, &s };
    struct trial_boot_state st;
    const trial_u8 d1[TRIAL_BOOT_SHA256_PREFIX_BYTES] = { 0xaa, 0xbb, 0xcc, 0xdd, 1, 2, 3, 4 };
    const trial_u8 d2[TRIAL_BOOT_SHA256_PREFIX_BYTES] = { 0xee, 0xff, 0x00, 0x11, 5, 6, 7, 8 };

    /* Slot 0: older valid CONSUMED record (seq 1). Slot 1: newer valid PENDING record (seq 2). */
    assert(trial_boot_arm(&io, d1, 1000u) == 0);
    assert(trial_boot_consume_on_boot(&io, NULL) == TRIAL_BOOT_USE_NEXT); /* slot 1, seq=2 */
    assert(trial_boot_arm(&io, d2, 2000u) == 0);                          /* slot 0, seq=3 */

    /* Corrupt newest slot (slot 0) -> falls back to alternate valid slot (slot 1, CONSUMED). */
    slot_ptr(&s, 0)[20] ^= 0x01;
    trial_boot_load(&io, &st);
    assert(st.slot == 1 && st.sequence == 2u && st.rec.state == TRIAL_STATE_CONSUMED);
    assert(trial_boot_consume_on_boot(&io, NULL) == TRIAL_BOOT_USE_PRIMARY);

    /* Next write overwrites the corrupt slot 0 cleanly. */
    assert(trial_boot_arm(&io, d2, 2000u) == 0);
    assert(s.last_slot == 0);
    trial_boot_load(&io, &st);
    assert(st.slot == 0 && st.sequence == 3u && st.rec.state == TRIAL_STATE_PENDING);

    /* Dual corrupt -> safe USE_PRIMARY, no write on read/consume. */
    slot_ptr(&s, 0)[0] ^= 0xFF;
    slot_ptr(&s, 1)[60] ^= 0xFF;
    unsigned writes_before = s.writes;
    trial_boot_load(&io, &st);
    assert(st.slot == -1 && st.rec.state == TRIAL_STATE_IDLE && st.rec.pending == 0u);
    assert(trial_boot_consume_on_boot(&io, NULL) == TRIAL_BOOT_USE_PRIMARY);
    assert(s.writes == writes_before);

    /* Read failure on both slots -> safe USE_PRIMARY. */
    s.fail_read[0] = 1;
    s.fail_read[1] = 1;
    assert(trial_boot_consume_on_boot(&io, NULL) == TRIAL_BOOT_USE_PRIMARY);
    s.fail_read[0] = 0;
    s.fail_read[1] = 0;

    /* 32-bit sequence wraparound: seq 0 beats 0xFFFFFFFF. */
    struct trial_boot_record r_old, r_new;
    trial_boot_zero(&r_old);
    r_old.state = TRIAL_STATE_PROMOTED;
    r_old.bundle_bytes = 111u;
    trial_boot_zero(&r_new);
    r_new.state = TRIAL_STATE_PENDING;
    r_new.pending = 1u;
    memcpy(r_new.sha256_prefix, d2, sizeof(d2));
    r_new.bundle_bytes = 222u;
    trial_boot_encode(&r_old, 0xFFFFFFFFu, slot_ptr(&s, 0));
    trial_boot_encode(&r_new, 0u, slot_ptr(&s, 1));
    trial_boot_load(&io, &st);
    assert(st.slot == 1 && st.sequence == 0u && st.rec.state == TRIAL_STATE_PENDING);
    assert(st.rec.bundle_bytes == 222u);
}

int main(void)
{
    test_nvram_layout_bounds_and_disjoint();
    test_record_encoding_and_bitflips();
    test_arm_consume_once_promote();
    test_crash_before_healthy_and_abort();
    test_corrupt_slots_and_seq_wrap();
    puts("trial boot: ok");
    return 0;
}
