// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for the boot guard record in macos_nvram (boot/guard/boot_guard.h).
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../../boot/guard/boot_guard.h"

struct sim {
    boot_guard_u8 slot[BOOT_GUARD_SLOTS][BOOT_GUARD_SLOT_BYTES];
    unsigned      writes;
    int           last_slot;
    int           fail_read[BOOT_GUARD_SLOTS];
    int           fail_write;
};

static int sim_read(void *ctx, unsigned slot, boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    struct sim *s = ctx;
    assert(slot < BOOT_GUARD_SLOTS);
    if (s->fail_read[slot]) return -1;
    memcpy(record, s->slot[slot], BOOT_GUARD_RECORD_BYTES);
    return 0;
}

static int sim_write(void *ctx, unsigned slot, const boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    struct sim *s = ctx;
    assert(slot < BOOT_GUARD_SLOTS);
    if (s->fail_write) return -1;
    memset(s->slot[slot], 0, BOOT_GUARD_SLOT_BYTES);
    memcpy(s->slot[slot], record, BOOT_GUARD_RECORD_BYTES);
    s->writes++;
    s->last_slot = (int)slot;
    return 0;
}

static int same(const struct boot_guard *a, unsigned launcher, unsigned boot_bin, unsigned macos, unsigned linux_os)
{
    return a->launcher == launcher && a->boot_bin == boot_bin && a->macos == macos && a->linux_os == linux_os;
}

static void test_record_layout(void)
{
    /* The record is fixed bytes: the installer's sentinel (boot/installer/device) depends on them. */
    struct boot_guard g = { 1, 2, 3, 4 };
    boot_guard_u8 r[BOOT_GUARD_RECORD_BYTES];
    boot_guard_encode(&g, 0x01020304u, r);
    assert(!memcmp(r, "BGRD", 4));
    assert(r[4] == 1 && r[5] == 0 && r[6] == 0 && r[7] == 0);
    assert(r[8] == 4 && r[9] == 3 && r[10] == 2 && r[11] == 1);
    assert(r[12] == 1 && r[13] == 2 && r[14] == 3 && r[15] == 4);
    for (unsigned i = 16; i < BOOT_GUARD_RECORD_BODY; ++i) assert(r[i] == 0);
    assert(boot_guard_get32(r + 60) == boot_guard_crc32(r, 60));
    assert(boot_guard_crc32((const boot_guard_u8 *)"123456789", 9) == 0xcbf43926u);

    /* Every single-bit flip is rejected. */
    for (unsigned byte = 0; byte < BOOT_GUARD_RECORD_BYTES; ++byte) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            boot_guard_u8 bad[BOOT_GUARD_RECORD_BYTES];
            struct boot_guard out;
            boot_guard_u32 seq;
            memcpy(bad, r, sizeof(bad));
            bad[byte] ^= (boot_guard_u8)(1u << bit);
            assert(!boot_guard_decode(bad, &out, &seq));
        }
    }
    struct boot_guard out;
    boot_guard_u32 seq = 0;
    assert(boot_guard_decode(r, &out, &seq) && seq == 0x01020304u && same(&out, 1, 2, 3, 4));
}

static void test_alternating_writes(void)
{
    struct sim s;
    memset(&s, 0, sizeof(s));
    struct boot_guard_io io = { sim_read, sim_write, &s };
    struct boot_guard_state st;
    struct boot_guard g;

    /* Erased partition (the installer writes zeros): every counter is zero and nothing is written to read it. */
    boot_guard_load(&io, &st);
    assert(st.slot == -1 && same(&st.g, 0, 0, 0, 0) && s.writes == 0);

    /* Writes alternate between the slots with increasing sequence numbers. */
    for (unsigned i = 1; i <= 6; ++i) {
        assert(boot_guard_note_launcher(&io) == i);
        assert(s.writes == i && s.last_slot == (int)((i - 1) % 2));
        boot_guard_load(&io, &st);
        assert(st.slot == s.last_slot && st.sequence == i && st.g.launcher == i);
    }

    /* An update that changes nothing is not written. */
    assert(boot_guard_note_linux(&io) == 1);
    unsigned writes = s.writes;
    assert(boot_guard_clear_launcher(&io) == 0 && s.writes == writes);
    boot_guard_read(&io, &g);
    assert(same(&g, 0, 0, 0, 1));

    /* A bad CRC in the newest slot falls back to the other one; the next write replaces the bad slot. */
    boot_guard_load(&io, &st);
    int newest = st.slot;
    s.slot[newest][14] ^= 0x01;
    boot_guard_load(&io, &st);
    assert(st.slot == 1 - newest && same(&st.g, 6, 0, 0, 0));
    assert(boot_guard_clear_launcher(&io) == 0 && s.last_slot == newest);
    boot_guard_read(&io, &g);
    assert(same(&g, 0, 0, 0, 0));

    /* Both slots bad, or both unreadable: every counter is zero. */
    s.slot[0][0] ^= 0xFF;
    s.slot[1][60] ^= 0xFF;
    boot_guard_load(&io, &st);
    assert(st.slot == -1 && same(&st.g, 0, 0, 0, 0));
    assert(boot_guard_note_linux(&io) == 1);
    boot_guard_read(&io, &g);
    assert(same(&g, 0, 0, 0, 1));
    s.fail_read[0] = s.fail_read[1] = 1;
    boot_guard_read(&io, &g);
    assert(same(&g, 0, 0, 0, 0));
    s.fail_read[0] = s.fail_read[1] = 0;

    /* A failed write reports failure and leaves the stored counters as they were. */
    s.fail_write = 1;
    assert(boot_guard_note_linux(&io) == 0);
    assert(boot_guard_clear(&io) == -1);
    s.fail_write = 0;
    boot_guard_read(&io, &g);
    assert(same(&g, 0, 0, 0, 1));

    /* Clear zeroes everything; counters saturate instead of wrapping. */
    assert(boot_guard_clear(&io) == 0);
    boot_guard_read(&io, &g);
    assert(same(&g, 0, 0, 0, 0));
    g = (struct boot_guard){ BOOT_GUARD_CAP, 0, 0, BOOT_GUARD_CAP };
    assert(boot_guard_write(&io, &g) == 0);
    assert(boot_guard_note_launcher(&io) == BOOT_GUARD_CAP && boot_guard_note_linux(&io) == BOOT_GUARD_CAP);

    /* The newer sequence wins across the 32-bit wrap. */
    boot_guard_encode(&(struct boot_guard){ 9, 0, 0, 0 }, 0xFFFFFFFFu, s.slot[0]);
    boot_guard_encode(&(struct boot_guard){ 7, 0, 0, 0 }, 0u, s.slot[1]);
    boot_guard_load(&io, &st);
    assert(st.slot == 1 && st.g.launcher == 7);
}

int main(void)
{
    test_record_layout();
    test_alternating_writes();
    puts("boot guard: ok");
    return 0;
}
