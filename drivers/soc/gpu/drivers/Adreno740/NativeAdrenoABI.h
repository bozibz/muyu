/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_ABI_H
#define NATIVE_ADRENO_ABI_H
#include <stddef.h>
#include <stdint.h>

/* Versioned kernel/user-client wire ABI for the native Adreno driver. This is
 * NOT the Metal, IOKit or Turnip ABI and it does not describe an ioctl. The
 * IOKit service will copy exactly these fixed-size records across its external
 * methods. All fields are little endian; both participants are ARM64. Every
 * array is inside one fixed record so a caller cannot pass a length that
 * disagrees with the storage. Unknown versions, methods and flags are refused
 * rather than ignored. */
enum {
    NativeAdrenoAbiVersion = 2,
    NativeAdrenoAbiMaxBuffers = 128,   /* a frame's IBs in one submission (Turnip splits a larger one) */
    NativeAdrenoMethodQuery = 1,
    NativeAdrenoMethodBoAlloc = 2,
    NativeAdrenoMethodBoMap = 3,
    NativeAdrenoMethodBoFree = 4,
    NativeAdrenoMethodSubmit = 5,
    NativeAdrenoMethodWaitFence = 6,
    NativeAdrenoMethodGetTimestamp = 7,
    NativeAdrenoMethodGetStatus = 8,
    NativeAdrenoMethodSetMetadata = 9,
    NativeAdrenoMethodGetMetadata = 10,
    NativeAdrenoMethodCreateQueue = 11,
    NativeAdrenoMethodCloseQueue = 12,
    NativeAdrenoMethodBoCpuMap = 13,
    NativeAdrenoMethodBoCpuUnmap = 14,
    NativeAdrenoMethodGetDeviceInfo = 15,
    NativeAdrenoMethodBoImport = 16,
    NativeAdrenoMethodSetPriority = 17,
    NativeAdrenoMethodNote = 18,
    NativeAdrenoMethodSubmitManifest = 19,
    NativeAdrenoMethodGetSurfaceGen = 20,
    NativeAdrenoMethodSubmitManifestFlex = 21,
    NativeAdrenoAbiMaxManifestAccesses = 40,
    NativeAdrenoAbiMaxManifestFlexBuffers = 32,
    NativeAdrenoAbiMaxManifestFlexAccesses = 160,
    NativeAdrenoAbiMaxManifestFlexEntries = 168,
    NativeAdrenoAbiMaxManifestFlexWireBytes = 4080,
    NativeAdrenoAbiMetadataBytes = 64
};
enum : uint32_t {
    NativeAdrenoTunnelProbeMethod = 0xffffffffu,
    NativeAdrenoTunnelTableCount = 21u,
    NativeAdrenoTunnelHandoffBase = 0x7000u,
    NativeAdrenoTunnelHandoffLast = 0x7003u,
    NativeAdrenoTunnelExportMethod = 0x7100u,
    NativeAdrenoTunnelTraceMethod = 0x7102u
};
/* Tunnel gate shared with AGXDeviceUserClient::externalMethod so tunnel calls
 * cannot bypass handoffOnly_ restrictions or table[] bounds. */
static inline bool nativeAdrenoTunnelAllowed(bool handoffOnly,bool isCompositor,uint32_t method,size_t tableCount)
{
    if(method==NativeAdrenoTunnelProbeMethod)return true;
    if(handoffOnly) {
        if(method==NativeAdrenoMethodSetPriority)return true;
        if(method==NativeAdrenoMethodSetMetadata && isCompositor)return true;
        if(method>=NativeAdrenoTunnelHandoffBase && method<=NativeAdrenoTunnelHandoffLast)return true;
        if(method==NativeAdrenoTunnelExportMethod || method==NativeAdrenoTunnelTraceMethod)return true;
        return false;
    }
    if(method>=1u && method<=tableCount)return true;
    if(method>=NativeAdrenoTunnelHandoffBase && method<=NativeAdrenoTunnelHandoffLast)return true;
    if(method==NativeAdrenoTunnelExportMethod || method==NativeAdrenoTunnelTraceMethod)return true;
    return false;
}
struct NativeAdrenoAbiParams {
    uint32_t abi_version;
    uint32_t input_bits;          /* GPU VA bits below 2^input_bits */
    uint32_t output_bits;         /* physical address bits */
    uint32_t flags;               /* NativeAdrenoParamsHostImport or zero */
    uint64_t max_bo_bytes;
};
enum {
    NativeAdrenoParamsHostImport = 1,  /* BoImport pins the caller's own pages (an IOSurface's) as a BO */
    NativeAdrenoParamsOwnedCoherent = 2, /* BOs are cacheable for the CPU and mapped write-back inner-shareable for the GPU (IO coherence): map them with the default cache mode, not write-combined */
    NativeAdrenoParamsMemoryPressure = 4,  /* now: the system could not give the last user BO its memory; give cached BOs back */
    NativeAdrenoParamsSubmitManifest = 8,
    NativeAdrenoParamsSubmitManifestSeed = 16,
    NativeAdrenoParamsStatusPage = 32,     /* RO shared 'STAT' page (NativeAdrenoSharedStatus) available via clientMemoryForType */
    NativeAdrenoParamsSubmitManifestFlex = 64,
    NativeAdrenoParamsImportRwCoherent = 128,   /* Client VM_WIMG_DEFAULT RW imports may request WB-IS coherent map (non-compositor) */
    NativeAdrenoParamsImportUncachedProbe = 256, /* BoMap reserved = NativeAdrenoMapFlagRequireUncached succeeds iff imported pages are kernel-verified ownerUncached */
    NativeAdrenoParamsScanoutCancelReturn = 512, /* Methods 19/21 return kIOReturnAborted (0xe00002eb) ONLY on pre-submission scanout/sleep-cancel rejection (zero new GPU fence issued) */
    NativeAdrenoParamsDpuUbwcModeShift = 10,    /* bits 10..11: DPU UBWC 4.0 scanout mode (0=off, 1=apps, 2=all) */
    NativeAdrenoParamsDpuUbwcModeMask = 3,
    NativeAdrenoParamsUbwcCompanionState = 4096 /* SetMetadata accepts 36B "UBWP" / 12B "UBWR" / 12B "UBWI" / 28B "UBWQ" explicit UBWC companion state protocol */
};
/* Pre-submission scanout/sleep-cancel return code from methods 19/21 (SubmitManifest /
 * SubmitManifestFlex) when NativeAdrenoParamsScanoutCancelReturn is advertised. Matches
 * kIOReturnAborted (0xe00002eb / -536870165); guarantees zero new GPU fence was issued. */
#if defined(__cplusplus)
static constexpr int32_t NativeAdrenoScanoutCancelStatus = static_cast<int32_t>(0xe00002ebu);
#else
#define NativeAdrenoScanoutCancelStatus ((int32_t)0xe00002eb)
#endif
struct NativeAdrenoAbiBoAlloc {
    uint64_t bytes;               /* 4KiB multiple, <= max_bo_bytes */
    uint32_t align_log2;          /* 12..24 */
    uint32_t contiguous;          /* 1 requires one raw physical span */
};
struct NativeAdrenoAbiBoAllocReply {
    uint64_t handle;              /* opaque to userspace, nonzero */
};
/* Pins [address, address + bytes) of the CALLING task and makes it a BO (reply: NativeAdrenoAbiBoAllocReply). The pages stay wired
 * until BoFree; they keep the caller's own CPU mapping and cache mode, so the caller cleans its caches before GPU use and invalidates
 * them after GPU writes (the GPU maps them non-cacheable). An imported BO has no CPU-map token. */
struct NativeAdrenoAbiBoImport {
    uint64_t address;             /* 4KiB aligned */
    uint64_t bytes;               /* 4KiB multiple, <= max_bo_bytes */
};
enum {
    NativeAdrenoMapFlagRequireUncached = 1 /* reserved bit0: map RW non-coherent import iff every page is ownerUncached, else kIOReturnUnsupported */
};
struct NativeAdrenoAbiBoMap {
    uint64_t handle;
    uint64_t iova;                /* 4KiB aligned, inside the mounted aperture */
    uint32_t permissions;         /* bit0 read, bit1 write; read required */
    uint32_t writeback;           /* 0 normal non-coherent, 1 WB/WA */
    uint32_t shareability;        /* 2 outer, 3 inner */
    uint32_t reserved;            /* NativeAdrenoMapFlag* or zero */
};
struct NativeAdrenoAbiBoMapReply {
    uint64_t iova;
};
struct NativeAdrenoAbiBoFree {
    uint64_t handle;
};
struct NativeAdrenoAbiSubmitBuffer {
    uint64_t handle;
    uint64_t iova;
    uint64_t bytes;               /* 4-byte multiple, dword count = bytes/4 */
};
struct NativeAdrenoAbiSubmit {
    uint32_t buffer_count;        /* 1..NativeAdrenoAbiMaxBuffers */
    uint32_t reserved;            /* zero */
    uint64_t queue;               /* open queue; 0 is created by open() */
    uint64_t wait_fence;          /* zero or an earlier fence of this client */
    uint64_t wait_timeout_ns;     /* used only when wait_fence is nonzero */
    NativeAdrenoAbiSubmitBuffer buffers[NativeAdrenoAbiMaxBuffers];
};
struct NativeAdrenoAbiMetadata {
    uint64_t handle;              /* object identity */
    uint32_t bytes;               /* set: length; get: requested capacity */
    uint32_t reserved;            /* zero */
    char text[NativeAdrenoAbiMetadataBytes]; /* raw bytes, not NUL terminated */
};
struct NativeAdrenoAbiSubmitReply {
    uint64_t fence;               /* nonzero CP timestamp value */
};
struct NativeAdrenoAbiWaitFence {
    uint64_t fence;
    uint64_t timeout_ns;          /* 0 polls once */
};
struct NativeAdrenoAbiTimestamp {
    uint64_t ticks;               /* GPU always-on counter value */
};
struct NativeAdrenoAbiBoCpuMap {
    uint64_t handle;
};
struct NativeAdrenoAbiBoCpuMapReply {
    uint32_t token;               /* clientMemoryForType selector */
    uint32_t reserved;            /* zero */
    uint64_t bytes;               /* bytes the mapping covers */
};
struct NativeAdrenoAbiBoCpuUnmap {
    uint64_t handle;
    uint32_t token;               /* exactly the token returned by map */
    uint32_t reserved;            /* zero */
};
/* The GPU priorities the process's Metal queues asked for, in Metal's numbering (MTLGPUPriority: 0 high, 1 normal, 2 low, 3 disabled,
 * 4 normal-high, 5 real-time; the strongest of its queues): foreground while the process renders visible UI, background otherwise (its
 * GPU role, task_get_gpu_role). A new connection has normal and disabled, a new Metal queue's values. */
struct NativeAdrenoAbiPriority {
    uint32_t foreground;          /* 0..5, 3 refused */
    uint32_t background;          /* 0..5 */
};
/* A note a process leaves in the kernel's log (the board's export writes it as a row of kernel.rings.txt), for what only the process knows
 * and has no file of its own to put it in (a sandboxed extension): its slow render passes and the pipelines it made or was refused.
 * kind 1 pass, 2 pipeline; the words are the kind's record (NativeAdrenoNotePass, NativeAdrenoNotePipeline in the frontend). */
enum { NativeAdrenoNoteWords = 30, NativeAdrenoNotePass = 1, NativeAdrenoNotePipeline = 2 };
struct NativeAdrenoAbiNote {
    uint32_t kind;
    uint32_t count;               /* words used, <= NativeAdrenoNoteWords */
    uint32_t words[NativeAdrenoNoteWords];
};
struct NativeAdrenoAbiQueue {
    uint64_t queue;               /* zero for create, an open id for close */
};
struct NativeAdrenoAbiQueueReply {
    uint64_t queue;               /* nonzero id of the created queue */
};
struct NativeAdrenoAbiStatus {
    uint64_t faults;              /* monotonic; change means context lost */
    uint64_t suspends;            /* monotonic suspend/reset count */
};
/* Fixed facts of the mounted GPU that the Vulkan driver needs and cannot derive: all come from the board code, which takes
 * them from the pinned sources (a6xx catalog, UBWC config, the programmed UCHE ranges), never from a guess. */
enum {
    NativeAdrenoDeviceClientIova = 1,     /* flags: the client chooses BO addresses (BoMap iova) */
    NativeAdrenoDeviceCachedCoherent = 2  /* flags: unused until IO-coherent BO memory exists */
};
struct NativeAdrenoAbiDeviceInfo {
    uint32_t chip_id;             /* ADRENO_CHIPID, e.g. 0x43050a01 */
    uint32_t gmem_bytes;
    uint64_t gmem_base;           /* UCHE GMEM window start (GPU address) */
    uint64_t uche_trap_base;
    uint64_t va_start;            /* first GPU address the client may map */
    uint64_t va_size;
    uint32_t highest_bank_bit;
    uint32_t ubwc_swizzle;        /* bit0 level 1, bit1 level 2, bit2 level 3 */
    uint32_t macrotile_mode;      /* 0 four channel, 1 eight channel */
    uint32_t ubwc_version;        /* encoder version, 4 for UBWC 4.0 */
    uint32_t flags;
    uint32_t reserved;            /* zero */
};
enum : uint32_t {
    NativeAdrenoStatusPageType = 0x53544154u,     /* 'STAT' */
    NativeAdrenoStatusPageMagic = 0x41445253u,    /* 'ADRS' */
    NativeAdrenoStatusPageVersion = 1u,
    NativeAdrenoStatusFlagIrqRetire = 1u << 0,
    NativeAdrenoStatusFlagPoisoned = 1u << 1,
    NativeAdrenoStatusFlagPreemption = 1u << 2
};
struct NativeAdrenoSharedStatus {
    uint32_t magic, version, seq, flags;
    uint32_t submitted, global_retired;
    uint32_t ring_retired[2];
    uint32_t fault_epoch, suspends, recovery_epoch;
    uint32_t reserved[5];
};
enum : uint32_t {
    NativeAdrenoManifestHasManifest = 1u << 0,
    NativeAdrenoManifestComplete = 1u << 1,
    NativeAdrenoManifestHasCpuTags = 1u << 2,
    NativeAdrenoManifestReasonShift = 8u,
    NativeAdrenoManifestReasonMask = 0xFFu,
    NativeAdrenoManifestKnownMask = NativeAdrenoManifestHasManifest | NativeAdrenoManifestComplete |
                                    NativeAdrenoManifestHasCpuTags |
                                    (NativeAdrenoManifestReasonMask << NativeAdrenoManifestReasonShift),
    NativeAdrenoAccessPageCountMask = 0x3FFFFFFFu,
    NativeAdrenoAccessRead = 1u << 30,
    NativeAdrenoAccessWrite = 1u << 31
};
struct NativeAdrenoAbiSubmitAccess {
    uint64_t handle;
    uint32_t offset_pages;
    uint32_t pages_and_flags;
    uint64_t cpu_tag;
};
struct NativeAdrenoAbiSubmitManifest {
    NativeAdrenoAbiSubmit base;
    uint32_t manifest_flags;
    uint32_t access_count;
    uint64_t manifest_seq;
    NativeAdrenoAbiSubmitAccess accesses[NativeAdrenoAbiMaxManifestAccesses];
};
struct NativeAdrenoAbiSubmitManifestFlexHdr {
    uint32_t buffer_count;
    uint32_t access_count;
    uint32_t manifest_flags;
    uint32_t reserved;
    uint64_t queue;
    uint64_t wait_fence;
    uint64_t wait_timeout_ns;
    uint64_t manifest_seq;
};
struct NativeAdrenoAbiSurfaceGenQuery {
    uint64_t handle;
};
struct NativeAdrenoAbiSurfaceGenReply {
    uint64_t surface_gen;
};
#if defined(__cplusplus)
static_assert(sizeof(NativeAdrenoSharedStatus) == 64, "ABI shared status layout");
static_assert(sizeof(NativeAdrenoAbiDeviceInfo) == 64, "ABI device info layout");
static_assert(sizeof(NativeAdrenoAbiParams) == 24, "ABI params layout");
static_assert(sizeof(NativeAdrenoAbiBoAlloc) == 16, "ABI alloc layout");
static_assert(sizeof(NativeAdrenoAbiBoMap) == 32, "ABI map layout");
static_assert(sizeof(NativeAdrenoAbiBoImport) == 16, "ABI import layout");
static_assert(sizeof(NativeAdrenoAbiSubmitBuffer) == 24, "ABI buffer layout");
static_assert(sizeof(NativeAdrenoAbiSubmit) == 32 + 24 * NativeAdrenoAbiMaxBuffers, "ABI submit layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuMap) == 8, "ABI cpu map layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuMapReply) == 16, "ABI cpu map reply layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuUnmap) == 16, "ABI cpu unmap layout");
static_assert(sizeof(NativeAdrenoAbiQueue) == 8, "ABI queue layout");
static_assert(sizeof(NativeAdrenoAbiQueueReply) == 8, "ABI queue reply layout");
static_assert(sizeof(NativeAdrenoAbiMetadata) == 80, "ABI metadata layout");
static_assert(sizeof(NativeAdrenoAbiWaitFence) == 16, "ABI wait layout");
static_assert(sizeof(NativeAdrenoAbiTimestamp) == 8, "ABI timestamp layout");
static_assert(sizeof(NativeAdrenoAbiStatus) == 16, "ABI status layout");
static_assert(sizeof(NativeAdrenoAbiSubmitAccess) == 24, "ABI submit access layout");
static_assert(sizeof(NativeAdrenoAbiSubmitManifest) == 4080, "ABI submit manifest layout");
static_assert(sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) == 48, "ABI submit manifest flex hdr layout");
static_assert(sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) +
                  sizeof(NativeAdrenoAbiSubmitAccess) * NativeAdrenoAbiMaxManifestFlexEntries ==
                  NativeAdrenoAbiMaxManifestFlexWireBytes,
              "ABI submit manifest flex wire limit");
static_assert(sizeof(NativeAdrenoAbiSurfaceGenQuery) == 8, "ABI surface gen query layout");
static_assert(sizeof(NativeAdrenoAbiSurfaceGenReply) == 8, "ABI surface gen reply layout");
#endif
#endif
