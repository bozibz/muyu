/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Exercise the exact diagnostic encoder/reader with an in-memory SDAM slot. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "piano_panic_record.h"

static uint8_t slot[8];
static unsigned transactions, fail_at;

static int
mock_update(uint16_t ppid, uint8_t reg, uint8_t mask, uint8_t value)
{
	assert(ppid == 0x071u && reg >= 0x50u && reg <= 0x57u);
	assert(mask == (reg == 0x56u ? 0x0fu : 0xffu));
	assert((value & ~mask) == 0);
	++transactions;
	assert(transactions <= 9u);
	if (transactions == 1u) {
		assert(reg == 0x56u && value == PIANO_NOTE_PENDING);
	} else if (transactions == 9u) {
		assert(reg == 0x56u && value > PIANO_NOTE_PENDING);
	} else {
		assert(reg != 0x56u);
	}
	if (transactions == fail_at) {
		return -1;
	}
	const unsigned i = reg - 0x50u;
	slot[i] = (uint8_t)((slot[i] & ~mask) | (value & mask));
	assert((slot[6] & 0xf0u) == 0x70u);
	return 0;
}

int
main(void)
{
	const uint64_t slide = 0x100000u;
	const uint64_t a = 0xfffffff008900004ULL, b = 0xfffffff00c8ffffcULL;
	assert(piano_note_index(a, slide) == 1u);
	assert(piano_note_index(b, slide) == 0xffffffu);
	assert(!piano_note_index(a - 8, slide));
	assert(!piano_note_index(b + 4, slide));
	assert(!piano_note_index(a + 1, slide));
	assert(!piano_note_index(0x08900004u, slide));
	assert(!piano_note_index(0u, 0u));
	const char msg[] = "Kernel data abort. at pc 0xfffffff008900004, lr 0xfffffff00c8ffffc (saved state: ...)";
	struct piano_panic_note n = piano_note_build(msg, strlen(msg), b, a, slide), out = {0};
	assert(n.kind == PIANO_NOTE_DATA && n.first == 1u && n.second == 0xffffffu);
	const char *partial = strstr(msg, "(saved state:");
	assert(partial);
	for (size_t len = 0; len <= (size_t)(partial - msg); ++len) {
		struct piano_panic_note cut = piano_note_build(msg, len, b, a, slide);
		assert(cut.kind == PIANO_NOTE_CALLER && cut.first == 0xffffffu && cut.second == 1u);
	}
	char bad[sizeof(msg)];
	memcpy(bad, msg, sizeof(bad));
	strstr(bad, "900004")[0] = 'x';
	assert(piano_note_build(bad, strlen(bad), a, b, slide).kind == PIANO_NOTE_CALLER);
	assert(piano_note_build("GPU timeout", 11u, a, b, slide).kind == PIANO_NOTE_TIMEOUT);
	assert(!piano_note_store(&n, 0x70, 0x56, false, mock_update));
	assert(!piano_note_store(&n, 0x70, 0x57, true, mock_update));
	assert(!piano_note_store(&n, 0x10, 0x56, true, mock_update));
	assert(!piano_note_store(&n, 0xf0, 0x56, true, mock_update));
	assert(!piano_note_store(NULL, 0x70, 0x56, true, mock_update));
	assert(!piano_note_store(&n, 0x70, 0x56, true, NULL));
	assert(transactions == 0u);
	for (fail_at = 1; fail_at <= 9; ++fail_at) {
		memcpy(slot, (const uint8_t[8]){59, 0, 36, 0, 0, 0, 0x76, 0x3f}, sizeof(slot));
		transactions = 0;
		assert(!piano_note_store(&n, 0x70, 0x56, true, mock_update));
		assert(transactions == fail_at && !piano_note_decode(slot, &out));
	}
	fail_at = 0;
	for (n.kind = PIANO_NOTE_CALLER; n.kind <= PIANO_NOTE_TIMEOUT; ++n.kind) {
		transactions = 0;
		assert(piano_note_store(&n, 0x70u, 0x56u, true, mock_update));
		assert(transactions == 9 && piano_note_decode(slot, &out));
		assert(out.kind == n.kind && out.first == n.first && out.second == n.second);
		for (unsigned bit = 0; bit < 64; ++bit) {
			if (bit >= 52 && bit < 56) {
				continue; /* upper nibble belongs to reset cause */
			}
			slot[bit/8] ^= (uint8_t)(1u << (bit % 8));
			assert(!piano_note_decode(slot, &out));
			slot[bit/8] ^= (uint8_t)(1u << (bit % 8));
		}
		slot[6] &= 0x0fu;
		assert(piano_note_decode(slot, &out)); /* cause consumed by startup */
		slot[6] |= 0x70u;
	}
	puts("panic notes: opt-in, bounds, reset bits, 9 interrupted writes and damaged records passed");
	return 0;
}
