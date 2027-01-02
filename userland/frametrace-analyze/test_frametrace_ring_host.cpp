// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests exercising the real KERNEL implementation of drivers/soc/frametrace/FrameTrace.h.
#define KERNEL 1
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../drivers/soc/frametrace/FrameTrace.h"

static int g_fails = 0;

#define CHECK(cond, msg) do {                                                \
    if (!(cond)) {                                                           \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
        ++g_fails;                                                           \
    }                                                                        \
} while (0)

static int ctrl_write(ErhaiTraceRing *ring, int val) {
    struct sysctl_oid oid{};
    struct sysctl_req req{};
    req.newptr = &val;
    req.newlen = sizeof(val);
    return erhaiTraceControl(ring, &oid, &req);
}

static int read_ring(ErhaiTraceRing *ring, std::vector<uint8_t> *out) {
    struct sysctl_req size_req{};
    int rc = erhaiTraceRead(ring, &size_req);
    if (rc != 0) return rc;
    out->assign(size_req.oldidx, 0);
    struct sysctl_req data_req{};
    data_req.oldptr = out->data();
    data_req.oldlen = out->size();
    return erhaiTraceRead(ring, &data_req);
}

static void reset_env() {
    mockTraceEnv() = MockTraceEnv{};
}

static void release_writer_at_50(void *ctx) {
    auto *ring = static_cast<ErhaiTraceRing *>(ctx);
    if (mockTraceEnv().delay_calls == 50u)
        __atomic_store_n(&ring->writers, 0u, __ATOMIC_SEQ_CST);
}

int main() {
    // 1. Default-off zero allocation and unallocated header readout.
    reset_env();
    ErhaiTraceRing gpuRing = {0, 32768u, 0, nullptr};
    CHECK(sizeof(ErhaiTraceEntry) == 24u, "ErhaiTraceEntry == 24 bytes");
    CHECK(32768u * sizeof(ErhaiTraceEntry) == 768u * 1024u, "32768 slots == 768 KiB");
    CHECK(!erhaiTraceOn(&gpuRing), "default off");
    int evalCount = 0;
    ERHAI_TRACE(&gpuRing, kErhaiTraceGpuSubmit, (++evalCount, 1u), 0u, 0u);
    CHECK(evalCount == 0, "ERHAI_TRACE skips arg eval when off");
    CHECK(mockTraceEnv().alloc_calls == 0u, "zero alloc while off");
    CHECK(gpuRing.entries == nullptr, "entries remain nullptr while off");

    std::vector<uint8_t> blob;
    CHECK(read_ring(&gpuRing, &blob) == 0, "read unallocated off ring succeeds");
    CHECK(blob.size() == sizeof(ErhaiTraceHeader), "unallocated read emits header only");
    ErhaiTraceHeader hdr{};
    std::memcpy(&hdr, blob.data(), sizeof(hdr));
    CHECK(hdr.magic == ERHAI_TRACE_MAGIC && hdr.version == ERHAI_TRACE_VERSION, "header magic/version");
    CHECK(hdr.capacity == 0u && hdr.next == 0u && hdr.on == 0u, "unallocated header zeroes");

    // 2. Write rejected (EPERM) on data oid.
    int dummy = 1;
    struct sysctl_req wreq{};
    wreq.newptr = &dummy;
    wreq.newlen = sizeof(dummy);
    CHECK(erhaiTraceRead(&gpuRing, &wreq) == EPERM, "data oid rejects writes with EPERM");

    // 3. Control rejects invalid values with EINVAL.
    CHECK(ctrl_write(&gpuRing, 2) == EINVAL, "control rejects 2 with EINVAL");
    CHECK(ctrl_write(&gpuRing, -1) == EINVAL, "control rejects -1 with EINVAL");
    CHECK(mockTraceEnv().alloc_calls == 0u, "EINVAL does not allocate");

    // 4. Defensive null-entries guard inside erhaiTraceSlow().
    gpuRing.on = 1u;
    gpuRing.entries = nullptr;
    erhaiTraceSlow(&gpuRing, kErhaiTraceGpuSubmit, 99u, 0u, 0u);
    CHECK(gpuRing.writers == 0u && gpuRing.next == 0u, "null entries guarded, writers balanced");
    gpuRing.on = 0u;

    // 5. EBUSY when snapshot guard held, or reading while on == 1, or stuck writer drains 1000 x 1 us.
    gpuRing.snapshot = 1u;
    CHECK(ctrl_write(&gpuRing, 1) == EBUSY, "control EBUSY under snapshot guard");
    CHECK(read_ring(&gpuRing, &blob) == EBUSY, "read EBUSY under snapshot guard");
    gpuRing.snapshot = 0u;

    reset_env();
    gpuRing.on = 1u;
    gpuRing.writers = 1u;
    CHECK(ctrl_write(&gpuRing, 0) == EBUSY, "stuck writer returns EBUSY");
    CHECK(gpuRing.on == 0u, "on cleared even when drain returns EBUSY");
    CHECK(mockTraceEnv().delay_calls == 1000u && mockTraceEnv().delay_total_us == 1000u,
          "drain spins 1000 x 1 us");
    CHECK(read_ring(&gpuRing, &blob) == EBUSY, "read EBUSY while writer active");

    // Writer clears mid-drain -> succeeds!
    reset_env();
    gpuRing.on = 1u;
    gpuRing.writers = 1u;
    mockTraceEnv().on_delay = release_writer_at_50;
    mockTraceEnv().on_delay_ctx = &gpuRing;
    CHECK(erhaiTraceDrain(&gpuRing, 1000u), "drain succeeds when writer exits at 50 us");
    CHECK(mockTraceEnv().delay_calls == 50u, "stopped spinning once writers==0");

    // 6. Lazy allocation of 32768 slots (768 KiB) on first enable.
    reset_env();
    CHECK(ctrl_write(&gpuRing, 1) == 0, "enable allocates 32768-slot ring");
    CHECK(mockTraceEnv().alloc_calls == 1u && mockTraceEnv().alloc_bytes == 768u * 1024u,
          "exact 768 KiB lazy allocation");
    CHECK(read_ring(&gpuRing, &blob) == EBUSY, "read EBUSY while ring on == 1");
    CHECK(ctrl_write(&gpuRing, 0) == 0, "disable succeeds");
    CHECK(read_ring(&gpuRing, &blob) == 0, "read after disable succeeds");
    CHECK(blob.size() == sizeof(ErhaiTraceHeader) + 768u * 1024u, "full header + 768 KiB payload");
    IOFreeData(gpuRing.entries, 768u * 1024u);
    gpuRing.entries = nullptr;

    // 7. Re-enable clears and ring wraparound preserves newest capacity slots.
    reset_env();
    ErhaiTraceRing small = {0, 4u, 0, nullptr};
    CHECK(ctrl_write(&small, 1) == 0, "enable small ring");
    for (uint32_t i = 1; i <= 6u; ++i)
        ERHAI_TRACE(&small, kErhaiTraceGpuSubmit, i, 100u, 0u);
    CHECK(ctrl_write(&small, 0) == 0, "disable small ring");
    CHECK(read_ring(&small, &blob) == 0, "read wrapped small ring");
    std::memcpy(&hdr, blob.data(), sizeof(hdr));
    CHECK(hdr.capacity == 4u && hdr.next == 6u, "wrap header metadata");
    const auto *slots = reinterpret_cast<const ErhaiTraceEntry *>(blob.data() + sizeof(hdr));
    CHECK(slots[0].a == 5u && slots[1].a == 6u && slots[2].a == 3u && slots[3].a == 4u,
          "wrapped ring holds newest 4 entries at i % 4");
    // Restart clears entries and reuses allocation (no second alloc).
    CHECK(ctrl_write(&small, 1) == 0, "restart small ring");
    CHECK(mockTraceEnv().alloc_calls == 1u, "restart reuses allocation");
    CHECK(ctrl_write(&small, 0) == 0, "stop small ring");
    CHECK(read_ring(&small, &blob) == 0, "read cleared small ring");
    std::memcpy(&hdr, blob.data(), sizeof(hdr));
    CHECK(hdr.next == 0u, "restart reset next to 0");
    IOFreeData(small.entries, 4u * sizeof(ErhaiTraceEntry));

    if (g_fails) {
        std::fprintf(stderr, "test_frametrace_ring_host: %d failure(s)\n", g_fails);
        return 1;
    }
    std::printf("test_frametrace_ring_host: ALL PASSED\n");
    return 0;
}
