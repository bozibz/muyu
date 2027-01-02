/* SPDX-License-Identifier: MIT */
#ifndef MUYU_GPU_TURNIP_BRIDGE_H
#define MUYU_GPU_TURNIP_BRIDGE_H
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>
#include "../gpu_abi.h"
#include "../GpuFrame.h"
#include "../core/GpuMemory.h"
#include "../drivers/Adreno740/NativeAdrenoPreempt.h"
#include "MuyuGpuGovernor.h"

class NativeAdrenoRing;
struct NativeAdrenoGpuBuffer;
struct NativeAdrenoGmuContextReport;

/* Pure SM8635 Adreno 735 (chip_id 0x43030b00) GpuInfo builder, tested directly on host. */
struct MuyuGpuTurnipInfoParams {
    bool io_coherent=false;
    bool turnip_coherent=true;
    bool surface_coherent=false;
    uint64_t ram_bytes=0;
    uint32_t mem_cap_mib=0;          /* muyu-gpu-mem-cap-mib override (0 = auto: min(75% RAM, RAM - 2 GiB)) */
    uint32_t ws_reserve_mib=0;       /* muyu-gpu-mem-ws-reserve-mib override (0 = auto: 1024 MiB <=8G, 1536 MiB 12G+) */
};

inline GpuInfo muyuGpuBuildA735Info(const MuyuGpuTurnipInfoParams &p,uint64_t *render_reserve_out=nullptr)
{
    GpuInfo info{};
    info.chip_id=0x43030b00u;                          /* SM8635 cliffs Adreno 735 (FD735) */
    /* GpuInfoRayTracing and GpuInfoSparse stay 0 on A735 until live HW fuse/SMMU PRR verification:
     * 待对照 muyu 实时 FDT/厂商模块核实 */
    info.flags=(p.io_coherent && p.turnip_coherent)?uint32_t(GpuInfoCached):0u;
    info.page=0;                                       /* populated per connection by GpuTurnipSession */
    info.gmem_base=0x0000000001000000ull;              /* 16 MiB (UCHE_GMEM_RANGE_MIN) */
    info.uche_trap_base=0x0001fffffffff000ull;         /* matches gpuHwInit() & TurnipMetal shader::ucheTrapBase */
    info.gmem_bytes=0x00180000u;                       /* 1.5 MiB GMEM */
    info.highest_bank_bit=16u;                         /* HBB=16 (required for UBWC 4.0) */
    info.ubwc_swizzle=6u;                              /* levels 2+3 */
    info.ubwc_version=4u;                              /* UBWC 4.0 */
    info.macrotile_mode=1u;                            /* FDL_MACROTILE_8_CHANNEL */
    info.cores=3u;                                     /* safe A735 SP default (matches MuyuGpu.json gpu-core-count=3): 待对照 muyu 实时 FDT/厂商模块核实 */
    const uint64_t cpu_page=GpuCpuPageBytes()?uint64_t(GpuCpuPageBytes()):uint64_t(GpuPageSize);
    info.max_bo_bytes=uint64_t(GpuMemoryMaxBytes)&~(cpu_page-1ull); /* 0xFFFFC000 on 16K XNU, 0xFFFFF000 on 4K */
    const uint64_t ram=p.ram_bytes?p.ram_bytes:(UINT64_C(8)<<30);
    const uint64_t three_quarters=(ram/4ull)*3ull;     /* 75% of system RAM */
    const uint64_t headroom_cap=(ram>(UINT64_C(2)<<30))?(ram-(UINT64_C(2)<<30)):0ull; /* leave >= 2 GiB for XNU (erhai) */
    uint64_t budget=three_quarters<headroom_cap?three_quarters:headroom_cap;
    if(p.mem_cap_mib!=0u) {
        budget=uint64_t(p.mem_cap_mib)<<20;
        const uint64_t max_safe=(ram>(UINT64_C(1)<<30))?(ram-(UINT64_C(1)<<30)):ram;
        if(budget>max_safe)budget=max_safe;
    }
    budget&=~uint64_t((UINT64_C(1)<<20)-1ull);
    if(budget<(UINT64_C(1)<<30))budget=UINT64_C(1)<<30;
    info.budget_bytes=budget;
    /* Adaptive WindowServer render_reserve: 1024 MiB on <= 8 GiB RAM (avoids starving 8 GB app budget
     * and shrinking softSurfaceCapLocked()), 1536 MiB on 12+ GiB, overridable via muyu-gpu-mem-ws-reserve-mib. */
    uint64_t reserve=p.ws_reserve_mib!=0u
        ?(uint64_t(p.ws_reserve_mib)<<20)
        :((ram>(UINT64_C(8)<<30))?(UINT64_C(1536)<<20):(UINT64_C(1024)<<20));
    if(reserve>budget/2ull)reserve=budget/2ull;
    if(render_reserve_out)*render_reserve_out=reserve;
    return info;
}

/* Pure policy helpers (tested directly on host). */
inline unsigned muyuGpuTurnipDefaultIfpc(bool turnip_enabled)
{
    return turnip_enabled ? 0u : 1u;
}

/* Graduated default 1 (proven 159K+ submits 0 faults & 2/2 llcc-off s2idle cold resumes);
 * preserve kill switch with muyu-gpu-turnip-preempt=0. */
inline bool muyuGpuTurnipDefaultPreempt(bool has_override,unsigned override_val)
{
    return !has_override || override_val!=0u;
}

/* Promoted default 1 after Wave Z54 live verification (OpenGL 2.1/4.1 + OpenCL + Safari/Wallpaper
 * 0 crashes across pre/post-s2idle); preserve kill switch with muyu-gpu-gl=0. */
inline unsigned muyuGpuTurnipDefaultGl(bool turnip_enabled)
{
    (void)turnip_enabled;
    return 1u;
}

/* Safe opt-in default 0: avoids poisoning gColdDevice.hfi on unsupported HFI GET_VALUE(122) probes. */
inline bool muyuGpuTurnipDefaultAbVote(bool has_override,unsigned override_val)
{
    return has_override && override_val==1u;
}

/* Safe opt-in default 0: preserves z82-safe stability while allowing muyu-gpu-host-bus-vote=1 A/B. */
inline bool muyuGpuDefaultHostBusVote(bool has_override,unsigned override_val)
{
    return has_override && override_val!=0u;
}

/* Host BusDCVS vote flags passed to MuyuThermal `muyu-bus-vote`:
 *   bit 0: active vote
 *   bit 1: LLCC bandwidth needed
 *   bit 2: decouple host DRV-2 CX/MX rail boost from GPU bursts (GMU votes GPU's own rails via GPU RSC). */
enum : uintptr_t {
    kMuyuGpuBusFlagActive = 1u,
    kMuyuGpuBusFlagLlcc = 2u,
    kMuyuGpuBusFlagDecoupleHostRails = 4u,
};

inline uintptr_t muyuGpuHostBusVoteFlags(bool active,bool llcc_needed,bool decouple_host_rails=true)
{
    if(!active)return 0u;
    return kMuyuGpuBusFlagActive |
           (llcc_needed?kMuyuGpuBusFlagLlcc:0u) |
           (decouple_host_rails?kMuyuGpuBusFlagDecoupleHostRails:0u);
}

/* Default 1 (enabled): back cacheable (>= 2 MiB) user BOs with 2 MiB physically-contiguous
 * 2 MiB-aligned chunks so ArmSmmu4KPagedMap emits 2 MiB L2 block PTEs; rollback with muyu-gpu-pt-2m=0. */
inline bool muyuGpuDefaultPt2m(bool has_override,unsigned override_val)
{
    return !has_override || override_val!=0u;
}

/* RAM-scaled global huge2m budget cap: 512 MiB on <= 8 GiB, 1024 MiB on 12+ GiB. */
inline uint64_t muyuGpuDefaultHuge2mBudgetBytes(uint64_t ram_bytes)
{
    const uint64_t ram=ram_bytes?ram_bytes:(UINT64_C(8)<<30);
    return (ram>(UINT64_C(8)<<30))?(UINT64_C(1024)<<20):(UINT64_C(512)<<20);
}

inline unsigned muyuGpuTurnipDefaultSurfaceCoherent(bool io_coherent,bool has_override,unsigned override_val)
{
    if(!io_coherent)return 0u;
    return (has_override?override_val:1u)==1u?1u:0u;
}

/* Gate MAIR0 AttrIndx=2 (0xf4 Outer-WB-RWA, Inner-NC, SH=2) for WC BOs & WC IOSurfaces behind
 * muyu-gpu-wc-llcc: strict opt-in default 0 (requires scid9Ok && muyu-gpu-wc-llcc=1).
 * Hardware hazard: CPU maps WC BOs as VM_WIMG_WCOMB (Outer-NC 0x44) while GPU 0xf4 is Outer-WB-RWA
 * into LLCC SCID 9 (wrScid=1, wrCache=1), and GpuMemory::unwire() returns 16 KiB pages to XNU
 * without flushing SCID 9 -> stale PM4 cpi=0x2001 + dirty SCID 9 evictions clobbering recycled
 * 16 KiB userland pages. Keep opt-in until CPU outer-cacheability & unwire() LLCC flush land. */
inline bool muyuGpuTurnipDefaultWcLlcc(bool scid9_ok,bool has_override,unsigned override_val)
{
    if(!scid9_ok)return false;
    return has_override && override_val!=0u;
}

inline bool muyuGpuTurnipShouldAllowCollapse(const MuyuGpuTurnipDcvsDecision &dec,bool in_flight)
{
    return !dec.inputWake && dec.idle && !in_flight && dec.wantSlumber;
}

/* Power-state register-read guards (12d6a760): prevent synchronous external aborts on collapsed CX/GX. */
inline bool muyuGpuTurnipCanReadCb0(bool suspended,bool cx_on)
{
    return !suspended && cx_on;
}
inline bool muyuGpuTurnipCanReadGx(bool suspended,bool cx_on,bool gx_on)
{
    return !suspended && cx_on && gx_on;
}

/* Pure host-testable shaded-progress Turnip hang watchdog (a0d964f3 + 5ca2df50).
 * Replaces pure-fence 2 s killing of legitimate compute shaders by tracking CP_RB_RPTR, IB1,
 * BV progress, and RBBM_STATUS GPU_BUSY_IGN_AHB_CP (bit 22) shading activity. */
struct MuyuGpuTurnipWatchdogSample {
    bool running=false;
    bool preempt_active=false;
    bool gx_on=true;
    uint32_t fence=0;
    uint64_t retired=0;
    uint32_t rptr=0;
    uint64_t ib1_base=0;
    uint32_t ib1_rem=0;
    uint32_t bv_rptr=0;
    uint32_t bv_ib1_rem=0;
    uint32_t rbbm_status=0;
};

struct MuyuGpuTurnipWatchdogDecision {
    bool hang=false;
    bool blame=false;
    bool shading=false;
    uint64_t stalled_ms=0;
};

class MuyuGpuTurnipWatchdog final {
public:
    static constexpr uint32_t kGpuBusyIgnAhbCp=1u<<22;
    static constexpr uint64_t kDefaultSingleRingShaderNs=UINT64_C(10000000000); /* 10 s when preempt=0 */

    void reset()
    {
        armed_=false;
        fence_=0;
        retired_=0;
        rptr_=0;
        ib1_base_=0;
        ib1_rem_=0;
        bv_rptr_=0;
        bv_ib1_rem_=0;
        busy_since_ns_=0;
        progress_since_ns_=0;
    }

    MuyuGpuTurnipWatchdogDecision step(uint64_t now_ns,const MuyuGpuTurnipWatchdogSample &s,
                                       uint64_t stuck_ns,
                                       uint64_t single_ring_shader_ns=kDefaultSingleRingShaderNs)
    {
        MuyuGpuTurnipWatchdogDecision out{};
        if(!s.running) {
            reset();
            return out;
        }
        const bool shading=s.gx_on && ((s.rbbm_status & kGpuBusyIgnAhbCp)!=0u);
        out.shading=shading;
        const bool cp_moved=s.gx_on && (s.rptr!=rptr_ || s.ib1_base!=ib1_base_ || s.ib1_rem!=ib1_rem_ ||
                                        s.bv_rptr!=bv_rptr_ || s.bv_ib1_rem!=bv_ib1_rem_);
        if(!armed_ || s.fence!=fence_ || s.retired!=retired_ || cp_moved) {
            armed_=true;
            fence_=s.fence;
            retired_=s.retired;
            if(s.gx_on) {
                rptr_=s.rptr;
                ib1_base_=s.ib1_base;
                ib1_rem_=s.ib1_rem;
                bv_rptr_=s.bv_rptr;
                bv_ib1_rem_=s.bv_ib1_rem;
            }
            busy_since_ns_=now_ns;
            progress_since_ns_=now_ns;
            return out;
        }
        if(shading) {
            busy_since_ns_=now_ns;
            /* With dual-ring preemption active, GpuScheduler::tick() injects a 1 s CP_NOP probe on
             * the idle lane and MuyuGpuTurnipRings::SwitchTimeoutUs (5 s) catches hung shaders while
             * letting legitimate multi-workgroup compute shaders run indefinitely. */
            if(s.preempt_active)return out;
            const uint64_t limit=single_ring_shader_ns>stuck_ns?single_ring_shader_ns:stuck_ns;
            if(now_ns>=progress_since_ns_ && (now_ns-progress_since_ns_)>=limit) {
                out.hang=true;
                out.blame=true;
                out.stalled_ms=(now_ns-progress_since_ns_)/1000000ull;
                reset();
            }
            return out;
        }
        if(now_ns>=busy_since_ns_ && (now_ns-busy_since_ns_)>=stuck_ns) {
            out.hang=true;
            /* Non-shading stall: do not immediately kill the job on first occurrence (a0d964f3);
             * GpuScheduler::rewind(false) sets stood=true and blames only if it stands there twice. */
            out.blame=false;
            out.stalled_ms=(now_ns-busy_since_ns_)/1000000ull;
            reset();
        }
        return out;
    }

private:
    bool armed_=false;
    uint32_t fence_=0;
    uint64_t retired_=0;
    uint32_t rptr_=0;
    uint64_t ib1_base_=0;
    uint32_t ib1_rem_=0;
    uint32_t bv_rptr_=0;
    uint32_t bv_ib1_rem_=0;
    uint64_t busy_since_ns_=0;
    uint64_t progress_since_ns_=0;
};

/* Lock-free atomic power/IFPC gate matching erhai A830PowerState::acquire().
 * Fast path (gx_state_ == GxUp) never acquires any mutex or calls hold_gx(). */
class MuyuGpuTurnipPowerGate {
public:
    enum : uint32_t {GxUp=0u,GxCollapsing=1u,GxCollapsed=2u,GxWaking=3u};
    static constexpr unsigned kMaxTransitionWaits=200000u;

    void init(bool ifpc_enabled)
    {
        __atomic_store_n(&suspended_,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&recovering_,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&ring_users_,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&gx_state_,ifpc_enabled?GxCollapsed:GxUp,__ATOMIC_RELEASE);
    }

    void setSuspended(bool v) {__atomic_store_n(&suspended_,v?1u:0u,__ATOMIC_SEQ_CST);}
    bool tryBeginRecovery() {return __atomic_exchange_n(&recovering_,1u,__ATOMIC_SEQ_CST)==0u;}
    void setRecovering(bool v) {__atomic_store_n(&recovering_,v?1u:0u,__ATOMIC_SEQ_CST);}
    bool suspended() const {return __atomic_load_n(&suspended_,__ATOMIC_ACQUIRE)!=0u;}
    bool recovering() const {return __atomic_load_n(&recovering_,__ATOMIC_ACQUIRE)!=0u;}
    uint32_t ringUsers() const {return __atomic_load_n(&ring_users_,__ATOMIC_ACQUIRE);}
    uint32_t gxState() const {return __atomic_load_n(&gx_state_,__ATOMIC_ACQUIRE);}
    /* Test/bringup helper to inspect or simulate in-flight transition state. */
    void setGxStateForTest(uint32_t state) {__atomic_store_n(&gx_state_,state,__ATOMIC_SEQ_CST);}

    IOReturn acquire(bool lost,bool ifpc_enabled,void (*hold_gx)(void *),void *cookie,
                     void (*pause_fn)(void *)=nullptr,void *pause_cookie=nullptr)
    {
        for(unsigned spin=0;spin<kMaxTransitionWaits;++spin) {
            if(lost)return kIOReturnNotResponding;
            if(__atomic_load_n(&suspended_,__ATOMIC_ACQUIRE) ||
               __atomic_load_n(&recovering_,__ATOMIC_ACQUIRE))
                return kIOReturnNotReady;
            __atomic_fetch_add(&ring_users_,1u,__ATOMIC_SEQ_CST);
            const bool blocked=__atomic_load_n(&suspended_,__ATOMIC_SEQ_CST) ||
                               __atomic_load_n(&recovering_,__ATOMIC_SEQ_CST);
            const uint32_t gx=__atomic_load_n(&gx_state_,__ATOMIC_SEQ_CST);
            if(!blocked && (gx==GxUp || !ifpc_enabled))
                return kIOReturnSuccess;
            __atomic_fetch_sub(&ring_users_,1u,__ATOMIC_SEQ_CST);
            if(blocked)return kIOReturnNotReady;
            if(!ifpc_enabled || !hold_gx)return kIOReturnNotReady;
            uint32_t expected=GxCollapsed;
            if(__atomic_compare_exchange_n(&gx_state_,&expected,GxWaking,false,
                                           __ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST)) {
                hold_gx(cookie);
                __atomic_store_n(&gx_state_,GxUp,__ATOMIC_SEQ_CST);
                continue;
            }
            if(pause_fn)pause_fn(pause_cookie);
#if defined(__aarch64__)
            else __asm__ volatile("yield" ::: "memory");
#endif
        }
        return kIOReturnNotReady;
    }

    void release()
    {
        __atomic_fetch_sub(&ring_users_,1u,__ATOMIC_RELEASE);
    }

    bool ensureUp(bool ifpc_enabled,void (*hold_gx)(void *),void *cookie,
                  void (*pause_fn)(void *)=nullptr,void *pause_cookie=nullptr)
    {
        if(!ifpc_enabled || !hold_gx)return true;
        for(unsigned spin=0;spin<kMaxTransitionWaits;++spin) {
            const uint32_t cur=__atomic_load_n(&gx_state_,__ATOMIC_ACQUIRE);
            if(cur==GxUp)return true;
            if(cur==GxCollapsed) {
                uint32_t expected=GxCollapsed;
                if(__atomic_compare_exchange_n(&gx_state_,&expected,GxWaking,false,
                                               __ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST)) {
                    hold_gx(cookie);
                    __atomic_store_n(&gx_state_,GxUp,__ATOMIC_SEQ_CST);
                    return true;
                }
                continue;
            }
            /* GxWaking or GxCollapsing: wait until the transition finishes, then re-check. */
            if(pause_fn)pause_fn(pause_cookie);
#if defined(__aarch64__)
            else __asm__ volatile("yield" ::: "memory");
#endif
        }
        return __atomic_load_n(&gx_state_,__ATOMIC_ACQUIRE)==GxUp;
    }

    bool tryCollapse(bool ifpc_enabled,void (*allow_collapse)(void *),void *cookie)
    {
        if(!ifpc_enabled || !allow_collapse)return false;
        uint32_t expected=GxUp;
        if(!__atomic_compare_exchange_n(&gx_state_,&expected,GxCollapsing,false,
                                        __ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST))
            return false;
        if(__atomic_load_n(&ring_users_,__ATOMIC_SEQ_CST)!=0u) {
            __atomic_store_n(&gx_state_,GxUp,__ATOMIC_SEQ_CST);
            return false;
        }
        allow_collapse(cookie);
        __atomic_store_n(&gx_state_,GxCollapsed,__ATOMIC_SEQ_CST);
        return true;
    }

private:
    volatile uint32_t suspended_=0;
    volatile uint32_t recovering_=0;
    volatile uint32_t ring_users_=0;
    volatile uint32_t gx_state_=GxUp;
};

/* Hardware callbacks provided by GpuPowerProbe.cpp so the Turnip core rides on our proven
 * SM8635 GMU/HFI/SQE/ZAP/LLCC/IRQ300/IFPC/s2idle bring-up without duplicating hardware code. */
struct MuyuGpuTurnipHwOps {
    void *cookie;
    NativeAdrenoRing *ring;
    bool (*irq_attached)(void *cookie);
    bool (*gpu_copy_page)(void *cookie,uint64_t src_iova,uint64_t dst_iova);
    bool (*dram_page)(void *cookie,uint64_t pa,uint32_t *out_words);
    void (*arm_busy_counter)(void *cookie);
    uint64_t (*read_busy_ticks)(void *cookie);
    bool (*vote_level)(void *cookie,unsigned level,uint32_t busy_permille);
    unsigned (*current_level)(void *cookie);
    void (*ifpc_hold_gx)(void *cookie);
    void (*ifpc_allow_collapse)(void *cookie);
    bool (*ifpc_enabled)(void *cookie);
    IOReturn (*restart_gpu)(void *cookie,uint32_t completed_seq);
    void (*set_actlr)(void *cookie);
    uint64_t (*ram_bytes)(void *cookie);
    bool (*aux_enter)(void *cookie);
    void (*aux_exit)(void *cookie);
    NativeAdrenoRing *ring1=nullptr;
    NativeAdrenoPreemptIo preempt_io{};
    uint64_t (*now_us)(void *cookie)=nullptr;
    bool (*cx_on)(void *cookie)=nullptr;
    bool (*gx_on)(void *cookie)=nullptr;
    bool (*read_rbbm_status)(void *cookie,uint32_t *out)=nullptr;
    bool (*hfi_poisoned)(void *cookie)=nullptr;
    bool (*read_uche_client_pf)(void *cookie,uint32_t *out)=nullptr;
};

extern "C" {
/* Boot-arg switch: `muyu-gpu-turnip=0|1` (default 0 = legacy NativeAdrenoMetalV2). */
bool muyu_gpu_turnip_enabled(void);

/* Boot-arg switch: `muyu-gpu-turnip-preempt=0|1` (defaults to 1 when turnip is enabled; 0 = single-ring). */
bool muyu_gpu_turnip_preempt_enabled(void);

/* Stage 1 (called from gpuStart() when muyu-gpu-turnip=1): prepares GpuSpace, programs CB0 + SID 0,
 * allocates & maps the 5 base kernel buffers (or all 11 when muyu-gpu-turnip-preempt=1) at their fixed IOVAs. */
IOReturn muyu_gpu_turnip_prepare_context(volatile uint8_t *smmu_base,size_t smmu_bytes,
    NativeAdrenoGpuBuffer out_buffers[11],volatile uint8_t *out_cpu[11],NativeAdrenoGmuContextReport *report);

/* Stage 2 (called from gpuStart() after ZAP + IRQ300): runs coherence/walk probes, pairs clocks,
 * publishes GpuDevice via GpuPublish(), and starts the frame-aware MuyuGpuGovernor + watchdog thread. */
IOReturn muyu_gpu_turnip_start(const MuyuGpuTurnipHwOps *ops);

/* Called from gpuIrq() top-half when IRQ 300 fires (lock-free, no-op in legacy mode). */
void muyu_gpu_turnip_irq(void);

/* Lock-free snapshot of Turnip preemption/ring/SMMU state for fault-irq and CB0 fault forensics. */
struct MuyuGpuTurnipFaultDiag {
    uint32_t preempt_active;
    uint32_t ring;
    uint32_t in_flight;
    uint32_t preempt_sw;
    uint32_t preempt_ok;
    uint32_t preempt_to;
    uint32_t ctx;
    uint32_t r1_rptr;
    uint32_t r1_wptr;
    uint32_t r1_fence;
    uint64_t ttbr0;
};

/* Lock-free Turnip preemption observability snapshot (safe for sysctl & describe()). */
struct MuyuGpuTurnipPreemptStats {
    uint32_t turnip_active;
    uint32_t preempt_active;
    uint32_t ring;
    uint32_t in_flight;
    uint32_t preempt_sw;
    uint32_t ok;
    uint32_t hi;
    uint32_t ulow;
    uint32_t clow;
    uint32_t nudge;
    uint32_t to;
    uint32_t fail;
};

/* Lock-free Turnip surface-pin observability snapshot (safe for sysctl). */
struct MuyuGpuTurnipPinStats {
    uint32_t turnip_active;
    uint64_t new_surface_id;
    uint64_t repin_same_id;
    uint64_t repin_same_ptr;
    uint64_t pin_failures;
    uint64_t lock_wait_us;
    uint64_t lock_wait_count;
    uint64_t lock_wait_1_5ms;
    uint64_t lock_wait_5ms;
    uint32_t lock_wait_max_us;
    uint64_t prepare_us;
    uint64_t prepare_count;
    uint64_t prepare_1_5ms;
    uint64_t prepare_5ms;
    uint32_t prepare_max_us;
    uint64_t segments_us;
    uint64_t segments_count;
    uint64_t segments_1_5ms;
    uint64_t segments_5ms;
    uint32_t segments_max_us;
    uint64_t map_us;
    uint64_t map_count;
    uint64_t map_1_5ms;
    uint64_t map_5ms;
    uint32_t map_max_us;
    uint64_t pages_4k;
    uint64_t blocks_64k;
    uint64_t blocks_2m;
};

/* Called from deferred CP_SW thread_call when preemption context switch finishes (outside hardirq). */
void muyu_gpu_turnip_preempt_irq(void);

/* Lock-free Turnip fault diagnostic snapshot (safe from thread_call/recovery contexts). */
void muyu_gpu_turnip_fault_diag(MuyuGpuTurnipFaultDiag *out);

/* Boot-persistent lock-free snapshot of the last GPU fault-irq (survives gpuRestart() / dmesg rollover). */
struct MuyuGpuLastFaultSnapshot {
    uint32_t count;      /* monotonic total fault-irq count since boot */
    uint32_t irq_status; /* RBBM_INT_0_STATUS */
    uint32_t cpi;        /* CP_INTERRUPT_STATUS (0x0823); 0x2001 = BIT(0) CP_OPCODE_ERROR | BIT(13) BV replica */
    uint32_t cpf;        /* CP_HW_FAULT (0x0821) */
    uint32_t prot;       /* CP_PROTECT_STATUS (0x0824) */
    uint32_t rbbm;       /* RBBM_STATUS (0x0210) */
    uint32_t swc;        /* CP_CONTEXT_SWITCH_CNTL (0x08a0) */
    uint32_t ring;       /* active Turnip ring (0=high, 1=low) */
    uint32_t in_flight;  /* preemption switch in flight (0/1) */
    uint32_t preempt_sw; /* total preemption switches */
    uint32_t preempt_ok; /* completed preemption switches */
    uint32_t preempt_to; /* preemption switch timeouts */
    uint32_t uche_client_pf; /* A740_UCHE_CLIENT_PF (0x00e19) & 0x7f when uche_pf_valid != 0 */
    uint8_t uche_pf_valid;   /* 1 if uche_client_pf was sampled with GX powered */
};

void muyu_gpu_last_cp_fault(MuyuGpuLastFaultSnapshot *out);
int muyu_gpu_last_cp_fault_string(char *buf,size_t size);

/* Read-only SM8635 LLCC hardware activation status snapshot (machdep.muyu_gpu_llcc_status). */
struct MuyuGpuLlccStatusSnapshot {
    uint32_t mode=0;
    uint32_t banks=0;
    uint32_t scid1_ok=0;
    uint32_t scid9_ok=0;
    uint32_t scid11_ok=0;
    uint32_t scid18_ok=0;
    uint32_t scid31_ok=0;
    uint32_t gbif_ok=0;
    uint32_t attr_ok=0;
    uint32_t wr_ok=0;
    uint32_t wc_llcc=0;
    uint32_t gbif_cntl0=0;
    uint32_t gbif_cntl1=0;
};

bool muyu_gpu_llcc_scid9_ok(void);
int muyu_gpu_llcc_status_string(char *buf,size_t size);
bool muyu_gpu_turnip_wc_llcc_active(void);

/* Lock-free Turnip preemption stats snapshot & formatting (safe from sysctl & describe()). */
void muyu_gpu_turnip_preempt_stats(MuyuGpuTurnipPreemptStats *out);
int muyu_gpu_turnip_preempt_stats_string(char *buf,size_t size);
size_t muyu_gpu_turnip_describe_append_preempt(char *buf,size_t used,size_t capacity);

/* Lock-free Turnip surface-pin stats snapshot & formatting (safe from sysctl). */
void muyu_gpu_turnip_pin_stats(MuyuGpuTurnipPinStats *out);
int muyu_gpu_turnip_pin_stats_string(char *buf,size_t size);

/* Highest monotonic fence issued across active Turnip rings (for cold restart preservation). */
uint32_t muyu_gpu_turnip_last_submitted(void);

/* Input, deadline & thermal ceiling hooks (safe to call from any thread; no-op in legacy mode). */
void muyu_gpu_turnip_note_input(void);
void muyu_gpu_turnip_note_deadline(uint32_t fence,uint64_t deadline_abs,uint32_t flags);
void muyu_gpu_turnip_set_ceiling_slot(unsigned slot,unsigned max_level);
void muyu_gpu_turnip_set_cpu_thermal_stage(uint32_t stage);
uint64_t muyu_gpu_turnip_frame_dcvs_hits(void);
uint64_t muyu_gpu_turnip_submits(void);

/* s2idle / IOPM suspend-resume hooks (called from GpuPowerProbe.cpp PM callbacks in Turnip mode). */
void muyu_gpu_turnip_pm_set_paused(bool paused);
bool muyu_gpu_turnip_is_suspended(void);
int muyu_gpu_turnip_pm_drain(uint32_t timeout_us,bool *poisoned_out);
bool muyu_gpu_turnip_pm_is_poisoned(void);
uint32_t muyu_gpu_turnip_pm_pending_count(void);
void muyu_gpu_turnip_pm_set_timers_paused(bool paused);
bool muyu_gpu_turnip_pm_wait_timers_idle(uint32_t timeout_us);
IOReturn muyu_gpu_turnip_reprogram_smmu_after_collapse(void);
IOReturn muyu_gpu_turnip_after_cold_restart(void);
}

/* Pure freestanding preemption stats formatters (zero IOKit/stdio deps; tested directly on host). */
namespace muyu_gpu_turnip_fmt {

inline void appendStr(char *buf,size_t size,size_t &pos,const char *s)
{
    if(!buf || !size || !s)return;
    while(*s && pos+1u<size)buf[pos++]=*s++;
}

inline void appendU32(char *buf,size_t size,size_t &pos,uint32_t v)
{
    if(!buf || !size)return;
    char tmp[10];
    unsigned n=0u;
    if(!v) {
        tmp[n++]='0';
    } else {
        while(v) {
            tmp[n++]=char('0'+(v%10u));
            v/=10u;
        }
    }
    while(n && pos+1u<size)buf[pos++]=tmp[--n];
}

inline void appendU64(char *buf,size_t size,size_t &pos,uint64_t v)
{
    if(!buf || !size)return;
    char tmp[20];
    unsigned n=0u;
    if(!v) {
        tmp[n++]='0';
    } else {
        while(v) {
            tmp[n++]=char('0'+(v%10ull));
            v/=10ull;
        }
    }
    while(n && pos+1u<size)buf[pos++]=tmp[--n];
}

inline void appendKv(char *buf,size_t size,size_t &pos,const char *key,uint32_t v,bool leadingSpace)
{
    if(leadingSpace)appendStr(buf,size,pos," ");
    appendStr(buf,size,pos,key);
    appendStr(buf,size,pos,"=");
    appendU32(buf,size,pos,v);
}

inline void appendKv64(char *buf,size_t size,size_t &pos,const char *key,uint64_t v,bool leadingSpace)
{
    if(leadingSpace)appendStr(buf,size,pos," ");
    appendStr(buf,size,pos,key);
    appendStr(buf,size,pos,"=");
    appendU64(buf,size,pos,v);
}

inline void appendHex32(char *buf,size_t size,size_t &pos,uint32_t v)
{
    if(!buf || !size)return;
    static constexpr char kHex[]="0123456789abcdef";
    char tmp[8];
    unsigned n=0u;
    if(!v) {
        tmp[n++]='0';
    } else {
        while(v) {
            tmp[n++]=kHex[v&0xfu];
            v>>=4;
        }
    }
    while(n && pos+1u<size)buf[pos++]=tmp[--n];
}

inline void appendHexKv(char *buf,size_t size,size_t &pos,const char *key,uint32_t v,bool leadingSpace)
{
    if(leadingSpace)appendStr(buf,size,pos," ");
    appendStr(buf,size,pos,key);
    appendStr(buf,size,pos,"=0x");
    appendHex32(buf,size,pos,v);
}

} // namespace muyu_gpu_turnip_fmt

/* Lock-free seqlock store for the last GPU fault-irq snapshot (trivially destructible for -mkernel). */
struct MuyuGpuLastFaultStore {
    volatile uint32_t seq_=0u;
    uint32_t total_=0u;
    MuyuGpuLastFaultSnapshot snap_{};

    void record(const MuyuGpuLastFaultSnapshot &in)
    {
        const uint32_t s=__atomic_load_n(&seq_,__ATOMIC_RELAXED);
        __atomic_store_n(&seq_,s+1u,__ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        ++total_;
        snap_=in;
        snap_.count=total_;
        __atomic_store_n(&seq_,s+2u,__ATOMIC_RELEASE);
    }

    void read(MuyuGpuLastFaultSnapshot *out) const
    {
        if(!out)return;
        *out={};
        for(unsigned attempt=0u;attempt<64u;++attempt) {
            const uint32_t s1=__atomic_load_n(&seq_,__ATOMIC_ACQUIRE);
            if(s1&1u) {
#if defined(__aarch64__) || defined(__arm64__)
                __asm__ volatile("yield":::"memory");
#endif
                continue;
            }
            const MuyuGpuLastFaultSnapshot copy=snap_;
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            const uint32_t s2=__atomic_load_n(&seq_,__ATOMIC_ACQUIRE);
            if(s1==s2) {
                *out=copy;
                return;
            }
        }
        *out=snap_;
    }
};

/* Formats machdep.muyu_gpu_last_cp_fault line (returns bytes written excluding NUL). */
inline size_t muyuGpuFormatLastFault(const MuyuGpuLastFaultSnapshot &s,char *buf,size_t size)
{
    if(!buf || !size)return 0u;
    size_t pos=0u;
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"count",s.count,false);
    if(s.count==0u) {
        buf[pos]='\0';
        return pos;
    }
    muyu_gpu_turnip_fmt::appendHexKv(buf,size,pos,"st",s.irq_status,true);
    muyu_gpu_turnip_fmt::appendHexKv(buf,size,pos,"cpi",s.cpi,true);
    muyu_gpu_turnip_fmt::appendHexKv(buf,size,pos,"cpf",s.cpf,true);
    muyu_gpu_turnip_fmt::appendHexKv(buf,size,pos,"prot",s.prot,true);
    muyu_gpu_turnip_fmt::appendHexKv(buf,size,pos,"rbbm",s.rbbm,true);
    muyu_gpu_turnip_fmt::appendHexKv(buf,size,pos,"swc",s.swc,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"ring",s.ring,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"in_flight",s.in_flight,true);
    muyu_gpu_turnip_fmt::appendStr(buf,size,pos," preempt_sw=");
    muyu_gpu_turnip_fmt::appendU32(buf,size,pos,s.preempt_sw);
    muyu_gpu_turnip_fmt::appendStr(buf,size,pos,"/");
    muyu_gpu_turnip_fmt::appendU32(buf,size,pos,s.preempt_ok);
    muyu_gpu_turnip_fmt::appendStr(buf,size,pos,"/");
    muyu_gpu_turnip_fmt::appendU32(buf,size,pos,s.preempt_to);
    if(s.uche_pf_valid)
        muyu_gpu_turnip_fmt::appendHexKv(buf,size,pos,"uche_pf",s.uche_client_pf&0x7fu,true);
    buf[pos]='\0';
    return pos;
}

/* Extracts MuyuGpuLlccStatusSnapshot from native_gpu_llcc[16] words exported by muyu_gpu_llcc::exportTelemetryWords. */
inline void muyuGpuLlccSnapshotFromWords(const uint32_t words[16],bool wc_llcc,MuyuGpuLlccStatusSnapshot *out)
{
    if(!out)return;
    *out={};
    if(!words)return;
    const uint32_t flags=words[12];
    out->mode=words[0];
    out->banks=words[3];
    out->attr_ok=(flags&1u)?1u:0u;
    out->wr_ok=(flags&2u)?1u:0u;
    out->scid1_ok=(flags&4u)?1u:0u;
    out->scid9_ok=(flags&8u)?1u:0u;
    out->scid11_ok=(flags&16u)?1u:0u;
    out->gbif_ok=(flags&32u)?1u:0u;
    out->scid18_ok=(flags&64u)?1u:0u;
    out->scid31_ok=(flags&128u)?1u:0u;
    out->wc_llcc=wc_llcc?1u:0u;
    out->gbif_cntl0=words[13];
    out->gbif_cntl1=words[14];
}

/* Formats machdep.muyu_gpu_llcc_status line (returns bytes written excluding NUL). */
inline size_t muyuGpuFormatLlccStatus(const MuyuGpuLlccStatusSnapshot &s,char *buf,size_t size)
{
    if(!buf || !size)return 0u;
    size_t pos=0u;
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"mode",s.mode,false);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"banks",s.banks,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"scid9Ok",s.scid9_ok?1u:0u,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"gbifOk",s.gbif_ok?1u:0u,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"wc_llcc",s.wc_llcc?1u:0u,true);
    muyu_gpu_turnip_fmt::appendStr(buf,size,pos," active_scids=");
    const struct {uint32_t ok; uint32_t id;} kList[5]={
        {s.scid1_ok,1u},{s.scid9_ok,9u},{s.scid11_ok,11u},{s.scid18_ok,18u},{s.scid31_ok,31u}
    };
    unsigned count=0u;
    for(const auto &it:kList) {
        if(!it.ok)continue;
        if(count++)muyu_gpu_turnip_fmt::appendStr(buf,size,pos,",");
        muyu_gpu_turnip_fmt::appendU32(buf,size,pos,it.id);
    }
    if(!count)muyu_gpu_turnip_fmt::appendStr(buf,size,pos,"none");
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"attr_ok",s.attr_ok?1u:0u,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"wr_ok",s.wr_ok?1u:0u,true);
    muyu_gpu_turnip_fmt::appendHexKv(buf,size,pos,"cntl0",s.gbif_cntl0,true);
    muyu_gpu_turnip_fmt::appendHexKv(buf,size,pos,"cntl1",s.gbif_cntl1,true);
    buf[pos]='\0';
    return pos;
}

/* Formats machdep.muyu_gpu_turnip_preempt_stats line (returns bytes written excluding NUL). */
inline size_t muyuGpuTurnipFormatPreemptStats(const MuyuGpuTurnipPreemptStats &s,char *buf,size_t size)
{
    if(!buf || !size)return 0u;
    size_t pos=0u;
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"turnip",s.turnip_active?1u:0u,false);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"preempt",s.preempt_active?1u:0u,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"ring",s.ring,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"in_flight",s.in_flight,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"preempt_sw",s.preempt_sw,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"ok",s.ok,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"hi",s.hi,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"ulow",s.ulow,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"clow",s.clow,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"nudge",s.nudge,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"to",s.to,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"fail",s.fail,true);
    buf[pos]='\0';
    return pos;
}

/* Appends compact preempt summary line to GpuDevice::describe() output (returns new used length excluding NUL). */
inline size_t muyuGpuTurnipAppendDescribePreempt(char *buf,size_t used,size_t capacity,
                                                 const MuyuGpuTurnipPreemptStats &s)
{
    if(!buf || !capacity)return 0u;
    size_t pos=used<capacity?used:capacity-1u;
    if(pos>0u && buf[pos-1u]!='\n' && pos+1u<capacity)buf[pos++]='\n';
    muyu_gpu_turnip_fmt::appendStr(buf,capacity,pos,"preempt: ");
    muyu_gpu_turnip_fmt::appendKv(buf,capacity,pos,"active",s.preempt_active?1u:0u,false);
    muyu_gpu_turnip_fmt::appendKv(buf,capacity,pos,"ring",s.ring,true);
    muyu_gpu_turnip_fmt::appendKv(buf,capacity,pos,"in_flight",s.in_flight,true);
    muyu_gpu_turnip_fmt::appendKv(buf,capacity,pos,"preempt_sw",s.preempt_sw,true);
    muyu_gpu_turnip_fmt::appendKv(buf,capacity,pos,"ok",s.ok,true);
    muyu_gpu_turnip_fmt::appendKv(buf,capacity,pos,"hi",s.hi,true);
    muyu_gpu_turnip_fmt::appendKv(buf,capacity,pos,"ulow",s.ulow,true);
    muyu_gpu_turnip_fmt::appendKv(buf,capacity,pos,"clow",s.clow,true);
    muyu_gpu_turnip_fmt::appendKv(buf,capacity,pos,"nudge",s.nudge,true);
    muyu_gpu_turnip_fmt::appendKv(buf,capacity,pos,"to",s.to,true);
    muyu_gpu_turnip_fmt::appendKv(buf,capacity,pos,"fail",s.fail,true);
    muyu_gpu_turnip_fmt::appendStr(buf,capacity,pos,"\n");
    buf[pos]='\0';
    return pos;
}

/* Formats machdep.muyu_gpu_turnip_pin_stats line (returns bytes written excluding NUL). */
inline size_t muyuGpuTurnipFormatPinStats(const MuyuGpuTurnipPinStats &s,char *buf,size_t size)
{
    if(!buf || !size)return 0u;
    size_t pos=0u;
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"turnip",s.turnip_active?1u:0u,false);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"new_surface_id",s.new_surface_id,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"repin_same_id",s.repin_same_id,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"repin_same_ptr",s.repin_same_ptr,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"pin_fail",s.pin_failures,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"lock_wait_us",s.lock_wait_us,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"lock_wait_n",s.lock_wait_count,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"lock_wait_1_5ms",s.lock_wait_1_5ms,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"lock_wait_5ms",s.lock_wait_5ms,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"lock_wait_max_us",s.lock_wait_max_us,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"prepare_us",s.prepare_us,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"prepare_n",s.prepare_count,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"prepare_1_5ms",s.prepare_1_5ms,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"prepare_5ms",s.prepare_5ms,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"prepare_max_us",s.prepare_max_us,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"segments_us",s.segments_us,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"segments_n",s.segments_count,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"segments_1_5ms",s.segments_1_5ms,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"segments_5ms",s.segments_5ms,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"segments_max_us",s.segments_max_us,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"map_us",s.map_us,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"map_n",s.map_count,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"map_1_5ms",s.map_1_5ms,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"map_5ms",s.map_5ms,true);
    muyu_gpu_turnip_fmt::appendKv(buf,size,pos,"map_max_us",s.map_max_us,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"pages_4k",s.pages_4k,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"blocks_64k",s.blocks_64k,true);
    muyu_gpu_turnip_fmt::appendKv64(buf,size,pos,"blocks_2m",s.blocks_2m,true);
    buf[pos]='\0';
    return pos;
}
#endif
