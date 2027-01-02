/* SPDX-License-Identifier: MIT */
#ifndef MUYU_GPU_GOVERNOR_H
#define MUYU_GPU_GOVERNOR_H
#include <stdint.h>

/* The lowest GPU clock that keeps up, in kHz. Two things ask for one:
 *   the work: a window of time in which the GPU was busy for a share of it needs the clock that makes the share BusyTarget;
 *   the display: a frame worked on from since to done needs the clock that makes it for the first refresh any clock makes. A load whose
 *     frames take 9 ms shows at 60 Hz with the GPU 60 % busy, so the first rule alone leaves it there.
 * A video's frames come at every other refresh and leave the GPU idle for longer than one: no clock shows more of them, so each may take a
 * whole refresh, whenever it began.
 * Neither depends on the clock it was measured at: raising the clock does not raise what is asked for. What was asked in the last Windows
 * windows holds. Times are ns. */
class MuyuGpuGovernor {
public:
    enum : uint32_t {
        BusyTarget=750,                                /* permille: above it fewer seconds of a 120 Hz load reach 115 fps */
        BusySlow=450,                                  /* of the slow frames': below half, where the same work fits in one refresh */
        BusyFull=900,                                  /* the window says nothing about how much more there is */
        FrameMargin=1100,
        Windows=6,                                     /* outlasts the pause that counts as idle: what a load asked for is there when it resumes */
        LateFrames=8,                                  /* in a row, for all the clock did */
        SlowFrames=8,                                  /* in a row, two refreshes apart or more */
        ResumeKhz=900000,                              /* L8 (900 MHz, unlocks SM8635 ACV perfmode=8 / 16.50 GB/s/ch) */
    };
    static constexpr uint64_t GiveUpNs=1000000000;

    /* A window closed. */
    void window(uint64_t now,uint32_t khz,uint32_t busy_permille,bool touch_active=false)
    {
        resuming_=false;
        const uint32_t frame=__atomic_exchange_n(&frame_,0u,__ATOMIC_ACQ_REL);
        if(__atomic_load_n(&late_,__ATOMIC_ACQUIRE)>=LateFrames) {
            deaf_until_=now+GiveUpNs;
            __atomic_store_n(&late_,0u,__ATOMIC_RELEASE);
            for(Ask &ask:asks_)ask.frame=0;
        }
        __atomic_store_n(&deaf_,now<deaf_until_,__ATOMIC_RELEASE);
        const bool slow=!touch_active && busy_permille<500 && __atomic_load_n(&slow_,__ATOMIC_ACQUIRE)>=SlowFrames;
        __atomic_store_n(&unhurried_,slow,__ATOMIC_RELEASE);
        const uint32_t target=slow?BusySlow:BusyTarget;
        asks_[next_++%Windows]={busy_permille>=BusyFull?khz*2:uint32_t(uint64_t(khz)*busy_permille/target),frame};
    }
    /* A frame the display wanted by due, or else a period later. From one thread, any. Returns true if an upscale was requested. */
    bool frame(uint32_t khz,uint32_t top_khz,uint64_t since,uint64_t done,uint64_t due,uint64_t period)
    {
        if(done<=since || !period || !top_khz)return false;
        const bool apart=since>=last_ && since-last_>=period*3/2;
        last_=since;
        const uint32_t slow=apart?__atomic_load_n(&slow_,__ATOMIC_ACQUIRE)+1:0;
        __atomic_store_n(&slow_,slow<SlowFrames?slow:uint32_t(SlowFrames),__ATOMIC_RELEASE);
        if(slow>=SlowFrames && __atomic_load_n(&unhurried_,__ATOMIC_ACQUIRE) && due<since+period)due=since+period;
        const uint64_t cycles=uint64_t(khz)*(done-since),soonest=since+cycles/top_khz+1;
        uint64_t by=__atomic_load_n(&deaf_,__ATOMIC_ACQUIRE)?due+period:due;
        if(by<soonest)by+=(soonest-by+period-1)/period*period;
        const uint32_t late=__atomic_load_n(&late_,__ATOMIC_ACQUIRE);
        /* Only count late frames when the GPU ran at top_khz and actually spent >= period (never CPU-late submits). */
        const bool cpuLate=(done-since)<period;
        const bool atCeiling=khz>=top_khz;
        __atomic_store_n(&late_,(done<=due || cpuLate || !atCeiling)?0:late+1,__ATOMIC_RELEASE);
        if(by<=since)return false;
        /* CPU-late / light frames (< half a refresh of GPU work with < half a refresh left before due):
         * do not divide by a tiny CPU-leftover budget and spike GPU to 1100 MHz (thermal death spiral). */
        uint64_t budget=by-since;
        if(budget<period/2 && (done-since)<period/2)budget=period/2;
        uint64_t ask=cycles/budget*FrameMargin/1000;
        if(ask>top_khz)ask=top_khz;
        if(ask>__atomic_load_n(&frame_,__ATOMIC_ACQUIRE)) {
            __atomic_store_n(&frame_,uint32_t(ask),__ATOMIC_RELEASE);
            return ask>khz;
        }
        return false;
    }
    /* The GPU went idle: the next work starts at twice what the last asked for, until a window has measured it (Linux msm_devfreq_active).
     * An animation opens with its heaviest frame, so never below ResumeKhz. */
    void pause() {resuming_=true;}
    bool resuming() const {return resuming_;}
    bool deaf() const {return __atomic_load_n(&deaf_,__ATOMIC_ACQUIRE);}
    bool unhurried() const {return __atomic_load_n(&unhurried_,__ATOMIC_ACQUIRE);}
    uint32_t khz() const
    {
        uint32_t most=__atomic_load_n(&frame_,__ATOMIC_ACQUIRE);
        for(const Ask &ask:asks_)most=ask.work>most?ask.work:most,most=ask.frame>most?ask.frame:most;
        return !resuming_?most:most*2>ResumeKhz?most*2:ResumeKhz;
    }

private:
    struct Ask {uint32_t work,frame;} asks_[Windows]={};
    uint32_t next_=0;
    bool resuming_=false;
    uint32_t frame_=0;                                 /* the most a frame asked for since the last window */
    uint32_t late_=0;                                  /* frames in a row that a higher clock was to bring in time and that were late */
    uint64_t last_=0;                                  /* when the last frame began */
    uint32_t slow_=0;                                  /* frames in a row far apart, up to SlowFrames */
    bool unhurried_=false;                             /* they are, and the GPU idles for more than a refresh between them */
    bool deaf_=false;                                  /* it did not: they get a refresh more for now */
    uint64_t deaf_until_=0;
};

/* HFI GX_BW_PERF_VOTE bandwidth-word quantization (pattern: erhai A830Dcvs::abQuantize, 4 DDR channels). */
enum : uint32_t {
    kMuyuGpuDdrChannels = 4u,
    kMuyuGpuHfiBwNoAb = 0xFFFF0000u,
    kMuyuGpuBusyNoAb = 0xFFFFFFFFu,
    kMuyuGpuHfiGetValue = 12u,
    kMuyuGpuHfiValueGmuAbVote = 122u,
};

inline uint32_t muyuGpuAbQuantize(uint32_t abKbps,uint32_t topKbps)
{
    if(!topKbps)return kMuyuGpuHfiBwNoAb;
    const uint64_t maximum=uint64_t(topKbps)*kMuyuGpuDdrChannels;
    uint64_t vote=uint64_t(abKbps)*65536ull/maximum;
    if(vote>0xFFFEull)vote=0xFFFEull;
    if(abKbps && !vote)vote=1ull;
    return (uint32_t(vote)<<16)|(1u<<8);
}

inline uint32_t muyuGpuHfiBwWord(unsigned bwIndex,bool abSupported,uint32_t busyPermille,
                                 const uint32_t *bwTable,unsigned bwCount)
{
    const uint32_t bus=uint32_t(bwIndex);
    if(!abSupported || !bwTable || bwCount<2u)return bus;
    if(busyPermille==kMuyuGpuBusyNoAb)return kMuyuGpuHfiBwNoAb|bus;
    if(busyPermille>1000u)busyPermille=1000u;
    const uint32_t ddr=bwIndex<bwCount?bwTable[bwIndex]:0u;
    const uint32_t top=bwTable[bwCount-1u];
    if(!top)return bus;
    const uint32_t abKbps=uint32_t(uint64_t(ddr)*kMuyuGpuDdrChannels*busyPermille/1000ull);
    return muyuGpuAbQuantize(abKbps,top)|bus;
}

static constexpr uint8_t kMuyuGpuActiveFloorAuto = 0xFFu;
static constexpr uint32_t kMuyuGpuDefaultActiveHoldMs = 120u;

/* Resolve active-burst GPU floor OPP level (0 = disabled, 1..topLevel = active floor):
 *   - Explicit boot-arg `muyu-gpu-active-floor`: 0 = off, 1 = top (L11 = 1100 MHz), 2..11 = min(val, top).
 *   - When omitted: Performance profile (`muyu-thermal-performance=1`) -> top; Balanced/Battery -> 0. */
inline unsigned muyuGpuResolveActiveFloorLevel(bool perfProfile, bool hasBootArg,
                                               uint32_t bootArgVal, unsigned topLevel)
{
    const unsigned top = (topLevel >= 1u && topLevel <= 11u) ? topLevel : 11u;
    if (hasBootArg) {
        if (bootArgVal == 0u) return 0u;
        if (bootArgVal == 1u) return top;
        return bootArgVal <= top ? bootArgVal : top;
    }
    return perfProfile ? top : 0u;
}

/* Pure SM8635 Adreno 735 (11-OPP / 7-BW) frame-aware DCVS controller wrapping MuyuGpuGovernor.
 * Zero IOKit dependencies so ASan/UBSan host tests exercise the exact kernel governor + OPP/ceiling/slumber logic. */
struct MuyuGpuTurnipDcvsConfig {
    uint8_t floorLevel=1;                              /* 1..11 (255 MHz) */
    uint8_t topLevel=11;                               /* 1..11 (1100 MHz) */
    uint32_t windowMs=16;                              /* XO-busy measurement window */
    uint32_t idleMs=64;                                /* without a submission and nothing in flight: pause & drop to floor */
    uint32_t slumberMs=4000;                           /* idle duration before slumber request (0 disables) */
    bool touchBoostEnabled=true;                       /* lightweight touch->GPU mid-OPP boost; opt-out: muyu-gpu-touch-boost=0 */
    uint32_t touchBoostKhz=736000;                     /* L6 (736 MHz) mid-OPP touch floor (NOT L11 thermal-baking) */
    uint32_t touchHoldMs=250;                          /* 250 ms smooth momentum-scroll deceleration hold (matches erhai/s8e) */
    uint8_t activeFloorLevel=kMuyuGpuActiveFloorAuto;  /* 0=off, 1..11=active burst floor, Auto=runtime default */
    uint32_t activeHoldMs=0;                           /* 0=runtime/default (120 ms), >0=explicit hold ms */
    bool deadlineBoostEnabled=true;                    /* proactive 2.5 ms pre-deadline rescue; rollback: muyu-gpu-deadline-boost=0 */
    uint32_t deadlineLeadUs=2500;                      /* trigger proportional OPP boost this many us before display deadline */
    uint32_t deadlineBoostHoldMs=32;                   /* hold deadline boost OPP for 32 ms (~4 frames at 120 Hz) */
    uint32_t hostBusBusyPermille=400;                  /* host BusDCVS boost threshold: >= 40% sustained GPU busy */
    uint32_t hostBusLevelKhz=950000;                   /* host BusDCVS boost threshold: OPP >= L9 (950 MHz, above ResumeKhz L8) */
    uint32_t hostBusReleaseIdleMs=80;                  /* hot tail before releasing host BusDCVS vote (matches s8e ddrBoostTick) */
};

struct MuyuGpuTurnipDcvsDecision {
    uint8_t wantLevel=1;
    bool voteChanged=false;
    bool idle=false;
    bool wantSlumber=false;
    bool inputWake=false;
    bool windowClosed=false;
    uint32_t busyPermille=0;
    uint32_t governorKhz=0;
    bool activeFloorHeld=false;
    bool deadlineBoostActive=false;
    bool deadlineBoostTriggered=false;
    uint64_t nextDeadlineTriggerNs=0;
    bool hostBusBoost=false;
    bool hostBusChanged=false;
    bool touchBoostActive=false;
};

class MuyuGpuTurnipDcvs {
public:
    static constexpr unsigned kLevels=11u;
    static constexpr unsigned kBwLevels=7u;
    static constexpr unsigned kCeilingSlots=4u;
    static constexpr unsigned kDeadlineInboxSize=8u;
    static constexpr unsigned kDeadlinePendingMax=4u;
    static constexpr uint64_t kDeadlineBoostLeadNs=2500000ull;   /* 2.5 ms pre-deadline rescue window */
    static constexpr uint64_t kDeadlineBoostHoldNs=32000000ull;  /* 32 ms (~4 frames at 120 Hz) hold */
    static constexpr uint64_t kDeadlineMinGraceNs=1000000ull;    /* 1 ms grace for freshly-registered non-missed light frames */
    static constexpr uint8_t kDeadlineBoostStepLevels=2u;        /* +2 OPP levels on pre-deadline hit */
    static constexpr uint8_t kDeadlineBoostPreCapLevel=9u;       /* L9 (950 MHz) pre-deadline cap; L11 only on miss or heavy busy */
    static constexpr uint32_t kDeadlineBoostHeavyBusyPermille=650u; /* >= 65% GPU busy allows escalation to maxLevel */
    static constexpr uint64_t kHostBusBoostAvgKbps=50000000ull;  /* 50 GB/s host DDR/LLCC vote */
    static constexpr uint64_t kHostBusBoostPeakKbps=66000000ull; /* 66 GB/s SM8635 LPDDR5X peak */
    static constexpr uint32_t kDefaultIdleSleepMs=250u;          /* idle service sleep window (matches erhai/s8e idleWindowMs=250) */
    static constexpr uint64_t kDefaultIdleSleepNs=250000000ull;
    static constexpr uint32_t kHotCpuActiveFloorBusyPermille=450u; /* >=45% busy (or queueDepth >= 2) when cpuStage >= 1 */
    static constexpr uint32_t kOppKhz[kLevels+1]={
        0u, 255000u, 353000u, 500000u, 633000u, 684000u, 736000u, 835000u, 900000u, 950000u, 1000000u, 1100000u
    };
    /* Matches ShengGmuVotesSource.h sheng_gpu_bandwidths[] (per-channel kB/s; 4 channels = 66.0 GB/s peak). */
    static constexpr uint32_t kBwKbps[kBwLevels]={
        0u, 2136718u, 6074218u, 6671875u, 12449218u, 14398437u, 16500000u
    };

    /* Process-wide runtime default active-burst floor configured by GpuPowerProbe boot-arg parsing.
     * Defaults to 0 (off) so Balanced/Battery and standalone host tests keep exact legacy behavior. */
    static void setRuntimeActiveFloor(uint8_t level,uint32_t holdMs=kMuyuGpuDefaultActiveHoldMs)
    {
        const uint32_t clampedLvl=level<=kLevels?uint32_t(level):uint32_t(kLevels);
        const uint32_t clampedHold=(holdMs>=16u && holdMs<=1000u)?holdMs:kMuyuGpuDefaultActiveHoldMs;
        __atomic_store_n(&gRuntimeActiveFloor_,clampedLvl,__ATOMIC_RELEASE);
        __atomic_store_n(&gRuntimeActiveHoldMs_,clampedHold,__ATOMIC_RELEASE);
    }
    static uint8_t runtimeActiveFloor()
    {
        return uint8_t(__atomic_load_n(&gRuntimeActiveFloor_,__ATOMIC_ACQUIRE));
    }
    static uint32_t runtimeActiveHoldMs()
    {
        return __atomic_load_n(&gRuntimeActiveHoldMs_,__ATOMIC_ACQUIRE);
    }

    void init(const MuyuGpuTurnipDcvsConfig &cfg,uint8_t initialLevel,uint64_t nowNs,bool preserveCeilings=false)
    {
        config_=cfg;
        if(config_.floorLevel<1)config_.floorLevel=1;
        if(config_.topLevel>kLevels)config_.topLevel=kLevels;
        if(config_.floorLevel>config_.topLevel)config_.floorLevel=config_.topLevel;
        if(!config_.windowMs)config_.windowMs=16;
        uint8_t af=(cfg.activeFloorLevel==kMuyuGpuActiveFloorAuto)
            ? runtimeActiveFloor()
            : cfg.activeFloorLevel;
        if(af>config_.topLevel)af=config_.topLevel;
        activeFloorLevel_=af;
        const uint32_t ah=cfg.activeHoldMs?cfg.activeHoldMs:runtimeActiveHoldMs();
        activeHoldMs_=(ah>=16u && ah<=1000u)?ah:kMuyuGpuDefaultActiveHoldMs;
        activeHoldUntilNs_=0;
        activeFloorFromHeavy_=false;
        curLevel_=initialLevel>=1 && initialLevel<=kLevels?initialLevel:config_.floorLevel;
        __atomic_store_n(&publishedLevel_,curLevel_,__ATOMIC_RELEASE);
        __atomic_store_n(&levelSinceNs_,nowNs,__ATOMIC_RELEASE);
        governor_=MuyuGpuGovernor{};
        if(!preserveCeilings) {
            for(unsigned i=0;i<kCeilingSlots;++i)__atomic_store_n(&ceilings_[i],0u,__ATOMIC_RELEASE);
            __atomic_store_n(&cpuThermalStage_,0u,__ATOMIC_RELEASE);
        }
        lastSubmitNs_=nowNs;
        idleSinceNs_=nowNs;
        lastWindowNs_=nowNs;
        touchUntilNs_=0;
        frameDoneNs_=0;
        khzNs_=0;
        windowSpanNs_=0;
        windowBusyNs_=0;
        lastBusyPermille_=0;
        haveWindowBusy_=false;
        windowCount_=0;
        refusedLevel_=0;
        refusedWindow_=0;
        refusedCount_=0;
        __atomic_store_n(&submits_,0u,__ATOMIC_RELEASE);
        seenSubmits_=0;
        windowStartSubmits_=0;
        __atomic_store_n(&inputs_,0u,__ATOMIC_RELEASE);
        seenInputs_=0;
        __atomic_store_n(&frameHits_,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&idle_,false,__ATOMIC_RELEASE);
        __atomic_store_n(&touchBoostEnabled_,cfg.touchBoostEnabled?1u:0u,__ATOMIC_RELEASE);
        __atomic_store_n(&deadlineBoostEnabled_,cfg.deadlineBoostEnabled?1u:0u,__ATOMIC_RELEASE);
        deadlineBoostUntil_=0;
        deadlineBoostLevel_=0;
        deadlineBoostActive_=false;
        nextDeadlineTriggerNs_=0;
        __atomic_store_n(&deadlineBoosts_,0u,__ATOMIC_RELEASE);
        for(unsigned i=0;i<kDeadlineInboxSize;++i) {
            deadlineInbox_[i].fence=0u;
            deadlineInbox_[i].triggerNs=0ull;
            deadlineInbox_[i].deadlineNs=0ull;
            __atomic_store_n(&deadlineInbox_[i].state,0u,__ATOMIC_RELEASE);
        }
        for(unsigned i=0;i<kDeadlinePendingMax;++i)deadlines_[i]={};
        hostBusActive_=false;
        hostBusLastHotNs_=0;
    }

    static uint32_t khzOf(uint8_t level) {return level>=1 && level<=kLevels?kOppKhz[level]:0u;}

    uint8_t levelAtLeast(uint32_t khz) const
    {
        for(uint8_t l=1;l<=kLevels;++l)if(kOppKhz[l]>=khz)return l;
        return uint8_t(kLevels);
    }

    uint8_t effectiveCeiling() const
    {
        uint8_t cap=config_.topLevel;
        for(unsigned i=0;i<kCeilingSlots;++i) {
            const uint32_t c=__atomic_load_n(&ceilings_[i],__ATOMIC_ACQUIRE);
            if(c>=1u && c<cap)cap=uint8_t(c);
        }
        return cap<1u?1u:cap;
    }

    /* Lock-free hooks (callable from any thread). */
    void noteSubmit(uint64_t nowNs)
    {
        __atomic_store_n(&lastSubmitNs_,nowNs,__ATOMIC_RELEASE);
        __atomic_fetch_add(&submits_,1u,__ATOMIC_SEQ_CST);
    }

    void noteInput()
    {
        if(!touchBoostEnabled())return;
        __atomic_fetch_add(&inputs_,1u,__ATOMIC_RELEASE);
    }

    void setTouchBoostEnabled(bool enabled)
    {
        __atomic_store_n(&touchBoostEnabled_,enabled?1u:0u,__ATOMIC_RELEASE);
    }
    bool touchBoostEnabled() const
    {
        return __atomic_load_n(&touchBoostEnabled_,__ATOMIC_ACQUIRE)!=0u;
    }

    /* Lock-free proactive display fence deadline registration.
     * Requires a non-zero fence; schedules an OPP rescue at `deadlineNs - deadlineLeadUs` (2.5 ms)
     * if `fence` has not retired yet. Returns true when enqueued so caller wakes service thread. */
    bool noteDeadline(uint32_t fence,uint64_t deadlineNs,uint64_t nowNs=0ull)
    {
        if(!fence || !deadlineNs || !deadlineBoostEnabled())return false;
        const uint64_t leadNs=config_.deadlineLeadUs
            ? uint64_t(config_.deadlineLeadUs)*1000ull
            : kDeadlineBoostLeadNs;
        uint64_t triggerNs=(deadlineNs>leadNs)?(deadlineNs-leadNs):0ull;
        if(nowNs && deadlineNs>nowNs) {
            /* Give freshly-registered, not-yet-missed frames a brief 1 ms grace so sub-ms light UI
             * frames submitted near VSync retire cleanly without triggering false pre-deadline boosts. */
            const uint64_t minTrigger=nowNs+kDeadlineMinGraceNs;
            const uint64_t clampedMin=(minTrigger<deadlineNs)?minTrigger:deadlineNs;
            if(triggerNs<clampedMin)triggerNs=clampedMin;
        }
        for(unsigned i=0;i<kDeadlineInboxSize;++i) {
            uint32_t expected=0u;
            if(__atomic_compare_exchange_n(&deadlineInbox_[i].state,&expected,1u,false,
                                           __ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {
                deadlineInbox_[i].fence=fence;
                deadlineInbox_[i].triggerNs=triggerNs;
                deadlineInbox_[i].deadlineNs=deadlineNs;
                __atomic_store_n(&deadlineInbox_[i].state,2u,__ATOMIC_RELEASE);
                return true;
            }
        }
        return false;
    }

    void setDeadlineBoostEnabled(bool enabled)
    {
        __atomic_store_n(&deadlineBoostEnabled_,enabled?1u:0u,__ATOMIC_RELEASE);
    }
    bool deadlineBoostEnabled() const
    {
        return __atomic_load_n(&deadlineBoostEnabled_,__ATOMIC_ACQUIRE)!=0u;
    }
    uint64_t deadlineBoosts() const
    {
        return __atomic_load_n(&deadlineBoosts_,__ATOMIC_ACQUIRE);
    }
    bool hostBusBoostActive() const {return hostBusActive_;}
    void commitHostBusBoost(bool active) {hostBusActive_=active;}
    void resetHostBusBoost() {hostBusActive_=false;hostBusLastHotNs_=0;}

    void setCeilingSlot(unsigned slot,uint8_t maxLevel)
    {
        if(slot<kCeilingSlots)__atomic_store_n(&ceilings_[slot],maxLevel<=kLevels?maxLevel:kLevels,__ATOMIC_RELEASE);
    }

    void setCeilingSlotIfUnset(unsigned slot,uint8_t maxLevel)
    {
        if(slot>=kCeilingSlots)return;
        const uint32_t clamped=maxLevel<=kLevels?uint32_t(maxLevel):uint32_t(kLevels);
        uint32_t expected=0u;
        (void)__atomic_compare_exchange_n(&ceilings_[slot],&expected,clamped,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    }

    uint32_t ceilingSlot(unsigned slot) const
    {
        return slot<kCeilingSlots?__atomic_load_n(&ceilings_[slot],__ATOMIC_ACQUIRE):0u;
    }

    void setCpuThermalStage(uint32_t stage)
    {
        __atomic_store_n(&cpuThermalStage_,stage<=3u?stage:3u,__ATOMIC_RELEASE);
    }

    uint32_t cpuThermalStage() const
    {
        return __atomic_load_n(&cpuThermalStage_,__ATOMIC_ACQUIRE);
    }

    /* Frame feedback from GpuFrame (muyu-gpu-frame): times in ns.
     * Returns true and increments frameHits_ ONLY when the governor genuinely requests an upscale
     * (never on CPU-late light frames or frames already at ceiling). */
    bool noteFrame(uint64_t sinceNs,uint64_t doneNs,uint64_t dueNs,uint64_t periodNs)
    {
        if(sinceNs<frameDoneNs_)sinceNs=frameDoneNs_;
        if(doneNs>frameDoneNs_)frameDoneNs_=doneNs;
        if(sinceNs<__atomic_load_n(&levelSinceNs_,__ATOMIC_ACQUIRE))return false;
        const uint32_t ran=khzOf(__atomic_load_n(&publishedLevel_,__ATOMIC_ACQUIRE));
        const uint32_t top=khzOf(effectiveCeiling());
        if(!ran || !top)return false;
        const bool upscale=governor_.frame(ran,top,sinceNs,doneNs,dueNs,periodNs);
        if(upscale) {
            __atomic_fetch_add(&frameHits_,1u,__ATOMIC_RELAXED);
            return true;
        }
        return false;
    }

    uint64_t frameHits() const {return __atomic_load_n(&frameHits_,__ATOMIC_ACQUIRE);}
    uint64_t windowCount() const {return windowCount_;}
    uint32_t refusedCount() const {return refusedCount_;}
    bool isIdle() const {return __atomic_load_n(&idle_,__ATOMIC_ACQUIRE);}
    uint8_t level() const {return curLevel_;}
    uint8_t publishedLevel() const {return __atomic_load_n(&publishedLevel_,__ATOMIC_ACQUIRE);}
    uint8_t activeFloorLevel() const {return activeFloorLevel_;}
    uint32_t activeHoldMs() const {return activeHoldMs_;}
    const MuyuGpuGovernor &governor() const {return governor_;}
    uint64_t lastWindowNs() const {return lastWindowNs_;}
    uint64_t windowNs() const {return uint64_t(config_.windowMs)*1000000ull;}

    /* Remaining time until the active XO measurement window closes (lastWindowNs_ + winNs).
     * Prevents mid-window wakes from re-sleeping a full +16 ms and delaying window closure. */
    uint64_t nextWindowSleepNs(uint64_t nowNs) const
    {
        const uint64_t win=windowNs();
        if(!lastWindowNs_)return win;
        const uint64_t deadline=lastWindowNs_+win;
        if(deadline<=nowNs)return 500000ull; /* overdue: brief 0.5 ms floor to avoid busy-spin */
        const uint64_t rem=deadline-nowNs;
        return rem>win?win:rem;
    }

    /* Remaining time until the next service wakeup: earliest of active XO window close,
     * pending proactive deadline trigger, or active deadline boost expiry. */
    uint64_t nextServiceSleepNs(uint64_t nowNs,uint64_t fallbackSleepNs) const
    {
        uint64_t sleepNs=fallbackSleepNs;
        if(!isIdle()) {
            const uint64_t winRem=nextWindowSleepNs(nowNs);
            if(winRem<sleepNs)sleepNs=winRem;
        }
        const uint64_t trig=__atomic_load_n(&nextDeadlineTriggerNs_,__ATOMIC_ACQUIRE);
        if(trig) {
            const uint64_t rem=(trig>nowNs)?(trig-nowNs):250000ull;
            if(rem<sleepNs)sleepNs=rem;
        }
        const uint64_t touchUntil=__atomic_load_n(&touchUntilNs_,__ATOMIC_ACQUIRE);
        if(touchBoostEnabled() && touchUntil>nowNs) {
            const uint64_t rem=touchUntil-nowNs;
            if(rem<sleepNs)sleepNs=rem;
        }
        if(deadlineBoostActive_ && deadlineBoostUntil_>nowNs) {
            const uint64_t rem=deadlineBoostUntil_-nowNs;
            if(rem<sleepNs)sleepNs=rem;
        }
        return sleepNs<250000ull?250000ull:sleepNs;
    }

    void resetWindow(uint64_t nowNs)
    {
        windowSpanNs_=0;
        windowBusyNs_=0;
        khzNs_=0;
        windowStartSubmits_=seenSubmits_;
        lastWindowNs_=nowNs;
    }

    void commitVote(uint8_t level,uint64_t nowNs,bool ok)
    {
        if(level<1 || level>kLevels)return;
        if(!ok) {
            /* Suppress retrying the same refused OPP until the next measurement window closes. */
            refusedLevel_=level;
            refusedWindow_=windowCount_;
            ++refusedCount_;
            return;
        }
        refusedLevel_=0;
        if(level!=curLevel_) {
            curLevel_=level;
            __atomic_store_n(&publishedLevel_,level,__ATOMIC_RELEASE);
            __atomic_store_n(&levelSinceNs_,nowNs,__ATOMIC_RELEASE);
        }
    }

    MuyuGpuTurnipDcvsDecision step(uint64_t nowNs,uint64_t dtNs,uint64_t busyNs,bool inFlight,uint32_t queueDepth=0u,uint32_t retiredFence=0u)
    {
        MuyuGpuTurnipDcvsDecision out{};
        const bool touchEn=touchBoostEnabled() && config_.touchBoostKhz!=0u && config_.touchHoldMs!=0u;
        const uint32_t curInputs=__atomic_load_n(&inputs_,__ATOMIC_ACQUIRE);
        if(curInputs!=seenInputs_) {
            seenInputs_=curInputs;
            if(touchEn) {
                __atomic_store_n(&touchUntilNs_,nowNs+uint64_t(config_.touchHoldMs)*1000000ull,__ATOMIC_RELEASE);
                out.inputWake=true;
            }
        }
        if(!touchEn)__atomic_store_n(&touchUntilNs_,0ull,__ATOMIC_RELEASE);
        const uint64_t touchUntilNow=__atomic_load_n(&touchUntilNs_,__ATOMIC_ACQUIRE);
        const bool touchActive=touchEn && (nowNs<touchUntilNow);

        const uint32_t curSubmits=__atomic_load_n(&submits_,__ATOMIC_ACQUIRE);
        const bool newSubmit=(curSubmits!=seenSubmits_);
        seenSubmits_=curSubmits;
        const uint64_t clampedBusy=(busyNs>dtNs)?dtNs:busyNs;
        /* Ignore sub-0.5% XO counter noise (GMU background tick baseline); overflow-proof. */
        const bool activeBusy=(dtNs>0ull) && (clampedBusy>0ull) && (clampedBusy>=dtNs/200ull);
        const bool activeWork=newSubmit || inFlight || activeBusy;
        const bool cpuHot=(__atomic_load_n(&cpuThermalStage_,__ATOMIC_ACQUIRE)>=1u);
        const bool queueHeavy=(queueDepth>=2u);
        const bool immediateActiveFloor=(!cpuHot && activeWork) || queueHeavy;
        if((newSubmit || (activeFloorLevel_>0u && immediateActiveFloor)) && __atomic_load_n(&idle_,__ATOMIC_ACQUIRE)) {
            /* New work after an idle pause: discard idle time so the first window measures only active work,
             * while governor_.khz() delivers max(2*last, ResumeKhz) until the first active window closes. */
            windowSpanNs_=0;
            windowBusyNs_=0;
            khzNs_=0;
            lastBusyPermille_=0;
            haveWindowBusy_=false;
            windowStartSubmits_=curSubmits;
            lastWindowNs_=nowNs;
            __atomic_store_n(&idle_,false,__ATOMIC_RELEASE);
        }
        if(activeFloorLevel_>0u) {
            if(cpuHot && !activeFloorFromHeavy_ && !queueHeavy) {
                activeHoldUntilNs_=0u;
            }
            if(immediateActiveFloor) {
                const uint64_t holdEnd=nowNs+uint64_t(activeHoldMs_)*1000000ull;
                if(holdEnd>activeHoldUntilNs_)activeHoldUntilNs_=holdEnd;
                if(queueHeavy)activeFloorFromHeavy_=true;
            }
        } else {
            activeFloorFromHeavy_=false;
        }

        if(dtNs) {
            windowSpanNs_+=dtNs;
            windowBusyNs_+=clampedBusy;
            khzNs_+=uint64_t(khzOf(curLevel_))*dtNs;
        }

        const uint64_t winNs=uint64_t(config_.windowMs)*1000000ull;
        if(windowSpanNs_>=winNs) {
            const uint32_t permille=uint32_t(windowBusyNs_*1000ull/windowSpanNs_);
            const uint32_t avgKhz=uint32_t(khzNs_/windowSpanNs_);
            const bool windowHeavy=(permille>=kHotCpuActiveFloorBusyPermille);
            out.windowClosed=true;
            out.busyPermille=permille;
            ++windowCount_;
            windowSpanNs_=0;
            windowBusyNs_=0;
            khzNs_=0;
            lastWindowNs_=nowNs;

            if(activeFloorLevel_>0u) {
                if(windowHeavy) {
                    const uint64_t holdEnd=nowNs+uint64_t(activeHoldMs_)*1000000ull;
                    if(holdEnd>activeHoldUntilNs_)activeHoldUntilNs_=holdEnd;
                    activeFloorFromHeavy_=true;
                    if(__atomic_load_n(&idle_,__ATOMIC_ACQUIRE))
                        __atomic_store_n(&idle_,false,__ATOMIC_RELEASE);
                } else if(!cpuHot && !queueHeavy) {
                    activeFloorFromHeavy_=false;
                }
            }
            if(nowNs>=activeHoldUntilNs_)activeFloorFromHeavy_=false;

            const uint64_t submitted=__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE);
            const uint64_t idleThresholdNs=uint64_t(config_.idleMs)*1000000ull;
            const uint32_t windowSubmits=curSubmits-windowStartSubmits_;
            windowStartSubmits_=curSubmits;
            const bool holdExpired=(activeFloorLevel_==0u) || (nowNs>=activeHoldUntilNs_);
            if(!__atomic_load_n(&idle_,__ATOMIC_ACQUIRE)) {
                if(!inFlight && !newSubmit && !activeBusy && holdExpired &&
                   nowNs>submitted && nowNs-submitted>=idleThresholdNs) {
                    governor_.pause();
                    idleSinceNs_=nowNs;
                    lastBusyPermille_=0;
                    haveWindowBusy_=false;
                    __atomic_store_n(&idle_,true,__ATOMIC_SEQ_CST);
                } else {
                    lastBusyPermille_=permille;
                    haveWindowBusy_=true;
                    // Compensate for CPU waitUntilCompleted turnaround gaps inside rapid synchronous
                    // compute/blit loops while keeping thermal/power ceilings and idle drop intact.
                    const bool syncBurst=(windowSubmits>=4u && permille>=500u) ||
                                         (windowSubmits>=2u && permille>=700u);
                    const uint32_t effPermille=(syncBurst && permille<MuyuGpuGovernor::BusyFull)
                        ? uint32_t(MuyuGpuGovernor::BusyFull) : permille;
                    governor_.window(nowNs,avgKhz?avgKhz:khzOf(curLevel_),effPermille,touchActive);
                }
            }
        }
        if(nowNs>=activeHoldUntilNs_)activeFloorFromHeavy_=false;

        /* Proactive pre-deadline OPP rescue: drain lock-free deadline inbox and step up OPP
         * proportionally only if the target fence is still unretired within <= 2.5 ms of deadline_ns
         * (escalating to maxLevel only on actual deadline miss or busyPermille >= 650). */
        const uint32_t curBusy=out.windowClosed?out.busyPermille:(haveWindowBusy_?lastBusyPermille_:0u);
        uint64_t nextTrigger=0ull;
        const bool dlTriggered=checkDeadlineBoost(nowNs,inFlight,retiredFence,curBusy,&nextTrigger);
        out.deadlineBoostTriggered=dlTriggered;
        out.nextDeadlineTriggerNs=nextTrigger;
        __atomic_store_n(&nextDeadlineTriggerNs_,nextTrigger,__ATOMIC_RELEASE);
        if(dlTriggered && __atomic_load_n(&idle_,__ATOMIC_ACQUIRE))
            __atomic_store_n(&idle_,false,__ATOMIC_RELEASE);

        const bool nowIdle=__atomic_load_n(&idle_,__ATOMIC_ACQUIRE);
        if(!out.windowClosed) {
            /* Never pass AB=0 on a non-window active boost/wake (noteInput/noteSubmit/noteFrame);
             * preserve the last active window busy permille or mark kMuyuGpuBusyNoAb (IB-only). */
            out.busyPermille=nowIdle?0u:((haveWindowBusy_ && lastBusyPermille_>0u)?lastBusyPermille_:uint32_t(kMuyuGpuBusyNoAb));
        }
        out.idle=nowIdle;
        out.governorKhz=governor_.khz();

        const uint8_t ceilLvl=effectiveCeiling();
        const uint8_t floorLvl=config_.floorLevel<=ceilLvl?config_.floorLevel:ceilLvl;
        uint8_t want=nowIdle?floorLvl:levelAtLeast(out.governorKhz);
        if(want<floorLvl)want=floorLvl;
        const bool activeFloorHeld=(activeFloorLevel_>0u) && !nowIdle && (nowNs<activeHoldUntilNs_);
        out.activeFloorHeld=activeFloorHeld;
        if(activeFloorHeld && activeFloorLevel_>want)want=activeFloorLevel_;
        out.touchBoostActive=touchActive;
        if(touchActive) {
            const uint8_t touchLvl=levelAtLeast(config_.touchBoostKhz);
            if(touchLvl>want)want=touchLvl;
        }
        const bool dlActive=deadlineBoostEnabled() && deadlineBoostActive_ && nowNs<deadlineBoostUntil_;
        out.deadlineBoostActive=dlActive;
        if(dlActive && deadlineBoostLevel_>want)want=deadlineBoostLevel_;
        if(want>ceilLvl)want=ceilLvl;
        if(want<1u)want=1u;

        out.wantLevel=want;
        const bool suppressed=(want==refusedLevel_ && windowCount_==refusedWindow_);
        out.voteChanged=(want!=curLevel_) && !suppressed;
        if(config_.slumberMs && nowIdle && !inFlight && !touchActive &&
           nowNs>=activeHoldUntilNs_ && !dlActive &&
           nowNs>=idleSinceNs_ && (nowNs-idleSinceNs_)>=uint64_t(config_.slumberMs)*1000000ull) {
            out.wantSlumber=true;
        }

        /* Host BusDCVS boost (muyu-bus-vote): require !governor_.resuming() so transient
         * ResumeKhz (L8 900 MHz) idle->active wakes never trigger 66 GB/s host DDR + High rails;
         * engage only on sustained load (busy >= 40% OR want >= L9 950 MHz OR active pre-deadline
         * rescue), hold 80 ms quiet release tail (matching s8e ddrBoostTick), and drop on slumber. */
        const uint32_t effBusy=out.windowClosed?out.busyPermille:(haveWindowBusy_?lastBusyPermille_:0u);
        const bool busHot=!nowIdle && !governor_.resuming() &&
                          ((effBusy>=config_.hostBusBusyPermille) ||
                           (khzOf(want)>=config_.hostBusLevelKhz) ||
                           dlActive);
        bool wantHostBus=hostBusActive_;
        if(out.wantSlumber) {
            wantHostBus=false;
        } else if(busHot) {
            hostBusLastHotNs_=nowNs;
            wantHostBus=true;
        } else if(hostBusActive_) {
            const uint64_t relNs=uint64_t(config_.hostBusReleaseIdleMs)*1000000ull;
            const uint64_t submitted=__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE);
            const bool hotTailExpired=(nowNs>=hostBusLastHotNs_) && ((nowNs-hostBusLastHotNs_)>=relNs);
            const bool submitTailExpired=!submitted || (nowNs>=submitted && (nowNs-submitted)>=relNs);
            if(hotTailExpired && submitTailExpired)wantHostBus=false;
        }
        out.hostBusBoost=wantHostBus;
        out.hostBusChanged=(wantHostBus!=hostBusActive_);
        return out;
    }

private:
    static bool fencePassed(uint32_t retired,uint32_t fence)
    {
        return fence!=0u && int32_t(retired-fence)>=0;
    }

    bool checkDeadlineBoost(uint64_t nowNs,bool inFlight,uint32_t retiredFence,uint32_t busyPermille,uint64_t *nextTriggerOut)
    {
        *nextTriggerOut=0ull;
        if(deadlineBoostActive_ && nowNs>=deadlineBoostUntil_) {
            deadlineBoostActive_=false;
            deadlineBoostLevel_=0u;
            deadlineBoostUntil_=0ull;
        }
        if(!deadlineBoostEnabled()) {
            for(unsigned i=0;i<kDeadlineInboxSize;++i) {
                if(__atomic_load_n(&deadlineInbox_[i].state,__ATOMIC_ACQUIRE)==2u)
                    __atomic_store_n(&deadlineInbox_[i].state,0u,__ATOMIC_RELEASE);
            }
            for(unsigned j=0;j<kDeadlinePendingMax;++j)deadlines_[j]={};
            deadlineBoostActive_=false;
            deadlineBoostLevel_=0u;
            deadlineBoostUntil_=0ull;
            return false;
        }
        for(unsigned i=0;i<kDeadlineInboxSize;++i) {
            if(__atomic_load_n(&deadlineInbox_[i].state,__ATOMIC_ACQUIRE)!=2u)continue;
            const uint32_t fence=deadlineInbox_[i].fence;
            const uint64_t triggerNs=deadlineInbox_[i].triggerNs;
            const uint64_t deadlineNs=deadlineInbox_[i].deadlineNs;
            __atomic_store_n(&deadlineInbox_[i].state,0u,__ATOMIC_RELEASE);
            if(!fence || fencePassed(retiredFence,fence))continue;
            int match=-1,freeSlot=-1,latestSlot=-1;
            for(unsigned j=0;j<kDeadlinePendingMax;++j) {
                if(deadlines_[j].active && (!deadlines_[j].fence || fencePassed(retiredFence,deadlines_[j].fence)))
                    deadlines_[j].active=false;
                if(deadlines_[j].active) {
                    if(deadlines_[j].fence==fence) {match=int(j);break;}
                    if(latestSlot<0 || deadlines_[j].triggerNs>deadlines_[latestSlot].triggerNs)latestSlot=int(j);
                } else if(freeSlot<0) {
                    freeSlot=int(j);
                }
            }
            if(match>=0) {
                if(triggerNs<deadlines_[match].triggerNs)deadlines_[match].triggerNs=triggerNs;
                if(deadlineNs<deadlines_[match].deadlineNs)deadlines_[match].deadlineNs=deadlineNs;
            } else if(freeSlot>=0) {
                deadlines_[freeSlot]={fence,triggerNs,deadlineNs,true};
            } else if(latestSlot>=0 && triggerNs<deadlines_[latestSlot].triggerNs) {
                deadlines_[latestSlot]={fence,triggerNs,deadlineNs,true};
            }
        }
        bool triggered=false;
        bool missed=false;
        uint64_t earliest=0ull;
        for(unsigned j=0;j<kDeadlinePendingMax;++j) {
            if(!deadlines_[j].active)continue;
            if(!deadlines_[j].fence || fencePassed(retiredFence,deadlines_[j].fence)) {
                deadlines_[j].active=false;
                continue;
            }
            if(nowNs>=deadlines_[j].triggerNs) {
                const bool entryMissed=nowNs>=deadlines_[j].deadlineNs;
                deadlines_[j].active=false;
                if(inFlight) {
                    triggered=true;
                    if(entryMissed)missed=true;
                }
            } else if(!earliest || deadlines_[j].triggerNs<earliest) {
                earliest=deadlines_[j].triggerNs;
            }
        }
        if(triggered) {
            const uint8_t ceilLvl=effectiveCeiling();
            const bool escalateToMax=missed || (busyPermille>=kDeadlineBoostHeavyBusyPermille);
            uint8_t boost=ceilLvl;
            const uint8_t touchFloor=config_.touchBoostKhz?levelAtLeast(config_.touchBoostKhz):config_.floorLevel;
            const uint8_t preCap=(kDeadlineBoostPreCapLevel>touchFloor?kDeadlineBoostPreCapLevel:touchFloor);
            if(!escalateToMax) {
                /* Proportional +2 OPP step-up from unboosted demand (floor touchBoostKhz, capped at
                 * L9=950 MHz so light pre-deadline hits never jump or self-ratchet to L11 1100 MHz). */
                const uint8_t govLvl=levelAtLeast(governor_.khz());
                const uint8_t unboosted=(govLvl>config_.floorLevel)?govLvl:config_.floorLevel;
                const uint8_t baseLvl=deadlineBoostActive_?unboosted:(curLevel_>unboosted?curLevel_:unboosted);
                boost=uint8_t(baseLvl+kDeadlineBoostStepLevels);
                if(boost<touchFloor)boost=touchFloor;
                if(boost>preCap)boost=preCap;
            }
            if(boost>ceilLvl)boost=ceilLvl;
            if(boost<1u)boost=1u;
            const uint64_t holdNs=config_.deadlineBoostHoldMs
                ? uint64_t(config_.deadlineBoostHoldMs)*1000000ull
                : kDeadlineBoostHoldNs;
            if(!deadlineBoostActive_ || boost>=deadlineBoostLevel_) {
                deadlineBoostLevel_=boost;
                deadlineBoostUntil_=nowNs+holdNs;
            } else if(deadlineBoostLevel_<=preCap) {
                deadlineBoostUntil_=nowNs+holdNs;
            }
            deadlineBoostActive_=true;
            __atomic_fetch_add(&deadlineBoosts_,1ull,__ATOMIC_RELAXED);
        }
        *nextTriggerOut=earliest;
        return triggered;
    }

    struct DeadlineInboxSlot {uint32_t state;uint32_t fence;uint64_t triggerNs;uint64_t deadlineNs;};
    struct DeadlineEntry {uint32_t fence;uint64_t triggerNs;uint64_t deadlineNs;bool active;};

    MuyuGpuTurnipDcvsConfig config_{};
    MuyuGpuGovernor governor_{};
    uint8_t curLevel_=1;
    uint8_t publishedLevel_=1;
    uint8_t activeFloorLevel_=0;
    uint32_t activeHoldMs_=kMuyuGpuDefaultActiveHoldMs;
    uint64_t activeHoldUntilNs_=0;
    bool activeFloorFromHeavy_=false;
    uint32_t cpuThermalStage_=0u;
    static inline uint32_t gRuntimeActiveFloor_=0u;
    static inline uint32_t gRuntimeActiveHoldMs_=kMuyuGpuDefaultActiveHoldMs;
    uint32_t ceilings_[kCeilingSlots]={};
    uint64_t levelSinceNs_=0;
    uint64_t lastSubmitNs_=0;
    uint64_t idleSinceNs_=0;
    uint64_t lastWindowNs_=0;
    uint64_t touchUntilNs_=0;
    uint64_t frameDoneNs_=0;
    uint64_t khzNs_=0;
    uint64_t windowSpanNs_=0;
    uint64_t windowBusyNs_=0;
    uint32_t lastBusyPermille_=0;
    bool haveWindowBusy_=false;
    uint64_t windowCount_=0;
    uint8_t refusedLevel_=0;
    uint64_t refusedWindow_=0;
    uint32_t refusedCount_=0;
    uint32_t submits_=0,seenSubmits_=0,windowStartSubmits_=0;
    uint32_t inputs_=0,seenInputs_=0;
    uint32_t touchBoostEnabled_=1u;
    uint64_t frameHits_=0;
    bool idle_=false;
    DeadlineInboxSlot deadlineInbox_[kDeadlineInboxSize]={};
    DeadlineEntry deadlines_[kDeadlinePendingMax]={};
    uint32_t deadlineBoostEnabled_=1u;
    uint64_t deadlineBoostUntil_=0;
    uint8_t deadlineBoostLevel_=0;
    bool deadlineBoostActive_=false;
    uint64_t nextDeadlineTriggerNs_=0;
    uint64_t deadlineBoosts_=0;
    bool hostBusActive_=false;
    uint64_t hostBusLastHotNs_=0;
};

/* Maps machdep.muyu_gpu_max_mhz (0 = uncapped, >0 = max MHz ceiling) to SM8635 Adreno 735 OPP level 0..11.
 * Returns the highest level whose frequency is <= mhz (clamped to L1 = 255 MHz for 1..254 MHz). */
inline unsigned muyuGpuMaxMhzToLevel(uint32_t mhz)
{
    if(!mhz)return 0u;
    const uint32_t khz=mhz>4000u?4000000u:(mhz*1000u);
    unsigned best=1u;
    for(unsigned l=1u;l<=MuyuGpuTurnipDcvs::kLevels;++l) {
        if(MuyuGpuTurnipDcvs::kOppKhz[l]<=khz)best=l;
    }
    return best;
}

/* Sensible Low Power Mode GPU ceiling on SM8635 Adreno 735 (L3 = 500 MHz, 6.67 GB/s/ch, vs L7 = 835 MHz).
 * Combines with optional boot-arg sheng-gpu-power-cap by taking the stricter non-zero cap on slot 1. */
static constexpr unsigned kMuyuGpuLpmDefaultCapLevel=3u;

inline unsigned muyuGpuLpmPowerModeCap(bool lpmActive,unsigned lpmCapLevel,unsigned bootPowerCapLevel)
{
    unsigned cap=(bootPowerCapLevel<=MuyuGpuTurnipDcvs::kLevels)?bootPowerCapLevel:MuyuGpuTurnipDcvs::kLevels;
    if(lpmActive) {
        const unsigned lpm=(lpmCapLevel>=1u && lpmCapLevel<=MuyuGpuTurnipDcvs::kLevels)
            ? lpmCapLevel : kMuyuGpuLpmDefaultCapLevel;
        if(!cap || lpm<cap)cap=lpm;
    }
    return cap;
}

#endif
