// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only the Hexagon instructions, resource manager and kernel transport
// are mocked. Exercise the production loader, session, ABI and DSP entry.
#include <stdint.h>
#include <stdatomic.h>
#include <time.h>
#include <errno.h>
#include "dense3_mock.h"
#include "MuyuCdspCore.h"
#include "../src/muyu_half_dot.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
static int fail, busy, hvx, hmx, power_state, products;
static unsigned char arena[131072] __attribute__((aligned(2048)));
int compute_resource_attr_init(void *p) { return !p || fail == 1; }
int compute_resource_attr_set_vtcm_param(void *p, unsigned size, unsigned char single) {
    assert(p && size == sizeof(arena) && single);
    return fail == 2;
}
int compute_resource_attr_set_hmx_param(void *p, unsigned char use) {
    assert(p && use);
    return fail == 3;
}
unsigned compute_resource_acquire(void *p, unsigned wait) {
    assert(p && power_state && wait == 500000 && !busy);
    if (fail == 5) return 0;
    busy = 1;
    return 99;
}
int compute_resource_release(unsigned id) {
    assert(id == 99 && busy && !hvx && !hmx);
    busy = 0;
    return fail == 12;
}
void *compute_resource_attr_get_vtcm_ptr(void *p) {
    assert(p && busy);
    return fail == 6 ? NULL : fail == 7 ? arena + 1 : arena;
}
int qurt_hvx_lock(int mode) {
    assert(busy && !hvx && mode == 1);
    if (fail == 8) return 1;
    hvx = 1;
    return 0;
}
int qurt_hvx_unlock(void) {
    assert(!hmx && hvx);
    hvx = 0;
    return fail == 11;
}
int compute_resource_hmx_lock2(unsigned id, unsigned mode) {
    assert(busy && hvx && !hmx && id == 99 && mode == 1);
    if (fail == 9) return 1;
    hmx = 1;
    return 0;
}
int compute_resource_hmx_unlock2(unsigned id, unsigned mode) {
    assert(busy && hvx && hmx && id == 99 && mode == 1);
    hmx = 0;
    return fail == 10;
}
int HAP_power_set(void *client, void *arg) {
    unsigned *req = arg;
    assert(client && req[0] == 13 && !req[1] && req[2] == (unsigned)!power_state);
    if (fail == (req[2] ? 4 : 13)) return -1;
    power_state = req[2];
    return 0;
}
#define MUYU_DENSE3_HOST_TEST 1
#include "../dsp/dense3.c"
#ifdef MUYU_DENSE3_COMPACT
typedef MuyuDense3CompactMap MockFrameMap;
#else
typedef MuyuDense3Map MockFrameMap;
#endif
#define index8 pos8
#include "model_tile.h"
#undef index8
static int product(u8 *mem) {
    assert(busy && hvx && hmx && power_state);
    u8 data[6144];
    ++products;
    if (fail == 14 && products == (DenseMethod == MuyuDense3CompactMethod ? 25 : 67)) return -1;
    model_tile(NULL, mem, (s8 *)(mem + 2048), data);
    for (unsigned i = 0; i < 2048; ++i)
        assert(data[i + 4096] == ((data[i + 2048] >> 7) ? 255 : 0));
    memcpy(mem + 8192, data, 2048);
    memcpy(mem + 4096, data + 2048, 2048);
#ifdef MUYU_DENSE3_COMPACT
    // Damage real intermediate products, before HVX selects and reduces
    // them. The diagonal control consumes the first tile of every layer.
    if (fail >= 30 && fail <= 32 && products == 1 + (fail - 30) * MuyuDense3CompactTiles) {
        memset(mem + 8192, 0, 2048);
        memset(mem + 4096, 0, 2048);
    }
    if (fail == 33) mem[4096] = 255;
#endif
    return 0;
}

static muyu_cdsp_mock_t *mock;
static muyu_cdsp_transport_ops_t adapter;
static _Atomic int listener_ready, closing, exiting;
static unsigned fused_calls, last_weight_bytes;
static uint64_t frame_iova, frame_size;

static void wait_signal(_Atomic int *flag) {
    struct timespec delay = {0, 1000000};
    for (unsigned i = 0; i < 5000 && !atomic_load(flag); ++i)
        nanosleep(&delay, NULL);
    assert(atomic_load(flag));
}

// Intercept the blocking listener outside the memory transport mutex.
// Ask for and return the real 8 KiB lease through the production codec.
static void next_request(const MuyuCdspInvokeIn *in, MuyuCdspInvokeOut *out) {
    const u32 *prev = (const u32 *)(uintptr_t)in->args[0].ptr_or_offset;
    u32 *next = (u32 *)(uintptr_t)in->args[2].ptr_or_offset;
    u32 *data = (u32 *)(uintptr_t)in->args[3].ptr_or_offset;
    static u64 heap;
    assert(!prev[0] || !prev[1]);
    *out = (MuyuCdspInvokeOut){0};
    if (!prev[0]) {
        data[0] = 32;
        data[1] = 0;
        memset(data + 2, 0, 32);
        data[4] = 4096;
        data[8] = 8192;
        data[10] = 16;
        next[0] = 1;
        next[1] = 56;
        next[2] = 0x02010100;
        next[3] = 44;
    } else if (prev[0] == 1) {
        assert(prev[2] == 24);
        memcpy(&heap, (const u8 *)(uintptr_t)in->args[1].ptr_or_offset + 16, 8);
        assert(heap);
        atomic_store(&listener_ready, 1);
        wait_signal(&closing);
        atomic_store(&listener_ready, 0);
        data[0] = 16;
        data[1] = 0;
        memcpy(data + 2, &heap, 8);
        data[4] = 8192;
        data[5] = 0;
        next[0] = 2;
        next[1] = 56;
        next[2] = 0x03010000;
        next[3] = 24;
    } else {
        assert(prev[0] == 2 && !prev[2]);
        atomic_store(&listener_ready, 1);
        wait_signal(&exiting);
        atomic_store(&listener_ready, 0);
        out->dsp_ret = (int32_t)0x8000040du;
    }
}

static int transport_call(void *ctx, void *conn, uint32_t selector, const void *data, size_t n, void *out,
                          size_t *bytes) {
    if (selector == MuyuCdspMethodInvoke && n == sizeof(MuyuCdspInvokeIn)) {
        const MuyuCdspInvokeIn *in = data;
        if (in->handle == MUYU_RPC_HANDLE_LISTENER && in->sc == MUYU_RPC_SCALARS_MAKE(4, 2, 2)) {
            next_request(in, out);
            *bytes = sizeof(MuyuCdspInvokeOut);
            return 0;
        }
    }
    if (selector == MuyuCdspMethodMmap && fail == 25 &&
        ((const MuyuCdspMmapIn *)data)->size == sizeof(MockFrameMap))
        return -ENOMEM;
    int rc = muyu_cdsp_mock_transport(mock)->call(ctx, conn, selector, data, n, out, bytes);
    if (!rc && selector == MuyuCdspMethodMmap &&
        ((const MuyuCdspMmapIn *)data)->size == sizeof(MockFrameMap)) {
        const MuyuCdspMmapOut *map = out;
        frame_iova = map->dsp_iova;
        frame_size = map->aligned_size;
    }
    if (!rc && selector == MuyuCdspMethodStatus)
        ((MuyuCdspStatus *)out)->active_invokes = (unsigned)atomic_load(&listener_ready);
    return rc;
}

static uint64_t load64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static void check_packet(const MuyuCdspInvokeIn *in) {
    uint8_t ctrl[MUYU_CDSP_PAGE_SIZE];
    MuyuCdspPackLayout layout;
    MuyuCdspMsg msg;
    MuyuCdspPackArg a[3];
    for (unsigned i = 0; i < 3; ++i) {
        a[i] = (MuyuCdspPackArg){.len = in->args[i].length,
                                 .mapped_iova = frame_iova,
                                 .mapped_page_size = frame_size,
                                 .offset = in->args[i].ptr_or_offset,
                                 .is_mapped = 1,
                                 .dmabuf_fd = (int32_t)in->args[i].buf_id};
    }
    assert(!muyu_cdsp_pack_invoke(ctrl, 0x10000000, sizeof(ctrl), 42, 77, 1, in->handle, in->sc, a, &layout,
                                  &msg));
    assert(layout.in_bufs == 2 && layout.out_bufs == 1 && msg.sc == in->sc && msg.size == sizeof(ctrl));
    uint64_t next = frame_iova;
    for (unsigned i = 0; i < 3; ++i) {
        const uint8_t *descriptor = ctrl + i * 16, *page = ctrl + 3 * (16 + 8) + i * 16;
        assert(load64(descriptor) == frame_iova + a[i].offset && load64(descriptor + 8) == a[i].len);
        assert(load64(page) == load64(descriptor) && load64(page) >= next);
        assert(load64(page + 8) == ((a[i].len + 4095) & ~UINT64_C(4095)));
        next = load64(page) + load64(page + 8);
        assert(next <= frame_iova + frame_size);
    }
}

static int invoke(void *unused, const MuyuCdspInvokeIn *in, void *const *args, int32_t *ret) {
    (void)unused;
    unsigned method = MUYU_RPC_SC_METHOD(in->sc);
    *ret = 0;
    if (in->handle == MUYU_RPC_HANDLE_LISTENER) {
        assert(method == 3);
        atomic_store(&closing, 0);
        atomic_store(&exiting, 0);
        return 0;
    }
    if (in->handle == MUYU_RPC_HANDLE_REMOTECTL) {
        if (!method) {
            const char *uri = args[1];
            assert(!strcmp(uri, DENSE3_URI) ||
                   !strcmp(uri, "file:///libmuyu_vector.so?muyu_vector_handle_invoke&_modver=1.0") ||
                   !strcmp(uri, "adsp_current_process"));
            ((u32 *)args[2])[0] = !strcmp(uri, "adsp_current_process") ? 99
                                  : !strcmp(uri, DENSE3_URI) ? DenseMethod : 11;
            ((u32 *)args[2])[1] = 0;
        } else {
            assert(method == 1);
            // Resource cleanup is retried on module close.
            assert(!busy && !hvx && !hmx);
            int saved = fail;
            fail = 0;
            assert(!muyu_dense3_handle_invoke(1, 0x01000010, NULL));
            fail = saved;
            atomic_store(&closing, 1);
            if (fail == 26) *ret = -1;
        }
        return 0;
    }
    if (in->handle == 99) {
        assert(!method);
        atomic_store(&exiting, 1);
        return 0;
    }
    if (in->handle == 11) {
        if (method == 9) return 0;
        assert(method == 11);
        unsigned count = in->args[0].length / 2048;
        assert(count && count <= 224);
        for (unsigned i = 0; i < count; ++i)
            model_tile(NULL, (u8 *)args[0] + i * 2048, (s8 *)args[1] + i * 1024, (u8 *)args[2] + i * 6144);
        return 0;
    }
    if (in->handle == DenseMethod && method == 9) {
        *ret = muyu_dense3_handle_invoke(1, in->sc, NULL);
        return 0;
    }
    assert(in->handle == DenseMethod && in->sc == MUYU_RPC_SCALARS_MAKE(DenseMethod, 2, 1));
    check_packet(in);
    last_weight_bytes = (unsigned)in->args[1].length;
    assert(in->args[0].buf_id && in->args[0].buf_id == in->args[1].buf_id &&
           in->args[0].buf_id == in->args[2].buf_id);
    assert(!in->args[0].ptr_or_offset && in->args[1].ptr_or_offset == offsetof(MockFrameMap, matrix) &&
           in->args[2].ptr_or_offset == offsetof(MockFrameMap, reply));
#ifdef MUYU_DENSE3_COMPACT
    assert(in->args[1].length==40960 || in->args[1].length==81920);
#endif
    Arg a[3];
    for (unsigned i = 0; i < 3; ++i)
        a[i] = (Arg){.b = {args[i], (u32)in->args[i].length}};
    MuyuDense3Request *request = args[0];
    assert(request->version == DenseVersion);
    for (unsigned other = MuyuDense3Method; other <= MuyuDense3CompactMethod; ++other)
        if (other != DenseMethod)
            assert(muyu_dense3_handle_invoke(1, MUYU_RPC_SCALARS_MAKE(other, 2, 1), a) == -2);
    static uint32_t lastSequence;
    assert(request->sequence && request->sequence != lastSequence);
    lastSequence = request->sequence;
    MuyuDense3Reply *reply = args[2];
    ++fused_calls;
    products = 0;
    if (fail == 15) return -EIO;
    if (fail == 16) return 0; // no DMA response
    if (fail == 17) request->version++;
    if (fail == 18) --a[1].b.size;
    if (fail == 19) ((u8 *)args[1])[a[1].b.size - 1] = 0x7f;
    if (fail == 35) ((u8 *)args[1])[0] ^= 1; // another legal two-bit coefficient
    *ret = muyu_dense3_handle_invoke(1, in->sc, a);
    if (!*ret) {
        assert((unsigned)products == reply->products[0] + reply->products[1] + reply->products[2]);
        if (fail == 20) --reply->sequence;
        if (fail == 21) reply->reserved[25] = 1;
        if (fail == 22) reply->products[2] = 0;
        if (fail == 23) reply->y[MuyuDense3Outputs - 1] ^= 1;
        if (fail == 24) reply->y[0] = 0x7e00;
        if (fail == 27) reply->products[0] += 8;
        if (fail == 28) reply->version = DenseVersion == 1 ? 2 : 1;
        if (fail == 29) reply->products[0] = reply->products[0] == 128 ? 2048 : 128;
        if (fail == 34) {
            --reply->products[0];
            ++reply->products[1];
        }
    }
    return 0;
}

void dense3_mock_begin(void) {
    for (unsigned i = 0; i < 0x7c00; ++i) {
        u64 lo = units(i), hi = i == 0x7bff ? 65536ull << 24 : units(i + 1);
        for (int side = -1; side <= 1; ++side) {
            i64 v = (i64)((lo + hi) << 4) + side;
            assert(round_q29(v) == round_dot((__int128)v * 524288));
            assert(round_q29(-v) == round_dot(-(__int128)v * 524288));
        }
    }
    muyu_cdsp_mock_config_t cfg = {.boot_state = MuyuCdspBootReady,
                                   .vtcm_size_bytes = 4194304,
                                   .status_flags = MUYU_CDSP_STATUS_FLAG_BOARD_CONFIGURED |
                                                   MUYU_CDSP_STATUS_FLAG_GLINK_UP |
                                                   MUYU_CDSP_STATUS_FLAG_HMX_PRESENT,
                                   .invoke_cb = invoke};
    mock = muyu_cdsp_mock_create(&cfg);
    assert(mock);
    adapter = *muyu_cdsp_mock_transport(mock);
    adapter.call = transport_call;
    muyu_cdsp_set_default_transport(&adapter);
}
void dense3_mock_vtcm(unsigned bytes) { muyu_cdsp_mock_set_vtcm_size(mock, bytes); }
void dense3_mock_fault(int code) { fail = code; }
unsigned dense3_mock_invocations(void) { return fused_calls; }
unsigned dense3_mock_weight_bytes(void) { return last_weight_bytes; }
unsigned dense3_mock_maps(void) {
    MuyuCdspStats s;
    muyu_cdsp_mock_get_stats(mock, &s);
    return (unsigned)s.mmap_total;
}
void dense3_mock_end(void) {
    MuyuCdspStatus state;
    MuyuCdspStats s;
    muyu_cdsp_mock_get_status(mock, &state);
    muyu_cdsp_mock_get_stats(mock, &s);
    assert(!state.active_contexts && !state.active_buffers && !state.mapped_bytes &&
           s.mmap_total == s.munmap_total && !busy && !hvx && !hmx && !power_state &&
           !atomic_load(&listener_ready));
    muyu_cdsp_set_default_transport(NULL);
    muyu_cdsp_mock_destroy(mock);
}
