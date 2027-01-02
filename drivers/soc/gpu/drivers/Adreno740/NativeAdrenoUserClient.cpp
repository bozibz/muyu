/* SPDX-License-Identifier: MIT */
#define NATIVE_GPU_TRACE_OPTIONAL
#include "NativeGpuTrace.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoScanoutSync.h"
#include "MuyuGpuUbwc.h"
#include <kern/task.h>
#include <sys/resource_private.h>   /* PRIO_DARWIN_GPU_*: the process's GPU role, set by the system */
/* Weak fallbacks for optional display/DPU consumer hooks (overridden by DPU driver or NativeAdrenoPublish.cpp). */
extern "C" {
__attribute__((weak)) bool native_adreno_scanout_busy(uint64_t) { return false; }
__attribute__((weak)) bool native_adreno_display_wake_info(struct NativeAdrenoDisplayWakeInfo *out) {
    if (out) {
        out->done_abs = 0u;
        out->gen = 0u;
        out->state = NATIVE_ADRENO_DISP_WAKE_NONE;
    }
    return false;
}
__attribute__((weak)) unsigned native_adreno_scanout_keys(struct NativeAdrenoScanoutSurface *, unsigned) { return 0u; }
__attribute__((weak)) const uint64_t *native_adreno_scanout_leaves(uint32_t) { return nullptr; }
__attribute__((weak)) bool native_adreno_dpu_ubwc_ready(void) { return false; }
__attribute__((weak)) bool native_adreno_is_dpu_scanout_surface(uint64_t) { return false; }
__attribute__((weak)) bool native_adreno_note_ubwc_surface(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t) { return false; }
__attribute__((weak)) bool native_adreno_note_ubwc_companion(uint64_t, void *, uint32_t, uint32_t, uint32_t, uint32_t) { return false; }
__attribute__((weak)) bool native_adreno_ubwc_companion_state_ready(void) { return false; }
__attribute__((weak)) bool native_adreno_note_ubwc_companion_pending_owned(uint64_t, uint64_t, void *, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t) { return false; }
__attribute__((weak)) bool native_adreno_commit_ubwc_companion_owned(uint64_t, uint64_t, void *, uint64_t) { return false; }
__attribute__((weak)) bool native_adreno_invalidate_ubwc_companion_owned(uint64_t, uint64_t, void *, uint64_t) { return false; }
__attribute__((weak)) bool native_adreno_ubwc_companion_ready(uint64_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t) { return false; }
__attribute__((weak)) void native_adreno_clear_ubwc_surface(uint64_t) {}
__attribute__((weak)) void native_adreno_clear_ubwc_by_companion(void *) {}
__attribute__((weak)) void native_adreno_clear_ubwc_by_anchor(uint64_t) {}
__attribute__((weak)) uint64_t native_adreno_scanout_writer(const NativeAdrenoMemory &memory, uint64_t, uint64_t) {
    if (!memory.spanCount()) return 0;
    const uint64_t pa = memory.spans()[0].physical;
    return native_adreno_scanout_busy(pa) ? pa : 0;
}
}
extern "C" volatile uint32_t native_adreno_trace_stage;
/* 0 keeps user BOs cacheable and maintained before every submission (int-070..097); the board sets it from the sheng-gpu-wc boot argument. */
/* sheng-gpu-owned-coherent=1 (default): the GPU's own BOs use the IO-coherent path (CPU write-back view, GPU write-back inner-shareable mapping
 * via MAIR[1]=0xff, SH=3) instead of write-combine: no write-combined audit and no cache maintenance per submission. Fail-closed until the board
 * proves IO coherence (native_adreno_io_coherent != 0); boards or boot-args may opt out immediately via sheng-gpu-owned-coherent=0. */
extern "C" boolean_t PE_parse_boot_argn(const char *,void *,int);
extern "C" {volatile uint32_t native_adreno_wc_enabled=1,native_adreno_owned_coherent=1,native_adreno_import_rw_coherent=~0u;extern volatile uint32_t native_adreno_io_coherent;}
bool NativeAdrenoUserClient::ownedCoherent() {return native_adreno_owned_coherent && native_adreno_io_coherent;}
bool NativeAdrenoUserClient::importRwCoherentEnabled()
{
    if(native_adreno_import_rw_coherent==~0u) {
        uint32_t on=1;
        PE_parse_boot_argn("gpu-import-rw-coherent",&on,sizeof on);
        native_adreno_import_rw_coherent=on?1u:0u;
    }
    return native_adreno_import_rw_coherent!=0;
}
bool NativeAdrenoUserClient::systemWriteCombined() {return native_adreno_wc_enabled && !ownedCoherent();}
/* BoImport record: [0] calls, [1] refused, [2..5] last refusal (status, stage, bytes, address), [6..9] first refusal. Stages 1..3 are this file's
 * checks, 10..19 NativeAdrenoMemory::importTask's. */
extern "C" {volatile uint64_t native_adreno_import_diag[10];}
/* Imports of 16 MiB or more (the compositor's scanout surfaces), oldest overwritten: per entry the caller's address, the first physical page, the bytes. */
extern "C" volatile uint32_t native_adreno_import_stage;
/* Imports and their release (int-233/234: Core Animation's render thread waited in vm_deallocate for pages a kernel wiring held): [0] imports
 * alive, [1] frees of an import refused, [2] last refusal status; then the 8 newest imports as {address, pid<<40|bytes, handle, state}, state
 * 1 alive, 2 released, 3 free refused. */
extern "C" {volatile uint64_t native_adreno_import_live[3+8*4];}
extern "C" int proc_selfpid(void);
static unsigned gImportNext;
static void noteImportState(uint64_t handle,uint64_t state)
{
    for(unsigned i=0;i<8;++i)if(native_adreno_import_live[3+i*4+2]==handle) {native_adreno_import_live[3+i*4+3]=state;return;}
}
extern "C" volatile uint32_t native_adreno_io_coherent;
/* Per kernel method: [method][0] calls, [1] calls that returned non-zero, [2] last status, [3] total time (us, 32-bit). Method numbers are the ABI's (1..16). */
extern "C" {extern uint64_t (*native_adreno_vm_now_us)(void);volatile uint32_t native_adreno_method_stats[24][4];volatile uint32_t native_adreno_map_fail[7][2];}
static void noteImport(IOReturn status,uint32_t stage,uint64_t bytes,uint64_t address)
{
    if(!status)return;
    native_adreno_import_diag[1]=native_adreno_import_diag[1]+1;
    native_adreno_import_diag[2]=(uint32_t)status;native_adreno_import_diag[3]=stage;native_adreno_import_diag[4]=bytes;native_adreno_import_diag[5]=address;
    if(native_adreno_import_diag[1]==1) {
        native_adreno_import_diag[6]=(uint32_t)status;native_adreno_import_diag[7]=stage;native_adreno_import_diag[8]=bytes;native_adreno_import_diag[9]=address;
    }
}
#include <IOKit/IOLib.h>
#include <string.h>
extern "C" {volatile uint32_t native_adreno_window_overflow[4][3];}   /* {count, last size KiB, last end MiB} per client window */
/* Reserved clientMemoryForType selectors handled by AGXDeviceUserClient before BO tokens.
 * Never issue a BO token equal to any of these values, or IOConnectMapMemory64 maps the
 * kernel fence page / firmware scanout / shared mailbox instead of the client's BO. */
extern "C" bool native_adreno_status_page_ready(void) __attribute__((weak));
extern "C" __attribute__((weak)) uint32_t native_adreno_dpu_ubwc_scanout_mode(void) { return 0u; }
static bool reservedBoToken(uint32_t token)
{
    return token==0x464Eu || token==NativeAdrenoStatusPageType || token==0x5343u || token==0xC0DEu;
}
NativeAdrenoUserClient::Entry *NativeAdrenoUserClient::find(uint64_t handle)
{
    return const_cast<Entry *>(static_cast<const NativeAdrenoUserClient *>(this)->find(handle));
}
const NativeAdrenoUserClient::Entry *NativeAdrenoUserClient::find(uint64_t handle) const
{
    const uint32_t index=entry_count_?index_.find(handle):UINT32_MAX;
    if(index>=entry_count_)return nullptr;
    const Entry &entry=at(index);
    return entry.used && entry.handle==handle?&entry:nullptr;
}
/* A new live entry with a handle: counted and findable. */
void NativeAdrenoUserClient::publish(Entry &entry)
{
    entry.used=true;entry.handle=next_handle_++;entry.token=entry.index+1;++live_;
    index_.insert(entry.handle,entry.index);
}
void NativeAdrenoUserClient::clear(Entry &entry)
{
    if(entry.used && live_)--live_;
    index_.erase(entry.handle);
    const size_t index=entry.index;if(index<free_hint_)free_hint_=index;
    entry.handle=0;entry.mapped=0;entry.iova=0;entry.used=false;
    entry.mapped_state=false;entry.unreleasable=false;entry.imported=false;entry.has_ubwc_reg=false;entry.metadata_bytes=0;
    entry.token=0;entry.mapping_leases=0;
    entry.ubwc_comp_handle=0;entry.ubwc_comp_desc=nullptr;entry.ubwc_comp_gen=0;
    entry.ubwc_anchor_handle=0;entry.ubwc_anchor_pa=0;
}
/* A free entry, with room in the handle index for it to be published; null without memory. */
NativeAdrenoUserClient::Entry *NativeAdrenoUserClient::free()
{
    if(!index_.reserve(live_+1))return nullptr;
    for(;;) {
        for(size_t i=free_hint_;i<entry_count_;++i) {
            if(reservedBoToken((uint32_t)(i+1)))continue;
            if(!at(i).used) {free_hint_=i;return &at(i);}
        }
        free_hint_=entry_count_;
        if(!grow())return nullptr;
    }
}
bool NativeAdrenoUserClient::grow()
{
    if(entry_count_>=UINT32_MAX-EntryChunk)return false;   /* tokens are entry indices plus one */
    const size_t chunk_index=entry_count_/EntryChunk;
    if(chunk_index==chunk_slots_) {
        const size_t slots=chunk_slots_?chunk_slots_*2:16;
        Entry **made=IONewData(Entry *,slots);
        if(!made)return false;
        for(size_t i=0;i<slots;++i)made[i]=i<chunk_slots_?chunks_[i]:nullptr;
        if(chunks_)IODeleteData(chunks_,Entry *,chunk_slots_);
        chunks_=made;chunk_slots_=slots;
    }
    Entry *chunk=IONewData(Entry,EntryChunk);
    if(!chunk)return false;
    memset(chunk,0,sizeof(Entry)*EntryChunk);
    for(size_t i=0;i<EntryChunk;++i)chunk[i].index=(uint32_t)(entry_count_+i);
    chunks_[chunk_index]=chunk;entry_count_+=EntryChunk;
    return true;
}
void NativeAdrenoUserClient::releaseEntries()
{
    for(size_t i=0;i<chunk_slots_;++i)if(chunks_[i])IODeleteData(chunks_[i],Entry,EntryChunk);
    if(chunks_)IODeleteData(chunks_,Entry *,chunk_slots_);
    chunks_=nullptr;chunk_slots_=0;entry_count_=0;
}
bool NativeAdrenoUserClient::growQueues()
{
    if(queue_capacity_>=UINT32_MAX/2)return false;
    const uint32_t size=queue_capacity_?queue_capacity_*2:8;
    Queue *made=IONewData(Queue,size);
    if(!made)return false;
    for(uint32_t i=0;i<size;++i)made[i]=i<queue_capacity_?queues_[i]:Queue{};
    if(queues_)IODeleteData(queues_,Queue,queue_capacity_);
    queues_=made;queue_capacity_=size;
    return true;
}
size_t NativeAdrenoUserClient::liveObjects() const
{
    return live_;
}
bool NativeAdrenoUserClient::mapped(uint64_t handle)
{
    Entry *entry=find(handle);return entry && entry->mapped_state;
}
NativeAdrenoMemory *NativeAdrenoUserClient::memoryOf(uint64_t handle)
{
    Entry *entry=find(handle);return entry && !entry->unreleasable?&entry->memory:nullptr;
}
IOReturn NativeAdrenoUserClient::open(uint32_t abi_version,NativeAdrenoVm *vm,
    NativeAdrenoSubmit *submit,NativeAdrenoRing *ring,uint32_t input_bits,uint32_t output_bits)
{
    if(open_ || vm_ || submit_)return kIOReturnBusy;
    if(abi_version!=NativeAdrenoAbiVersion)return kIOReturnUnsupported;
    if(!vm || !submit || !ring || input_bits<31 || input_bits>48 ||
        output_bits<32 || output_bits>48 || vm->poisoned() || submit->poisoned() ||
        ring->poisoned())return kIOReturnBadArgument;
    if(!grow())return kIOReturnNoMemory;
    if(!index_.allocate()) {releaseEntries();return kIOReturnNoMemory;}
    if(!growQueues()) {releaseEntries();index_.release();return kIOReturnNoMemory;}
    free_hint_=0;live_=0;
    vm_=vm;submit_=submit;ring_=ring;input_bits_=input_bits;output_bits_=output_bits;
    next_handle_=1;open_=true;
    queues_[0]={0,true};
    /* Each client is a new GPU context for the CP (useContext before each submission). */
    static uint32_t contexts;
    do context_=__atomic_add_fetch(&contexts,1,__ATOMIC_RELAXED); while(!context_);
    /* Monotonic non-zero owner ID binding explicit UBWC companion transactions to this client. */
    static uint64_t next_owner_id;
    do client_owner_id_=__atomic_add_fetch(&next_owner_id,1u,__ATOMIC_RELAXED); while(!client_owner_id_);
    blocked_scanout_surface_=0;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::setScope(uint64_t queue_base,uint64_t window_start,uint64_t window_bytes)
{
    if(!open_)return kIOReturnNotReady;
    if(queue_base%NativeAdrenoQueueRange || (window_start&4095) || (window_bytes&4095) ||
        (window_bytes && (window_start+window_bytes<window_start || window_start+window_bytes>(UINT64_C(1)<<input_bits_))))
        return kIOReturnBadArgument;
    /* A client that owns no range yet has none to drain: its queue_base_ is the default 0, the render server's range, and the render server
     * nearly always has a job in flight, so every other process was refused here with kIOReturnBusy (int-200: WidgetRenderer_Default). */
    (void)submit_->retireCompleted();
    if(liveObjects() || ownRangeOutstanding() || submit_->rangeOutstanding(queue_base,NativeAdrenoQueueRange))return kIOReturnBusy;
    queue_base_=queue_base;scoped_=true;window_start_=window_start;window_bytes_=window_bytes;window_peak_=0;
    return kIOReturnSuccess;
}
bool NativeAdrenoUserClient::ownRangeOutstanding() const
{
    return (scoped_ || used_) && submit_->rangeOutstanding(queue_base_,NativeAdrenoQueueRange);
}
IOReturn NativeAdrenoUserClient::close()
{
    if(!open_)return kIOReturnNotReady;
    (void)submit_->retireCompleted();
    if(liveObjects() || ownRangeOutstanding())return kIOReturnBusy;
    for(uint32_t i=1;i<queue_capacity_;++i)if(queues_[i].active)return kIOReturnBusy;
    releaseEntries();index_.release();
    if(queues_)IODeleteData(queues_,Queue,queue_capacity_);
    queues_=nullptr;queue_capacity_=0;
    queue_base_=0;scoped_=used_=false;window_start_=window_bytes_=window_peak_=0;
    client_owner_id_=0;blocked_scanout_surface_=0;
    open_=false;vm_=nullptr;submit_=nullptr;ring_=nullptr;timer_=nullptr;status_=nullptr;info_=nullptr;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::releaseAll(const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!open_)return kIOReturnNotReady;
    if(!clock)return kIOReturnBadArgument;
    IOReturn status=(scoped_ || used_)?submit_->waitRange(queue_base_,NativeAdrenoQueueRange,clock,timeout_us):kIOReturnSuccess;
    if(status)return status;
    /* Drain every releasable entry rather than aborting on the first quarantined/unreleasable
     * or poisoned-VM entry, so teardown never leaks all subsequent BOs and imported IOSurfaces. */
    IOReturn first_error=kIOReturnSuccess;
    for(size_t index=0;index<entry_count_;++index) {
        Entry &entry=at(index);
        if(!entry.used)continue;
        if(entry.unreleasable) {if(!first_error)first_error=kIOReturnBusy;continue;}
        entry.mapping_leases=0;
        NativeAdrenoAbiBoFree request{entry.handle};
        status=freeBo(&request);
        if(status && !first_error)first_error=status;
    }
    for(uint32_t i=1;i<queue_capacity_;++i) {
        if(!queues_[i].active)continue;
        if(!submit_->queueOutstanding(queue_base_+i))queues_[i]=Queue{};
        else if(!first_error)first_error=kIOReturnBusy;
    }
    return first_error?first_error:close();
}
NativeAdrenoMemory *NativeAdrenoUserClient::memoryForToken(uint32_t token)
{
    if(!open_ || !token || token>entry_count_ || reservedBoToken(token))return nullptr;
    Entry &entry=at(token-1);
    return entry.used && !entry.unreleasable && entry.token==token && entry.mapping_leases?&entry.memory:nullptr;
}
uint32_t NativeAdrenoUserClient::mappingLeases(uint32_t token) const
{
    if(!open_ || !token || token>entry_count_ || reservedBoToken(token))return 0;
    const Entry &entry=at(token-1);
    return entry.used && entry.token==token?entry.mapping_leases:0;
}
static bool ubwcCompanionStateSupported()
{
    /* Protocol support is reported independently of live native_adreno_dpu_ubwc_ready() so older
     * DPU backends cannot falsely advertise bit 4096 and shutdown still permits "UBWI" cleanup. */
    return native_adreno_ubwc_companion_state_ready();
}
bool NativeAdrenoUserClient::anchorAliasPaired(const Entry *self,uint64_t anchor_pa) const
{
    if(!anchor_pa)return false;
    for(size_t index=0;index<entry_count_;++index) {
        const Entry &other=at(index);
        if(!other.used || &other==self || !other.imported || !other.ubwc_comp_handle)continue;
        if(!other.memory.spans() || !other.memory.spanCount())continue;
        if(other.memory.spans()[0].physical==anchor_pa)return true;
    }
    return false;
}
bool NativeAdrenoUserClient::clearUbwcCompanionPair(Entry &anchor,bool invalidate_registry)
{
    const uint64_t anchorPa=(anchor.imported && anchor.memory.spans() && anchor.memory.spanCount())
        ?anchor.memory.spans()[0].physical:0u;
    const uint64_t compHandle=anchor.ubwc_comp_handle;
    void *const compDesc=anchor.ubwc_comp_desc;
    const uint64_t compGen=anchor.ubwc_comp_gen;
    bool invalidated=false;
    if(invalidate_registry && client_owner_id_ && anchorPa && compDesc && compGen) {
        invalidated=native_adreno_invalidate_ubwc_companion_owned(
            client_owner_id_,anchorPa,compDesc,compGen);
    }
    if(compHandle) {
        Entry *comp=find(compHandle);
        if(comp && comp->ubwc_anchor_handle==anchor.handle &&
           comp->metadata_bytes==12u && memcmp(comp->metadata,"UBWP",4)==0) {
            uint64_t storedGen=0;
            memcpy(&storedGen,comp->metadata+4,sizeof(storedGen));
            if(storedGen==compGen) {
                memset(comp->metadata,0,sizeof(comp->metadata));
                comp->metadata_bytes=0u;
                comp->ubwc_anchor_handle=0;
                comp->ubwc_anchor_pa=0;
            }
        }
    }
    anchor.ubwc_comp_handle=0;
    anchor.ubwc_comp_desc=nullptr;
    anchor.ubwc_comp_gen=0;
    return invalidated;
}
IOReturn NativeAdrenoUserClient::query(NativeAdrenoAbiParams *params)
{
    if(!params)return kIOReturnBadArgument;
    *params={};
    if(!open_)return kIOReturnNotReady;
    params->abi_version=NativeAdrenoAbiVersion;
    params->input_bits=input_bits_;params->output_bits=output_bits_;
    const uint32_t ubwc_mode = native_adreno_dpu_ubwc_scanout_mode() & NativeAdrenoParamsDpuUbwcModeMask;
    params->flags=NativeAdrenoParamsHostImport|NativeAdrenoParamsImportUncachedProbe|
        NativeAdrenoParamsSubmitManifest|NativeAdrenoParamsSubmitManifestSeed|
        NativeAdrenoParamsSubmitManifestFlex|
        ((&native_adreno_status_page_ready && native_adreno_status_page_ready())?NativeAdrenoParamsStatusPage:0u)|
        (ownedCoherent()?NativeAdrenoParamsOwnedCoherent:0u)|
        (importRwCoherentAllowed()?NativeAdrenoParamsImportRwCoherent:0u)|
        (NativeAdrenoMemory::memoryPressure()?NativeAdrenoParamsMemoryPressure:0u)|
        NativeAdrenoParamsScanoutCancelReturn|
        ((ubwc_mode<=2u?ubwc_mode:0u)<<NativeAdrenoParamsDpuUbwcModeShift)|
        (ubwcCompanionStateSupported()?NativeAdrenoParamsUbwcCompanionState:0u);
    params->max_bo_bytes=maxBoBytes();
    return kIOReturnSuccess;
}
/* Per client slot (4, the kernel's own client last): [0] live objects now, [1] their peak, [2] refused BoAllocs, [3] last refusal status,
 * [4] bytes of the last refused request, [5] the window's highest mapped end in MiB above its start. Turnip turns any refusal into
 * VK_ERROR_OUT_OF_DEVICE_MEMORY, which its command streams do not check (int-237: backboardd wrote through a NULL stream pointer). */
extern "C" {volatile uint32_t native_adreno_client_stats[5][6];}
/* Per client slot: MiB of its own BOs live now and at most (imports not counted). */
extern "C" {volatile uint32_t native_adreno_client_bytes[5][2];}
static volatile uint32_t *clientStats(uint32_t slot) {
    return native_adreno_client_stats[slot<4?slot:4];
}
static void noteLive(uint32_t slot,size_t live) {
    volatile uint32_t *stats=clientStats(slot);
    stats[0]=(uint32_t)live;if(live>stats[1])stats[1]=(uint32_t)live;
}
IOReturn NativeAdrenoUserClient::allocBo(const NativeAdrenoAbiBoAlloc *request,
    NativeAdrenoAbiBoAllocReply *reply)
{
    const IOReturn status=allocBoInner(request,reply);
    if(status && request) {
        volatile uint32_t *stats=clientStats(stats_slot_);
        stats[2]=stats[2]+1;stats[3]=(uint32_t)status;stats[4]=(uint32_t)request->bytes;
    }
    if(entry_count_)noteLive(stats_slot_,liveObjects());
    return status;
}
IOReturn NativeAdrenoUserClient::allocBoInner(const NativeAdrenoAbiBoAlloc *request,
    NativeAdrenoAbiBoAllocReply *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;reply->handle=0;
    if(!open_)return kIOReturnNotReady;
    const uint64_t limit=maxBoBytes();
    if(!request->bytes || (request->bytes&4095) || request->bytes>limit ||
        request->align_log2<12 || request->align_log2>24 || request->contiguous>1)
        return kIOReturnBadArgument;
    Entry *entry=free();
    if(!entry)return kIOReturnNoResources;
    /* User BOs are write-combined for the CPU, as the GPU maps them non-cacheable: no per-submission cache maintenance.
     * int-147 kept them cacheable under IO coherence and mapped the GPU side write-back: the first Turnip IB executed zeros and the GPU hung
     * (the kernel's cacheable alias read zeros past the first line too). A coherent own BO needs a client that asks for a write-back view. */
    IOReturn status;
    if(request->contiguous) {
        /* Only a caller that needs one physical run gets the kernel's contiguous allocation (XNU scans physical memory for it).
         * Contiguous owned BOs use kernel-allocated pages (system() == false) whose userspace views map raw physical spans with
         * kIOMapInhibitCache in NativeAdrenoPublish.cpp::clientMemoryForType; keep them out of the owned-coherent WB-IS path
         * (and write-combined when WC is enabled) so CPU uncached/WC attributes always match GPU non-cacheable PTEs. */
        const bool contig_wc=native_adreno_wc_enabled!=0;
        status=entry->memory.allocate((size_t)request->bytes,output_bits_,true,(size_t)request->bytes);
        if(!status && contig_wc)status=entry->memory.makeWriteCombined();
    }
    else status=entry->memory.allocateSystem((size_t)request->bytes,output_bits_,(size_t)request->bytes,systemWriteCombined(),offered_pages_);
    if(status) {
        /* A failed allocation can leave quarantine behind; never reuse it. */
        clear(*entry);
        if(entry->memory.release()!=kIOReturnSuccess) {
            entry->used=true;entry->unreleasable=true;++live_;
        }
        return status==kIOReturnUnsupported?kIOReturnUnsupported:status;
    }
    publish(*entry);
    entry->mapped=0;entry->iova=0;entry->mapped_state=false;
    reply->handle=entry->handle;
    owned_bytes_+=entry->memory.bytes();if(owned_bytes_>owned_peak_)owned_peak_=owned_bytes_;
    {volatile uint32_t *b=native_adreno_client_bytes[stats_slot_<4?stats_slot_:4];b[0]=(uint32_t)(owned_bytes_>>20);b[1]=(uint32_t)(owned_peak_>>20);}
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::importBo(const NativeAdrenoAbiBoImport *request,void *task,
    NativeAdrenoAbiBoAllocReply *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;reply->handle=0;
    if(!open_)return kIOReturnNotReady;
    native_adreno_import_diag[0]=native_adreno_import_diag[0]+1;
    const uint64_t limit=maxBoBytes();
    if(!task || !request->address || ((request->address|request->bytes)&4095) || !request->bytes || request->bytes>limit) {
        noteImport(kIOReturnBadArgument,1,request->bytes,request->address);
        return kIOReturnBadArgument;
    }
    Entry *entry=free();
    if(!entry) {noteImport(kIOReturnNoResources,2,request->bytes,request->address);return kIOReturnNoResources;}
    const IOReturn status=entry->memory.importTask(task,request->address,(size_t)request->bytes,output_bits_,(size_t)request->bytes,
        offered_imported_);
    if(status) {
        noteImport(status,native_adreno_import_stage,request->bytes,request->address);
        clear(*entry);
        if(entry->memory.release()!=kIOReturnSuccess) {entry->used=true;entry->unreleasable=true;++live_;}
        return status;
    }
    publish(*entry);
    entry->mapped=0;entry->iova=0;entry->mapped_state=false;entry->imported=true;entry->imported_pid=proc_selfpid();
    reply->handle=entry->handle;
    native_adreno_import_live[0]=native_adreno_import_live[0]+1;
    {
        const unsigned slot=3+(gImportNext++%8)*4;
        native_adreno_import_live[slot]=request->address;native_adreno_import_live[slot+1]=(uint64_t)proc_selfpid()<<40|request->bytes;
        native_adreno_import_live[slot+2]=entry->handle;native_adreno_import_live[slot+3]=1;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::mapBo(const NativeAdrenoAbiBoMap *request,
    NativeAdrenoAbiBoMapReply *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;reply->iova=0;
    if(!open_)return kIOReturnNotReady;
    if(!(request->permissions&1) || (request->permissions&~3u) || request->writeback>1 ||
        (request->shareability!=2 && request->shareability!=3) ||
        (request->reserved&~NativeAdrenoMapFlagRequireUncached) ||
        (request->iova&4095))return kIOReturnBadArgument;
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    if(entry->mapped_state)return kIOReturnBusy;
    const uint64_t end=request->iova+entry->memory.bytes();
    if(window_bytes_ && (request->iova<window_start_ || end<request->iova || end>window_start_+window_bytes_)) {
        /* Per window: how often a mapping fell outside it, and the last one's size and end (MiB), for the boot log's [gpu windows] row. */
        const uint32_t slot=stats_slot_;
        if(slot<4) {
            native_adreno_window_overflow[slot][0]=native_adreno_window_overflow[slot][0]+1;
            native_adreno_window_overflow[slot][1]=uint32_t(entry->memory.bytes()>>10);
            native_adreno_window_overflow[slot][2]=uint32_t(end>>20);
        }
        return kIOReturnBadArgument;
    }
    uint64_t handle=0;
    /* Memory the owner maps read-only could only be pinned for reading: the GPU gets the read half of what was asked. */
    const unsigned permissions=entry->memory.readOnly()?(request->permissions&~2u):request->permissions;
    if(request->reserved&NativeAdrenoMapFlagRequireUncached) {
        if(!entry->memory.imported() || request->writeback!=0u || request->shareability!=2u || !(permissions&2u))
            return kIOReturnBadArgument;
        if(!entry->memory.ownerUncached())
            return kIOReturnUnsupported;
    }
    if(entry->memory.imported() && (permissions&2u) && request->writeback) {
        if(!importRwCoherentAllowed() || entry->memory.ownerUncached() || request->shareability!=3u)
            return kIOReturnBadArgument;
    }
    /* Never map an owner-uncached (WC/NC) IOSurface as write-back inner-shareable (WB-IS), even for RO imports. */
    if(entry->memory.imported() && entry->memory.ownerUncached() && request->writeback)
        return kIOReturnBadArgument;
    /* Contiguous owned BOs (!system()) are mapped kIOMapInhibitCache in clientMemoryForType: never map them
     * GPU WB-IS (writeback=1) even when ownedCoherent() is active, to avoid CPU-uncached vs GPU-WB-IS mismatch. */
    if(!entry->memory.imported() && !entry->memory.system() && request->writeback)
        return kIOReturnBadArgument;
    /* Imported memory is the owner's cacheable memory (IOSurfaces, no-copy buffers): once the board proved IO coherence, the GPU maps it
     * write-back inner-shareable (Linux's IOMMU_CACHE PTE) and the CPU caches over it need no maintenance. The GPU's own BOs stay
     * non-cacheable: their CPU view is write-combined, and a snoop could find a stale line of the kernel's cacheable alias. */
    /* Only memory the GPU never writes is mapped coherent by default: sysmem passes written through write-back inner-shareable mappings
     * stopped the GPU inside its end-of-pass cache clean (BR and BV idle at the clean events), while non-coherent mappings never did.
     * Owner-uncached (WC/NC) imports must NEVER be promoted to WB-IS (writeback=1, shareability=3). */
    const bool import_uncached=entry->memory.imported() && entry->memory.ownerUncached();
    const bool coherent=(entry->memory.imported() && native_adreno_io_coherent && !(permissions&2u) && !import_uncached) ||
        (!entry->memory.imported() && entry->memory.system() && ownedCoherent());
    const unsigned map_writeback=import_uncached?0u:(coherent?1u:request->writeback);
    const unsigned map_shareability=import_uncached?2u:(coherent?3u:request->shareability);
    const IOReturn status=vm_->map(&entry->memory,0,request->iova,permissions,
        map_writeback,map_shareability,&handle);
    if(status)return status;
    entry->mapped=handle;entry->iova=request->iova;entry->mapped_state=true;
    if(end>window_peak_)window_peak_=end;
    if(window_bytes_ && window_peak_>window_start_)clientStats(stats_slot_)[5]=(uint32_t)((window_peak_-window_start_)>>20);
    reply->iova=request->iova;
    return kIOReturnSuccess;
}
static void noteFreeRefused(bool imported,uint64_t handle,IOReturn status)
{
    if(!imported)return;
    native_adreno_import_live[1]=native_adreno_import_live[1]+1;native_adreno_import_live[2]=(uint32_t)status;noteImportState(handle,3);
}
IOReturn NativeAdrenoUserClient::freeBo(const NativeAdrenoAbiBoFree *request)
{
    native_adreno_trace_stage=1;
    if(!request)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    Entry *entry=find(request->handle);
    if(!entry)return kIOReturnBadArgument;
    if(entry->unreleasable) {noteFreeRefused(entry->imported,entry->handle,kIOReturnBusy);return kIOReturnBusy;}
    if(entry->mapping_leases) {noteFreeRefused(entry->imported,entry->handle,kIOReturnBusy);return kIOReturnBusy;}
    native_adreno_trace_stage=2;
    if(entry->mapped_state) {
        /* Completed jobs must not pin the buffer: retire what the CP has passed before the unmap decides. */
        submit_->retireCompleted(); /* a poisoned execbuf refuses and the unmap below stays refused too */
        native_adreno_trace_stage=3;
        const IOReturn unmap=vm_->unmap(entry->mapped);
        native_adreno_trace_stage=4;
        if(unmap) {noteFreeRefused(entry->imported,entry->handle,unmap);return unmap;}
        entry->mapped_state=false;entry->mapped=0;entry->iova=0;
    }
    const size_t bytes=entry->memory.bytes();
    /* Harden UBW4/UBWP/UBWC unpair before releasing backing memory (UniXNU/Adreno740 PR #48). */
    if(entry->imported && entry->memory.spanCount()) {
        const uint64_t pa=entry->memory.spans()[0].physical;
        if(entry->ubwc_comp_handle || entry->ubwc_comp_gen) {
            (void)clearUbwcCompanionPair(*entry,true);
        }
        if(entry->metadata_bytes==20u && memcmp(entry->metadata,"UBW4",4)==0) {
            native_adreno_clear_ubwc_surface(pa);
            memset(entry->metadata,0,sizeof(entry->metadata));
            entry->metadata_bytes=0u;
        } else if(entry->metadata_bytes==12u && memcmp(entry->metadata,"UBWP",4)==0) {
            bool invalidated=false;
            if(entry->ubwc_anchor_handle) {
                Entry *anchor=find(entry->ubwc_anchor_handle);
                if(anchor && anchor->ubwc_comp_handle==entry->handle &&
                   anchor->ubwc_comp_desc==entry->memory.importedDescriptor()) {
                    invalidated=clearUbwcCompanionPair(*anchor,true);
                }
            }
            if(!invalidated && entry->memory.importedDescriptor())
                native_adreno_clear_ubwc_by_companion(entry->memory.importedDescriptor());
            memset(entry->metadata,0,sizeof(entry->metadata));
            entry->metadata_bytes=0u;
            entry->ubwc_anchor_handle=0;
            entry->ubwc_anchor_pa=0;
        } else if(entry->metadata_bytes==4u && memcmp(entry->metadata,"UBWC",4)==0 &&
                  entry->memory.importedDescriptor()) {
            native_adreno_clear_ubwc_by_companion(entry->memory.importedDescriptor());
            memset(entry->metadata,0,sizeof(entry->metadata));
            entry->metadata_bytes=0u;
            entry->ubwc_anchor_handle=0;
            entry->ubwc_anchor_pa=0;
        }
    }
    /* Ephemeral 4 KiB anchor BOs are imported by link_scanout_address(), tagged
     * with UBWI/UBWC, and immediately freed; never evict gUbwcSlots/gDpuSeenPas
     * on a 4 KiB handle free. Full-size (> 4 KiB) imported anchor or companion
     * BOs always forget their PA on free (even if registered via a separate 4 KiB
     * anchor handle), preventing PA-reuse ABA without breaking in-place UBWC4. */
    const uint64_t forgetPa=(entry->imported && bytes>4096u && entry->memory.spanCount()>0)
        ?entry->memory.spans()[0].physical:0;
    const IOReturn release=
        (entry->imported && freed_imported_)?entry->memory.releaseImportedInto(freed_imported_):
        (freed_pages_?entry->memory.releaseSystemInto(freed_pages_):entry->memory.release());
    if(release) {noteFreeRefused(entry->imported,entry->handle,release);return release;}
    if(forgetPa)native_adreno_ubwc_forget_pa(forgetPa);
    if(!entry->imported) {
        owned_bytes_-=bytes<owned_bytes_?bytes:owned_bytes_;
        native_adreno_client_bytes[stats_slot_<4?stats_slot_:4][0]=(uint32_t)(owned_bytes_>>20);
    }
    if(entry->imported) {native_adreno_import_live[0]=native_adreno_import_live[0]-1;noteImportState(entry->handle,2);}
    clear(*entry);
    return kIOReturnSuccess;
}
/* The GPU priority this process's next submission takes: its queues' foreground value while it renders visible UI (any GPU role above
 * background), their background value otherwise. A process that never told us keeps the daemon's default (no ring choice). */
/* Which processes told the driver what (the newest 32): pid, foreground priority, background priority, the GPU role then, the time (ms of
 * the submission clock when the board gave one, else 0) and how many times this connection had told it before (0 the runtime's first call
 * at device open, later ones the process's own setGPUPriority:/setBackgroundGPUPriority: through the frontend). */
extern "C" {volatile uint32_t native_adreno_prio_log[32][6];volatile uint32_t native_adreno_prio_count;}
extern "C" uint64_t native_adreno_now_us(void) __attribute__((weak));
int32_t NativeAdrenoUserClient::submitPriority() const
{
    if(priority_foreground_<0 && priority_background_<0)return -1;
    const int32_t role=task_get_gpu_role(current_task());
    const bool background=role==PRIO_DARWIN_GPU_DENY || role==PRIO_DARWIN_GPU_BACKGROUND || role==PRIO_DARWIN_GPU_UTILITY;
    return background?(priority_background_>=0?priority_background_:priority_foreground_)
                     :(priority_foreground_>=0?priority_foreground_:priority_background_);
}
IOReturn NativeAdrenoUserClient::setPriority(uint32_t foreground,uint32_t background)
{
    if(!open_)return kIOReturnNotReady;
    if(foreground>5 || background>5 || foreground==3)return kIOReturnBadArgument;
    priority_foreground_=int32_t(foreground);
    priority_background_=int32_t(background);
    {
        const uint32_t n=native_adreno_prio_count;
        volatile uint32_t *row=native_adreno_prio_log[n&31];
        row[0]=uint32_t(proc_selfpid());row[1]=foreground;row[2]=background;row[3]=uint32_t(task_get_gpu_role(current_task()));
        row[4]=&native_adreno_now_us?uint32_t(native_adreno_now_us()/1000):0;row[5]=priority_told_;
        native_adreno_prio_count=n+1;
        if(priority_told_<0xffffffffu)++priority_told_;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::submitCommon(uint32_t buffer_count,const NativeAdrenoAbiSubmitBuffer *wire_buffers,
    uint64_t queue,uint64_t wait_fence,uint64_t wait_timeout_ns,
    const NativeAdrenoVmManifestAccess *manifest,size_t manifest_count,
    bool has_manifest,bool manifest_complete,bool manifest_has_cpu_tags,
    NativeAdrenoAbiSubmitReply *reply,const NativeAdrenoRingClock *clock)
{
    if(!wire_buffers || !reply)return kIOReturnBadArgument;reply->fence=0;
    if(!open_)return kIOReturnNotReady;
    if(!buffer_count || buffer_count>NativeAdrenoAbiMaxBuffers)return kIOReturnBadArgument;
    if(queue>=queue_capacity_ || !queues_[queue].active)
        return kIOReturnBadArgument;
    if(has_manifest && blocked_scanout_surface_)return kIOReturnBusy;
    if(wait_fence) {
        if(!clock || wait_fence>UINT32_MAX)return kIOReturnBadArgument;
        const uint32_t wait_us=wait_timeout_ns==0?0:
            (wait_timeout_ns>UINT64_C(0xffffffff)*1000u?0xffffffffu:
            (wait_timeout_ns<1000u?1u:(uint32_t)(wait_timeout_ns/1000)));
        const IOReturn waited=submit_->observeFence((uint32_t)wait_fence,clock,wait_us);
        if(waited)return waited;
    }
    NativeAdrenoSubmitBuffer *buffers=submit_buffers_;
    for(uint32_t i=0;i<buffer_count;++i) {
        const NativeAdrenoAbiSubmitBuffer &wire=wire_buffers[i];
        if(!wire.bytes || (wire.bytes&3))return kIOReturnBadArgument;
        Entry *entry=find(wire.handle);
        if(!entry || !entry->mapped_state)return kIOReturnBadArgument;
        buffers[i]={entry->mapped,wire.iova,(size_t)wire.bytes};
    }
    uint32_t fence=0;
    used_=true;
    ring_->useContext(context_);
    submit_->nextOwner(proc_selfpid());
    submit_->nextPriority(submitPriority());
    submit_->nextRole(task_get_gpu_role(current_task()));
    const IOReturn status=submit_->submit(vm_,buffers,buffer_count,queue_base_+queue,&fence,clock,
        manifest,manifest_count,has_manifest,manifest_complete,manifest_has_cpu_tags);
    submit_->noteSubmitPackShadow(queue_base_+queue,buffer_count,uint32_t(wait_fence),
        false,false,false,status!=kIOReturnSuccess);
    if(status)return status;
    reply->fence=fence;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::submit(const NativeAdrenoAbiSubmit *request,
    NativeAdrenoAbiSubmitReply *reply,const NativeAdrenoRingClock *clock)
{
    if(!request || request->reserved)return kIOReturnBadArgument;
    return submitCommon(request->buffer_count,request->buffers,request->queue,request->wait_fence,
        request->wait_timeout_ns,nullptr,0,false,false,false,reply,clock);
}
IOReturn NativeAdrenoUserClient::submitManifest(const NativeAdrenoAbiSubmitManifest *request,
    NativeAdrenoAbiSubmitReply *reply,const NativeAdrenoRingClock *clock)
{
    if(!request || request->base.reserved)return kIOReturnBadArgument;
    if(request->manifest_flags&~NativeAdrenoManifestKnownMask)return kIOReturnBadArgument;
    if(request->access_count>NativeAdrenoAbiMaxManifestAccesses)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    const bool complete=(request->manifest_flags&NativeAdrenoManifestHasManifest)!=0 &&
                        (request->manifest_flags&NativeAdrenoManifestComplete)!=0;
    const bool has_cpu_tags=(request->manifest_flags&NativeAdrenoManifestHasCpuTags)!=0;
    blocked_scanout_surface_=0;
    for(uint32_t i=0;i<request->access_count;++i) {
        const NativeAdrenoAbiSubmitAccess &wa=request->accesses[i];
        Entry *entry=find(wa.handle);
        if(!entry || !entry->mapped_state)return kIOReturnBadArgument;
        if((wa.pages_and_flags&NativeAdrenoAccessWrite) && !blocked_scanout_surface_ && entry->memory.imported()) {
            const uint64_t total=entry->memory.bytes();
            const uint64_t off_bytes=uint64_t(wa.offset_pages)<<12;
            if(off_bytes<total) {
                const uint32_t pages=wa.pages_and_flags&NativeAdrenoAccessPageCountMask;
                const uint64_t max_len=total-off_bytes;
                uint64_t len_bytes=pages?(uint64_t(pages)<<12):max_len;
                if(len_bytes>max_len)len_bytes=max_len;
                blocked_scanout_surface_=native_adreno_scanout_writer(entry->memory,off_bytes,len_bytes);
            }
        }
        manifest_accesses_[i]={entry->mapped,wa.offset_pages,wa.pages_and_flags,wa.cpu_tag};
    }
    return submitCommon(request->base.buffer_count,request->base.buffers,request->base.queue,
        request->base.wait_fence,request->base.wait_timeout_ns,
        manifest_accesses_,request->access_count,true,complete,has_cpu_tags,reply,clock);
}
IOReturn NativeAdrenoUserClient::submitManifestFlex(const void *input,size_t input_size,
    NativeAdrenoAbiSubmitReply *reply,const NativeAdrenoRingClock *clock)
{
    if(!input || input_size<sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) || !reply)
        return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    NativeAdrenoAbiSubmitManifestFlexHdr hdr{};
    memcpy(&hdr,input,sizeof(hdr));
    if(hdr.reserved)return kIOReturnBadArgument;
    if(!hdr.buffer_count || hdr.buffer_count>NativeAdrenoAbiMaxManifestFlexBuffers)
        return kIOReturnBadArgument;
    if(hdr.access_count>NativeAdrenoAbiMaxManifestFlexAccesses)return kIOReturnBadArgument;
    if(uint64_t(hdr.buffer_count)+uint64_t(hdr.access_count)>NativeAdrenoAbiMaxManifestFlexEntries)
        return kIOReturnBadArgument;
    const size_t expected_bytes=sizeof(NativeAdrenoAbiSubmitManifestFlexHdr)+
        (size_t(hdr.buffer_count)+size_t(hdr.access_count))*sizeof(NativeAdrenoAbiSubmitAccess);
    if(input_size!=expected_bytes)return kIOReturnBadArgument;
    if(hdr.manifest_flags&~NativeAdrenoManifestKnownMask)return kIOReturnBadArgument;
    const uint8_t *ptr=static_cast<const uint8_t *>(input)+sizeof(NativeAdrenoAbiSubmitManifestFlexHdr);
    memcpy(submit_request_.buffers,ptr,size_t(hdr.buffer_count)*sizeof(NativeAdrenoAbiSubmitBuffer));
    ptr+=size_t(hdr.buffer_count)*sizeof(NativeAdrenoAbiSubmitBuffer);
    blocked_scanout_surface_=0;
    for(uint32_t i=0;i<hdr.access_count;++i) {
        NativeAdrenoAbiSubmitAccess wa{};
        memcpy(&wa,ptr+size_t(i)*sizeof(NativeAdrenoAbiSubmitAccess),sizeof(wa));
        Entry *entry=find(wa.handle);
        if(!entry || !entry->mapped_state)return kIOReturnBadArgument;
        if((wa.pages_and_flags&NativeAdrenoAccessWrite) && !blocked_scanout_surface_ && entry->memory.imported()) {
            const uint64_t total=entry->memory.bytes();
            const uint64_t off_bytes=uint64_t(wa.offset_pages)<<12;
            if(off_bytes<total) {
                const uint32_t pages=wa.pages_and_flags&NativeAdrenoAccessPageCountMask;
                const uint64_t max_len=total-off_bytes;
                uint64_t len_bytes=pages?(uint64_t(pages)<<12):max_len;
                if(len_bytes>max_len)len_bytes=max_len;
                blocked_scanout_surface_=native_adreno_scanout_writer(entry->memory,off_bytes,len_bytes);
            }
        }
        manifest_accesses_[i]={entry->mapped,wa.offset_pages,wa.pages_and_flags,wa.cpu_tag};
    }
    const bool complete=(hdr.manifest_flags&NativeAdrenoManifestHasManifest)!=0 &&
                        (hdr.manifest_flags&NativeAdrenoManifestComplete)!=0;
    const bool has_cpu_tags=(hdr.manifest_flags&NativeAdrenoManifestHasCpuTags)!=0;
    native_adreno_manifest_stats[1]=native_adreno_manifest_stats[1]+1;
    return submitCommon(hdr.buffer_count,submit_request_.buffers,hdr.queue,hdr.wait_fence,
        hdr.wait_timeout_ns,manifest_accesses_,hdr.access_count,true,complete,has_cpu_tags,reply,clock);
}
IOReturn NativeAdrenoUserClient::getSurfaceGen(const NativeAdrenoAbiSurfaceGenQuery *request,
    NativeAdrenoAbiSurfaceGenReply *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;reply->surface_gen=0;
    if(!open_)return kIOReturnNotReady;
    Entry *entry=find(request->handle);
    if(!entry || !entry->mapped_state)return kIOReturnBadArgument;
    const IOReturn status=vm_->surfaceGen(entry->mapped,&reply->surface_gen);
    if(!status)native_adreno_manifest_stats[7]=native_adreno_manifest_stats[7]+1;
    return status;
}
IOReturn NativeAdrenoUserClient::attachTimer(const NativeAdrenoTimer *timer)
{
    if(!open_)return kIOReturnNotReady;
    if(!timer || timer_ )return kIOReturnBadArgument;
    timer_=timer;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::timestamp(NativeAdrenoAbiTimestamp *reply)
{
    if(!reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    if(!timer_)return kIOReturnUnsupported;
    return timer_->read(&reply->ticks);
}
IOReturn NativeAdrenoUserClient::attachDeviceInfo(const NativeAdrenoAbiDeviceInfo *info)
{
    if(!open_)return kIOReturnNotReady;
    if(!info || info_ || info->reserved || !info->chip_id || !info->va_size)return kIOReturnBadArgument;
    info_=info;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::deviceInfo(NativeAdrenoAbiDeviceInfo *reply)
{
    if(!reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    if(!info_)return kIOReturnUnsupported;
    *reply=*info_;
    if(window_bytes_){reply->va_start=window_start_;reply->va_size=window_bytes_;}
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::attachStatus(const NativeAdrenoStatus *status)
{
    if(!open_)return kIOReturnNotReady;
    if(!status || status_)return kIOReturnBadArgument;
    status_=status;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::status(NativeAdrenoAbiStatus *reply)
{
    if(!reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    if(!status_)return kIOReturnUnsupported;
    /* msm MSM_PARAM_FAULTS: the global count plus this client's own VM's (a hang its submission caused). */
    const NativeAdrenoStatusCounts counts=status_->counts();
    reply->faults=counts.faults+(vm_?vm_->faults():0);reply->suspends=counts.suspends;
    return kIOReturnSuccess;
}
size_t NativeAdrenoUserClient::inputSize(uint32_t method)
{
    switch(method) {
    case NativeAdrenoMethodQuery:
    case NativeAdrenoMethodGetTimestamp:
    case NativeAdrenoMethodGetStatus:
    case NativeAdrenoMethodGetDeviceInfo:return 0;
    case NativeAdrenoMethodBoAlloc:return sizeof(NativeAdrenoAbiBoAlloc);
    case NativeAdrenoMethodBoMap:return sizeof(NativeAdrenoAbiBoMap);
    case NativeAdrenoMethodBoImport:return sizeof(NativeAdrenoAbiBoImport);
    case NativeAdrenoMethodBoFree:return sizeof(NativeAdrenoAbiBoFree);
    case NativeAdrenoMethodSubmit:return sizeof(NativeAdrenoAbiSubmit);
    case NativeAdrenoMethodSetMetadata:
    case NativeAdrenoMethodGetMetadata:return sizeof(NativeAdrenoAbiMetadata);
    case NativeAdrenoMethodCreateQueue:
    case NativeAdrenoMethodCloseQueue:return sizeof(NativeAdrenoAbiQueue);
    case NativeAdrenoMethodBoCpuMap:return sizeof(NativeAdrenoAbiBoCpuMap);
    case NativeAdrenoMethodBoCpuUnmap:return sizeof(NativeAdrenoAbiBoCpuUnmap);
    case NativeAdrenoMethodWaitFence:return sizeof(NativeAdrenoAbiWaitFence);
    case NativeAdrenoMethodSubmitManifest:return sizeof(NativeAdrenoAbiSubmitManifest);
    case NativeAdrenoMethodGetSurfaceGen:return sizeof(NativeAdrenoAbiSurfaceGenQuery);
    case NativeAdrenoMethodSubmitManifestFlex:return sizeof(NativeAdrenoAbiSubmitManifestFlexHdr);
    default:return SIZE_MAX;
    }
}
size_t NativeAdrenoUserClient::outputSize(uint32_t method)
{
    switch(method) {
    case NativeAdrenoMethodQuery:return sizeof(NativeAdrenoAbiParams);
    case NativeAdrenoMethodBoAlloc:return sizeof(NativeAdrenoAbiBoAllocReply);
    case NativeAdrenoMethodBoMap:return sizeof(NativeAdrenoAbiBoMapReply);
    case NativeAdrenoMethodBoFree:return 0;
    case NativeAdrenoMethodSubmit:return sizeof(NativeAdrenoAbiSubmitReply);
    case NativeAdrenoMethodSubmitManifest:return sizeof(NativeAdrenoAbiSubmitReply);
    case NativeAdrenoMethodGetSurfaceGen:return sizeof(NativeAdrenoAbiSurfaceGenReply);
    case NativeAdrenoMethodSubmitManifestFlex:return sizeof(NativeAdrenoAbiSubmitReply);
    case NativeAdrenoMethodWaitFence:return 0;
    case NativeAdrenoMethodGetTimestamp:return sizeof(NativeAdrenoAbiTimestamp);
    case NativeAdrenoMethodGetStatus:return sizeof(NativeAdrenoAbiStatus);
    case NativeAdrenoMethodGetDeviceInfo:return sizeof(NativeAdrenoAbiDeviceInfo);
    case NativeAdrenoMethodGetMetadata:return sizeof(NativeAdrenoAbiMetadata);
    case NativeAdrenoMethodSetMetadata:return 0;
    case NativeAdrenoMethodCreateQueue:return sizeof(NativeAdrenoAbiQueueReply);
    case NativeAdrenoMethodCloseQueue:return 0;
    case NativeAdrenoMethodBoCpuMap:return sizeof(NativeAdrenoAbiBoCpuMapReply);
    case NativeAdrenoMethodBoCpuUnmap:return 0;
    case NativeAdrenoMethodBoImport:return sizeof(NativeAdrenoAbiBoAllocReply);
    default:return SIZE_MAX;
    }
}
IOReturn NativeAdrenoUserClient::dispatch(uint32_t method,const void *input,
    size_t input_size,void *output,size_t output_size,const NativeAdrenoRingClock *clock)
{
    struct Tally {
        uint32_t method;uint64_t began;IOReturn *result;const NativeAdrenoRingClock *clock;
        Tally(uint32_t m,IOReturn *r,const NativeAdrenoRingClock *c):method(m),began(c && c->now_us?c->now_us(c->cookie):0),result(r),clock(c) {}
        ~Tally() {
            if(method>=24)return;
            const uint64_t now=clock && clock->now_us?clock->now_us(clock->cookie):0;
            native_adreno_method_stats[method][0]=native_adreno_method_stats[method][0]+1;
            if(*result)native_adreno_method_stats[method][1]=native_adreno_method_stats[method][1]+1;
            native_adreno_method_stats[method][2]=(uint32_t)*result;
            native_adreno_method_stats[method][3]=native_adreno_method_stats[method][3]+(uint32_t)(now-began);
        }
    };
    /* The same clock times the VM's table transactions (the board service's probe never ran on this path, so nothing else installed it).
     * Copy by value: callers such as GpuPowerProbe::ucCall() pass a stack-allocated NativeAdrenoRingClock. */
    static NativeAdrenoRingClock vm_clock_copy{};
    if(clock && clock->now_us) {
        vm_clock_copy=*clock;
        native_adreno_vm_now_us=[]()->uint64_t{return vm_clock_copy.now_us?vm_clock_copy.now_us(vm_clock_copy.cookie):0;};
    }
    IOReturn tally_result=kIOReturnSuccess;
    Tally tally(method,&tally_result,clock);
    const size_t expected_in=inputSize(method),expected_out=outputSize(method);
    if(expected_in==SIZE_MAX || expected_out==SIZE_MAX)return tally_result=kIOReturnUnsupported;
    if(method==NativeAdrenoMethodSubmitManifestFlex) {
        if(input_size<sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) ||
           input_size>NativeAdrenoAbiMaxManifestFlexWireBytes ||
           ((input_size-sizeof(NativeAdrenoAbiSubmitManifestFlexHdr))%sizeof(NativeAdrenoAbiSubmitAccess))!=0 ||
           output_size!=expected_out)
            return tally_result=kIOReturnBadArgument;
    } else if(input_size!=expected_in || output_size!=expected_out) {
        return tally_result=kIOReturnBadArgument;
    }
    if((input_size && !input) || (expected_out && !output))return tally_result=kIOReturnBadArgument;
    IOReturn status=kIOReturnSuccess;
    switch(method) {
    case NativeAdrenoMethodQuery: {
        NativeAdrenoAbiParams reply{};
        status=query(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoAlloc: {
        NativeAdrenoAbiBoAlloc request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoAllocReply reply{};
        status=allocBo(&request,&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoImport:
        // Only the IOKit wrapper owns a caller task. Never return a stale handle
        // to a mailbox client attempting this task-bound selector.
        memset(output,0,sizeof(NativeAdrenoAbiBoAllocReply));
        status=kIOReturnUnsupported;
        break;
    case NativeAdrenoMethodBoMap: {
        NativeAdrenoAbiBoMap request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoMapReply reply{};
        status=mapBo(&request,&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        else {
            /* Why maps fail (int-135: 55 of 191, and the translator answers each as a device out-of-memory): status, count, and what the table
             * held and the failed request asked for the last time. */
            unsigned at=0;while(at<5 && native_adreno_map_fail[at][0] && native_adreno_map_fail[at][0]!=(uint32_t)status)++at;
            native_adreno_map_fail[at][0]=(uint32_t)status;native_adreno_map_fail[at][1]=native_adreno_map_fail[at][1]+1;
            native_adreno_map_fail[5][0]=vm_?(uint32_t)vm_->spanCount():0u;
            native_adreno_map_fail[5][1]=vm_?(uint32_t)vm_->objectCount():0u;
            native_adreno_map_fail[6][0]=(uint32_t)(request.iova>>12);native_adreno_map_fail[6][1]=(uint32_t)(request.handle);
        }
        break;
    }
    case NativeAdrenoMethodBoFree: {
        NativeAdrenoAbiBoFree request{};
        memcpy(&request,input,sizeof(request));
        status=freeBo(&request);
        break;
    }
    case NativeAdrenoMethodSubmit: {
        NativeAdrenoAbiSubmit &request=submit_request_;
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiSubmitReply reply{};
        status=submit(&request,&reply,clock);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodSubmitManifest: {
        NativeAdrenoAbiSubmitManifest &request=manifest_request_;
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiSubmitReply reply{};
        status=submitManifest(&request,&reply,clock);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodGetSurfaceGen: {
        NativeAdrenoAbiSurfaceGenQuery request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiSurfaceGenReply reply{};
        status=getSurfaceGen(&request,&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodSubmitManifestFlex: {
        NativeAdrenoAbiSubmitReply reply{};
        status=submitManifestFlex(input,input_size,&reply,clock);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodWaitFence: {
        NativeAdrenoAbiWaitFence request{};
        memcpy(&request,input,sizeof(request));
        status=waitFence(&request,clock);
        break;
    }
    case NativeAdrenoMethodGetDeviceInfo: {
        NativeAdrenoAbiDeviceInfo reply{};
        status=deviceInfo(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodGetTimestamp: {
        NativeAdrenoAbiTimestamp reply{};
        status=timestamp(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoCpuMap: {
        NativeAdrenoAbiBoCpuMap request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoCpuMapReply reply{};
        status=cpuMap(&request,&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoCpuUnmap: {
        NativeAdrenoAbiBoCpuUnmap request{};
        memcpy(&request,input,sizeof(request));
        status=cpuUnmap(&request);
        break;
    }
    case NativeAdrenoMethodCreateQueue: {
        NativeAdrenoAbiQueueReply reply{};
        status=createQueue(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodCloseQueue: {
        NativeAdrenoAbiQueue request{};
        memcpy(&request,input,sizeof(request));
        status=closeQueue(&request);
        break;
    }
    case NativeAdrenoMethodSetMetadata: {
        NativeAdrenoAbiMetadata request{};
        memcpy(&request,input,sizeof(request));
        status=setMetadata(&request);
        break;
    }
    case NativeAdrenoMethodGetMetadata: {
        NativeAdrenoAbiMetadata request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiMetadata reply{};
        status=getMetadata(&request,&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodGetStatus: {
        NativeAdrenoAbiStatus reply{};
        status=this->status(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    default:return kIOReturnUnsupported;
    }
    tally_result=status;
    return status;
}
IOReturn NativeAdrenoUserClient::cpuMap(const NativeAdrenoAbiBoCpuMap *request,
    NativeAdrenoAbiBoCpuMapReply *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    /* An imported BO is the caller's own memory, already mapped where it came from. */
    if(entry->memory.imported())return kIOReturnUnsupported;
    if(entry->mapping_leases==UINT32_MAX)return kIOReturnNoResources;
    ++entry->mapping_leases;
    reply->token=entry->token;reply->bytes=entry->memory.bytes();
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::checkCpuUnmap(const NativeAdrenoAbiBoCpuUnmap *request,uint32_t *leases_out) const
{
    if(leases_out)*leases_out=0;
    if(!request)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(request->reserved)return kIOReturnBadArgument;
    const Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable || !entry->token)return kIOReturnBadArgument;
    if(request->token!=entry->token)return kIOReturnBadArgument;
    if(!entry->mapping_leases)return kIOReturnBusy;
    if(leases_out)*leases_out=entry->mapping_leases;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::cpuUnmap(const NativeAdrenoAbiBoCpuUnmap *request)
{
    if(!request)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(request->reserved)return kIOReturnBadArgument;
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable || !entry->token)return kIOReturnBadArgument;
    if(request->token!=entry->token)return kIOReturnBadArgument;
    if(!entry->mapping_leases)return kIOReturnBusy;
    --entry->mapping_leases;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::createQueue(NativeAdrenoAbiQueueReply *reply)
{
    if(!reply)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    for(;;) {
        for(uint32_t i=1;i<queue_capacity_;++i)if(!queues_[i].active) {
            queues_[i]={i,true};
            reply->queue=i;
            return kIOReturnSuccess;
        }
        if(!growQueues())return kIOReturnNoMemory;
    }
}
IOReturn NativeAdrenoUserClient::closeQueue(const NativeAdrenoAbiQueue *request)
{
    if(!request)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(!request->queue || request->queue>=queue_capacity_)return kIOReturnBadArgument;
    Queue &queue=queues_[request->queue];
    if(!queue.active)return kIOReturnBadArgument;
    /* A queue must be drained by the caller before it disappears. Retire any fences the CP already
     * passed (clients using the lockless fence page do not call WaitFence first). */
    (void)submit_->retireCompleted();
    if(submit_->queueOutstanding(queue_base_+request->queue))
        return kIOReturnBusy;
    queue={};
    return kIOReturnSuccess;
}
static inline uint32_t readU32Le(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1])<<8) | (uint32_t(p[2])<<16) | (uint32_t(p[3])<<24);
}
static inline uint64_t readU64Le(const uint8_t *p)
{
    return uint64_t(readU32Le(p)) | (uint64_t(readU32Le(p+4))<<32);
}
static bool validUbwcScanoutLayout(uint32_t pixelOffset,uint32_t pixelPitch,uint32_t flagPitch,uint32_t totalBytes)
{
    return pixelOffset!=0 && (pixelOffset%4096u)==0 &&
           pixelPitch>=256u && (pixelPitch%256u)==0 && pixelPitch<=0xffffu &&
           flagPitch>=64u && (flagPitch%64u)==0 && flagPitch<=0xffffu &&
           totalBytes>pixelOffset;
}
IOReturn NativeAdrenoUserClient::setMetadata(const NativeAdrenoAbiMetadata *request)
{
    if(!request)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(request->reserved || request->bytes>NativeAdrenoAbiMetadataBytes)return kIOReturnBadArgument;
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    if(request->bytes>=4) {
        const uint8_t *p=reinterpret_cast<const uint8_t *>(request->text);
        /* Reject malformed lengths for reserved UBWC/DPU metadata magics before any generic storage fallback.
         * Note: "UBWI" accepts 12 B (UKE explicit companion invalidate) OR 20 B (MUYU in-place UBWC4). */
        const bool isUbw0=!memcmp(p,"UBW0",4);
        const bool isDpuq=!memcmp(p,"DPUQ",4);
        const bool isUbwr=!memcmp(p,"UBWR",4);
        const bool isUbwi=!memcmp(p,"UBWI",4);
        const bool isUbw4=!memcmp(p,"UBW4",4);
        const bool isUbwc=!memcmp(p,"UBWC",4);
        const bool isUbwp=!memcmp(p,"UBWP",4);
        const bool isUbwq=!memcmp(p,"UBWQ",4);
        if((isUbw0 && request->bytes!=4u) ||
           (isDpuq && request->bytes!=4u) ||
           (isUbwr && request->bytes!=12u) ||
           (isUbwi && request->bytes!=12u && request->bytes!=20u) ||
           (isUbw4 && request->bytes!=20u) ||
           (isUbwc && request->bytes!=28u) ||
           (isUbwp && request->bytes!=36u) ||
           (isUbwq && request->bytes!=28u)) {
            return kIOReturnBadArgument;
        }
        if(isUbw0) {
            if(!entry->imported || !entry->memory.spans() || !entry->memory.spanCount() ||
               !entry->memory.spans()[0].physical)return kIOReturnBadArgument;
            const uint64_t pa=entry->memory.spans()[0].physical;
            if(entry->metadata_bytes==20u &&
               (!memcmp(entry->metadata,"UBW4",4) || !memcmp(entry->metadata,"UBWI",4))) {
                native_adreno_clear_ubwc_surface(pa);
                native_adreno_ubwc_forget_pa(pa);
                memset(entry->metadata,0,sizeof(entry->metadata));
                entry->metadata_bytes=0u;
                entry->has_ubwc_reg=false;
            } else if(entry->ubwc_comp_handle || entry->ubwc_comp_gen) {
                /* Owned pair: invalidate only this client's exact (owner, anchor, desc, gen) tuple. */
                (void)clearUbwcCompanionPair(*entry,true);
            } else {
                /* Legacy unpair: clear unowned anchor entry without disturbing another client's owned pair. */
                native_adreno_clear_ubwc_by_anchor(pa);
                native_adreno_ubwc_forget_pa(pa);
                entry->has_ubwc_reg=false;
            }
            return kIOReturnSuccess;
        }
        if(isUbwq) {
            if(!entry->imported || !entry->memory.spans() || !entry->memory.spanCount() ||
               !entry->memory.spans()[0].physical)return kIOReturnBadArgument;
            if(!native_adreno_ubwc_companion_state_ready() || !native_adreno_dpu_ubwc_ready())
                return kIOReturnUnsupported;
            uint64_t compHandle=0;
            uint32_t meta[4]={};
            memcpy(&compHandle,request->text+4,sizeof(compHandle));
            memcpy(meta,request->text+12,sizeof(meta));
            Entry *comp=find(compHandle);
            if(!comp || comp==entry || comp->unreleasable || !comp->imported ||
               !comp->memory.spans() || !comp->memory.spanCount() || !comp->memory.spans()[0].physical ||
               comp->memory.spans()[0].physical==entry->memory.spans()[0].physical ||
               comp->memory.bytes()<meta[3]) {
                return kIOReturnBadArgument;
            }
            return native_adreno_ubwc_companion_ready(entry->memory.spans()[0].physical,
                                                      comp->memory.spans()[0].physical,
                                                      meta[3],meta[0],meta[1],meta[2])
                ?kIOReturnSuccess:kIOReturnNotFound;
        }
        if(isUbwi && request->bytes==12u) {
            if(!entry->imported || !entry->memory.spans() || !entry->memory.spanCount() ||
               !entry->memory.spans()[0].physical)return kIOReturnBadArgument;
            if(!native_adreno_ubwc_companion_state_ready())return kIOReturnUnsupported;
            uint64_t compGen=0;
            memcpy(&compGen,request->text+4,sizeof(compGen));
            if(!compGen)return kIOReturnBadArgument;
            if(!entry->ubwc_comp_handle || !entry->ubwc_comp_desc || entry->ubwc_comp_gen!=compGen)
                return kIOReturnNotFound;
            const uint64_t pa=entry->memory.spans()[0].physical;
            const bool invalidated=native_adreno_invalidate_ubwc_companion_owned(client_owner_id_,pa,entry->ubwc_comp_desc,compGen);
            (void)clearUbwcCompanionPair(*entry,false);
            return invalidated?kIOReturnSuccess:kIOReturnNotFound;
        }
        if(isUbwr) {
            if(!entry->imported || !entry->memory.spans() || !entry->memory.spanCount() ||
               !entry->memory.spans()[0].physical)return kIOReturnBadArgument;
            if(!native_adreno_ubwc_companion_state_ready() || !native_adreno_dpu_ubwc_ready())
                return kIOReturnUnsupported;
            uint64_t compGen=0;
            memcpy(&compGen,request->text+4,sizeof(compGen));
            if(!compGen)return kIOReturnBadArgument;
            if(!entry->ubwc_comp_handle || !entry->ubwc_comp_desc || entry->ubwc_comp_gen!=compGen)
                return kIOReturnNotFound;
            Entry *comp=find(entry->ubwc_comp_handle);
            if(!comp || !comp->imported || comp->ubwc_anchor_handle!=entry->handle ||
               comp->memory.importedDescriptor()!=entry->ubwc_comp_desc)
                return kIOReturnNotFound;
            return native_adreno_commit_ubwc_companion_owned(client_owner_id_,
                                                             entry->memory.spans()[0].physical,
                                                             entry->ubwc_comp_desc,compGen)
                ?kIOReturnSuccess:kIOReturnNotFound;
        }
        if(isUbwp) {
            if(!entry->imported || !entry->memory.spans() || !entry->memory.spanCount() ||
               !entry->memory.spans()[0].physical)return kIOReturnBadArgument;
            if(!native_adreno_ubwc_companion_state_ready() || !native_adreno_dpu_ubwc_ready())
                return kIOReturnUnsupported;
            uint64_t compHandle=0;
            uint32_t meta[4]={};
            uint64_t compGen=0;
            memcpy(&compHandle,request->text+4,sizeof(compHandle));
            memcpy(meta,request->text+12,sizeof(meta));
            memcpy(&compGen,request->text+28,sizeof(compGen));
            Entry *comp=find(compHandle);
            if(!compGen || !comp || comp==entry || comp->unreleasable || !comp->imported || comp->memory.readOnly() ||
               !comp->memory.importedDescriptor() || comp->memory.bytes()<meta[3] ||
               !comp->memory.spans() || !comp->memory.spanCount() || !comp->memory.spans()[0].physical ||
               comp->memory.spans()[0].physical==entry->memory.spans()[0].physical) {
                return kIOReturnBadArgument;
            }
            if(comp->ubwc_anchor_handle && comp->ubwc_anchor_handle!=entry->handle)
                return kIOReturnBusy;
            if(anchorAliasPaired(entry,entry->memory.spans()[0].physical))
                return kIOReturnBusy;
            if(entry->ubwc_comp_gen==compGen && entry->ubwc_comp_desc &&
               entry->ubwc_comp_desc!=comp->memory.importedDescriptor()) {
                return kIOReturnBadArgument;
            }
            const uint64_t anchorPa=entry->memory.spans()[0].physical;
            void *const compDesc=comp->memory.importedDescriptor();
            if(!native_adreno_note_ubwc_companion_pending_owned(client_owner_id_,anchorPa,compDesc,
                                                                meta[3],meta[0],meta[1],meta[2],compGen))
                return kIOReturnNoResources;
            if(entry->ubwc_comp_handle || entry->ubwc_comp_gen)
                (void)clearUbwcCompanionPair(*entry,false);
            if(comp->metadata_bytes==20u && memcmp(comp->metadata,"UBW4",4)==0 && comp->memory.spanCount()) {
                native_adreno_clear_ubwc_surface(comp->memory.spans()[0].physical);
            }
            memset(comp->metadata,0,sizeof(comp->metadata));
            memcpy(comp->metadata,"UBWP",4);
            memcpy(comp->metadata+4,&compGen,sizeof(compGen));
            comp->metadata_bytes=12u;
            comp->ubwc_anchor_handle=entry->handle;
            comp->ubwc_anchor_pa=anchorPa;
            entry->ubwc_comp_handle=comp->handle;
            entry->ubwc_comp_desc=compDesc;
            entry->ubwc_comp_gen=compGen;
            return kIOReturnSuccess;
        }
        if(isDpuq) {
            if(!entry->memory.imported() || !entry->memory.spanCount() ||
               !entry->memory.spans()[0].physical)return kIOReturnBadArgument;
            if(!native_adreno_dpu_pa_seen(entry->memory.spans()[0].physical))
                return kIOReturnNotFound;
            memcpy(entry->metadata,request->text,request->bytes);
            entry->metadata_bytes=request->bytes;
            return kIOReturnSuccess;
        }
        if(isUbwc) {
            if(!entry->memory.imported() || !entry->memory.spanCount() ||
               !entry->memory.spans()[0].physical)return kIOReturnBadArgument;
            const uint64_t compHandle=readU64Le(p+4);
            const uint32_t pixelOffset=readU32Le(p+12);
            const uint32_t pixelPitch=readU32Le(p+16);
            const uint32_t flagPitch=readU32Le(p+20);
            const uint32_t totalBytes=readU32Le(p+24);
            if(!validUbwcScanoutLayout(pixelOffset,pixelPitch,flagPitch,totalBytes))return kIOReturnBadArgument;
            Entry *comp=find(compHandle);
            if(!comp || comp==entry || comp->unreleasable || !comp->memory.imported() ||
               !comp->memory.spanCount() || !comp->memory.spans()[0].physical ||
               !comp->memory.importedDescriptor() || comp->memory.bytes()<totalBytes)
                return kIOReturnBadArgument;
            const uint64_t anchorPa=entry->memory.spans()[0].physical;
            if(anchorAliasPaired(entry,anchorPa))return kIOReturnBusy;
            const IOReturn st=native_adreno_ubwc_register_companion(
                anchorPa,
                comp->memory.importedDescriptor(),
                comp->memory.spans()[0].physical,
                pixelOffset,pixelPitch,flagPitch,totalBytes);
            if(st)return st;
            if(entry->ubwc_comp_handle || entry->ubwc_comp_gen)
                (void)clearUbwcCompanionPair(*entry,false);
            if(comp->metadata_bytes==20u && memcmp(comp->metadata,"UBW4",4)==0 && comp->memory.spanCount()) {
                native_adreno_clear_ubwc_surface(comp->memory.spans()[0].physical);
            }
            if(entry->memory.bytes()>4096u)entry->has_ubwc_reg=true;
            comp->has_ubwc_reg=true;
            comp->ubwc_anchor_handle=0;
            comp->ubwc_anchor_pa=0;
            memcpy(entry->metadata,request->text,request->bytes);
            entry->metadata_bytes=request->bytes;
            return kIOReturnSuccess;
        }
        if(isUbwi) {
            /* 20-byte MUYU in-place UBWC4 registration. */
            if(!entry->memory.imported() || !entry->memory.spanCount() ||
               !entry->memory.spans()[0].physical)return kIOReturnBadArgument;
            const uint32_t pixelOffset=readU32Le(p+4);
            const uint32_t pixelPitch=readU32Le(p+8);
            const uint32_t flagPitch=readU32Le(p+12);
            const uint32_t totalBytes=readU32Le(p+16);
            if(!validUbwcScanoutLayout(pixelOffset,pixelPitch,flagPitch,totalBytes) ||
               (entry->memory.bytes()!=4096u && entry->memory.bytes()<totalBytes))
                return kIOReturnBadArgument;
            const IOReturn st=native_adreno_ubwc_register_inplace(
                entry->memory.spans()[0].physical,
                pixelOffset,pixelPitch,flagPitch,totalBytes);
            if(st)return st;
            if(entry->memory.bytes()>4096u)entry->has_ubwc_reg=true;
            memcpy(entry->metadata,request->text,request->bytes);
            entry->metadata_bytes=request->bytes;
            return kIOReturnSuccess;
        }
        if(isUbw4) {
            if(!entry->imported || entry->memory.readOnly() || !entry->memory.spanCount() ||
               !entry->memory.spans()[0].physical)return kIOReturnBadArgument;
            if(!native_adreno_dpu_ubwc_ready())return kIOReturnUnsupported;
            uint32_t meta[4]={};
            memcpy(meta,request->text+4,sizeof(meta));
            if(meta[3]>entry->memory.bytes())return kIOReturnBadArgument;
            if(entry->metadata_bytes==20u && !memcmp(entry->metadata,"UBW4",4)) {
                return !memcmp(entry->metadata,request->text,20u)?kIOReturnSuccess:kIOReturnBusy;
            }
            if(!native_adreno_note_ubwc_surface(entry->memory.spans()[0].physical,
                                                meta[3],meta[0],meta[1],meta[2]))
                return kIOReturnNoResources;
            memcpy(entry->metadata,request->text,request->bytes);
            entry->metadata_bytes=request->bytes;
            return kIOReturnSuccess;
        }
    }
    if(entry->imported && ((entry->metadata_bytes==20u && !memcmp(entry->metadata,"UBW4",4)) ||
                           (entry->metadata_bytes==4u && !memcmp(entry->metadata,"UBWC",4)) ||
                           (entry->metadata_bytes==12u && !memcmp(entry->metadata,"UBWP",4)))) {
        return entry->metadata_bytes==request->bytes && !memcmp(entry->metadata,request->text,request->bytes)
            ?kIOReturnSuccess:kIOReturnBusy;
    }
    if(request->bytes)memcpy(entry->metadata,request->text,request->bytes);
    entry->metadata_bytes=request->bytes;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::getMetadata(const NativeAdrenoAbiMetadata *request,
    NativeAdrenoAbiMetadata *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;
    /* Snapshot the request so an in/out alias is still well defined. */
    const uint64_t handle=request->handle;
    const uint32_t asked=request->bytes;
    const uint32_t reserved=request->reserved;
    *reply={};
    if(!open_)return kIOReturnNotReady;
    if(reserved || asked>NativeAdrenoAbiMetadataBytes)return kIOReturnBadArgument;
    Entry *entry=find(handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    if(asked<entry->metadata_bytes)return kIOReturnBadArgument;
    reply->handle=entry->handle;reply->bytes=entry->metadata_bytes;
    if(entry->metadata_bytes)memcpy(reply->text,entry->metadata,entry->metadata_bytes);
    return kIOReturnSuccess;
}
extern "C" {volatile uint64_t native_uke_wait_classes[17];volatile uint64_t native_uke_wait_procs[9][6];volatile char native_uke_wait_names[8][16];
uint32_t native_uke_wait_claimed[8];}
extern "C" void proc_selfname(char *,int);
IOReturn NativeAdrenoUserClient::waitFence(const NativeAdrenoAbiWaitFence *request,
    const NativeAdrenoRingClock *clock)
{
    if(!request || !clock)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(!request->fence || request->fence>UINT32_MAX)return kIOReturnBadArgument;
    const uint32_t timeout_us=request->timeout_ns==0?0:
        (request->timeout_ns>UINT64_C(0xffffffff)*1000u?0xffffffffu:
        (request->timeout_ns<1000u?1u:(uint32_t)(request->timeout_ns/1000)));
    /* uke (2026-11-07): half of all waits ended in timeout (M42: 9175 of 18332). Which kind: per requested timeout class (0 = a status poll,
     * up to 1 ms, up to 20 ms, longer) the waits that completed and those that timed out, and the microseconds each class spent here, so
     * the log tells polls from real stalls. [0..3] completed, [4..7] timed out, [8..11] us completed, [12..15] us timed out, [16] longest us. */
    const unsigned cls=timeout_us==0?0:timeout_us<=1000?1:timeout_us<=20000?2:3;
    const uint64_t began=clock->now_us?clock->now_us(clock->cookie):0;
    const IOReturn status=submit_->wait((uint32_t)request->fence,clock,timeout_us);
    const uint64_t took=clock->now_us?clock->now_us(clock->cookie)-began:0;
    const unsigned slot=status==kIOReturnTimeout?4u:0u;
    native_uke_wait_classes[slot+cls]=native_uke_wait_classes[slot+cls]+1;
    native_uke_wait_classes[8+slot+cls]=native_uke_wait_classes[8+slot+cls]+took;
    if(took>native_uke_wait_classes[16])native_uke_wait_classes[16]=took;
    /* Who waits: the first 8 processes by name; the rest go to slot 8 ("other"). Words per slot: polls, polls timed out, waits, waits
     * timed out, us in waits, longest us. Diagnostic only: concurrent updates may lose a count. */
    {
        char name[16]={};proc_selfname(name,sizeof name);
        unsigned at=8;
        for(unsigned i=0;i<8;++i) {
            if(native_uke_wait_names[i][0] && !strncmp((const char *)native_uke_wait_names[i],name,sizeof name)) {at=i;break;}
            if(!native_uke_wait_names[i][0]) {
                uint32_t expected=0;
                if(__atomic_compare_exchange_n(&native_uke_wait_claimed[i],&expected,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
                    memcpy((void *)native_uke_wait_names[i],name,sizeof name);at=i;break;
                }
            }
        }
        volatile uint64_t *w=native_uke_wait_procs[at];
        const bool poll=timeout_us==0,out=status==kIOReturnTimeout;
        if(poll) {w[0]=w[0]+1;if(out)w[1]=w[1]+1;}
        else {w[2]=w[2]+1;if(out)w[3]=w[3]+1;w[4]=w[4]+took;if(took>w[5])w[5]=took;}
    }
    return status;
}
