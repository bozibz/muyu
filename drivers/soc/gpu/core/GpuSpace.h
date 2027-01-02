/* SPDX-License-Identifier: MIT */
#ifndef GPU_SPACE_H
#define GPU_SPACE_H
#include "ArmSmmu4KPaged.h"
#include "ArmSmmu4KProgram.h"
#include "GpuMemory.h"
#include "GpuPlatform.h"

/* A stretch of GPU addresses, owned by whoever embeds it. */
struct GpuRange {
    uint64_t iova=0,bytes=0;
    uint32_t owner=0;                                  /* the connection whose jobs may run it and whom a fault in it names */
    ArmSmmu4KPagedAttrs attrs{};
    bool mapped=false;
};
struct GpuAccess {unsigned permissions;bool cached;bool llcc=false;};  /* ArmSmmu4KRead...; cached: WB-IS (AttrIndx=1); llcc (when !cached): Outer-WB-RWA/Inner-NC (AttrIndx=2, SH=2) */

/* Optional per-map timing & granularity breakdown populated by GpuSpace::map() when non-null. */
struct GpuMapStats {
    uint64_t (*now)(void)=nullptr;
    uint64_t lock_wait_abs=0;
    uint64_t map_abs=0;
    uint64_t pages_4k=0;
    uint64_t blocks_64k=0;
    uint64_t blocks_2m=0;
};

struct GpuSpaceConfig {
    unsigned input_bits,output_bits;
    uint64_t bytes;                                    /* the space is [0, bytes) */
    uint64_t pool_start,pool_end;                      /* where reserve() looks */
    bool walk_coherent=false;                          /* true once SMMU coherent table walks are proven */
};
/* Hardware SMMU binding supplied by the board bridge once CB0 is programmed and streams are routed. */
struct GpuSmmuOps {
    void *cookie;
    const ArmSmmu4KIo *io;
    IOReturn (*verify)(void *cookie,unsigned bank);
    IOReturn (*fault)(void *cookie,unsigned bank);
};
struct GpuSmmuBinding {
    GpuSmmuOps ops;
    unsigned bank;
    unsigned asid;
    uint64_t context_offset;
};
/* Registers of the SMMU answer only while the GPU is awake. */
struct GpuSpacePower {
    void *context;
    bool (*begin)(void *);                             /* false: they do not answer, though a job may still run */
    void (*end)(void *);
    bool (*still)(void *);                             /* after that, may wait: no job runs before settle(); false: ask begin again */
};

/* One SMMU context's address space: which ranges are taken, and the page tables, whose pages come as they are needed. */
class GpuSpace final {
public:
    GpuSpace()=default;
#if defined(ADRENO830_HOST_TEST) || defined(MUYU_GPU_CORE_HOST_TEST)
    ~GpuSpace() {release();}
#else
    ~GpuSpace()=default;
#endif
    GpuSpace(const GpuSpace &)=delete;
    GpuSpace &operator=(const GpuSpace &)=delete;
    void release();
    IOReturn prepare(const GpuSpaceConfig &,uint64_t *root);
    IOReturn attach(const GpuSmmuBinding &);
    void setPower(const GpuSpacePower &power) {power_=power;}
    void setWalkCoherent(bool coherent) {__atomic_store_n(&walk_coherent_,coherent,__ATOMIC_RELEASE);}
    bool walkCoherent() const {return __atomic_load_n(&walk_coherent_,__ATOMIC_ACQUIRE);}
    void setWcLlcc(bool enabled) {__atomic_store_n(&wc_llcc_,enabled,__ATOMIC_RELEASE);}
    bool wcLlcc() const {return __atomic_load_n(&wc_llcc_,__ATOMIC_ACQUIRE);}
    uint64_t rootPhysical() const {return space_.root_physical;}

    /* The lowest free addresses of the pool, 64 KiB aligned and never across a 4 GiB line, which the firmware cannot fetch over. Refused
     * when less than kept would be left. */
    IOReturn reserve(GpuRange *,uint64_t bytes,uint64_t kept=0);
    IOReturn reserveAt(GpuRange *,uint64_t iova,uint64_t bytes);
    IOReturn map(GpuRange *,const GpuMemory &,GpuAccess,GpuMapStats *stats=nullptr);
    /* The one page of the object, all over the range. */
    IOReturn fill(GpuRange *,const GpuMemory &page,GpuAccess);
    /* When this returns the GPU no longer reaches the pages. It may wait for a recovery. */
    void unmap(GpuRange *);
    void release(GpuRange *);
    /* What was unmapped while the GPU slept leaves the TLB here, before the first job after the wake. */
    void settle();
    /* Reclaim emptied L3/L2 tables within a bounded time budget (default 500 us) off the hot path.
     * Issues one TLBIASID + TLBSYNC outside lock_ before returning retired pages to the free list. */
    static constexpr uint64_t TrimBudgetUs=500u;
    size_t trimTables(uint64_t budget_us=TrimBudgetUs,uint64_t (*now_ns)(void)=nullptr);
    uint64_t trimmedTables() const {return __atomic_load_n(&trimmed_tables_,__ATOMIC_ACQUIRE);}

    bool readable(uint32_t owner,uint64_t iova,uint64_t bytes);
    uint32_t ownerAt(uint64_t iova);
    uint64_t tableBytes() const {return uint64_t(space_.counters.table_pages)*GpuPageSize;}
    size_t rangeCount() const {return count_;}
    bool dead() const {return __atomic_load_n(&dead_,__ATOMIC_ACQUIRE);}
    const ArmSmmu4KPagedSpace &pagedSpace() const {return space_;}

private:
    enum : size_t {MaxChunks=256,MaxTrimRanges=64,TrimBatch=64,TrimMaxSteps=8};
    static constexpr uint64_t TrimSliceBytes=UINT64_C(128)<<20;
    struct Chunk {GpuMemory memory;};
    struct TableSpan {uint64_t physical;unsigned char *cpu;size_t bytes;};
    struct TrimRange {uint64_t iova,bytes;};
    /* lock_ protects page tables/free_pages_/stale_; range_lock_ protects ranges_[]/hints/taken_
     * (never nested with lock_ so readable() never stalls behind ArmSmmu4KPagedMap/Unmap). */
    GpuMutex lock_,range_lock_,grow_,tlbi_lock_;
    GpuSpaceConfig config_{};
    ArmSmmu4KPagedSpace space_{};
    GpuRange **ranges_=nullptr;                        /* by address */
    size_t count_=0,capacity_=0;
    uint64_t taken_=0;                                 /* bytes of the ranges */
    uint64_t hint_=0;                                  /* nothing free in the pool below it */
    uint64_t block_hint_=0;                            /* nothing 2 MiB-aligned free in the pool below it */
    Chunk *chunks_=nullptr;
    TableSpan *table_spans_=nullptr;                   /* sorted by physical PA for O(log N) tableCpu() */
    size_t chunk_count_=0,table_span_count_=0,free_pages_=0;
    uint64_t free_head_=0;                             /* free table pages, linked through their first word */
    TrimRange trim_ranges_[MaxTrimRanges]={};
    size_t trim_count_=0;
    uint64_t trim_cursor_=0;
    uint64_t trimmed_tables_=0;
    bool trim_sweep_=false;
    GpuSmmuOps ops_{};
    unsigned bank_=0,asid_=0;
    uint64_t context_offset_=0;
    GpuSpacePower power_{};
    bool attached_=false,dead_=false,stale_=false,walk_coherent_=false,wc_llcc_=false;

    size_t after(uint64_t iova) const;
    IOReturn insert(GpuRange *,size_t at);
    IOReturn grow(size_t pages);
    IOReturn addChunk(size_t bytes);
    IOReturn mapRuns(GpuRange *,const ArmSmmu4KPagedRuns &,GpuAccess,GpuMapStats *stats=nullptr);
    void noteTrimLocked(uint64_t iova,uint64_t bytes);
    void invalidate(const GpuRange *,bool full_asid=false,uint32_t tlb_stride=0);
    void fail();
    static int tableAllocate(void *,uint64_t *,volatile uint64_t **);
    static void tableRelease(void *,uint64_t,volatile uint64_t *);
    static volatile uint64_t *tableCpu(void *,uint64_t);
    static int tablePublish(void *,volatile uint64_t *,size_t);
    static int tableBbmSync(void *,uint64_t);
};
#endif
