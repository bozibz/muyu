// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "fake_kernel.h"
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <algorithm>
#include <cassert>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <time.h>

namespace fake {

struct Event { uint32_t slot; unsigned uses; };

std::vector<Job> jobs;
unsigned calls[GpuMethodCount];
uint64_t budget = UINT64_MAX;
bool refuseSubmit;
bool muyu;

alignas(GpuPageBytes) GpuPage page;
static std::mutex mutex;
static std::condition_variable changed;
static std::map<uint64_t, Bo> bos;                     // by address
static std::map<uint64_t, uint32_t> timelines;         // handle to slot
static std::map<uint32_t, uint32_t> ports;             // name to slot
static uint64_t nextHandle = 0x100000001, nextAddress = 0x7f0000000;
static uint32_t nextSlot = 1;
static bool atOnce = true;

static uint64_t pages(uint64_t bytes) { return (bytes + 16383) & ~16383ull; }

static uint64_t unfinished() {
    for (size_t i = 0; i < jobs.size(); i++)
        if (!jobs[i].done)
            return i;
    return jobs.size();
}

static void release() {
    for (auto &[iova, bo] : bos)
        if (bo.closed && bo.memory && bo.lastJob <= unfinished()) {
            if (bo.source != GpuBoPages) {
                memset(bo.memory, 0xdd, bo.bytes);
                free(bo.memory);
            }
            bo.memory = nullptr;
        }
}

static void reach(uint32_t slot, uint64_t value) {
    if (page.slots[slot] < value)
        __atomic_store_n(&page.slots[slot], value, __ATOMIC_RELEASE);
}

static bool reached(const GpuPoint &point) { return page.slots[timelines.at(point.handle)] >= point.value; }

static void bind(const Job &job) {
    std::map<uint32_t, const char *> &bound = const_cast<Bo *>(byHandle(job.bind.bo))->bound;
    const Bo *memory = byHandle(job.bind.memory);
    for (const GpuBindRange &range : job.ranges)
        for (uint32_t i = 0; i < range.pages; i++)
            if (memory) bound[range.page + i] = memory->memory + 4096ull * (range.memory_page + i);
            else bound.erase(range.page + i);
}

static void end(size_t count, bool faulted) {
    for (size_t i = unfinished(); count && i < jobs.size(); i++) {
        Job &job = jobs[i];
        const uint32_t slot = timelines.at(job.queue);
        if (job.done || page.slots[slot] + 1 < job.value || !std::all_of(job.waits.begin(), job.waits.end(), reached))
            continue;
        count--;
        if (faulted)
            reach(slot + 1, job.value);
        bind(job);
        job.done = true;
        reach(slot, job.value);
        for (const GpuPoint &point : job.signals)
            reach(timelines.at(point.handle), point.value);
    }
    release();
    changed.notify_all();
}

void finishAtOnce(bool on) { std::lock_guard lock(mutex); atOnce = on; }
void finish(size_t count) { std::lock_guard lock(mutex); end(count, false); }
void fault(size_t count) { std::lock_guard lock(mutex); end(count, true); }
void loseGpu() { std::lock_guard lock(mutex); __atomic_store_n(&page.lost, 1, __ATOMIC_RELEASE); changed.notify_all(); }

const Bo *find(uint64_t iova) {
    auto next = bos.upper_bound(iova);
    if (next == bos.begin())
        return nullptr;
    const Bo &bo = std::prev(next)->second;
    return iova < bo.iova + bo.bytes && bo.memory ? &bo : nullptr;
}

const Bo *byHandle(uint64_t handle) {
    for (auto &[iova, bo] : bos)
        if (bo.handle == handle)
            return &bo;
    return nullptr;
}

size_t live() {
    size_t count = 0;
    for (auto &[iova, bo] : bos)
        count += bo.memory && bo.state != GpuBoEmpty;
    return count;
}

uint64_t liveBytes() {
    uint64_t bytes = 0;
    for (auto &[iova, bo] : bos)
        bytes += bo.memory && bo.source == GpuBoNew && bo.state != GpuBoEmpty ? bo.bytes : 0;
    return bytes;
}

static kern_return_t create(const GpuBoCreate &in, GpuBoCreated &out) {
    const bool made = in.source == GpuBoNew;
    const bool sparse = in.flags & GpuBoSparse;
    if (made ? in.object || !in.bytes : in.flags & (GpuBoCached | GpuBoNoCpu | GpuBoUnbacked | GpuBoSparse))
        return kIOReturnBadArgument;
    if (sparse && in.flags != GpuBoSparse)
        return kIOReturnBadArgument;
    if ((in.source == GpuBoSurface && in.bytes) || (in.source == GpuBoPages && (in.object | in.bytes) & 4095))
        return kIOReturnBadArgument;
    const uint64_t bytes = in.source == GpuBoSurface ? 1 << 20 : pages(in.bytes);
    if (made && !(in.flags & (GpuBoUnbacked | GpuBoSparse)) && liveBytes() + bytes > budget)
        return kIOReturnNoMemory;
    char *memory = sparse                    ? nullptr
                   : in.source == GpuBoPages ? reinterpret_cast<char *>(in.object)
                                             : static_cast<char *>(aligned_alloc(16384, bytes));
    if (memory && in.source != GpuBoPages)
        memset(memory, 0, bytes);
    const Bo bo = {nextHandle++, nextAddress, bytes, in.object, memory, in.source, in.flags, uint32_t(in.flags & GpuBoUnbacked ? GpuBoEmpty : GpuBoKeep),
                   false, 0, {}};
    nextAddress += bytes + 16384;                      // addresses are never used twice, and neighbours never touch
    bos[bo.iova] = bo;
    out = {bo.handle, bo.iova, made && !(in.flags & GpuBoNoCpu) ? reinterpret_cast<uint64_t>(memory) : 0, bytes};
    return KERN_SUCCESS;
}

static kern_return_t add(Job &job, GpuSubmitted &out) {
    job.value = 1;
    for (const Job &other : jobs)
        job.value += other.queue == job.queue;
    jobs.push_back(job);
    out.value = job.value;
    if (atOnce)
        end(SIZE_MAX, false);
    return KERN_SUCCESS;
}

static kern_return_t submitBind(const char *in, size_t bytes, GpuSubmitted &out) {
    const GpuBind &head = *reinterpret_cast<const GpuBind *>(in);
    const Bo *bo = byHandle(head.bo), *memory = byHandle(head.memory);
    if (refuseSubmit || bytes > GpuMaxInput || bytes != sizeof(head) + sizeof(GpuBindRange) * head.ranges || !head.ranges || head.zero)
        return kIOReturnBadArgument;
    if (head.waits || head.signals || !timelines.count(head.queue))                         // the backend has no use for those points
        return kIOReturnBadArgument;
    if (!bo || bo->closed || !(bo->flags & GpuBoSparse) || (head.memory && (!memory || !memory->memory)))
        return kIOReturnBadArgument;
    const auto *ranges = reinterpret_cast<const GpuBindRange *>(in + sizeof(head));
    uint64_t end = 0;
    for (const GpuBindRange &range : std::vector(ranges, ranges + head.ranges)) {
        if (!range.pages || range.page < end || (memory ? (range.memory_page + uint64_t(range.pages)) * 4096 > memory->bytes : range.memory_page))
            return kIOReturnBadArgument;
        end = uint64_t(range.page) + range.pages;
    }
    Job job = {.queue = head.queue, .bind = head, .ranges = {ranges, ranges + head.ranges}};
    return end * 4096 > bo->bytes ? kIOReturnBadArgument : add(job, out);
}

static kern_return_t submit(const char *in, size_t bytes, GpuSubmitted &out) {
    const GpuSubmit &head = *reinterpret_cast<const GpuSubmit *>(in);
    if (refuseSubmit || bytes > GpuMaxInput || bytes != sizeof(head) + 16 * (head.ibs + head.surfaces + head.waits + head.signals) || !timelines.count(head.queue))
        return kIOReturnBadArgument;
    Job job = {.queue = head.queue};
    const char *at = in + sizeof(head);
    auto take = [&]<class T>(std::vector<T> &list, size_t count) {
        const T *first = reinterpret_cast<const T *>(at);
        list.assign(first, first + count);
        at += count * sizeof(T);
    };
    take(job.ibs, head.ibs);
    take(job.surfaces, head.surfaces);
    take(job.waits, head.waits);
    take(job.signals, head.signals);
    return add(job, out);
}

// Never waits for long, as if signals kept interrupting the thread.
static kern_return_t wait(std::unique_lock<std::mutex> &lock, const GpuWait &in, const GpuPoint *points) {
    auto done = [&] {
        const size_t count = std::count_if(points, points + in.count, reached);
        return count == in.count || (count && in.flags & GpuWaitAny);
    };
    if (changed.wait_for(lock, std::chrono::milliseconds(1), done))
        return KERN_SUCCESS;
    return page.lost ? kIOReturnAborted : kIOReturnTimeout;
}

static uint32_t normalizeMethod(uint32_t selector) {
    switch (selector) {
    case 10: return GpuMethodBoCreate;
    case 14: return GpuMethodQueueCreate;
    case 15: return GpuMethodEventCreate;
    case 21: return GpuMethodBind;
    default: return selector;
    }
}

static kern_return_t call(uint32_t rawMethod, const char *in, size_t inBytes, void *out) {
    const uint32_t method = normalizeMethod(rawMethod);
    std::unique_lock lock(mutex);
    if (method < GpuMethodCount) calls[method]++;
    const uint64_t handle = inBytes >= 8 ? *reinterpret_cast<const uint64_t *>(in) : 0;
    switch (method) {
    case GpuMethodInfo:
        *static_cast<GpuInfo *>(out) = {.chip_id = 0x43030b00u, .flags = GpuInfoCached | GpuInfoRayTracing | GpuInfoSparse, .page = reinterpret_cast<uint64_t>(&page),
                                        .gmem_base = 0x4000000, .uche_trap_base = 0x1fffffffff000, .gmem_bytes = 0xc00000,
                                        .highest_bank_bit = 16, .ubwc_swizzle = 6, .ubwc_version = 4, .macrotile_mode = 1, .cores = 3,
                                        .max_bo_bytes = 1ull << 32, .budget_bytes = 8ull << 30};
        if (muyu) {
            auto &info = *static_cast<GpuInfo *>(out);
            info.flags = GpuInfoCached;
            info.gmem_base = 0x1000000;
            info.gmem_bytes = 0x180000;
        }
        return KERN_SUCCESS;
    case GpuMethodBoCreate:
        return create(*reinterpret_cast<const GpuBoCreate *>(in), *static_cast<GpuBoCreated *>(out));
    case GpuMethodBoState: {
        Bo *bo = const_cast<Bo *>(byHandle(handle));
        if (!bo || bo->closed || bo->source != GpuBoNew)
            return kIOReturnBadArgument;
        const uint32_t before = bo->state, state = reinterpret_cast<const GpuBoState *>(in)->state;
        if (state == GpuBoKeep && before == GpuBoEmpty && liveBytes() + bo->bytes > budget)
            return kIOReturnNoMemory;
        bo->state = state;
        *static_cast<GpuBoState *>(out) = {handle, before};
        return KERN_SUCCESS;
    }
    case GpuMethodQueueCreate:
        *static_cast<GpuQueueCreated *>(out) = {nextHandle, nextSlot, nextSlot + 1};
        timelines[nextHandle++] = nextSlot;
        nextSlot += 2;
        return KERN_SUCCESS;
    case GpuMethodEventCreate: {
        const auto &event = *reinterpret_cast<const GpuEventCreate *>(in);
        if (event.port && !ports.count(event.port))
            return kIOReturnBadArgument;
        const uint32_t slot = event.port ? ports[event.port] : nextSlot++;
        if (!event.port)
            page.slots[slot] = event.initial;
        *static_cast<GpuEventCreated *>(out) = {nextHandle, slot};
        timelines[nextHandle++] = slot;
        return KERN_SUCCESS;
    }
    case GpuMethodEventExport:
        if (!timelines.count(handle))
            return kIOReturnBadArgument;
        *static_cast<GpuPort *>(out) = {uint32_t(0x1000 + ports.size())};
        ports[static_cast<GpuPort *>(out)->name] = timelines[handle];
        return KERN_SUCCESS;
    case GpuMethodEventSignal:
        if (!timelines.count(handle))
            return kIOReturnBadArgument;
        reach(timelines[handle], reinterpret_cast<const GpuPoint *>(in)->value);
        if (atOnce)
            end(SIZE_MAX, false);
        changed.notify_all();
        return KERN_SUCCESS;
    case GpuMethodSubmit:
        return submit(in, inBytes, *static_cast<GpuSubmitted *>(out));
    case GpuMethodBind:
        return submitBind(in, inBytes, *static_cast<GpuSubmitted *>(out));
    case GpuMethodWait:
        return wait(lock, *reinterpret_cast<const GpuWait *>(in), reinterpret_cast<const GpuPoint *>(in + sizeof(GpuWait)));
    case GpuMethodClose:
        if (timelines.erase(handle))
            return KERN_SUCCESS;
        if (Bo *bo = const_cast<Bo *>(byHandle(handle)); bo && !bo->closed) {
            bo->closed = true;
            bo->lastJob = jobs.size();
            release();
            return KERN_SUCCESS;
        }
        return kIOReturnBadArgument;
    }
    return kIOReturnBadArgument;
}

}  // namespace fake

extern "C" {

#ifndef __APPLE__
task_port_t mach_task_self(void) { return 1; }
#endif

kern_return_t IOServiceOpen(io_service_t, task_port_t, uint32_t type, io_connect_t *connection) {
    fake::page.clock_zero = 5000;
    *connection = 7;
    return type == GpuOpenType ? KERN_SUCCESS : kIOReturnBadArgument;
}

kern_return_t IOServiceClose(io_connect_t) { return KERN_SUCCESS; }

kern_return_t IOConnectCallMethod(io_connect_t connection, uint32_t selector, const uint64_t *, uint32_t scalars, const void *in, size_t inBytes,
                                  uint64_t *, uint32_t *, void *out, size_t *) {
    assert(connection == 7 && !scalars && selector < GpuMethodCount);
    return fake::call(selector, static_cast<const char *>(in), inBytes, out);
}

#ifndef __APPLE__
uint64_t mach_absolute_time(void) {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 24000000ull + now.tv_nsec * 3ull / 125;
}

kern_return_t mach_timebase_info(mach_timebase_info_t info) {
    *info = {.numer = 125, .denom = 3};
    return KERN_SUCCESS;
}

#endif
}
