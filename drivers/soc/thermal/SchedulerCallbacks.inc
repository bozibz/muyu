// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: onepluspad-2pro-macos commit 9cf8c02 (drivers/soc/thermal/SchedulerCallbacks.inc)
//
// XNU sched_perfcontrol csw / QUANTUM_EXPIRY callbacks and SM8635 3-domain EPSS fast-switch bridge.
// The thread-load snapshots advance only on real context switches.
governor::Tracker tracker;
governor::FrameRoleTracker frameRoleTracker;
governor::ClusterPlacementStats clusterPlacementStats;

// Shared by scheduler callbacks, input boost, and the MuyuThermal control loop.
struct SchedState {
    static constexpr unsigned kMaxDomains = 3;
    unsigned domainCount = kMaxDomains;
    governor::Domain domains[kMaxDomains]{};
    governor::EpssChannel ep[kMaxDomains]{};
    int8_t coreDomain[governor::Tracker::kCores]{};
    uint64_t domainMask[kMaxDomains]{};
    uint32_t maxKhz[kMaxDomains]{};
    uint32_t curKhz[kMaxDomains]{};
    governor::SchedutilDomain sched[kMaxDomains]{};
    IOSimpleLock *fcLock[kMaxDomains]{};
    uint64_t levelChanges[kMaxDomains]{};
    uint64_t cswUpdates[kMaxDomains]{};
    uint64_t cswSeen[kMaxDomains]{};
    uint64_t commitFail[kMaxDomains]{};
    uint64_t commitSkip[kMaxDomains]{};
    uint64_t cswCpuIdBad = 0;
    uint64_t inputBoostDurationAbs = 0;
    uint64_t inputBoosts = 0;
    uint32_t callbackState = 0;  // bit 0 admits callbacks, the upper bits count users
    uint32_t fastSwitchReady = 0;
    uint32_t boostsAllowed = 1;  // 0 when thermal band >= 1, low-power/low-battery, or parked/dark
} schedState;

// Admission and counting share one atomic operation so unregister cannot see zero
// between an entrant observing the open gate and acquiring its reference.
constexpr uint32_t kOpen = 1, kUser = 2;
struct CallbackScope {
    const bool admitted = (__atomic_fetch_add(&schedState.callbackState, kUser, __ATOMIC_ACQUIRE) & kOpen) != 0;
    ~CallbackScope() { __atomic_fetch_sub(&schedState.callbackState, kUser, __ATOMIC_RELEASE); }
    bool accepts(uint64_t timestamp) const {
        // XNU samples the event before it loads the function pointer. A saved
        // pointer invoked after restart still carries the previous run's time.
        return admitted && timestamp > tracker.base;
    }
};

// Serialises a domain's EPSS perf_state writers (Linux sugov_update_shared's update_lock):
// the scheduler callbacks on its cores, input boost, and the thermal control loop.
// Allocated once and never freed.
struct FcGuard {
    IOSimpleLock *lock;
    IOInterruptState state;
    explicit FcGuard(IOSimpleLock *l) : lock(l), state(IOSimpleLockLockDisableInterrupt(l)) {}
    ~FcGuard() { IOSimpleLockUnlockEnableInterrupt(lock, state); }
    FcGuard(const FcGuard &) = delete;
    FcGuard &operator=(const FcGuard &) = delete;
};

// The scheduler keeps 64 bytes per thread for the controller (osfmk/arm/thread.h perfcontrol_state).
static_assert(sizeof(governor::ThreadLoad) <= 64, "perfcontrol state");

inline governor::ThreadLoad *threadLoad(struct perfcontrol_thread_data *thread) {
    if (!thread || thread->perfctl_class == PERFCONTROL_CLASS_IDLE || !thread->perfctl_state)
        return nullptr;
    auto *slot = static_cast<governor::ThreadLoad *>(thread->perfctl_state);
    if (thread->perfctl_class == PERFCONTROL_CLASS_UTILITY ||
        thread->perfctl_class == PERFCONTROL_CLASS_BACKGROUND) {
        slot->flags |= governor::kThreadFlagBackground;
    } else {
        slot->flags &= ~governor::kThreadFlagBackground;
    }
    return slot;
}

inline bool interactiveFloorEligible(const struct perfcontrol_thread_data *thread) {
    return thread &&
           thread->perfctl_class != PERFCONTROL_CLASS_IDLE &&
           thread->perfctl_class != PERFCONTROL_CLASS_BACKGROUND &&
           thread->perfctl_class != PERFCONTROL_CLASS_UTILITY;
}

inline bool schedGovernorActive() {
    return __atomic_load_n(&gCpuGovernor, __ATOMIC_RELAXED) == 1;
}

inline bool deadlineDvfsActive() {
    return __atomic_load_n(&gCpuDeadlineDvfs, __ATOMIC_RELAXED) == 1;
}

inline bool edgeFrameRoleActive() {
    return __atomic_load_n(&gEdgeFrameRole, __ATOMIC_RELAXED) == 1;
}

inline bool edgeThreePsetActive() {
    return __atomic_load_n(&gEdgeThreePset, __ATOMIC_RELAXED) == 1;
}

inline bool bgQosEcorePinActive() {
    return __atomic_load_n(&gBgQosEcorePin, __ATOMIC_RELAXED) == 1;
}

inline bool isBgOrUtilClass(const struct perfcontrol_thread_data *thread) {
    return thread &&
           (thread->perfctl_class == PERFCONTROL_CLASS_IDLE ||
            thread->perfctl_class == PERFCONTROL_CLASS_BACKGROUND ||
            thread->perfctl_class == PERFCONTROL_CLASS_UTILITY);
}

void updateFrequency(perfcontrol_event event, uint32_t cpu, uint64_t timestamp,
                     governor::ThreadLoad *off, governor::ThreadLoad *on, bool floorEligible,
                     uint64_t onWait = 0) {
    const int8_t d = cpu < governor::Tracker::kCores ? schedState.coreDomain[cpu] : -1;
    const bool validDomain = d >= 0 && unsigned(d) < schedState.domainCount;
    const bool quantum = event == QUANTUM_EXPIRY;
    if (!validDomain) {
        __atomic_fetch_add(&schedState.cswCpuIdBad, 1u, __ATOMIC_RELAXED);
    } else if (!quantum) {
        __atomic_fetch_add(&schedState.cswSeen[d], 1u, __ATOMIC_RELAXED);
    }
    const uint32_t curKhz = validDomain ? __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED) : 0;
    const uint32_t maxKhz = validDomain ? schedState.maxKhz[d] : 0;
    // A quantum continues the same run. liveKhz() projects it from the last real switch.
    if (!quantum) tracker.contextSwitch(cpu, timestamp, off, on, curKhz, maxKhz, floorEligible, onWait);
    if (!validDomain || !__atomic_load_n(&schedState.domains[d].count, __ATOMIC_ACQUIRE) ||
        !schedState.fcLock[d] ||
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        !schedGovernorActive()) return;
    auto &ds = schedState.sched[d];
    const uint64_t now = mach_absolute_time();
    if (!ds.shouldUpdate(now, true)) return;
    const unsigned activeCores = !quantum ? tracker.domainActiveCount(schedState.domainMask[d]) : 1u;
    const bool domainIdle = !quantum && on == nullptr && activeCores == 0u;
    const uint32_t capIdx = __atomic_load_n(&ds.maxLevel, __ATOMIC_ACQUIRE);
    const uint32_t thermalCapKhz =
        capIdx < schedState.domains[d].count ? schedState.domains[d].levels[capIdx].khz : maxKhz;
    const uint32_t roleFloor = edgeFrameRoleActive()
        ? frameRoleTracker.activeFloorKhz(unsigned(d), timestamp, maxKhz, thermalCapKhz)
        : 0u;
    const uint32_t reqKhz = domainIdle
        ? 0u
        : tracker.domainDemandKhz(schedState.domainMask[d], timestamp, curKhz, maxKhz, thermalCapKhz, unsigned(d),
                                  deadlineDvfsActive(), roleFloor);
    unsigned target = reqKhz ? governor::slowestAtLeast(schedState.domains[d], reqKhz) : 0u;
    const uint32_t curTarget = __atomic_load_n(&ds.nextLevel, __ATOMIC_ACQUIRE);
    target = ds.clampLevel(target);
    const bool rising = target > curTarget;
    if (target == curTarget) {
        ds.clearLowHold();
        return;
    }
    if (rising || domainIdle) {
        ds.clearLowHold();
    } else {
        if (quantum) return;
        if (!ds.allowDrop(now)) return;
    }
    if (!ds.shouldUpdate(now, rising || domainIdle, rising)) return;
    auto commit = [&] {
        if (!(__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) ||
            !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
            !schedGovernorActive() ||
            !schedState.ep[d].ready()) return;
        if (domainIdle && tracker.domainActiveCount(schedState.domainMask[d]) != 0u) return;
        const auto request = quantum ? governor::FastRequest::RiseOnly
                           : (domainIdle ? governor::FastRequest::IdleDrop : governor::FastRequest::Demand);
        governor::CommitResult res = governor::CommitResult::Skipped;
        const int appliedTarget = ds.commitEpss(schedState.ep[d], schedState.domains[d], target,
                                                mach_absolute_time, request, &res);
        if (appliedTarget >= 0) {
            __atomic_store_n(&schedState.curKhz[d], schedState.domains[d].levels[appliedTarget].khz, __ATOMIC_RELEASE);
            __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
            if (!quantum) __atomic_fetch_add(&schedState.cswUpdates[d], 1u, __ATOMIC_RELAXED);
        } else if (res == governor::CommitResult::Failed) {
            __atomic_fetch_add(&schedState.commitFail[d], 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&schedState.commitSkip[d], 1u, __ATOMIC_RELAXED);
        }
    };
    if (quantum) {
        // XNU thread_quantum_expire runs at splsched. Never wait on another domain writer here.
        if (!IOSimpleLockTryLock(schedState.fcLock[d])) return;
        commit();
        IOSimpleLockUnlock(schedState.fcLock[d]);
    } else {
        FcGuard guard(schedState.fcLock[d]);
        commit();
    }
}

void contextSwitch(perfcontrol_event event, uint32_t cpu, uint64_t timestamp, uint32_t,
                   struct perfcontrol_thread_data *offcore, struct perfcontrol_thread_data *oncore,
                   struct perfcontrol_cpu_counters *, uint64_t *) {
    CallbackScope scope;
    if (!scope.accepts(timestamp)) return;
    // DIAGNOSTIC-ONLY (audit): XNU sched_perfcontrol `csw` returns void and exposes
    // no thread-migration / pset-override / CPU-affinity hook. Furthermore,
    // `in.loadPermille` is not populated here (stays 0). The return value of
    // selectCluster() is intentionally recorded in clusterPlacementStats for
    // telemetry only; it does NOT steer thread placement or CPU frequency.
    if (oncore && (edgeThreePsetActive() || bgQosEcorePinActive())) {
        governor::ClusterPlacementInput in{};
        const governor::ThreadLoad *tl = threadLoad(oncore);
        in.demandUtil = tl ? tl->util : 0u;
        in.bgOrUtilQos = isBgOrUtilClass(oncore);
        in.role = in.bgOrUtilQos ? governor::FrameRole::Background : governor::FrameRole::None;
        in.edgeThreePset = edgeThreePsetActive();
        in.pinBgToEcore = bgQosEcorePinActive();
        for (unsigned i = 0; i < schedState.domainCount && i < 3u; ++i) {
            const uint32_t capIdx = __atomic_load_n(&schedState.sched[i].maxLevel, __ATOMIC_ACQUIRE);
            const uint32_t dc = __atomic_load_n(&schedState.domains[i].count, __ATOMIC_ACQUIRE);
            in.maxKhz[i] = schedState.maxKhz[i];
            in.deliverableKhz[i] = (dc && capIdx < dc) ? schedState.domains[i].levels[capIdx].khz : in.maxKhz[i];
        }
        clusterPlacementStats.record(governor::selectCluster(in));
    }
    updateFrequency(event, cpu, timestamp, threadLoad(offcore), threadLoad(oncore),
                    interactiveFloorEligible(oncore),
                    oncore ? oncore->scheduling_latency_at_same_basepri : 0);
}

void stateUpdate(perfcontrol_event event, uint32_t cpu, uint64_t timestamp, uint32_t,
                 struct perfcontrol_thread_data *thread, uint64_t *) {
    CallbackScope scope;
    if (!scope.accepts(timestamp)) return;
    if (event == QUANTUM_EXPIRY && threadLoad(thread))
        updateFrequency(event, cpu, timestamp, nullptr, nullptr, false);
}

// XNU invokes work_interval_notify with no locks held whenever userspace notifies a work interval
// (CoreAnimation / WindowServer / coreaudiod). Telemetry counters are always recorded while gov=1;
// frequency-floor actuation is strictly gated by machdep.muyu_cpu_deadline_dvfs (default 0 / OFF).
void workIntervalNotify(perfcontrol_state_t, perfcontrol_work_interval_t wi) {
    CallbackScope scope;
    if (!wi) return;
    const uint64_t now = mach_absolute_time();
    if (!scope.accepts(now)) return;
    const unsigned cpu = unsigned(cpu_number());
    const int8_t d = cpu < governor::Tracker::kCores ? schedState.coreDomain[cpu] : -1;
    if (d < 0 || unsigned(d) >= schedState.domainCount) return;
    const unsigned domIdx = unsigned(d);
    const uint32_t curKhz = __atomic_load_n(&schedState.curKhz[domIdx], __ATOMIC_RELAXED);
    const uint32_t maxKhz = schedState.maxKhz[domIdx];
    tracker.recordWorkInterval(domIdx, now, wi->create_flags, wi->start, wi->finish, wi->deadline,
                               wi->next_start, curKhz, maxKhz);
    const bool parked = __atomic_load_n(&gParked, __ATOMIC_ACQUIRE) != 0u;
    const governor::FrameRole wiRole = governor::classifyFrameRole(wi->create_flags, wi->qos_class, false);
    const uint64_t wiLeaseAbs = tracker.halfLife; // ~32 ms (~2 frames @ 60 Hz / ~4 @ 120 Hz)
    frameRoleTracker.noteRole(domIdx, wiRole, now, wiLeaseAbs, !parked && edgeFrameRoleActive() && wi->finish == 0ull);
    if (edgeFrameRoleActive() && wi->finish != 0ull && wi->next_start == 0ull)
        frameRoleTracker.revokeRole(domIdx, wiRole);
    const bool dlOn = deadlineDvfsActive();
    const bool roleOn = edgeFrameRoleActive();
    if (parked || (!dlOn && !roleOn) || !schedGovernorActive() ||
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&schedState.domains[domIdx].count, __ATOMIC_ACQUIRE) ||
        !schedState.fcLock[domIdx]) return;
    auto &ds = schedState.sched[domIdx];
    const uint32_t capIdx = __atomic_load_n(&ds.maxLevel, __ATOMIC_ACQUIRE);
    const uint32_t thermalCapKhz =
        capIdx < schedState.domains[domIdx].count ? schedState.domains[domIdx].levels[capIdx].khz : maxKhz;
    const uint32_t dlFloor = dlOn ? tracker.deadlineFloorKhz(domIdx, now, curKhz, maxKhz, thermalCapKhz) : 0u;
    const uint32_t roleFloor = roleOn ? frameRoleTracker.activeFloorKhz(domIdx, now, maxKhz, thermalCapKhz) : 0u;
    const uint32_t floorReq = dlFloor > roleFloor ? dlFloor : roleFloor;
    if (!floorReq) return;
    const unsigned target = ds.clampLevel(governor::slowestAtLeast(schedState.domains[domIdx], floorReq));
    if (target <= __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)) return;
    if (!ds.shouldUpdate(now, true)) return;
    if (dlFloor && dlFloor >= roleFloor)
        __atomic_fetch_add(&tracker.deadline[domIdx].floorHits, 1ull, __ATOMIC_RELAXED);
    FcGuard guard(schedState.fcLock[domIdx]);
    if (!(__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) ||
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gParked, __ATOMIC_ACQUIRE) != 0u ||
        !schedGovernorActive() ||
        (!deadlineDvfsActive() && !edgeFrameRoleActive()) ||
        !schedState.ep[domIdx].ready()) return;
    governor::CommitResult res = governor::CommitResult::Skipped;
    const int appliedTarget = ds.commitEpss(schedState.ep[domIdx], schedState.domains[domIdx], target,
                                            mach_absolute_time, governor::FastRequest::RiseOnly, &res);
    if (appliedTarget >= 0) {
        __atomic_store_n(&schedState.curKhz[domIdx], schedState.domains[domIdx].levels[appliedTarget].khz,
                         __ATOMIC_RELEASE);
        __atomic_fetch_add(&schedState.levelChanges[domIdx], 1u, __ATOMIC_RELAXED);
    } else if (res == governor::CommitResult::Failed) {
        __atomic_fetch_add(&schedState.commitFail[domIdx], 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&schedState.commitSkip[domIdx], 1u, __ATOMIC_RELAXED);
    }
}

void boostInputNow() {
    CallbackScope scope;
    if (!scope.admitted ||
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&schedState.boostsAllowed, __ATOMIC_ACQUIRE) ||
        !schedGovernorActive()) return;
    const uint64_t duration = __atomic_load_n(&schedState.inputBoostDurationAbs, __ATOMIC_RELAXED);
    if (!duration) return;
    const uint64_t now = mach_absolute_time();
    tracker.boostInput(now, duration);
    __atomic_fetch_add(&schedState.inputBoosts, 1u, __ATOMIC_RELAXED);
    for (unsigned d = 0; d < schedState.domainCount && d < SchedState::kMaxDomains; ++d) {
        const auto &dom = schedState.domains[d];
        if (!__atomic_load_n(&dom.count, __ATOMIC_ACQUIRE) || !schedState.ep[d].ready() || !schedState.fcLock[d]) continue;
        auto &ds = schedState.sched[d];
        const unsigned target = ds.clampLevel(governor::slowestAtLeast(dom, tracker.inputBoostTarget(d)));
        if (target <= __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)) continue;
        if (!ds.shouldUpdate(now, true)) continue;
        FcGuard guard(schedState.fcLock[d]);
        if (!(__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) ||
            !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&gParked, __ATOMIC_ACQUIRE) != 0u ||
            !schedGovernorActive() ||
            !schedState.ep[d].ready()) continue;
        governor::CommitResult res = governor::CommitResult::Skipped;
        const int appliedTarget = ds.commitEpss(schedState.ep[d], dom, target,
                                                mach_absolute_time, governor::FastRequest::RiseOnly, &res);
        if (appliedTarget >= 0) {
            __atomic_store_n(&schedState.curKhz[d], dom.levels[appliedTarget].khz, __ATOMIC_RELEASE);
            __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
        } else if (res == governor::CommitResult::Failed) {
            __atomic_fetch_add(&schedState.commitFail[d], 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&schedState.commitSkip[d], 1u, __ATOMIC_RELAXED);
        }
    }
}

struct sched_perfcontrol_callbacks callbacks;

void registerPerfcontrol() {
    callbacks = {};
    callbacks.version = SCHED_PERFCONTROL_CALLBACKS_VERSION_5;
    callbacks.work_interval_notify = workIntervalNotify;
    callbacks.csw = contextSwitch;
    callbacks.state_update = stateUpdate;
    __atomic_fetch_or(&schedState.callbackState, kOpen, __ATOMIC_RELEASE);
    sched_perfcontrol_register_callbacks(&callbacks, sizeof(governor::ThreadLoad));
}

void unregisterPerfcontrol() {
    __atomic_fetch_and(&schedState.callbackState, ~kOpen, __ATOMIC_ACQ_REL);
    sched_perfcontrol_register_callbacks(nullptr, 0);
    // XNU dispatches at splsched. Cross the IRQ-masked pointer load and return
    // on CPUs accepting IPIs. A secondary can schedule before its first IPI
    // (kern/startup.c, processor_start_thread), so also drain admitted users.
#ifdef MUYU_PERFCONTROL_HOST_TEST
    cpu_broadcast_xcall_simple(FALSE, [](void *) {}, nullptr);
#else
    uint32_t sync = 0;
    cpu_broadcast_xcall(&sync, FALSE, [](void *arg) {
        auto *s = static_cast<uint32_t *>(arg);
        if (__atomic_sub_fetch(s, 1u, __ATOMIC_RELAXED) == 0)
            thread_wakeup(reinterpret_cast<event_t>(s));
    }, &sync);
#endif
    while (__atomic_load_n(&schedState.callbackState, __ATOMIC_ACQUIRE) != 0)
        IOSleep(1);
}
