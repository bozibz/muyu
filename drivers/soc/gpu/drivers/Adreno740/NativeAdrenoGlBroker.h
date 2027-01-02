/* SPDX-License-Identifier: MIT */
/* OpenGL-over-Metal (AppleMetalOpenGLRenderer) IOAccelSurface & IOSurfaceSendRight drawable broker.
 * Ported from UniXNU/Adreno740 PR #36 (cecd849, MIT) with portable table state for host ASan/UBSan tests.
 *
 * Protocol:
 * - IOAccelCreateSurface opens the accelerator with type 0 or 0x20 ((flags >> 9) & 0x20) and issues
 *   IOAccelSurface selectors (2, 6, 7, 8, 9, 10, 16, 17).
 * - NativeAdrenoMetalV2 NMV2GLDrawable opens type 0 in the same process and atomically registers both
 *   backing IOSurfaceSendRight Mach ports via broker selector 21 (returning a monotonic non-zero
 *   generation token required by selector 22) so IOAccelSurfaceControl(0x14, bufIdx) exports a fresh
 *   verified +1 send right via IOUserClient::copyPortNameForObjectInTask. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum : uint32_t {
    NativeAdrenoGlSurfaceOpenType0 = 0u,
    NativeAdrenoGlSurfaceOpenType2 = 0x20u,
    NativeAdrenoGlSelGetState = 2u,
    NativeAdrenoGlSelSetShapeBacking = 6u,
    NativeAdrenoGlSelSetIdMode = 7u,
    NativeAdrenoGlSelSetScale = 8u,
    NativeAdrenoGlSelSetShape = 9u,
    NativeAdrenoGlSelFlush = 10u,
    NativeAdrenoGlSelControl = 16u,
    NativeAdrenoGlSelSetShapeBackingLen = 17u,
    NativeAdrenoGlSelBrokerQuery = 20u,
    NativeAdrenoGlSelBrokerRegPorts = 21u,
    NativeAdrenoGlSelBrokerUnreg = 22u,
    NativeAdrenoGlControlGetIOSurfacePort = 0x14u,
};

namespace native_adreno_gl {

static constexpr unsigned kMaxSurfaces = 64u;
static constexpr unsigned kMaxSurfacesPerTask = 16u;

template <typename TaskT, typename ObjT>
struct SurfaceEntry {
    bool inUse;
    TaskT task;
    uint32_t sid;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint64_t drawableMode;
    uint32_t accelRefs;
    bool drawableReg;
    uint64_t regGen;
    const void *brokerClient;
    ObjT *bufObjs[2];
};

/* Caller MUST serialize all methods under an external leaf lock (gGlSurfaceLock) and
 * release any returned ObjT* pointers ONLY AFTER dropping that lock. */
template <typename TaskT, typename ObjT>
struct SurfaceTable {
    uint64_t nextGen = 1u;
    SurfaceEntry<TaskT, ObjT> entries[kMaxSurfaces]{};

    void reset() {
        nextGen = 1u;
        memset(entries, 0, sizeof(entries));
    }

    SurfaceEntry<TaskT, ObjT> *find(TaskT task, uint32_t sid, bool create) {
        SurfaceEntry<TaskT, ObjT> *freeSlot = nullptr;
        unsigned taskCount = 0u;
        for (unsigned i = 0u; i < kMaxSurfaces; ++i) {
            auto &e = entries[i];
            if (e.inUse) {
                if (e.task == task) {
                    if (e.sid == sid) return &e;
                    ++taskCount;
                }
            } else if (!freeSlot) {
                freeSlot = &e;
            }
        }
        if (create && freeSlot && taskCount < kMaxSurfacesPerTask) {
            memset(freeSlot, 0, sizeof(*freeSlot));
            freeSlot->inUse = true;
            freeSlot->task = task;
            freeSlot->sid = sid;
            return freeSlot;
        }
        return nullptr;
    }

    /* Returns: 0 = success, 1 = bad arg, 2 = not found (existing sid vanished), 3 = no resources. */
    int setIdMode(TaskT task, uint32_t sid, uint32_t flags, uint32_t &surfaceSid) {
        if (!sid) return 1;
        if (surfaceSid == sid) {
            auto *cur = find(task, sid, false);
            if (!cur) return 2;
            cur->flags = flags;
            return 0;
        }
        /* Find or allocate the new slot BEFORE releasing any prior sid so a full table never drops the old binding. */
        auto *e = find(task, sid, true);
        if (!e) return 3;
        if (surfaceSid) {
            auto *prev = find(task, surfaceSid, false);
            if (prev) {
                if (prev->accelRefs > 0u) --prev->accelRefs;
                if (prev->accelRefs == 0u && !prev->drawableReg) memset(prev, 0, sizeof(*prev));
            }
        }
        ++e->accelRefs;
        surfaceSid = sid;
        e->flags = flags;
        return 0;
    }

    bool setBounds(TaskT task, uint32_t surfaceSid, int16_t w, int16_t h) {
        if (!surfaceSid) return false;
        if (w > 0 && h > 0) {
            auto *e = find(task, surfaceSid, false);
            if (e) {
                e->width = uint32_t(w);
                e->height = uint32_t(h);
            }
        }
        return true;
    }

    bool query(TaskT task, uint32_t sid, uint32_t &width, uint32_t &height, uint64_t &mode) {
        auto *e = sid ? find(task, sid, false) : nullptr;
        if (!e) {
            width = 0u;
            height = 0u;
            mode = 0u;
            return false;
        }
        width = e->width;
        height = e->height;
        mode = e->drawableMode ? e->drawableMode : uint64_t(e->flags);
        return true;
    }

    ObjT *lookupBufObj(TaskT task, uint32_t surfaceSid, uint32_t bufIdx) {
        if (!surfaceSid || bufIdx >= 2u) return nullptr;
        auto *e = find(task, surfaceSid, false);
        if (!e || !e->drawableReg || !e->bufObjs[bufIdx]) return nullptr;
        return e->bufObjs[bufIdx];
    }

    bool registerPorts(TaskT task, const void *brokerClient, uint32_t sid,
                       ObjT *obj0, ObjT *obj1, uint64_t drawableMode,
                       uint64_t &outGen, ObjT *oldObjs[2], bool &glBrokerUsed) {
        oldObjs[0] = nullptr;
        oldObjs[1] = nullptr;
        outGen = 0u;
        if (!sid || !obj0 || !obj1) return false;
        auto *e = find(task, sid, true);
        if (!e) return false;
        oldObjs[0] = e->bufObjs[0];
        oldObjs[1] = e->bufObjs[1];
        e->bufObjs[0] = obj0;
        e->bufObjs[1] = obj1;
        e->drawableReg = true;
        e->brokerClient = brokerClient;
        e->drawableMode = drawableMode;
        outGen = nextGen++;
        if (nextGen == 0u) nextGen = 1u;
        e->regGen = outGen;
        glBrokerUsed = true;
        return true;
    }

    void unregisterPorts(TaskT task, uint32_t sid, uint64_t gen, ObjT *drop[2]) {
        drop[0] = nullptr;
        drop[1] = nullptr;
        if (!sid || !gen) return;
        auto *e = find(task, sid, false);
        if (e && e->drawableReg && e->regGen == gen) {
            drop[0] = e->bufObjs[0];
            drop[1] = e->bufObjs[1];
            e->bufObjs[0] = nullptr;
            e->bufObjs[1] = nullptr;
            e->drawableReg = false;
            e->regGen = 0u;
            e->drawableMode = 0u;
            e->brokerClient = nullptr;
            if (e->accelRefs == 0u) memset(e, 0, sizeof(*e));
        }
    }

    /* Detaches all state owned by one client connection. Collects up to maxDrop ObjT* into toDrop
     * (caller releases after dropping the lock). Returns true if all entries were detached, or false
     * if toDrop filled up and the caller should release the batch and call again. */
    bool detachClient(TaskT task, const void *brokerClient, uint32_t &surfaceSid,
                      bool &glBrokerUsed, ObjT **toDrop, unsigned maxDrop, unsigned &dropCount) {
        dropCount = 0u;
        if (surfaceSid) {
            auto *e = find(task, surfaceSid, false);
            if (e) {
                if (e->accelRefs > 0u) --e->accelRefs;
                if (e->accelRefs == 0u && !e->drawableReg) memset(e, 0, sizeof(*e));
            }
            surfaceSid = 0u;
        }
        if (glBrokerUsed) {
            for (unsigned i = 0u; i < kMaxSurfaces; ++i) {
                auto &e = entries[i];
                if (!e.inUse || e.task != task || e.brokerClient != brokerClient) continue;
                const unsigned needed = (e.bufObjs[0] ? 1u : 0u) + (e.bufObjs[1] ? 1u : 0u);
                if (dropCount + needed > maxDrop) return false;
                for (unsigned b = 0u; b < 2u; ++b) {
                    if (e.bufObjs[b]) toDrop[dropCount++] = e.bufObjs[b];
                    e.bufObjs[b] = nullptr;
                }
                e.drawableReg = false;
                e.regGen = 0u;
                e.drawableMode = 0u;
                e.brokerClient = nullptr;
                if (e.accelRefs == 0u) memset(&e, 0, sizeof(e));
            }
            glBrokerUsed = false;
        }
        return true;
    }
};

} /* namespace native_adreno_gl */
