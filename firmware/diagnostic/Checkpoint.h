// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef DIAGNOSTIC_CHECKPOINT_H
#define DIAGNOSTIC_CHECKPOINT_H
typedef __UINT64_TYPE__ diag_u64;
typedef __UINT32_TYPE__ diag_u32;
typedef __UINT8_TYPE__ diag_u8;

struct mailbox {
    diag_u64 base;
    diag_u32 size;
    diag_u32 written;
    diag_u64 armed_at;
};

static inline void clean(const volatile void *p)
{
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
}

static inline void clean_range(const volatile void *start, diag_u32 len)
{
    if (!len) return;
    diag_u64 addr = (diag_u64)start & ~63ULL;
    diag_u64 end  = ((diag_u64)start + (diag_u64)len + 63ULL) & ~63ULL;
    for (; addr < end; addr += 64ULL) {
        clean((const volatile void *)addr);
    }
}

static inline void checkpoint(struct mailbox *box, const char *message)
{
    // Linux persistent_ram_buffer: DBGC, next byte, valid length, data.
    if (!box || !message || !box->base || box->size <= 12u || box->written >= box->size - 12u) return;
    volatile diag_u32 *header = (volatile diag_u32 *)box->base;
    volatile diag_u8 *data = (volatile diag_u8 *)(header + 3);
    diag_u32 start = box->written;
    for (; *message && box->written < box->size - 12u; ++message) {
        data[box->written++] = *message;
    }
    clean_range(data + start, box->written - start);
    __asm__ volatile("dsb sy" ::: "memory");
    header[0] = 0x43474244;
    header[1] = box->written;
    header[2] = box->written;
    clean_range(header, 12u);
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline diag_u64 counter(void)
{
    diag_u64 value;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(value));
    return value;
}

static inline diag_u64 frequency(void)
{
    diag_u64 value;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}

__attribute__((noreturn)) static inline void system_reset(void)
{
    register diag_u64 call __asm__("x0") = 0x84000009;
    __asm__ volatile("dsb sy; smc #0" : "+r"(call) :: "memory");
    for (;;) __asm__ volatile("wfi");
}
#endif
