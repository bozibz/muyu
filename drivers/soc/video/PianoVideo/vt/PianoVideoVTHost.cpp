// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Native V6 endpoint of the approved UniXNU VT frontend (vt/UPSTREAM).
// One exclusive, bounded Baseline/Main320x240 AVC stream. Selector3 snapshots,
// validates and enqueues. The worker pumps HFI during asynchronous guest waits;
// output lookups/maps are scoped to a copy. No DRC, synchronous decode or HEVC.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include "PianoVideoVTWire.h"
#include "PianoVideoVTContract.h"
#include "PianoVideoVTSurface.h"
#include "PianoVideoVTEnc.h"
#include "PianoVideoAdmission.h"
#include "PianoVideoHevcRandomAccess.h"
#include "PianoVideoCadence.h"
#include "../VideoDirect.h"
#include "../VideoDecodeControls.h"
#include "../VideoStreamState.h"
#include "../VideoTiming.h"
#include "../VideoEncode.h"
using namespace vtwire;
using pianovideo::native::Frame;
namespace contract = pianovideo::vtcontract;
extern "C" {
volatile uint32_t droidvm_vthost_sessions, droidvm_vthost_enc_sessions;
volatile uint32_t droidvm_vthost_frames_in, droidvm_vthost_frames_out, droidvm_vthost_errors;
volatile uint32_t droidvm_vthost_enc_frames_out, droidvm_vthost_vp9_frames_out, droidvm_vthost_av1_frames_out;
volatile uint32_t droidvm_vthost_zc_hits, droidvm_vthost_zc_misses;
volatile uint32_t droidvm_vthost_ack_avg_us, droidvm_vthost_prefetch_depth;
volatile uint32_t droidvm_vthost_error_stage, droidvm_vthost_replies, droidvm_vthost_unknown, droidvm_vthost_last_unknown;
volatile int32_t droidvm_vthost_error_value;
void piano_video_vt_publish_telemetry(void);
int proc_selfpid(void);
}
class IOSurface;
class IOSurfaceRoot;
IOSurface *ioSurfaceRootLookup(IOSurfaceRoot *, uint32_t, task_t) __asm("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");
uint32_t ioSurfacePixelFormat(const IOSurface *) __asm("__ZNK9IOSurface14getPixelFormatEv");
uint32_t ioSurfacePlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t ioSurfaceAllocSize(const IOSurface *) __asm("__ZNK9IOSurface12getAllocSizeEv");
uint64_t ioSurfaceAllocOffset(const IOSurface *) __asm("__ZNK9IOSurface14getAllocOffsetEv");
uint64_t ioSurfaceBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint64_t ioSurfacePlaneWidth(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t ioSurfacePlaneHeight(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneHeightEj");
uint64_t ioSurfacePlaneOffset(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint32_t ioSurfacePlaneAddressFormat(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface21getPlaneAddressFormatEj");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
IOReturn ioSurfaceDeviceLock(IOSurface *, uint32_t) __asm("__ZN9IOSurface17deviceLockSurfaceEj");
IOReturn ioSurfaceDeviceUnlock(IOSurface *, uint32_t) __asm("__ZN9IOSurface19deviceUnlockSurfaceEj");
namespace {
constexpr int kBadData = -12909, kUnsupported = -12910, kBadState = -12903, kDecodeError = -12911, kNoMemory = -12904;
struct Client;
struct Session;
void attributes(Session *s);
struct CachedSurface {
  uint32_t id = 0;
  IOSurface *surf = nullptr;
  IOMemoryDescriptor *mem = nullptr;
  IOMemoryMap *map = nullptr;
  uint8_t *dst = nullptr;
  uint64_t mapLen = 0;
  uint64_t allocOffset = 0;
  IODirection prepDir = kIODirectionInOut;
  bool prepared = false;
  bool cacheable = true;
  bool zcMapped = false;
  bool zcInFlight = false;
  bool zcSpare = false;
  uint32_t zcBytes = 0;
  uint8_t zcUuid[16] = {};
  pianovideo::vtsurface::DeviceLockState devLock;
  contract::Surface meta;
  uint64_t lastUsed = 0;
};
bool lockSurface(CachedSurface &c, uint32_t options) {
  return c.devLock.lock(c.surf != nullptr, options, [&](uint32_t opts) {
    return ioSurfaceDeviceLock(c.surf, opts);
  });
}
void unlockSurface(CachedSurface &c) {
  c.devLock.unlock([&](uint32_t opts) {
    if (c.surf) (void)ioSurfaceDeviceUnlock(c.surf, opts);
  });
}
constexpr unsigned kSurfaceCacheSize = 16;
struct Session {
  enum ZcState : uint8_t { ZcDisabled = 0, ZcAuto = 1, ZcActive = 2 };
  Client *client = nullptr;
  uint8_t uuid[16] = {};
  uint32_t native = 0;
  pianovideo::stream::DecoderLease lease;
  bool assembling = false; // held from the first fragment through final admission
  IOLock *lock = nullptr;
  bool started=false, stopping=false, invalidating=false, workerRunning=false, busy=false, workEvent=false;
  bool nativePrepared=false, nativeInputSubmitted=false, pendingPrefetch=false;
  ZcState zcState=ZcDisabled;
  unsigned zcQueued=0, perfZcHits=0;
  uint32_t dpbaExtRight=0, dpbaExtBottom=0, dpbaAllocBytes=0;
  uint8_t spareZcSlots[kSurfaceCacheSize] = {};
  unsigned spareSurfaces = 0; // reclaimed ZC surfaces from no-image/corrupt completions
  bool tiles = false;
  struct Tile { contract::Placement at; uint8_t canvas[16] = {}; uint32_t surfaceId = 0; } tile[pianovideo::stream::Credits];
  pianovideo::direct::ModeController directMode;
  int currentZcSlot=-1;
  uint64_t prefetchToken=0;
  pianovideo::codec::Config config;
  pianovideo::codec::Config scratchConfig;
  uint32_t codecFourcc=0;
  pianovideo::stream::Ledger frames;
  struct Input { uint8_t *bytes=nullptr; uint32_t size=0, alloc=0; uint64_t reply=0, deadline=0; bool dropNoOutput=false, shown=true; } inputs[pianovideo::stream::Credits];
  contract::FragmentAssembler frag;
  contract::RejectedFrames rejected;
  pianovideo::hevc::RandomAccessState hevcRa;
  pianovideo::timing::PipelineTiming timing;
  pianovideo::cadence::FrameClock clock;
  pianovideo::controls::DecodeControls controls;
  bool finishWanted=false;
  uint64_t finishRequest=0;
  uint64_t pictureSentMs=0, pictureRequest=0;
  uint32_t pictureSid=0;
  pianovideo::admission::CallbackWait callbackWait;
  uint64_t finishDeadline=0;
  uint32_t finishType=0;
  pianovideo::vtsurface::TransientLockPolicy lockRecovery;
  int firstError=0, closeError=0;
  uint64_t nextRequest=100;
  pianovideo::stream::Guest guest;
  pianovideo::stream::Guest dbufGuest;
  pianovideo::stream::InvalidateGate invalidateGate;
  uint32_t replySurfaceID=0;
  bool replyHasSurface=false;
  int replyError=0;
  uint8_t replyUuid[16]={};
  uint32_t dbufSurfaceID=0;
  bool dbufHasSurface=false;
  int dbufReplyError=0;
  uint8_t dbufUuid[16]={};
  IOService *surfaceRootSvc=nullptr;
  CachedSurface mapCache[kSurfaceCacheSize] = {};
  CachedSurface *activeSlot=nullptr;
  uint64_t cacheClock=0;
  unsigned cacheHits=0,cacheMisses=0;
  unsigned surfaceOpens=0,surfaceCloses=0,maps=0,mapsReleased=0;
  unsigned surfaceLookups=0,surfaceInvalidates=0,surfaceReleases=0,activeReleases=0;
  unsigned surfRetains=0,memPrepares=0,memCompletes=0,zcMaps=0,zcUnmaps=0;
  unsigned staleEvicts=0,lruEvicts=0,busySkips=0;
  uint64_t perfCopyMs=0,perfMaxCopyMs=0,perfAckMs=0,perfWindowStartMs=0;
  unsigned perfFrames=0,perfTotal=0;
  Frame frame;
  uint64_t currentToken=0, currentSyncRequest=0;
  uint32_t currentFlags=1;
  bool current=false, currentAccepted=false, currentEmitted=false, currentImage=false, currentSync=false;
  int currentError=0;
  unsigned guestHighWater=0, rejectLogCount=0;
};
struct EncSession;
struct Client {
  static constexpr unsigned kMaxSessions = 8;
  static constexpr unsigned kMaxEncSessions = 4;
  void *transport = nullptr;
  bool (*send)(void *, const uint8_t *, uint32_t) = nullptr;
  bool (*drained)(void *) = nullptr;
  task_t task = nullptr;
  int pid = 0;
  IOLock *lock = nullptr;
  Session *sessions[kMaxSessions] = {};
  EncSession *encSessions[kMaxEncSessions] = {};
};
Session *findSession(Client *c, const uint8_t uuid[16]) {
  if (!c) return nullptr;
  for (auto *s : c->sessions)
    if (s && !memcmp(s->uuid, uuid, 16)) return s;
  return nullptr;
}
void failure(Session *s, uint32_t stage, int error) {
  droidvm_vthost_errors = droidvm_vthost_errors + 1;
  droidvm_vthost_error_stage = stage;
  droidvm_vthost_error_value = error;
  if (s) { IOLockLock(s->lock); if (!s->firstError) s->firstError = error; IOLockUnlock(s->lock); }
  piano_video_vt_publish_telemetry();
  IOLog("PianoVideoVT V5a: first-error stage %u status %d session %u\n", stage, error, s ? s->native : 0);
}
bool sendBytes(Client *c, const uint8_t *b, uint32_t n) {
  const bool ok = c && b && n && c->send(c->transport, b, n);
  if (ok) droidvm_vthost_replies = droidvm_vthost_replies + 1;
  else failure(nullptr, 20, kDecodeError);
  return ok;
}
bool send(Client *c, const Writer &w, const uint8_t *b) {
  return w.ok() && sendBytes(c, b, w.size());
}
bool status(Client *c, const Header &h, int error) {
  uint8_t b[128]; Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),error);
  IOLog("PianoVideoVT V5a: reply %c%c%c%c request %llu status %d\n",int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,error);
  return send(c,w,b);
}
IOService *surfaceRoot() {
  OSDictionary *matching=IOService::nameMatching("IOSurfaceRoot");
  IOService *root=matching?IOService::waitForMatchingService(matching,1000000000ULL):nullptr;
  OSSafeReleaseNULL(matching);return root;
}
bool sameCodecFourcc(uint32_t a,uint32_t b){
  return a==b || ((a==cc("hvc1")||a==cc("hev1")) && (b==cc("hvc1")||b==cc("hev1")));
}
const char *decoderIdForFourcc(uint32_t fourcc){
  return (fourcc==cc("hvc1")||fourcc==cc("hev1")) ? "com.unixnu.pianovideo.decoder.hevc"
       : (fourcc==cc("av01")) ? "com.unixnu.pianovideo.decoder.av1"
       : (fourcc==cc("vp09")) ? "com.unixnu.pianovideo.decoder.vp9"
                              : "com.unixnu.pianovideo.decoder.avc";
}
void cleanSurfaceRange(const uint8_t *start, uint64_t length) {
  if (!start || !length) return;
  uint64_t ctr = 0;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uint64_t line = 4ull << ((ctr >> 16) & 15u);
  const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
  for (uintptr_t p = reinterpret_cast<uintptr_t>(start) & ~(line - 1); p < end; p += line)
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}
void cleanAndInvalidateSurfaceRange(const uint8_t *start, uint64_t length) {
  if (!start || !length) return;
  uint64_t ctr = 0;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uint64_t line = 4ull << ((ctr >> 16) & 15u);
  const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
  for (uintptr_t p = reinterpret_cast<uintptr_t>(start) & ~(line - 1); p < end; p += line)
    __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}
bool evictSlot(Session *s, unsigned idx, bool nativeAlreadyClosed = false) {
  CachedSurface &c = s->mapCache[idx];
  if (c.zcMapped) {
    if (!nativeAlreadyClosed && s && s->native) {
      const int urc = piano_video_native_zc_unmap(s->native, idx);
      if (urc != 0) return false;
    }
    c.zcMapped = false;
    c.zcInFlight = false;
    c.zcSpare = false;
    ++s->zcUnmaps;
  }
  unlockSurface(c);
  if (c.map) { OSSafeReleaseNULL(c.map); ++s->mapsReleased; }
  if (c.prepared && c.mem) {
    c.mem->complete(c.prepDir);
    c.prepared = false;
    ++s->memCompletes;
  }
  if (c.surf) {
    reinterpret_cast<OSObject *>(c.surf)->release();
    c.surf = nullptr;
    ++s->surfaceReleases;
  }
  c = CachedSurface{};
  return true;
}
bool zcEligible(const pianovideo::codec::Config &cfg, const contract::Surface &v, uint64_t allocOffset, uint64_t memLen,
                uint32_t &rawNeed, pianovideo::direct::RejectReason &rejectReason) {
  using namespace pianovideo;
  const uint32_t cw = cfg.codedWidth ? cfg.codedWidth : session::alignUp(cfg.width, 16u);
  const uint32_t ch = cfg.codedHeight ? cfg.codedHeight : session::alignUp(cfg.height, 16u);
  const unsigned bitDepth = cfg.bitDepth ? cfg.bitDepth : 8u;
  const auto req = direct::requirementsFor(cfg.width, cfg.height, cw, ch, cfg.cropLeft, cfg.cropTop, bitDepth, &cfg.color);
  rawNeed = req.rawBytes;
  direct::SurfaceDesc sd;
  sd.id = v.id;
  sd.format = v.format;
  sd.planes = v.planes;
  sd.allocOffset = allocOffset;
  sd.allocSize = v.size;
  sd.memLen = memLen ? memLen : v.size;
  for (unsigned p = 0; p < 2u; ++p) {
    sd.plane[p].width = v.plane[p].width;
    sd.plane[p].height = v.plane[p].height;
    sd.plane[p].offset = v.plane[p].offset;
    sd.plane[p].stride = v.plane[p].stride;
    sd.plane[p].addrFmt = v.plane[p].nonlinear;
  }
  return direct::checkEligible(req, sd, rejectReason);
}
bool lookupSurface(Session *s,uint32_t id,contract::Surface &v,const contract::Placement *tileAt=nullptr) {
  if(!id || s->activeSlot){failure(s,45,kBadState);return false;}
  if (!s->surfaceRootSvc) {
    s->surfaceRootSvc=surfaceRoot();
    if(s->surfaceRootSvc)++s->surfaceOpens;
    IOLog("PianoVideoVT V5a: IOSurfaceRoot kernel lookup pid %d root %u\n",s->client->pid,unsigned(s->surfaceRootSvc!=nullptr));
    if(!s->surfaceRootSvc){failure(s,40,int(kIOReturnNotFound));return false;}
  }
  IOSurface *surf=ioSurfaceRootLookup(reinterpret_cast<IOSurfaceRoot *>(s->surfaceRootSvc),id,s->client->task);
  if(!surf){
    IOLog("PianoVideoVT V5a: surface lookup id %u pid %d -> NULL\n",id,s->client->pid);
    failure(s,42,int(kIOReturnNotFound));
    return false;
  }
  ++s->surfRetains;
  ++s->surfaceLookups;
  IOMemoryDescriptor *mem=ioSurfaceMemory(surf);
  const uint64_t memLen=mem?mem->getLength():0;
  const uint64_t allocOff=ioSurfaceAllocOffset(surf);
  for(unsigned i=0;i<kSurfaceCacheSize;++i){
    CachedSurface &slot=s->mapCache[i];
    if(slot.id==id && slot.surf==surf && slot.mem==mem && slot.dst && slot.allocOffset==allocOff &&
       slot.mapLen==memLen && slot.allocOffset<=memLen && slot.meta.size<=memLen-slot.allocOffset){
      reinterpret_cast<OSObject *>(surf)->release();
      ++s->surfaceReleases;
      if(slot.zcInFlight){
        failure(s,86,kBadState);
        return false;
      }
      slot.lastUsed=++s->cacheClock;
      v=slot.meta;
      s->activeSlot=&slot;
      ++s->cacheHits;
      return true;
    }
  }
  // Evict stale entry sharing this recycled IOSurface ID before allocating a new mapping.
  for(unsigned i=0;i<kSurfaceCacheSize;++i){
    if(s->mapCache[i].id==id && !s->mapCache[i].zcInFlight && !s->mapCache[i].zcSpare && &s->mapCache[i]!=s->activeSlot){
      if(evictSlot(s,i,false)) ++s->staleEvicts;
    }
  }
  ++s->cacheMisses;
  const uint64_t allocSize=ioSurfaceAllocSize(surf);
  const uint64_t baseOff=ioSurfaceBaseOffset(surf);
  v={};
  v.id=id;
  v.base=mem?4096ull:0ull;
  uint64_t effectiveSize=0;
  const bool offOk=mem!=nullptr && contract::validateAllocOffset(allocOff,allocSize,memLen,effectiveSize);
  v.size=effectiveSize;
  v.format=ioSurfacePixelFormat(surf);
  v.planes=ioSurfacePlaneCount(surf);
  if(v.planes>=2){
    for(unsigned p=0;p<2;++p){
      v.plane[p]={ioSurfacePlaneWidth(surf,p),ioSurfacePlaneHeight(surf,p),
                  ioSurfacePlaneOffset(surf,p),ioSurfacePlaneBytesPerRow(surf,p),
                  ioSurfacePlaneAddressFormat(surf,p)};
    }
  }
  const bool ok=offOk && (tileAt
      ? contract::placement(v,s->config.pixelFormat(),s->config.width,s->config.height,*tileAt)
      : contract::surface(v,s->config.width,s->config.height));
  if(!ok || s->cacheMisses<=kSurfaceCacheSize) {
    IOLog("PianoVideoVT V5a: surface lookup id %u format %08x planes %u size %llu mem %llu allocOff %llu baseOff %llu p0(%llux%llu off %llu str %llu af %u) p1(%llux%llu off %llu str %llu af %u) valid %u\n",
          id,v.format,v.planes,v.size,memLen,allocOff,baseOff,
          v.plane[0].width,v.plane[0].height,v.plane[0].offset,v.plane[0].stride,v.plane[0].nonlinear,
          v.plane[1].width,v.plane[1].height,v.plane[1].offset,v.plane[1].stride,v.plane[1].nonlinear,unsigned(ok));
  }
  if(!ok){
    reinterpret_cast<OSObject *>(surf)->release();
    ++s->surfaceReleases;
    failure(s,42,kBadData);
    return false;
  }
  // Prepare and map the IOSurface backing; deviceLockSurface/deviceUnlockSurface
  // wraps every DMA bind and CPU copy (ref: erhai a75cb5c1, BSD-2-Clause-Patent).
  IODirection prepDir=kIODirectionInOut;
  IOReturn prepared=mem->prepare(prepDir);
  if(prepared!=kIOReturnSuccess){
    prepDir=kIODirectionNone;
    prepared=mem->prepare(prepDir);
  }
  if(prepared!=kIOReturnSuccess){
    IOLog("PianoVideoVT V5a: surface prepare failed id %u status %08x\n",id,prepared);
    reinterpret_cast<OSObject *>(surf)->release();
    ++s->surfaceReleases;
    failure(s,61,int(prepared));
    return false;
  }
  ++s->memPrepares;
  const bool dmaCoherent = piano_video_native_dma_coherent();
  const IOOptionBits mapOpts = pianovideo::direct::needsCopybackOverride(dmaCoherent)
      ? (kIOMapAnywhere | kIOMapCopybackCache)
      : kIOMapAnywhere;
  IOMemoryMap *map=mem->createMappingInTask(kernel_task,0,mapOpts);
  if(!map && mapOpts!=kIOMapAnywhere) map=mem->createMappingInTask(kernel_task,0,kIOMapAnywhere);
  uint8_t *dst=map?reinterpret_cast<uint8_t *>(map->getVirtualAddress()):nullptr;
  const uint64_t mappedLen=map?map->getLength():0;
  if(!dst || allocOff>mappedLen || v.size>mappedLen-allocOff){
    OSSafeReleaseNULL(map);
    mem->complete(prepDir);
    ++s->memCompletes;
    reinterpret_cast<OSObject *>(surf)->release();
    ++s->surfaceReleases;
    failure(s,62,kNoMemory);
    return false;
  }
  int victim=-1;
  for(unsigned i=0;i<kSurfaceCacheSize;++i){
    const CachedSurface &cs=s->mapCache[i];
    if(cs.zcInFlight || cs.zcSpare || &cs==s->activeSlot){++s->busySkips;continue;}
    if(cs.zcMapped && s->native && piano_video_native_zc_slot_busy(s->native,i)){++s->busySkips;continue;}
    if(!cs.surf){victim=int(i);break;}
    if(victim<0||cs.lastUsed<s->mapCache[victim].lastUsed)victim=int(i);
  }
  const bool wasOccupied=(victim>=0)&&(s->mapCache[victim].surf!=nullptr);
  if(victim<0 || !evictSlot(s,unsigned(victim),false)){
    OSSafeReleaseNULL(map);
    mem->complete(prepDir);
    ++s->memCompletes;
    reinterpret_cast<OSObject *>(surf)->release();
    ++s->surfaceReleases;
    failure(s,62,kNoMemory);
    return false;
  }
  if(wasOccupied) ++s->lruEvicts;
  ++s->maps;
  const IOOptionBits cacheMode=map->getMapOptions()&kIOMapCacheMask;
  CachedSurface &slot=s->mapCache[victim];
  slot.id=id;
  slot.surf=surf;
  slot.mem=mem;
  slot.map=map;
  slot.dst=dst;
  slot.mapLen=mappedLen;
  slot.allocOffset=allocOff;
  slot.prepDir=prepDir;
  slot.prepared=true;
  slot.cacheable=(cacheMode!=kIOMapInhibitCache && cacheMode!=kIOMapWriteCombineCache);
  slot.meta=v;
  slot.lastUsed=++s->cacheClock;
  s->activeSlot=&slot;
  return true;
}
pianovideo::vtsurface::CopyOutcome copyFrame(Session *s,const Frame &f,const contract::Surface &v) {
  CachedSurface *slot=s->activeSlot;
  if(!slot || !slot->dst || slot->allocOffset>slot->mapLen || v.size>slot->mapLen-slot->allocOffset ||
     !f.memory || f.memory->getLength()<f.length || !f.cpu ||
     !contract::layout(f.layout,f.length,s->config.width,s->config.height) ||
     !contract::surface(v,s->config.width,s->config.height)){failure(s,60,kBadData);return pianovideo::vtsurface::CopyOutcome::FatalError;}
  if(!lockSurface(*slot,pianovideo::vtsurface::kLockWrite)){
    if(s->lockRecovery.onLockFailure()){
      IOLog("PianoVideoVT V6: transient deviceLockSurface(0) failed session %u token %llu surface %u skips %u (consec %u) -> skipping frame\n",
            s->native,f.token,v.id,s->lockRecovery.totalSkips,s->lockRecovery.consecutiveSkips);
      return pianovideo::vtsurface::CopyOutcome::TransientLockFailed;
    }
    IOLog("PianoVideoVT V6: persistent deviceLockSurface(0) failures (%u consecutive) session %u surface %u -> failing session\n",
          s->lockRecovery.consecutiveSkips,s->native,v.id);
    failure(s,62,kNoMemory);
    return pianovideo::vtsurface::CopyOutcome::FatalError;
  }
  s->lockRecovery.onSuccess();
  const auto &l=f.layout;
  const uint32_t bpp=(l.bitdepth==10u)?2u:1u;
  const uint32_t rowBytes=l.width*bpp;
  uint8_t *dst=slot->dst+slot->allocOffset;
  __asm__ volatile("dsb sy" ::: "memory");
  for(unsigned p=0;p<2;++p){
    const uint32_t off=p?l.uvOffset:l.yOffset, cy=p?(l.cropY/2):l.cropY, rows=p?(l.height/2):l.height;
    const uint64_t srcOff=off+uint64_t(cy)*l.stride+uint64_t(l.cropX)*bpp;
    const uint8_t *srcBase=const_cast<const uint8_t *>(f.cpu)+srcOff;
    uint8_t *dstBase=dst+v.plane[p].offset;
    if(!l.cropX && l.stride==v.plane[p].stride){
      const uint64_t copyLen=(rows>1?uint64_t(rows-1)*l.stride:0ull)+rowBytes;
      memcpy(dstBase,srcBase,copyLen);
    }else{
      for(uint32_t y=0;y<rows;++y)
        memcpy(dstBase+uint64_t(y)*v.plane[p].stride,srcBase+uint64_t(y)*l.stride,rowBytes);
    }
    if(slot->cacheable){
      const uint64_t span=uint64_t(rows)*v.plane[p].stride;
      const uint64_t avail=v.size>v.plane[p].offset?v.size-v.plane[p].offset:0;
      cleanSurfaceRange(dstBase,span<avail?span:avail);
    }
  }
  unlockSurface(*slot);
  if(s->perfTotal<2)
    IOLog("PianoVideoVT V5a: copy success token %llu active %ux%u %ubit bytes %u stride %u->%llu IOSurface %u cacheable %u\n",
          f.token,l.width,l.height,l.bitdepth,rowBytes*l.height*3u/2u,l.stride,v.plane[0].stride,v.id,unsigned(slot->cacheable));
  return pianovideo::vtsurface::CopyOutcome::Ok;
}
pianovideo::vtsurface::CopyOutcome copyTile(Session *s,const Frame &f,const contract::Surface &v,const contract::Placement &at) {
  CachedSurface *slot=s->activeSlot;
  if(!slot || !slot->dst || slot->allocOffset>slot->mapLen || v.size>slot->mapLen-slot->allocOffset ||
     !f.memory || f.memory->getLength()<f.length || !f.cpu ||
     !contract::layout(f.layout,f.length,s->config.width,s->config.height) ||
     !contract::placement(v,f.layout.format,f.layout.width,f.layout.height,at)){failure(s,60,kBadData);return pianovideo::vtsurface::CopyOutcome::FatalError;}
  if(!lockSurface(*slot,pianovideo::vtsurface::kLockWrite)){
    if(s->lockRecovery.onLockFailure()){
      IOLog("PianoVideoVT V6: transient tile deviceLockSurface(0) failed session %u token %llu surface %u skips %u (consec %u) -> skipping tile\n",
            s->native,f.token,v.id,s->lockRecovery.totalSkips,s->lockRecovery.consecutiveSkips);
      return pianovideo::vtsurface::CopyOutcome::TransientLockFailed;
    }
    IOLog("PianoVideoVT V6: persistent tile deviceLockSurface(0) failures (%u consecutive) session %u surface %u -> failing session\n",
          s->lockRecovery.consecutiveSkips,s->native,v.id);
    failure(s,62,kNoMemory);
    return pianovideo::vtsurface::CopyOutcome::FatalError;
  }
  s->lockRecovery.onSuccess();
  const auto &l=f.layout;
  const uint32_t bpp=(l.bitdepth==10u)?2u:1u;
  uint8_t *dst=slot->dst+slot->allocOffset;
  __asm__ volatile("dsb sy" ::: "memory");
  for(unsigned p=0;p<2;++p){
    const uint32_t off=p?l.uvOffset:l.yOffset;
    const uint32_t cx=p?(l.cropX+at.x):(l.cropX+at.x), cy=p?((l.cropY+at.y)/2u):(l.cropY+at.y);
    const uint32_t rows=p?((at.height+1u)/2u):at.height;
    const uint32_t copyCols=p?(((at.width+1u)/2u)*2u):at.width;
    const uint32_t rowBytes=copyCols*bpp;
    const uint64_t srcOff=off+uint64_t(cy)*l.stride+uint64_t(cx)*bpp;
    const uint8_t *srcBase=const_cast<const uint8_t *>(f.cpu)+srcOff;
    const uint64_t dstOff=v.plane[p].offset+uint64_t(p?(at.dy/2u):at.dy)*v.plane[p].stride+uint64_t(at.dx)*bpp;
    uint8_t *dstBase=dst+dstOff;
    for(uint32_t y=0;y<rows;++y)
      memcpy(dstBase+uint64_t(y)*v.plane[p].stride,srcBase+uint64_t(y)*l.stride,rowBytes);
    if(slot->cacheable){
      const uint64_t span=uint64_t(rows)*v.plane[p].stride;
      const uint64_t avail=v.size>dstOff?v.size-dstOff:0;
      cleanSurfaceRange(dstBase,span<avail?span:avail);
    }
  }
  unlockSurface(*slot);
  return pianovideo::vtsurface::CopyOutcome::Ok;
}
uint64_t nowUs(){uint64_t t;clock_get_uptime(&t);uint64_t ns;absolutetime_to_nanoseconds(t,&ns);return ns/1000;}
uint64_t nowMs(){return nowUs()/1000;}
bool releaseSurface(Session *s){
  if(s->activeSlot){
    s->activeSlot=nullptr;
    ++s->activeReleases;
  }
  return true;
}
void closeSurface(Session *s, bool nativeAlreadyClosed = false){
  releaseSurface(s);
  s->spareSurfaces=0;
  for(unsigned i=0;i<kSurfaceCacheSize;++i){
    s->mapCache[i].zcInFlight=false;
    s->mapCache[i].zcSpare=false;
    (void)evictSlot(s,i,nativeAlreadyClosed);
  }
  if(s->surfaceRootSvc){OSSafeReleaseNULL(s->surfaceRootSvc);++s->surfaceCloses;}
}
bool request(Session *s,Writer &w,const uint8_t *b,uint64_t id,uint32_t type){
  Header finish{};
  IOLockLock(s->lock);
  const uint64_t now=nowMs();
  bool admitted=!s->stopping&&s->guest.begin(id,type,now);
  s->replyHasSurface=false;
  s->replyError=kDecodeError;
  if(admitted && !s->invalidateGate.onRequestSent(id,type)){s->guest.clear();admitted=false;}
  if(admitted){
    s->pictureSentMs=now;
    s->pictureRequest=id;
    s->pictureSid=s->native;
    const pianovideo::admission::FinalPicture picture{
      s->frames.pending,s->invalidateGate.unanswered,s->currentAccepted,s->currentSync,
      s->currentImage,s->pendingPrefetch||s->dbufGuest.type||s->rejected.count,
      s->firstError!=0||s->currentError!=0||s->invalidating};
    if(type==cc("Demt")&&s->finishType==cc("dfin")){
      finish.request=picture.takeFinish(s->finishWanted,s->finishDeadline,s->finishRequest,now);
      finish.type=s->finishType;
      memcpy(finish.uuid,s->uuid,16);
    }
  }
  IOLockUnlock(s->lock);
  if(!admitted)return false;
  // The caller can be blocked in dfin on the very queue that dispatches
  // the synchronous guest-side notification for this asynchronous image.
  // Order the reply first. No DPB reset, retirement or fake ACK here.
  if(finish.request){
    const bool sent=status(s->client,finish,0);
    IOLog("PianoVideoVT finish session %u request %llu before Demt %llu sent %u\n",
          s->native,finish.request,id,unsigned(sent));
    if(!sent){
      IOLockLock(s->lock);
      s->invalidateGate.cancelRequest(id,type);
      s->guest.clear();
      IOLockUnlock(s->lock);
      failure(s,32,kDecodeError);
      return false;
    }
  }
  const bool ok=send(s->client,w,b);
  if(ok&&finish.request) {
    IOLockLock(s->lock);
    if(!s->stopping && s->guest.matches(id,type))
      s->callbackWait.begin(id,now,s->guest.deadline);
    IOLockUnlock(s->lock);
  }
  if(!ok){
    IOLockLock(s->lock);s->invalidateGate.cancelRequest(id,type);s->guest.clear();IOLockUnlock(s->lock);
    failure(s,30,kDecodeError);
  }
  return ok;
}
bool requestDbuf(Session *s,Writer &w,const uint8_t *b,uint64_t id){
  IOLockLock(s->lock);
  bool admitted=!s->stopping&&!s->invalidating&&s->dbufGuest.begin(id,cc("Dbuf"),nowMs());
  s->dbufHasSurface=false;
  s->dbufReplyError=kDecodeError;
  if(admitted && !s->invalidateGate.onRequestSent(id,cc("Dbuf"))){s->dbufGuest.clear();admitted=false;}
  IOLockUnlock(s->lock);
  if(!admitted)return false;
  const bool ok=send(s->client,w,b);
  if(!ok){
    IOLockLock(s->lock);s->invalidateGate.cancelRequest(id,cc("Dbuf"));s->dbufGuest.clear();IOLockUnlock(s->lock);
    failure(s,30,kDecodeError);
  }
  return ok;
}
// Caller holds s->lock. Never wait inside selector3: sending the deferred dfrm
// reply atomically with publication lets Dbuf/Demt ACKs stay routable.
// Ref: erhai vt/Sm8750VideoVTHost.cpp:286-305 (BSD-2-Clause-Patent).
bool answerAdmission(Session *s,pianovideo::stream::Record &f,uint64_t id,uint32_t type){
  if(s->stopping||s->invalidating||s->firstError||f.phase!=pianovideo::stream::Phase::Admitting)return false;
  uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagReply,s->uuid,id);
  w.s32(cc(",err"),0);w.u32(cc(",inf"),1);
  const bool sent=send(s->client,w,b);
  if(sent){
    s->frames.publish(f.token);
    s->workEvent=true;IOLockWakeup(s->lock,&s->workEvent,false);
  }else{
    f.phase=pianovideo::stream::Phase::Emitted;
    if(!s->firstError)s->firstError=kDecodeError;
    s->stopping=true;
    s->workEvent=true;IOLockWakeup(s->lock,&s->workEvent,false);
  }
  return sent;
}
void answerInvalidate(Session *s){
  uint64_t req=0;
  IOLockLock(s->lock);
  const bool ready=s->invalidateGate.takeAnswer(req);
  const int err=s->closeError?kDecodeError:0;
  IOLockUnlock(s->lock);
  if(ready){Header h;h.type=cc("dinv");h.request=req;memcpy(h.uuid,s->uuid,16);status(s->client,h,err);}
}
void sendSyncReply(Session *s,uint64_t requestId,int error,bool hasImage){
  if(!s||!requestId)return;
  uint8_t b[128];Writer w(b,sizeof b);
  w.header(s->tiles?cc("dtil"):cc("dfrm"),FlagReply,s->uuid,requestId);
  w.s32(cc(",err"),error);
  w.u32(cc(",inf"),contract::completionInfo(0u,hasImage,error));
  (void)send(s->client,w,b);
}
void emitFrame(Session *s,int error,const uint8_t *uuid=nullptr,bool hasImage=true){
  uint8_t b[192];const uint64_t id=s->nextRequest++;Writer w(b,sizeof b);
  const uint32_t type=s->tiles?cc("TDem"):cc("Demt");
  const bool image=uuid&&hasImage&&!error;
  w.header(type,FlagHostRequest,s->uuid,id);w.s64(s->tiles?cc(",til"):cc(",frm"),int64_t(s->currentToken));w.s32(cc(",err"),error);
  // Asynchronous=1, FrameDropped=2. A NULL no-output completion has no Dbuf UUID (tiles still name their canvas UUID).
  const uint32_t info=contract::completionInfo(s->currentFlags,image,error);
  w.u32(cc(",inf"),info);if(uuid)w.uuid(cc(",uui"),uuid);
  s->currentError=error;s->currentImage=image;
  const bool sent=request(s,w,b,id,type);
  s->timing.onEmit(s->currentToken,nowUs());
  IOLockLock(s->lock);s->currentEmitted=sent;if(sent&&s->currentAccepted){auto *f=s->frames.find(s->currentToken);if(f)f->phase=pianovideo::stream::Phase::Emitted;}IOLockUnlock(s->lock);
  if(error || s->perfTotal<2)
    IOLog("PianoVideoVT V6: %s session %u token %llu status %d image %u inf %u completed-once 1 request %llu\n",s->tiles?"TDem":"Demt",s->native,s->currentToken,error,unsigned(image),info,id);
}
void refreshDpbaPostPsc(Session *s, uint32_t codedW, uint32_t codedH, uint32_t colorInfo) {
  if (!s || s->tiles) return;
  bool changed = false;
  if (codedW && codedH && (codedW != s->config.codedWidth || codedH != s->config.codedHeight)) {
    s->config.codedWidth = codedW;
    s->config.codedHeight = codedH;
    changed = true;
  }
  if (colorInfo) {
    const auto merged = pianovideo::color::mergeColor(
        s->config.color, pianovideo::color::unpackHfiSignalColorInfo(colorInfo));
    if (merged.valid && merged != s->config.color) {
      s->config.color = merged;
      changed = true;
    }
  }
  const auto wantA = pianovideo::direct::attributesFor(
      s->config.width, s->config.height, s->config.codedWidth, s->config.codedHeight,
      s->config.bitDepth ? s->config.bitDepth : 8u, &s->config.color);
  if (changed || pianovideo::direct::dpbaPaddingChanged(s->dpbaExtRight, s->dpbaExtBottom, s->dpbaAllocBytes, wantA))
    attributes(s);
}
void settleCurrent(Session *s){
  IOLockLock(s->lock);
  if(s->currentAccepted && !s->frames.retire(s->currentToken) && !s->stopping){
    IOLockUnlock(s->lock);failure(s,73,kBadState);return;
  }
  s->callbackWait={};
  s->guest.clear();s->current=false;s->currentAccepted=false;s->currentEmitted=false;
  s->currentFlags=1;s->currentSync=false;s->currentSyncRequest=0;s->currentImage=false;s->currentError=0;
  IOLockUnlock(s->lock);
}
// The worker and the post-join retry return the same outstanding token.
// Record its first error even if the following close reports busy instead.
void returnDecoderFrame(Session *s) {
  if(!s->native||(!s->frame.memory&&s->frame.zcSlot<0&&!s->frame.noOutput))return;
  const int rc=piano_video_native_frame_release(s->native,&s->frame);
  if(rc&&!s->closeError){
    s->closeError=rc;
    IOLog("PianoVideoVT V6: outstanding frame release failed session %u status %d\n",s->native,rc);
  }
}
void closeNativeDecoder(Session *s) {
  if(!s->native)return;
  const int rc=piano_video_native_close(s->native,&s->lease);
  if(!s->closeError)s->closeError=rc;
  if(s->lease.phase==pianovideo::stream::DecoderLease::Consumed){
    IOLockLock(s->lock);s->native=0;IOLockUnlock(s->lock);
  }
}
void worker(void *arg,wait_result_t){
  Session *s=static_cast<Session *>(arg);thread_set_thread_name(current_thread(),"piano-video-v6");
  bool nativeStarted=false;
  for(;;){
    IOLockLock(s->lock);const bool stopping=s->stopping||s->firstError;IOLockUnlock(s->lock);if(stopping)break;
    const uint64_t irqSeen=piano_video_native_irq_gen();
    bool didWork=false;
    // This pump runs even while waiting for a guest surface or Demt ACK.
    if(nativeStarted && s->native){
      bool retired=false;
      const int rc=piano_video_native_poll(s->native,&s->frame,&s->lease,&retired);
      if(rc<0){IOLog("PianoVideoVT V6: poll failed rc=%d session=%u %ux%u\n",rc,s->native,s->config.width,s->config.height);failure(s,70,rc);break;}
      if(retired){
        IOLog("PianoVideoVT V6: budget retirement confirmed session %u\n",s->native);
        break;
      }
      if(rc==0){
        didWork=true;
        refreshDpbaPostPsc(s,s->frame.layout.codedWidth,s->frame.layout.codedHeight,s->frame.layout.colorInfo);
      }
      uint64_t ebdTok=0, ebdUs=0;
      if(piano_video_native_last_ebd(s->native,&ebdTok,&ebdUs)) s->timing.onEbd(ebdTok,ebdUs);
    }
    IOLockLock(s->lock);
    const uint32_t stage=s->guest.type;const bool replied=s->guest.replied;
    const int replyError=s->replyError;
    const uint32_t dbufStage=s->dbufGuest.type;const bool dbufReplied=s->dbufGuest.replied;
    const int dbufReplyError=s->dbufReplyError;const bool dbufHasSurface=s->dbufHasSurface;
    const uint32_t dbufSurfaceID=s->dbufSurfaceID;uint8_t dbufUuid[16];memcpy(dbufUuid,s->dbufUuid,16);
    const uint64_t curMs=nowMs();
    bool admissionTimedOut=false;
    if(auto *admission=s->frames.nextAdmission()){
      if(!s->stopping&&!s->invalidating&&!s->firstError){
        auto &ain=s->inputs[unsigned(admission-s->frames.frames)];
        if(pianovideo::stream::deferredAdmissionExpired(ain.reply,ain.deadline,curMs)){
          admissionTimedOut=true;
        }else if(ain.reply&&s->frames.replyReady()){
          const uint64_t req=ain.reply;
          ain.reply=ain.deadline=0;
          if(answerAdmission(s,*admission,req,s->tiles?cc("dtil"):cc("dfrm")))didWork=true;
        }
      }
    }
    bool syncTimedOut=false;
    for(auto &f:s->frames.frames)if(f.phase!=pianovideo::stream::Phase::Free&&f.sync&&f.syncRequest&&curMs>=f.syncDeadline){syncTimedOut=true;break;}
    const bool finishTimedOut=pianovideo::stream::joinFinishExpired(s->finishWanted,s->finishDeadline,curMs);
    const unsigned pendingOnTimeout=s->frames.pending;
    auto &receipt=s->callbackWait;
    const uint64_t pictureId=s->guest.request;
    bool handoff=false;
    if(receipt.pending(pictureId)&&!replied){
      const bool onlyCallback=s->currentEmitted && s->currentAccepted && !s->currentSync &&
          s->currentImage && !s->currentError && !s->finishWanted && !s->rejected.count &&
          !s->pendingPrefetch && !dbufStage && pendingOnTimeout==1 && s->invalidateGate.unanswered==1;
      if(!onlyCallback)receipt.demand(pictureId,curMs,s->guest.deadline);
      else if(receipt.due(pictureId,curMs)&&s->client->drained)
        handoff=receipt.observe(pictureId,curMs,s->guest.deadline,s->client->drained(s->client->transport));
    }
    const bool callbackStalled=receipt.parked(pictureId)&&receipt.expired(s->guest,curMs);
    const bool timedOut=receipt.expired(s->guest,curMs)||s->dbufGuest.expired(curMs)||syncTimedOut||admissionTimedOut||finishTimedOut;
    IOLockUnlock(s->lock);
    if(handoff)IOLog("PianoVideoVT ACK session %u request %llu queue drained at %llu ms, callback outstanding\n",
                     s->native,pictureId,curMs-s->pictureSentMs);
    if(timedOut){
      if(finishTimedOut)
        IOLog("PianoVideoVT V6: join-only finish timeout session %u pending %u after %llu ms\n",
              s->native,pendingOnTimeout,(unsigned long long)pianovideo::stream::kJoinFinishTimeoutMs);
      else if(admissionTimedOut)
        IOLog("PianoVideoVT V6: deferred dfrm admission timeout session %u pending %u after %llu ms\n",
              s->native,pendingOnTimeout,(unsigned long long)pianovideo::stream::kDeferredAdmissionTimeoutMs);
      IOLog("PianoVideoVT ACK timeout session %u request %llu callback %u buffer %u sync %u admission %u finish %u\n",
            s->native,pictureId,unsigned(callbackStalled),unsigned(dbufStage!=0),unsigned(syncTimedOut),
            unsigned(admissionTimedOut),unsigned(finishTimedOut));
      failure(s,finishTimedOut?32:callbackStalled?33:30,kDecodeError);
      break;
    }
    // A fresh Dbuf can return the image still named by the outstanding
    // Demt. Leave its reply queued until the picture ACK retires the slot.
    const int curSlot=s->currentZcSlot;
    const uint32_t deliveredId=curSlot>=0&&curSlot<int(kSurfaceCacheSize)?s->mapCache[curSlot].id:0;
    const bool holdDbuf=pianovideo::admission::deferReuse(s->pendingPrefetch,stage!=0,
        dbufHasSurface&&!dbufReplyError,dbufSurfaceID,curSlot,kSurfaceCacheSize,deliveredId);
    if(dbufStage&&dbufReplied&&!holdDbuf){
      didWork=true;
      if(s->pendingPrefetch){
        s->pendingPrefetch=false;
        contract::Surface v{};bool ok=!dbufReplyError&&dbufHasSurface&&lookupSurface(s,dbufSurfaceID,v);
        CachedSurface *slot=s->activeSlot;
        const unsigned slotIdx=slot?unsigned(slot-s->mapCache):kSurfaceCacheSize;
        uint32_t rawNeed=0;
        pianovideo::direct::RejectReason rejectReason=pianovideo::direct::RejectReason::SlotBusy;
        const bool elig=ok&&slotIdx<kSurfaceCacheSize&&zcEligible(s->config,v,slot->allocOffset,slot->mapLen,rawNeed,rejectReason);
        bool zcOk=false;
        if(elig){
          const uint64_t zcOff=slot->allocOffset+v.plane[0].offset;
          if(!lockSurface(*slot,pianovideo::vtsurface::kLockWrite)){
            rejectReason=pianovideo::direct::RejectReason::DeviceLockFailed;
          }else{
            if(pianovideo::direct::needsCacheMaint(piano_video_native_dma_coherent(), slot->cacheable) &&
               slot->dst && zcOff <= slot->mapLen && rawNeed <= slot->mapLen - zcOff) {
              cleanAndInvalidateSurfaceRange(slot->dst + zcOff, rawNeed);
              ++s->directMode.cacheMaintOps;
            }
            if(!slot->zcMapped||slot->zcBytes<rawNeed) {
              const bool wasZcMapped=slot->zcMapped;
              zcOk=piano_video_native_zc_map(s->native,slotIdx,slot->mem,zcOff,rawNeed)==0;
              if(zcOk) { ++s->directMode.maps; if(!wasZcMapped) ++s->zcMaps; }
              else rejectReason=pianovideo::direct::RejectReason::SmmuMapFailed;
            } else {
              zcOk=true;
            }
            if(zcOk)zcOk=piano_video_native_zc_queue(s->native,slotIdx,rawNeed)==0;
            if(zcOk){
              slot->zcMapped=true;slot->zcBytes=rawNeed;slot->zcInFlight=true;slot->zcSpare=false;
              memcpy(slot->zcUuid,dbufUuid,16);++s->zcQueued;s->zcState=Session::ZcActive;
              s->directMode.onDirectQueued();
            }else{
              unlockSurface(*slot);
            }
          }
        }
        releaseSurface(s);
        IOLockLock(s->lock);s->dbufGuest.clear();IOLockUnlock(s->lock);
        if(!zcOk){
          s->directMode.onReject(rejectReason);
          IOLog("PianoVideoVT ZC: surface rejected (why=%s replyErr=%d has=%u elig=%u fmt=%08x rawNeed=%u sz=%llu p0.off=%llu p0.str=%llu p1.off=%llu)\n",
                pianovideo::direct::rejectName(rejectReason),dbufReplyError,unsigned(dbufHasSurface),unsigned(elig),
                v.format,rawNeed,v.size,v.plane[0].offset,v.plane[0].stride,v.plane[1].offset);
          if(s->directMode.allowsDirect())continue; // request another surface before committing to copy
          const int fallbackRc=s->native?piano_video_native_zc_fallback(s->native):kBadState;
          if(fallbackRc){failure(s,76,fallbackRc);break;}
          s->zcState=Session::ZcDisabled;
          s->spareSurfaces=0;
          for(auto &cs:s->mapCache)cs.zcSpare=false;
        }
      }else{
        const uint64_t lookupStart=nowMs();
        contract::Surface v{};bool ok=!dbufReplyError&&dbufHasSurface&&lookupSurface(s,dbufSurfaceID,v);
        const uint64_t lookupEnd=nowMs();
        IOLockLock(s->lock);const bool cancelled=s->stopping;IOLockUnlock(s->lock);
        pianovideo::vtsurface::CopyOutcome copyRc=pianovideo::vtsurface::CopyOutcome::FatalError;
        if(ok&&!cancelled) copyRc=copyFrame(s,s->frame,v);
        const bool lockSkipped=(copyRc==pianovideo::vtsurface::CopyOutcome::TransientLockFailed);
        ok=ok&&!cancelled&&(copyRc==pianovideo::vtsurface::CopyOutcome::Ok);
        const uint64_t copyEnd=nowMs();
        const bool disposed=releaseSurface(s);ok=ok&&disposed;
        s->timing.onDirectOrCopyDone(s->frame.token,nowUs());
        const uint64_t copyMs=copyEnd-lookupEnd;
        s->perfCopyMs+=copyMs;
        if(copyMs>s->perfMaxCopyMs)s->perfMaxCopyMs=copyMs;
        if((!ok && !lockSkipped) || s->perfTotal<2)
          IOLog("PianoVideoVT V6: copy timing token %llu lookup-ms %llu map-copy-ms %llu close-ms %llu surface-open %u maps %u hit %u/%u\n",s->frame.token,
            lookupEnd-lookupStart,copyMs,nowMs()-copyEnd,s->surfaceOpens,s->maps,s->cacheHits,s->cacheHits+s->cacheMisses);
        const int released=piano_video_native_frame_release(s->native,&s->frame);
        if(released){failure(s,74,released);break;}
        s->directMode.onFallbackDelivered();
        __atomic_fetch_add(&droidvm_vthost_zc_misses, 1u, __ATOMIC_RELAXED);
        IOLockLock(s->lock);s->dbufGuest.clear();IOLockUnlock(s->lock);
        if(cancelled)break;
        if(lockSkipped) emitFrame(s,0,nullptr,false);
        else emitFrame(s,ok?0:kDecodeError,dbufHasSurface?dbufUuid:nullptr);
      }
    }
    if(stage&&replied){
      didWork=true;
      if(true){
        const uint64_t ackMs=nowMs()-s->pictureSentMs;
        if(s->currentZcSlot>=0&&s->currentZcSlot<int(kSurfaceCacheSize)){
          s->mapCache[s->currentZcSlot].zcInFlight=false;
          s->currentZcSlot=-1;
        }
        const bool wasSync=s->currentSync;
        const uint64_t syncReq=s->currentSyncRequest;
        const bool hadImg=s->currentImage;
        const int curErr=s->currentError;
        if(replyError){
          if(wasSync&&syncReq){IOLockLock(s->lock);s->currentSync=false;s->currentSyncRequest=0;IOLockUnlock(s->lock);sendSyncReply(s,syncReq,replyError,false);}
          failure(s,31,replyError);break;
        }
        s->timing.onAck(s->currentToken,nowUs());
        if(s->currentAccepted&&s->currentImage){
          const uint64_t tNowUs=nowUs();
          (void)s->clock.onDelivered(tNowUs,ackMs*1000ull);
          droidvm_vthost_frames_out=droidvm_vthost_frames_out+1;
          if(s->config.kind==pianovideo::session::Codec::Vp9)
            droidvm_vthost_vp9_frames_out=droidvm_vthost_vp9_frames_out+1;
          else if(s->config.kind==pianovideo::session::Codec::Av1)
            droidvm_vthost_av1_frames_out=droidvm_vthost_av1_frames_out+1;
          ++s->perfTotal;
          ++s->perfFrames;
          if(s->perfTotal<=4u || (s->perfTotal&15u)==0u){
            const uint64_t avgAckUs=s->timing.stages[unsigned(pianovideo::timing::Stage::ReadyAck)].avgUs();
            droidvm_vthost_ack_avg_us=avgAckUs>UINT32_MAX?UINT32_MAX:uint32_t(avgAckUs);
            piano_video_vt_publish_telemetry();
          }
          s->perfAckMs+=ackMs;
          const uint64_t now=nowMs();
          if(!s->perfWindowStartMs)s->perfWindowStartMs=now;
          if(s->perfFrames>=120){
            const uint64_t dt=now>s->perfWindowStartMs?(now-s->perfWindowStartMs):1;
            const auto &tAcc=s->timing.stages[unsigned(pianovideo::timing::Stage::AcceptSubmit)];
            const auto &tEbd=s->timing.stages[unsigned(pianovideo::timing::Stage::SubmitEbd)];
            const auto &tFbd=s->timing.stages[unsigned(pianovideo::timing::Stage::SubmitFbd)];
            const auto &tDir=s->timing.stages[unsigned(pianovideo::timing::Stage::FbdDirect)];
            const auto &tAck=s->timing.stages[unsigned(pianovideo::timing::Stage::ReadyAck)];
            IOLog("PianoVideoVT perf: %ux%u %ubit codec=%u frames=%u fps=%llu late=%u avg-copy=%llu avg-ack=%llu cache=%u/%u zc=%u/%u us(acc=%llu ebd=%llu fbd=%llu dir=%llu ack=%llu p95=%u)\n",
                  s->config.width,s->config.height,s->config.bitDepth?s->config.bitDepth:8u,unsigned(s->config.kind),
                  s->perfFrames,(uint64_t(s->perfFrames)*1000ull)/dt,s->clock.lateFrames,
                  s->perfCopyMs/s->perfFrames,s->perfAckMs/s->perfFrames,
                  s->cacheHits,s->cacheHits+s->cacheMisses,s->perfZcHits,s->perfFrames,
                  tAcc.avgUs(),tEbd.avgUs(),tFbd.avgUs(),tDir.avgUs(),tAck.avgUs(),tFbd.p95BucketUpperUs());
            s->perfFrames=0;s->perfCopyMs=0;s->perfMaxCopyMs=0;s->perfAckMs=0;s->perfZcHits=0;s->perfWindowStartMs=now;
          }
        }
        settleCurrent(s);
        if(wasSync&&syncReq)sendSyncReply(s,syncReq,curErr,hadImg&&!curErr);
      }
    }
    if(!s->current&&!s->guest.type){
      contract::RejectedFrame rejected;
      IOLockLock(s->lock);
      const bool reject=s->rejected.pop(rejected);
      IOLockUnlock(s->lock);
      if(reject){
        didWork=true;s->current=true;s->currentToken=uint64_t(rejected.token);s->currentAccepted=false;
        s->currentFlags=1u;s->currentSync=false;s->currentSyncRequest=0;
        emitFrame(s,rejected.error);
      }else if(s->frame.zcSlot>=0||s->frame.noOutput||(s->frame.memory&&!s->dbufGuest.type&&!s->pendingPrefetch)){
        didWork=true;
        s->timing.onFbd(s->frame.token,nowUs());
        IOLockLock(s->lock);auto *f=s->frames.find(s->frame.token);
        const bool valid=f&&f->phase==pianovideo::stream::Phase::Submitted;
        const unsigned fIdx=valid?unsigned(f-s->frames.frames):pianovideo::stream::Credits;
        const uint32_t flags=valid?f->flags:1u;
        const bool isSync=valid&&f->sync;
        const uint64_t syncReq=valid?f->syncRequest:0;
        if(valid){f->phase=pianovideo::stream::Phase::Delivering;f->sync=false;f->syncRequest=0;}
        IOLockUnlock(s->lock);
        if(!valid){failure(s,75,kBadData);break;}
        s->current=true;s->currentAccepted=true;s->currentToken=s->frame.token;
        s->currentFlags=flags;s->currentSync=isSync;s->currentSyncRequest=syncReq;
        if(s->frame.zcSlot>=0){
          const uint32_t zcIdx=uint32_t(s->frame.zcSlot);
          if(s->zcQueued)--s->zcQueued;
          const bool noImage=(flags&2)!=0||s->frame.length==0u||s->frame.noOutput||zcIdx>=kSurfaceCacheSize;
          if(!noImage){
            CachedSurface &cs=s->mapCache[zcIdx];
            const uint64_t zcOff=cs.allocOffset+cs.meta.plane[0].offset;
            __asm__ volatile("dsb sy" ::: "memory");
            if(pianovideo::direct::needsCacheMaint(piano_video_native_dma_coherent(), cs.cacheable) &&
               cs.dst && cs.zcBytes && zcOff <= cs.mapLen && cs.zcBytes <= cs.mapLen - zcOff) {
              cleanAndInvalidateSurfaceRange(cs.dst + zcOff, cs.zcBytes);
              ++s->directMode.cacheMaintOps;
            }
            unlockSurface(cs);
            s->timing.onDirectOrCopyDone(s->currentToken,nowUs());
            ++s->perfZcHits;s->directMode.onDirectDelivered();s->currentZcSlot=int(zcIdx);
            __atomic_fetch_add(&droidvm_vthost_zc_hits, 1u, __ATOMIC_RELAXED);
          } else if(zcIdx<kSurfaceCacheSize){
            unlockSurface(s->mapCache[zcIdx]);
            s->mapCache[zcIdx].zcInFlight=false;
            // Reclaim the unused ZC surface so a later frame reuses it without a redundant guest Dbuf.
            if(s->mapCache[zcIdx].zcMapped && !s->mapCache[zcIdx].zcSpare && s->spareSurfaces<kSurfaceCacheSize){
              s->mapCache[zcIdx].zcSpare=true;
              s->spareZcSlots[s->spareSurfaces++]=uint8_t(zcIdx);
            }
          }
          const uint8_t *zcU=noImage?nullptr:s->mapCache[zcIdx].zcUuid;
          const int released=piano_video_native_frame_release(s->native,&s->frame);
          if(released){failure(s,74,released);break;}
          emitFrame(s,0,zcU);
        }else if(s->frame.noOutput && !s->frame.memory){
          const int released=piano_video_native_frame_release(s->native,&s->frame);
          if(released){failure(s,74,released);break;}
          if(s->tiles&&fIdx<pianovideo::stream::Credits) emitFrame(s,0,s->tile[fIdx].canvas,false);
          else emitFrame(s,0);
        }else if(s->tiles&&fIdx<pianovideo::stream::Credits){
          auto &t=s->tile[fIdx];
          if((flags&2)||s->frame.length==0u){
            const int released=piano_video_native_frame_release(s->native,&s->frame);
            if(released){failure(s,74,released);break;}
            emitFrame(s,0,t.canvas,false);
          }else{
            contract::Surface v{};
            bool ok=lookupSurface(s,t.surfaceId,v,&t.at);
            pianovideo::vtsurface::CopyOutcome copyRc=pianovideo::vtsurface::CopyOutcome::FatalError;
            if(ok) copyRc=copyTile(s,s->frame,v,t.at);
            const bool lockSkipped=(copyRc==pianovideo::vtsurface::CopyOutcome::TransientLockFailed);
            ok=ok&&(copyRc==pianovideo::vtsurface::CopyOutcome::Ok);
            const bool disposed=releaseSurface(s);ok=ok&&disposed;
            const int released=piano_video_native_frame_release(s->native,&s->frame);
            if(released){failure(s,74,released);break;}
            if(lockSkipped) emitFrame(s,0,t.canvas,false);
            else emitFrame(s,ok?0:kDecodeError,t.canvas,ok);
          }
        }else if((flags&2)||s->frame.length==0u){
          const int released=piano_video_native_frame_release(s->native,&s->frame);
          if(released){failure(s,74,released);break;}emitFrame(s,0);
        }else{
          uint8_t b[128];const uint64_t id=s->nextRequest++;Writer w(b,sizeof b);
          w.header(cc("Dbuf"),FlagHostRequest,s->uuid,id);w.s64(cc(",frm"),int64_t(s->currentToken));requestDbuf(s,w,b,id);
        }
      }
    }
    // Submit the oldest accepted AU (or retire an ordered droppedNoOutput slot once all earlier
    // frames have completed). EBD releases DMA input, never frame credit.
    IOLockLock(s->lock);
    int chosen=-1;uint64_t oldest=UINT64_MAX;
    int oldestInFlight=-1;uint64_t oldestInFlightSerial=UINT64_MAX;
    bool hasInFlight=false;
    unsigned pendingOutputCount=0;
    const bool finishNow=s->finishWanted;
    for(unsigned i=0;i<pianovideo::stream::Credits;++i){
      auto &f=s->frames.frames[i];
      if(f.phase==pianovideo::stream::Phase::Queued&&f.serial<oldest){chosen=int(i);oldest=f.serial;}
      if((f.phase==pianovideo::stream::Phase::Queued||f.phase==pianovideo::stream::Phase::Submitted||f.phase==pianovideo::stream::Phase::Delivering)&&!(f.flags&2u)&&!s->inputs[i].dropNoOutput)
        ++pendingOutputCount;
      if(f.phase==pianovideo::stream::Phase::Submitted||f.phase==pianovideo::stream::Phase::Delivering){
        hasInFlight=true;
        const bool better=(oldestInFlight<0)
            || (!(f.flags&2u) && (s->frames.frames[oldestInFlight].flags&2u))
            || (((f.flags&2u) == (s->frames.frames[oldestInFlight].flags&2u)) && f.serial<oldestInFlightSerial);
        if(better){oldestInFlight=int(i);oldestInFlightSerial=f.serial;}
      }
    }
    const bool dropChosen=(chosen>=0)&&s->inputs[chosen].dropNoOutput;
    bool emitDropNow=false;
    if(dropChosen){
      const bool earlier=s->frames.hasEarlierPending(s->frames.frames[chosen].serial);
      if(earlier||s->current||s->guest.type||s->pendingPrefetch||s->dbufGuest.type||s->frame.memory||s->frame.zcSlot>=0||s->frame.noOutput){
        chosen=-1;
      }else{
        auto &f=s->frames.frames[chosen];
        s->inputs[chosen].dropNoOutput=false;
        f.phase=pianovideo::stream::Phase::Delivering;
        s->current=true;s->currentAccepted=true;s->currentToken=f.token;
        s->currentFlags=f.flags;s->currentSync=f.sync;s->currentSyncRequest=f.syncRequest;
        f.sync=false;f.syncRequest=0;
        emitDropNow=true;
      }
    }
    const bool chosenNoOutput=(chosen>=0)&&(!dropChosen)&&((s->frames.frames[chosen].flags&2u)!=0u||!s->inputs[chosen].shown);
    const bool hasOutputInFlight=(oldestInFlight>=0)&&((s->frames.frames[oldestInFlight].flags&2u)==0u);
    IOLockUnlock(s->lock);
    if(emitDropNow){
      didWork=true;
      if(s->tiles) emitFrame(s,0,s->tile[chosen].canvas,false);
      else emitFrame(s,0);
      continue;
    }
    if(s->native&&s->zcState!=Session::ZcDisabled){
      const unsigned liveZc=piano_video_native_zc_queued_count(s->native);
      if(s->zcQueued!=liveZc) s->zcQueued=liveZc;
    }
    const bool chosenStartsNoOutZc=chosen>=0&&chosenNoOutput&&s->zcState==Session::ZcActive&&s->zcQueued==0u;
    const bool chosenNeedsZc=(chosen>=0&&!chosenNoOutput)||chosenStartsNoOutZc;
    const uint64_t prefetchTok=chosenNeedsZc?s->frames.frames[chosen].token
                              :hasOutputInFlight?s->frames.frames[oldestInFlight].token:0u;
    if((chosen>=0||hasOutputInFlight)&&s->zcState!=Session::ZcDisabled){
      if(!s->native){failure(s,71,kBadState);break;}
      if(!s->nativePrepared){
        const int prc=piano_video_native_prepare(s->native,&s->config);
        if(prc<0){IOLog("PianoVideoVT V6: prepare failed rc=%d session=%u %ux%u\n",prc,s->native,s->config.width,s->config.height);failure(s,71,prc);break;}
        s->nativePrepared=true;
      }
      const bool is4K = (uint64_t(s->config.width) * uint64_t(s->config.height) > 1920ull * 1088ull);
      const unsigned wantPrefetch = s->clock.targetPrefetchDepth(true, is4K);
      droidvm_vthost_prefetch_depth = wantPrefetch;
      if(pianovideo::stream::shouldPrefetchZc(true,s->zcQueued,wantPrefetch,
            chosenNeedsZc,hasOutputInFlight,finishNow,false,s->dbufGuest.type!=0,s->pendingPrefetch,
            pendingOutputCount,false)){
        bool reusedSpare=false;
        while(s->spareSurfaces>0){
          const unsigned spareIdx=s->spareZcSlots[--s->spareSurfaces];
          if(spareIdx>=kSurfaceCacheSize)continue;
          CachedSurface &slot=s->mapCache[spareIdx];
          if(!slot.zcSpare)continue;
          slot.zcSpare=false;
          if(!slot.zcMapped||slot.zcInFlight||!slot.zcBytes)continue;
          if(!lockSurface(slot,pianovideo::vtsurface::kLockWrite))continue;
          const uint64_t zcOff=slot.allocOffset+slot.meta.plane[0].offset;
          if(pianovideo::direct::needsCacheMaint(piano_video_native_dma_coherent(), slot.cacheable) &&
             slot.dst && zcOff <= slot.mapLen && slot.zcBytes <= slot.mapLen - zcOff) {
            cleanAndInvalidateSurfaceRange(slot.dst + zcOff, slot.zcBytes);
            ++s->directMode.cacheMaintOps;
          }
          if(piano_video_native_zc_queue(s->native,spareIdx,slot.zcBytes)==0){
            slot.zcInFlight=true;
            ++s->zcQueued;
            didWork=true;
            reusedSpare=true;
            break;
          }
          unlockSurface(slot);
        }
        if(!reusedSpare){
          didWork=true;
          s->pendingPrefetch=true;
          s->prefetchToken=prefetchTok;
          uint8_t b[128];const uint64_t id=s->nextRequest++;Writer w(b,sizeof b);
          w.header(cc("Dbuf"),FlagHostRequest,s->uuid,id);w.s64(cc(",frm"),int64_t(prefetchTok));
          if(!requestDbuf(s,w,b,id))s->pendingPrefetch=false;
        }
      }
    }
    if(chosen>=0){
      if(!s->native){failure(s,72,kBadState);break;}
      auto &in=s->inputs[chosen];auto &record=s->frames.frames[chosen];
      // On frame 0 in ZcAuto, wait briefly for the first Dbuf reply so frame 0 starts Zero-Copy.
      // Wakes immediately on workEvent (Dbuf reply, dinv, or teardown).
      if(!nativeStarted&&s->zcState==Session::ZcAuto&&s->pendingPrefetch){
        IOLockLock(s->lock);
        if(!s->stopping&&!s->invalidating&&!s->firstError&&!s->workEvent&&!s->dbufGuest.replied){
          uint64_t dl=0;clock_interval_to_deadline(100u,kMillisecondScale,&dl); // no-poll-exempt: one-time frame-0 ZcAuto Dbuf reply wait
          IOLockSleepDeadline(s->lock,&s->workEvent,dl,THREAD_UNINT);
        }
        s->workEvent=false;
        IOLockUnlock(s->lock);
        continue;
      }
      const int rc=piano_video_native_submit_ex(s->native,in.bytes,in.size,record.token,&s->config,in.shown);
      if(rc<0){IOLog("PianoVideoVT V6: submit failed rc=%d session=%u %ux%u\n",rc,s->native,s->config.width,s->config.height);failure(s,72,rc);break;}
      if(!rc){
        didWork=true;
        const bool wasStarted=nativeStarted;
        if(!nativeStarted&&s->zcState==Session::ZcAuto){
          // Frame 0 opened VPU30 in arena-RAW mode (zc=0); never attempt ZC mid-session.
          s->zcState=Session::ZcDisabled;
        }
        nativeStarted=true;in.size=0;
        if(!wasStarted){
          pianovideo::native::Layout pscLayout{};
          if(piano_video_native_layout(s->native,&pscLayout))
            refreshDpbaPostPsc(s,pscLayout.codedWidth,pscLayout.codedHeight,pscLayout.colorInfo);
        }
        const uint64_t subNow=nowUs();
        s->timing.onSubmit(record.token,subNow);
        s->clock.lastSubmitUs=subNow;
        IOLockLock(s->lock);if(!s->stopping)record.phase=pianovideo::stream::Phase::Submitted;IOLockUnlock(s->lock);
      }
    }
    IOLockLock(s->lock);
    const bool finish=s->finishWanted;
    const bool rejectedPending=(s->rejected.count!=0);
    const bool waitingGuest=(s->guest.type!=0)||(s->dbufGuest.type!=0);
    const unsigned inFlightCount=s->frames.pending;
    IOLockUnlock(s->lock);
    if(finish&&chosen<0&&pianovideo::stream::joinFinishReady(inFlightCount,s->current,s->pendingPrefetch,
          waitingGuest,(s->frame.memory!=nullptr||s->frame.zcSlot>=0||s->frame.noOutput),rejectedPending)){
      // Join-only dfin barrier (ref: erhai Sm8750VideoVTHost.cpp:594-605): wait until all accepted
      // frames retire without sending destructive HFI_CMD_DRAIN and without resetting s->hevcRa,
      // preserving DPB references across preroll/seek joins.
      IOLockLock(s->lock);
      const bool done=(s->frames.pending==0)&&!s->stopping&&!s->firstError;
      Header h;h.type=s->finishType?s->finishType:cc("dfin");h.request=s->finishRequest;memcpy(h.uuid,s->uuid,16);
      if(done){s->finishWanted=false;s->finishDeadline=0;}
      IOLockUnlock(s->lock);
      if(done){
        didWork=true;
        status(s->client,h,0);
        IOLog("PianoVideoVT V6: join-only finish barrier session %u pending0\n",s->native);
      }
    }
    if(didWork) continue;
    const bool activeVpu=nativeStarted&&(chosen>=0||hasInFlight||finish);
    bool needSleep=false;
    IOLockLock(s->lock);
    needSleep=!s->stopping&&!s->firstError&&!s->workEvent;
    if(s->native){
      // Read the admission state again under the same lock used by queue().
      // Only the scheduler lock is nested here, never the hardware lock.
      const bool idleDrained=needSleep&&!s->invalidating&&!s->frames.pending&&!s->finishWanted&&
          !s->assembling&&!s->rejected.count&&!s->guest.type&&!s->dbufGuest.type&&
          !s->invalidateGate.unanswered&&!s->current&&!s->pendingPrefetch&&!s->zcQueued&&
          !s->frame.memory&&s->frame.zcSlot<0&&!s->frame.noOutput;
      if(!piano_video_native_mark_idle(s->native,idleDrained,&s->lease))needSleep=false;
    }
    if(!needSleep) s->workEvent=false;
    IOLockUnlock(s->lock);
    if(needSleep){
      if(activeVpu) {
        const uint32_t waitMs=s->clock.workerWaitMs(activeVpu,inFlightCount,waitingGuest);
        (void)piano_video_native_irq_wait(irqSeen, waitMs);
      } else {
        IOLockLock(s->lock);
        if(!s->stopping&&!s->firstError&&!s->workEvent){
          uint64_t dl=0;
          // ACK, invalidate and a new admission all set workEvent under
          // this lock. No periodic pump is needed for an idle callback.
          const uint64_t at=nowMs();
          const uint64_t limit=s->callbackWait.parked(s->guest.request)?s->callbackWait.idleUntil:0;
          const uint32_t waitMs=limit?uint32_t(limit>at?limit-at:1u):100u;
          clock_interval_to_deadline(waitMs,kMillisecondScale,&dl);
          IOLockSleepDeadline(s->lock,&s->workEvent,dl,THREAD_UNINT);
        }
        s->workEvent=false;
        IOLockUnlock(s->lock);
      }
    }
  }
  // Cancellation suppresses success before STOP/CLOSE. Old epoch replies cannot
  // enter a new session: destroy() joins this worker before releasing the client.
  // Per erhai b9aef621 (BSD-2-Clause-Patent), an invalidated session still completes
  // every accepted async frame (and tile) with a dropped completion so callers such
  // as VTDecompressionSessionInvalidate never hang waiting on Demt/TDem.
  IOLockLock(s->lock);const bool invalidated=s->invalidating;s->stopping=true;s->guest.cancel();s->dbufGuest.cancel();
  const bool finish=s->finishWanted;const uint64_t finishID=s->finishRequest;
  const uint32_t finishType=s->finishType?s->finishType:cc("dfin");s->finishWanted=false;s->finishDeadline=0;
  const uint32_t emitType=s->tiles?cc("TDem"):cc("Demt");
  const uint32_t tokKey=s->tiles?cc(",til"):cc(",frm");
  const int termErr=invalidated?0:pianovideo::stream::externalDecodeError(s->firstError);
  const auto emitExitDropped=[&](uint64_t token,uint32_t flags,int err,const uint8_t *canvasUuid){
    const uint64_t reqId=s->nextRequest++;
    uint8_t b[192];Writer w(b,sizeof b);w.header(emitType,FlagHostRequest,s->uuid,reqId);
    w.s64(tokKey,int64_t(token));w.s32(cc(",err"),err);w.u32(cc(",inf"),contract::completionInfo(flags,false,err));
    if(canvasUuid)w.uuid(cc(",uui"),canvasUuid);
    const bool tracked=s->invalidateGate.onRequestSent(reqId,emitType);
    IOLockUnlock(s->lock);
    const bool sent=send(s->client,w,b);
    IOLockLock(s->lock);
    if(tracked&&!sent)s->invalidateGate.cancelRequest(reqId,emitType);
  };
  if(s->current && !s->currentAccepted && !s->currentEmitted && (s->tiles || !s->currentSync)){
    emitExitDropped(s->currentToken,s->currentFlags,termErr,nullptr);
  }
  if(s->current && s->currentSync && s->currentSyncRequest){
    const uint64_t syncReq=s->currentSyncRequest;s->currentSync=false;s->currentSyncRequest=0;
    IOLockUnlock(s->lock);sendSyncReply(s,syncReq,pianovideo::stream::externalDecodeError(s->firstError),false);IOLockLock(s->lock);
  }
  contract::RejectedFrame rejection;
  while(s->rejected.pop(rejection))emitExitDropped(uint64_t(rejection.token),1u,invalidated?0:kDecodeError,nullptr);
  // Complete deferred (Admitting) dfrm replies before exitEmit so macOS 27.3
  // retires every accepted async frame cleanly on failure or invalidation.
  // Ref: erhai vt/Sm8750VideoVTHost.cpp:663-671 (BSD-2-Clause-Patent).
  for(unsigned i=0;i<pianovideo::stream::Credits;++i)if(s->inputs[i].reply){
    const uint64_t req=s->inputs[i].reply;
    s->inputs[i].reply=s->inputs[i].deadline=0;
    const auto plan=pianovideo::stream::heldCleanupPlan(invalidated,kDecodeError);
    uint8_t b[128];Writer w(b,sizeof b);w.header(s->tiles?cc("dtil"):cc("dfrm"),FlagReply,s->uuid,req);
    w.s32(cc(",err"),plan.error);w.u32(cc(",inf"),plan.info);
    IOLockUnlock(s->lock);const bool sent=send(s->client,w,b);IOLockLock(s->lock);
    pianovideo::stream::completeHeldReply(s->frames.frames[i],plan,sent);
  }
  for(unsigned i=0;i<pianovideo::stream::Credits;++i){
    auto &f=s->frames.frames[i];
    if(pianovideo::stream::exitEmit(f,s->tiles)){
      emitExitDropped(f.token,f.flags,termErr,s->tiles?s->tile[i].canvas:nullptr);
      f.phase=pianovideo::stream::Phase::Emitted;
    }
    if(f.phase!=pianovideo::stream::Phase::Free && f.sync && f.syncRequest){
      const uint64_t syncReq=f.syncRequest;f.sync=false;f.syncRequest=0;
      IOLockUnlock(s->lock);sendSyncReply(s,syncReq,pianovideo::stream::externalDecodeError(s->firstError),false);IOLockLock(s->lock);
    }
  }
  s->frames.cancel();IOLockUnlock(s->lock);
  if(s->currentZcSlot>=0&&s->currentZcSlot<int(kSurfaceCacheSize)){
    s->mapCache[s->currentZcSlot].zcInFlight=false;
    s->currentZcSlot=-1;
  }
  if(s->native)piano_video_native_cancel(s->native,&s->lease);
  returnDecoderFrame(s);
  for(auto &in:s->inputs)if(in.bytes){IOFree(in.bytes,in.alloc);in={};}
  if(finish){Header h;h.type=finishType;h.request=finishID;memcpy(h.uuid,s->uuid,16);status(s->client,h,kDecodeError);}
  const uint32_t closedSid=s->native;
  closeNativeDecoder(s);
  if(!s->native&&!s->lease.pinned)closeSurface(s,true);
  IOLog("PianoVideoVT V6: worker close session %u status %d pending0 cancelled %u rasl-drop %u late %u map %u/%u high-water %u lock-skip %u\n",
        closedSid,s->closeError,s->frames.cancelled,s->hevcRa.droppedRasl,s->clock.lateFrames,
        s->directMode.maps,s->directMode.rejectCount,s->frames.highWater,s->lockRecovery.totalSkips);
  IOLog("PianoVideoVT V6p: surface final lookup %u retain %u release %u mem-bal %d map-bal %d zc-bal %d root-bal %d stale %u lru %u skip %u\n",
        s->surfaceLookups,s->surfRetains,s->surfaceReleases,
        int(s->memPrepares)-int(s->memCompletes),
        int(s->maps)-int(s->mapsReleased),
        int(s->zcMaps)-int(s->zcUnmaps),
        int(s->surfaceOpens)-int(s->surfaceCloses),
        s->staleEvicts,s->lruEvicts,s->busySkips);
  const uint64_t finalAckUs=s->timing.stages[unsigned(pianovideo::timing::Stage::ReadyAck)].avgUs();
  if(s->timing.stages[unsigned(pianovideo::timing::Stage::ReadyAck)].count)
    droidvm_vthost_ack_avg_us=finalAckUs>UINT32_MAX?UINT32_MAX:uint32_t(finalAckUs);
  piano_video_vt_publish_telemetry();
  // Resolve and send dinv reply while s->workerRunning is still true so teardown()/destroy()
  // cannot free s before this worker finishes touching s->lock/client/uuid.
  uint64_t dinvReq=0;
  int dinvErr=0;
  IOLockLock(s->lock);
  s->invalidateGate.onWorkerExit();
  const bool sendDinv=s->invalidateGate.takeAnswer(dinvReq);
  if(sendDinv)dinvErr=s->closeError?kDecodeError:0;
  IOLockUnlock(s->lock);
  if(sendDinv){Header h;h.type=cc("dinv");h.request=dinvReq;memcpy(h.uuid,s->uuid,16);status(s->client,h,dinvErr);}
  IOLockLock(s->lock);s->workerRunning=false;IOLockWakeup(s->lock,&s->workerRunning,false);IOLockUnlock(s->lock);
  thread_terminate(current_thread());
}
void teardown(Session *s) {
  IOLockLock(s->lock);s->invalidating=true;s->stopping=true;s->workEvent=true;
  IOLockWakeup(s->lock,&s->workEvent,false);
  IOLockWakeup(s->lock,&s->busy,false);
  piano_video_native_irq_kick();
  while(s->workerRunning){
    uint64_t dl=0;clock_interval_to_deadline(s->controls.cancelTimeoutMs?s->controls.cancelTimeoutMs:250u,kMillisecondScale,&dl);
    (void)IOLockSleepDeadline(s->lock,&s->workerRunning,dl,THREAD_UNINT);
    if(s->workerRunning) piano_video_native_irq_kick();
  }
  IOLockUnlock(s->lock);
  returnDecoderFrame(s);
  closeNativeDecoder(s);
  s->spareSurfaces=0;
  s->frag.reset([](void *p,uint32_t sz){IOFree(p,sz);});
  for(auto &in:s->inputs)if(in.bytes){IOFree(in.bytes,in.alloc);in={};}
  const bool released=!s->native&&!s->lease.pinned;
  if(released)closeSurface(s,true);
  IOLog("PianoVideoVT V5a: invalidate safe worker-joined 1 surfaces-released %u close-status %d\n",
        unsigned(released),s->closeError);
}
void disposeJoinedDecoder(void *context) {
  auto *s=static_cast<Session *>(context);
  if(s->lease.pinned)closeSurface(s,true);
  IOLockFree(s->lock);
  delete s;
}
void destroy(Session *s){
  if(!s)return;
  teardown(s);
  s->client=nullptr;
  if(s->lease.pinned&&piano_video_native_defer_joined(&s->lease,s,disposeJoinedDecoder))return;
  disposeJoinedDecoder(s);
}
bool descriptor(Client *c,const Header &h,const uint8_t *m,uint32_t n,contract::FormatReport &r,pianovideo::codec::Config *cfg=nullptr) {
  const bool valid=contract::formatRequest(m,n,r,cfg);
  IOLog("PianoVideoVT V5b: format %c%c%c%c request %llu pid %d fds-type %08x bytes %u declared %u codec %08x size %ux%u extensions %u atoms %u terminal-zero4 %u avcC %u decision %s\n",
    int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,c->pid,
    r.parameterType,r.bytes,r.declared,r.codec,r.width,r.height,r.extensionBytes,r.atomBytes,unsigned(r.terminalZero),r.avcBytes,r.decision);
  return valid;
}
void attributes(Session *s) {
  auto *p=new vtwire::PlistMessage<1024>();if(!p){failure(s,10,kNoMemory);return;}
  const auto a=pianovideo::direct::attributesFor(s->config.width,s->config.height,s->config.codedWidth,s->config.codedHeight,
                                                    s->config.bitDepth?s->config.bitDepth:8u,&s->config.color);
  const int attrs=pianovideo::direct::buildDpbaDict(*p,a);
  Writer w(p->bytes,sizeof p->bytes);w.header(cc("Dpba"),0,s->uuid,0);w.plist(cc(",pba"),*p,attrs);send(s->client,w,p->bytes);delete p;
  s->dpbaExtRight=a.extendedPixelsRight;
  s->dpbaExtBottom=a.extendedPixelsBottom;
  s->dpbaAllocBytes=a.expectedRawBytes;
  IOLog("PianoVideoVT V5a: Dpba active %ux%u extR %u extB %u alloc %u fmt=%08x matrix=%s prim=%s xfer=%s align %u/%u\n",
        a.width,a.height,a.extendedPixelsRight,a.extendedPixelsBottom,a.expectedRawBytes,a.pixelFormat,
        a.ycbcrMatrix?a.ycbcrMatrix:"none",a.colorPrimaries?a.colorPrimaries:"none",
        a.transferFunction?a.transferFunction:"none",a.bytesPerRowAlignment,a.planeAlignment);
}
void tileRequirements(Session *s) {
  auto *p=new vtwire::PlistMessage<contract::kTileStartBytes>();if(!p){failure(s,10,kNoMemory);return;}
  Writer w(p->bytes,sizeof p->bytes);
  if(contract::tileStart(w,s->uuid,s->config.pixelFormat(),contract::kMaxCanvasSide,contract::kMaxCanvasSide,*p))
    send(s->client,w,p->bytes);
  else failure(s,10,kNoMemory);
  delete p;
}
int start(Session *s,const Header &h,const uint8_t *m,uint32_t n,bool tiles=false) {
  contract::FormatReport r;if(!descriptor(s->client,h,m,n,r,&s->scratchConfig))return kUnsupported;
  IOLockLock(s->lock);const bool started=s->started||s->stopping;IOLockUnlock(s->lock);if(started)return kBadState;
  if(s->codecFourcc && !sameCodecFourcc(s->codecFourcc,s->scratchConfig.fourcc))return kUnsupported;
  s->controls = pianovideo::controls::muyuNativeControls();
  s->controls.allowAv1 = piano_video_native_av1_enabled();
  s->controls.allowHevc10Bit = piano_video_native_hevc10_enabled();
  s->controls.allowAv110Bit = piano_video_native_av1_10bit_enabled();
  s->controls.vp9Mode = piano_video_native_vp9_enabled()
      ? pianovideo::controls::Vp9Mode::EnabledBringup
      : pianovideo::controls::Vp9Mode::DisabledFallbackSw;
  const uint32_t dmode=tiles?0u:piano_video_native_direct_mode();
  s->controls.allowDirectOutput = (dmode != 0u);
  const auto admit=pianovideo::controls::evaluate(s->controls,{
      s->scratchConfig.kind,s->scratchConfig.width,s->scratchConfig.height,
      s->scratchConfig.bitDepth?s->scratchConfig.bitDepth:8u,0u,false,s->controls.allowDirectOutput});
  if(admit.vtStatus != 0){
    IOLog("PianoVideoVT: %s rejected codec %u %ux%u %ubit verdict=%s -> fallback-sw\n",
          tiles?"dsts":"dsta",unsigned(s->scratchConfig.kind),s->scratchConfig.width,s->scratchConfig.height,
          s->scratchConfig.bitDepth,pianovideo::controls::verdictName(admit.verdict));
    return admit.vtStatus;
  }
  uint32_t nativeSid=0;
  const int orc=piano_video_native_open_budget(&nativeSid,&s->scratchConfig,s->controls.allowDirectOutput);
  if(orc!=0 || !nativeSid){
    IOLog("PianoVideoVT: %s rejected over-budget codec %u %ux%u %ubit rc=%d -> -12910\n",
          tiles?"dsts":"dsta",unsigned(s->scratchConfig.kind),s->scratchConfig.width,s->scratchConfig.height,
          s->scratchConfig.bitDepth,orc);
    return kUnsupported;
  }
  s->config=s->scratchConfig;
  s->native=nativeSid;
  s->lease.sid=nativeSid;
  s->tiles=tiles;
  s->nativePrepared=false;s->nativeInputSubmitted=false;s->pendingPrefetch=false;s->zcQueued=0;s->spareSurfaces=0;s->currentZcSlot=-1;
  s->dpbaExtRight=0;s->dpbaExtBottom=0;s->dpbaAllocBytes=0;
  s->hevcRa.reset(false);
  s->clock.init(s->config.width,s->config.height);
  s->timing.reset(s->clock.targetIntervalUs);
  const auto pol=dmode==0u?pianovideo::direct::Policy::Off:(dmode>=2u?pianovideo::direct::Policy::DirectOnly:pianovideo::direct::Policy::Auto);
  s->directMode.init(pol);
  s->zcState=dmode?Session::ZcAuto:Session::ZcDisabled;
  s->started=true;s->workerRunning=true;s->invalidateGate.workerRunning=true;thread_t t=nullptr;
  if(kernel_thread_start(worker,s,&t)!=KERN_SUCCESS){
    s->workerRunning=false;s->invalidateGate.workerRunning=false;s->stopping=true;
    piano_video_native_close(s->native,&s->lease);s->native=0;
    return kNoMemory;
  }
  thread_deallocate(t);
  if(tiles) tileRequirements(s);
  else attributes(s);
  IOLog("PianoVideoVT V5a: %s native session %08x codec %u %ux%u %ubit vps=%u sps=%u pps=%u%s\n",
        tiles?"dsts":"dsta",s->native,unsigned(s->config.kind),s->config.width,s->config.height,s->config.bitDepth,
        s->config.hevc.vpsCount,s->config.hevc.spsCount,s->config.hevc.ppsCount,tiles?" tiles=1":"");
  return 0;
}
int queue(Session *s,uint64_t requestId,const uint8_t *m,uint32_t n,contract::InputReport &r,
          bool tile=false,const uint32_t *ids=nullptr,unsigned surfaces=0){
  if(tile!=s->tiles||!contract::inputRequest(m,n,r,&s->config,&s->scratchConfig,tile))return kBadData;
  if(tile&&(surfaces!=1||!ids||!ids[0])){r.decision="tile-surface";return kBadData;}
  IOLockLock(s->lock);
  if(!s->started||s->stopping||s->firstError||s->finishWanted||s->frames.pending==pianovideo::stream::Credits||s->frames.find(uint64_t(r.token))){
    IOLockUnlock(s->lock);r.decision="state-or-credit-or-duplicate";return kBadState;
  }
  const bool first=!s->nativeInputSubmitted;
  // Honor ResetDecoderBeforeDecoding (r.restart) for H.264/HEVC/AV1/VP9 by prepending out-of-band
  // parameter sets / sequence headers on restart as well as on the initial access unit.
  bool forcePrepend=first||r.restart;
  bool craRestart=false;
  bool dropNoOutput=false;
  auto nextRa = s->hevcRa;
  bool updateRa = false;
  if(s->config.kind==pianovideo::session::Codec::Hevc && r.isHevc){
    // Rewrite both initial CRA (!entry.open) and post-reset seek CRA (r.restart) to BLA_W_LP.
    craRestart = s->hevcRa.shouldRewriteCraAsBla(r.hevcPicture, r.restart);
    const auto act=nextRa.classify(r.hevcPicture,first,r.restart);
    updateRa = true;
    if(act==pianovideo::hevc::RaAction::RejectWaitIrap){
      IOLockUnlock(s->lock);r.decision="first-picture-not-IDR";return kBadData;
    }
    if(act==pianovideo::hevc::RaAction::DropNoOutput){
      dropNoOutput=true;
      r.decision="hevc-rasl-drop-no-output";
    }else if(act==pianovideo::hevc::RaAction::PrependParamsAndDecode){
      forcePrepend=true;
    }
  } else if(first&&!r.isKey){
    IOLockUnlock(s->lock);r.decision="first-picture-not-IDR";return kBadData;
  }
  unsigned idx=pianovideo::stream::Credits;
  for(unsigned i=0;i<pianovideo::stream::Credits;++i)
    if(s->frames.frames[i].phase==pianovideo::stream::Phase::Free){idx=i;break;}
  if(idx==pianovideo::stream::Credits){IOLockUnlock(s->lock);r.decision="credit-or-duplicate";return kBadState;}
  auto &in=s->inputs[idx];
  uint32_t normalized=0;
  if(!dropNoOutput){
    const uint32_t cap=(r.bytes<=contract::kMaxAuBytes-4096u)?(r.bytes+4096u):contract::kMaxAuBytes;
    if(cap>in.alloc){
      uint32_t newCap=(cap+4095u)&~4095u;
      if(newCap>contract::kMaxAuBytes)newCap=contract::kMaxAuBytes;
      uint8_t *nb=static_cast<uint8_t *>(IOMalloc(newCap));
      if(!nb){IOLockUnlock(s->lock);return kNoMemory;}
      if(in.bytes)IOFree(in.bytes,in.alloc);
      in.bytes=nb;in.alloc=newCap;in.size=0;
    }
    normalized=contract::normalize(r.data,r.bytes,in.bytes,in.alloc,s->config,forcePrepend,craRestart);
    if(!normalized){IOLockUnlock(s->lock);return kBadData;}
  }
  const bool sync=!(r.flags&1u);
  // Withdraw the idle offer before granting a credit. If budget eviction
  // won, the transport must not enqueue a completion on the old worker.
  if(!piano_video_native_mark_idle(s->native,false,&s->lease)){
    IOLockUnlock(s->lock);r.decision="native-retiring";r.transportReject=true;return kBadState;
  }
  auto *record=s->frames.accept(uint64_t(r.token),r.flags,false,sync,sync?requestId:0u,sync?(nowMs()+8000u):0u);
  if(!record||record!=&s->frames.frames[idx]){IOLockUnlock(s->lock);r.decision="credit-or-duplicate";return kBadState;}
  if(updateRa) s->hevcRa = nextRa;
  if(!dropNoOutput) s->nativeInputSubmitted = true;
  if(tile){s->tile[idx].at=r.at;memcpy(s->tile[idx].canvas,r.canvas,16);s->tile[idx].surfaceId=ids[0];}
  in.size=normalized;in.reply=0;in.deadline=0;in.dropNoOutput=dropNoOutput;in.shown=dropNoOutput?false:r.showFrame;
  if(r.durScale>0 && r.durVal>0) s->clock.onSampleDuration(r.durVal,r.durScale);
  s->timing.onAccept(uint64_t(r.token),nowUs());
  const unsigned pending=s->frames.pending;
  // Successful admission returns with the session lock held through reply
  // enqueue/publication. Error paths unlock themselves. This also prevents an
  // unrelated worker failure from settling an unpublished frame too early.
  if(s->perfTotal<2)
    IOLog("PianoVideoVT V6: accepted session %u token %llu flags %u normalized-bytes %u drop %u pending %u\n",
          s->native,uint64_t(r.token),r.flags,normalized,unsigned(dropNoOutput),pending);
  droidvm_vthost_frames_in=droidvm_vthost_frames_in+1;return 0;
}
void capabilities(Client *c,const Header &h,const uint8_t *m,uint32_t n) {
  int32_t codec=0,version=0;
  if(!paramS32(m,n,cc(",cod"),codec)||!paramS32(m,n,cc(",ver"),version)||version!=6||!piano_video_native_ready()){
    status(c,h,kUnsupported);
    return;
  }
  auto *p=new vtwire::PlistMessage<2048>();
  if(!p){status(c,h,kNoMemory);return;}
  const int root=contract::decoderCapabilities(*p,uint32_t(codec),piano_video_native_hevc10_enabled(),
                                               piano_video_native_av1_enabled(),piano_video_native_vp9_enabled());
  if(root<0){delete p;status(c,h,kUnsupported);return;}
  Writer w(p->bytes,sizeof p->bytes);
  w.header(h.type,FlagReply,h.uuid,h.request);
  w.s32(cc(",err"),0);
  w.u32(cc(",ver"),6);
  w.plist(cc(",dca"),*p,root);
  send(c,w,p->bytes);
  delete p;
}
void inventory(Client *c,const Header &h) {
  constexpr uint32_t kReplyBytes = pianovideo::vtenc::kDecoderReplyBytes;
  Plist *p=new Plist();if(!p){status(c,h,kNoMemory);return;}
  uint8_t *b=static_cast<uint8_t *>(IOMalloc(kReplyBytes));
  if(!b){delete p;status(c,h,kNoMemory);return;}
  int entries[4]={};
  unsigned count=0;
  const bool isDec = (h.type==cc("decs"));
  if(isDec&&piano_video_native_ready()){
    pianovideo::vtenc::buildDecoderInventory(*p,piano_video_native_av1_enabled(),piano_video_native_vp9_enabled(),entries,count);
  }else if(h.type==cc("encs")&&piano_video_native_ready()&&piano_video_native_enc_enabled()){
    entries[0]=pianovideo::vtenc::buildEncoderInventoryEntry(*p,false);
    entries[1]=pianovideo::vtenc::buildEncoderInventoryEntry(*p,true);
    count=2;
  }
  const int list=p->array(entries,count);
  Writer w(b,kReplyBytes);w.header(h.type,FlagReply,h.uuid,h.request);w.plist(isDec?cc(",dec"):cc(",enc"),*p,list);w.u32(cc(",ver"),6);
  const bool ok = send(c,w,b);
  const uint32_t bytes = w.size();
  IOFree(b,kReplyBytes);delete p;
  IOLog("PianoVideoVT V5a: inventory version6 %s=%u bytes=%u ok=%u\n",isDec?"decoders":"encoders",count,bytes,unsigned(ok));
}
void properties(Client *c,const Header &h,bool value,Session *s) {
  Plist *p=new Plist();if(!p){status(c,h,kNoMemory);return;}uint8_t b[512];int root;
  if(value){
    bool hardware=false;
    if(s){IOLockLock(s->lock);hardware=s->started&&!s->stopping;IOLockUnlock(s->lock);}
    root=p->boolean(hardware);
  }
  else{
    const int keys[]={p->string("PropertyType"),p->string("ReadWriteStatus")};const int values[]={p->string("Boolean"),p->string("ReadOnly")};
    const int name=p->string("UsingHardwareAcceleratedVideoDecoder"),type=p->dict(keys,values,2);root=p->dict(&name,&type,1);
  }
  Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.plist(value?cc(",val"):cc(",sup"),*p,root);send(c,w,b);delete p;
}

// ----------------------------------------------------------------------------------------------- Hardware Encode Host Session
struct EncJob {
  pianovideo::admission::Ticket reply;
  uint64_t token = 0, serial = 0;
  uint32_t surfaceId = 0;
  int64_t ptsVal = 0, durVal = 0;
  int32_t ptsScale = 90000, durScale = 90000;
  bool forceKey = false, active = false, submitted = false;
};
struct EncSession {
  static constexpr unsigned kMaxJobs = 32;
  Client *client = nullptr;
  uint8_t uuid[16] = {};
  uint32_t native = 0, codecFourcc = 0;
  IOLock *lock = nullptr;
  bool started = false, nativeStarted = false, epbaPending = false, stopping = false, invalidating = false, workerRunning = false, workEvent = false;
  bool sentFormatDesc = false, waitingFormatReply = false, waitingEmitReply = false, waitingDroppedEmit = false;
  bool finishWanted = false, drainStarted = false;
  pianovideo::vtsurface::TransientLockPolicy lockRecovery;
  uint64_t epbaRequest = 0, estaRequest = 0;
  uint64_t finishRequest = 0, nextRequest = 100, jobSerial = 0, lastPts = 0;
  int firstError = 0, closeError = 0, replyError = 0;
  pianovideo::stream::Guest guest;
  pianovideo::native::EncConfig cfg;
  IOService *surfaceRootSvc = nullptr;
  CachedSurface mapCache[kSurfaceCacheSize] = {};
  uint64_t cacheClock = 0;
  unsigned perfEncoded = 0;
  EncJob jobs[kMaxJobs] = {};
  pianovideo::encode::ReusableBuffer avccBuf, sbfBuf;
  uint8_t *cfgBuf = nullptr;
  uint32_t cfgCap = pianovideo::vtenc::kMaxCfgBytes;
  uint8_t chunkBuf[pianovideo::vtenc::kEemtChunkLimit] = {};
  pianovideo::native::EncPacket pkt;
  int64_t pendingPtsVal = 0, pendingDurVal = 0;
  int32_t pendingPtsScale = 90000, pendingDurScale = 90000;
};
EncSession *findEncSession(Client *c, const uint8_t uuid[16]) {
  if (!c) return nullptr;
  for (auto *s : c->encSessions)
    if (s && !memcmp(s->uuid, uuid, 16)) return s;
  return nullptr;
}
void encCloseSurfaces(EncSession *s) {
  for (unsigned i = 0; i < kSurfaceCacheSize; ++i) {
    CachedSurface &c = s->mapCache[i];
    unlockSurface(c);
    OSSafeReleaseNULL(c.map);
    if (c.prepared && c.mem) { c.mem->complete(c.prepDir); c.prepared = false; }
    if (c.surf) { reinterpret_cast<OSObject *>(c.surf)->release(); c.surf = nullptr; }
    c = CachedSurface{};
  }
  if (s->surfaceRootSvc) OSSafeReleaseNULL(s->surfaceRootSvc);
}
uint8_t *encAllocData(uint32_t bytes) { return static_cast<uint8_t *>(IOMallocData(bytes)); }
void encFreeData(uint8_t *p, uint32_t bytes) { IOFreeData(p, bytes); }
void encFreeBufs(EncSession *s) {
  s->avccBuf.release(encFreeData);
  s->sbfBuf.release(encFreeData);
  if (s->cfgBuf) { IOFreeData(s->cfgBuf, s->cfgCap); s->cfgBuf = nullptr; }
}
CachedSurface *encLookupSurface(EncSession *s, uint32_t id, int *outErr = nullptr) {
  if (outErr) *outErr = kBadData;
  if (!id) {
    IOLog("PianoVideoVT VEnc: encLookupSurface reject id=0\n");
    return nullptr;
  }
  if (!s->surfaceRootSvc) {
    s->surfaceRootSvc = surfaceRoot();
    if (!s->surfaceRootSvc) {
      IOLog("PianoVideoVT VEnc: encLookupSurface reject id=%u reason=no-surface-root\n", id);
      return nullptr;
    }
  }
  IOSurface *surf = ioSurfaceRootLookup(reinterpret_cast<IOSurfaceRoot *>(s->surfaceRootSvc), id, s->client->task);
  if (!surf) {
    IOLog("PianoVideoVT VEnc: encLookupSurface reject id=%u reason=root-lookup-failed\n", id);
    return nullptr;
  }
  IOLockLock(s->lock);
  const auto snapCfg = s->cfg;
  const bool nativeStarted = s->nativeStarted;
  IOLockUnlock(s->lock);
  const bool cfgTenBit = snapCfg.tenBit;
  const bool allowX420 = (snapCfg.codec == 3u) && piano_video_native_enc10_enabled() &&
                         (cfgTenBit || !nativeStarted);
  auto isFmtOk = [&](uint32_t format) -> bool {
    return cfgTenBit
        ? (format == cc("x420"))
        : (format == cc("420v") || format == cc("420f") || (allowX420 && format == cc("x420")));
  };
  IOMemoryDescriptor *mem = ioSurfaceMemory(surf);
  const uint64_t memLen = mem ? mem->getLength() : 0;
  const uint64_t allocOff = ioSurfaceAllocOffset(surf);
  for (unsigned i = 0; i < kSurfaceCacheSize; ++i) {
    CachedSurface &slot = s->mapCache[i];
    if (slot.id == id && slot.surf == surf && slot.mem == mem && slot.dst && slot.allocOffset == allocOff &&
        slot.mapLen == memLen && slot.allocOffset <= memLen && slot.meta.size <= memLen - slot.allocOffset) {
      reinterpret_cast<OSObject *>(surf)->release();
      if (!isFmtOk(slot.meta.format)) {
        IOLog("PianoVideoVT VEnc: encLookupSurface cache-hit reject id=%u reason=bad-format fmt=%08x tenBit=%u allowX420=%u\n",
              id, slot.meta.format, unsigned(cfgTenBit), unsigned(allowX420));
        if (outErr) *outErr = kUnsupported;
        return nullptr;
      }
      slot.lastUsed = ++s->cacheClock;
      return &slot;
    }
  }
  const uint64_t allocSize = ioSurfaceAllocSize(surf);
  contract::Surface v = {};
  v.id = id;
  v.base = mem ? 4096ull : 0ull;
  uint64_t effectiveSize = 0;
  const bool offOk = mem != nullptr && contract::validateAllocOffset(allocOff, allocSize, memLen, effectiveSize);
  v.size = effectiveSize;
  v.format = ioSurfacePixelFormat(surf);
  v.planes = ioSurfacePlaneCount(surf);
  if (v.planes >= 2) {
    for (unsigned p = 0; p < 2; ++p)
      v.plane[p] = {ioSurfacePlaneWidth(surf, p), ioSurfacePlaneHeight(surf, p),
                    ioSurfacePlaneOffset(surf, p), ioSurfacePlaneBytesPerRow(surf, p),
                    ioSurfacePlaneAddressFormat(surf, p)};
  }
  const bool fmtOk = isFmtOk(v.format);
  const bool surfContractOk = contract::surface(v, snapCfg.width, snapCfg.height);
  const bool ok = offOk && fmtOk && surfContractOk;
  if (!ok) {
    if (outErr) *outErr = (!fmtOk ? kUnsupported : kBadData);
    IOLog("PianoVideoVT VEnc: encLookupSurface reject id=%u reason=%s mem=%u fmt=%08x(%c%c%c%c) planes=%u cfg=%ux%u tenBit=%u allowX420=%u fmtOk=%u contractOk=%u size=%llu maxSz=%llu alloc=%llu allocOff=%llu memLen=%llu p0(w=%llu h=%llu off=%llu str=%llu nl=%u) p1(w=%llu h=%llu off=%llu str=%llu nl=%u)\n",
          id, !mem ? "no-mem" : (!offOk ? "bad-alloc-offset" : (!fmtOk ? "bad-format" : "contract-fail")),
          mem ? 1u : 0u, v.format,
          char((v.format >> 24) & 0xffu), char((v.format >> 16) & 0xffu),
          char((v.format >> 8) & 0xffu), char(v.format & 0xffu),
          v.planes, snapCfg.width, snapCfg.height,
          unsigned(cfgTenBit), unsigned(allowX420), unsigned(fmtOk), unsigned(surfContractOk),
          (unsigned long long)v.size, (unsigned long long)contract::kMaxSurfaceBytes,
          (unsigned long long)allocSize, (unsigned long long)allocOff, (unsigned long long)memLen,
          (unsigned long long)v.plane[0].width, (unsigned long long)v.plane[0].height,
          (unsigned long long)v.plane[0].offset, (unsigned long long)v.plane[0].stride,
          unsigned(v.plane[0].nonlinear),
          (unsigned long long)v.plane[1].width, (unsigned long long)v.plane[1].height,
          (unsigned long long)v.plane[1].offset, (unsigned long long)v.plane[1].stride,
          unsigned(v.plane[1].nonlinear));
    reinterpret_cast<OSObject *>(surf)->release();
    return nullptr;
  }
  IODirection prepDir = kIODirectionInOut;
  IOReturn prep = mem->prepare(prepDir);
  if (prep != kIOReturnSuccess) { prepDir = kIODirectionNone; prep = mem->prepare(prepDir); }
  if (prep != kIOReturnSuccess) {
    IOLog("PianoVideoVT VEnc: encLookupSurface reject id=%u reason=mem-prepare err=%#x size=%llu\n",
          id, unsigned(prep), (unsigned long long)v.size);
    reinterpret_cast<OSObject *>(surf)->release();
    return nullptr;
  }
  const bool dmaCoherent = piano_video_native_dma_coherent();
  const IOOptionBits mapOpts = pianovideo::direct::needsCopybackOverride(dmaCoherent)
      ? (kIOMapAnywhere | kIOMapCopybackCache)
      : kIOMapAnywhere;
  IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, mapOpts);
  if (!map && mapOpts != kIOMapAnywhere) map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
  uint8_t *dst = map ? reinterpret_cast<uint8_t *>(map->getVirtualAddress()) : nullptr;
  const uint64_t mappedLen = map ? map->getLength() : 0;
  if (!dst || allocOff > mappedLen || v.size > mappedLen - allocOff) {
    IOLog("PianoVideoVT VEnc: encLookupSurface reject id=%u reason=mem-map dst=%u mapLen=%llu allocOff=%llu need=%llu\n",
          id, dst ? 1u : 0u, (unsigned long long)mappedLen, (unsigned long long)allocOff, (unsigned long long)v.size);
    OSSafeReleaseNULL(map); mem->complete(prepDir); reinterpret_cast<OSObject *>(surf)->release(); return nullptr;
  }
  for(unsigned i=0;i<kSurfaceCacheSize;++i){
    if(s->mapCache[i].id==id){
      CachedSurface &old=s->mapCache[i];
      unlockSurface(old);
      OSSafeReleaseNULL(old.map);
      if(old.prepared&&old.mem){old.mem->complete(old.prepDir);old.prepared=false;}
      if(old.surf){reinterpret_cast<OSObject *>(old.surf)->release();old.surf=nullptr;}
      old=CachedSurface{};
    }
  }
  unsigned victim = 0;
  for (unsigned i = 0; i < kSurfaceCacheSize; ++i) {
    if (!s->mapCache[i].surf) { victim = i; break; }
    if (s->mapCache[i].lastUsed < s->mapCache[victim].lastUsed) victim = i;
  }
  CachedSurface &c = s->mapCache[victim];
  unlockSurface(c);
  OSSafeReleaseNULL(c.map);
  if (c.prepared && c.mem) c.mem->complete(c.prepDir);
  if (c.surf) reinterpret_cast<OSObject *>(c.surf)->release();
  const IOOptionBits cacheMode = map->getMapOptions() & kIOMapCacheMask;
  c = {};
  c.id = id; c.surf = surf; c.mem = mem; c.map = map; c.dst = dst; c.mapLen = mappedLen; c.allocOffset = allocOff;
  c.prepDir = prepDir; c.prepared = true;
  c.cacheable = (cacheMode != kIOMapInhibitCache && cacheMode != kIOMapWriteCombineCache);
  c.meta = v; c.lastUsed = ++s->cacheClock;
  return &c;
}
void encFailure(EncSession *s, uint32_t stage, int error) {
  droidvm_vthost_errors = droidvm_vthost_errors + 1;
  droidvm_vthost_error_stage = stage;
  droidvm_vthost_error_value = error;
  if (s) { IOLockLock(s->lock); if (!s->firstError) s->firstError = error; IOLockUnlock(s->lock); }
  piano_video_vt_publish_telemetry();
  IOLog("PianoVideoVT VEnc: error stage %u status %d session %u\n", stage, error, s ? s->native : 0);
}
// Publish one ordered admission under the session lock. The receive
// thread never waits for a hardware interrupt or an encoder callback.
bool encAcceptLocked(EncSession *s, EncJob &job) {
  uint8_t rb[128];
  Writer w(rb,sizeof rb);
  w.header(cc("efrm"),FlagReply,s->uuid,job.reply.request);
  w.s32(cc(",err"),0);
  w.u32(cc(",inf"),1);
  const bool accepted=send(s->client,w,rb);
  job.reply={};
  if(!accepted){
    job.active=false;
    s->stopping=true;
    if(!s->firstError)s->firstError=kDecodeError;
  }
  return accepted;
}

void encWorker(void *arg, wait_result_t) {
  EncSession *s = static_cast<EncSession *>(arg);
  thread_set_thread_name(current_thread(), "piano-venc");
  for (;;) {
    IOLockLock(s->lock);
    bool stopping = s->stopping || s->firstError || s->invalidating;
    const auto admissions = pianovideo::admission::inspect(s->jobs);
    bool didWork = false, admissionTimedOut = false;
    if (!stopping && admissions.next >= 0) {
      auto &next = s->jobs[admissions.next];
      admissionTimedOut = pianovideo::admission::expired(next.reply,nowMs());
      if (!admissionTimedOut && admissions.ready()) {
        didWork = encAcceptLocked(s,next);
        stopping = !didWork;
      }
    }
    IOLockUnlock(s->lock);
    if (admissionTimedOut) { encFailure(s,174,kDecodeError); break; }
    if (stopping) break;
    const uint64_t irqSeen = piano_video_native_irq_gen();
    if (s->native) {
      const int rc = piano_video_native_enc_poll(s->native, &s->pkt);
      if (rc < 0) { encFailure(s, 170, rc); break; }
      if (rc == 0) didWork = true;
    }
    IOLockLock(s->lock);
    const uint32_t gstage = s->guest.type;
    const bool greplied = s->guest.replied;
    const int grc = s->replyError;
    const bool timedOut = s->guest.expired(nowMs());
    IOLockUnlock(s->lock);
    if (timedOut) { encFailure(s, 130, kDecodeError); break; }
    if (gstage && greplied) {
      didWork = true;
      IOLockLock(s->lock); s->guest.clear(); IOLockUnlock(s->lock);
      if (grc) { encFailure(s, 131, grc); break; }
      if (gstage == cc("Efds")) {
        s->waitingFormatReply = false;
      } else if (gstage == cc("Eemt")) {
        s->waitingEmitReply = false;
        const bool wasDrop = s->waitingDroppedEmit;
        s->waitingDroppedEmit = false;
        if (s->pkt.bytes && s->native) (void)piano_video_native_enc_release(s->native, s->pkt.index);
        s->pkt = {};
        if (!wasDrop) {
          ++s->perfEncoded;
          droidvm_vthost_enc_frames_out = droidvm_vthost_enc_frames_out + 1;
          if (s->perfEncoded <= 4u || (s->perfEncoded & 15u) == 0u) piano_video_vt_publish_telemetry();
        }
      }
    }
    if (s->pkt.bytes && !s->guest.type && !s->waitingFormatReply && !s->waitingEmitReply) {
      didWork = true;
      uint32_t avccLen = 0, cfgLen = 0;
      bool isKey = s->pkt.isKey;
      IOLockLock(s->lock);
      const auto pktCfg = s->cfg;
      IOLockUnlock(s->lock);
      const auto codec = (pktCfg.codec == 3u) ? pianovideo::encode::Codec::Hevc : pianovideo::encode::Codec::Avc;
      const uint32_t needAvcc = s->pkt.size <= contract::kMaxEncSampleBytes ? s->pkt.size : 0u;
      if (!needAvcc || !s->avccBuf.ensure(needAvcc, contract::kMaxEncSampleBytes, encAllocData, encFreeData)) {
        IOLog("PianoVideoVT VEnc: frame size %u exceeds reusable avcc cap %u -> error\n",
              s->pkt.size, contract::kMaxEncSampleBytes);
        encFailure(s, 172, (s->pkt.size > contract::kMaxEncSampleBytes) ? kBadData : kNoMemory);
        break;
      }
      const bool convTenBit = pktCfg.tenBit;
      const bool convOk = pianovideo::encode::convertAnnexB(
          codec, s->pkt.bytes, s->pkt.size, s->avccBuf.data, s->avccBuf.cap, avccLen,
          s->cfgBuf, s->cfgCap, cfgLen, isKey, convTenBit);
      if (!convOk) {
        IOLockLock(s->lock);
        (void)pianovideo::encode::reclaimSubmittedJob(s->jobs, EncSession::kMaxJobs, s->pkt.token);
        IOLockUnlock(s->lock);
        (void)piano_video_native_enc_release(s->native, s->pkt.index);
        s->pkt = {};
        continue;
      }
      int64_t ptsVal = s->pendingPtsVal, durVal = s->pendingDurVal;
      int32_t ptsScale = s->pendingPtsScale, durScale = s->pendingDurScale;
      EncJob matchedJob{};
      IOLockLock(s->lock);
      if (pianovideo::encode::reclaimSubmittedJob(s->jobs, EncSession::kMaxJobs, s->pkt.token, &matchedJob)) {
        ptsVal = matchedJob.ptsVal; durVal = matchedJob.durVal;
        ptsScale = matchedJob.ptsScale; durScale = matchedJob.durScale;
      }
      IOLockUnlock(s->lock);
      s->pendingPtsVal = ptsVal; s->pendingDurVal = durVal;
      s->pendingPtsScale = ptsScale; s->pendingDurScale = durScale;
      const bool hevc = (pktCfg.codec == 3u);
      if (!s->sentFormatDesc && cfgLen > 0) {
        Plist *pl = new Plist();
        uint32_t efdsLen = 0;
        if (pl) {
          const uint64_t reqId = s->nextRequest++;
          efdsLen = pianovideo::vtenc::buildEfdsMessage(
              *pl, s->uuid, reqId, pktCfg.width, pktCfg.height, hevc,
              s->cfgBuf, cfgLen, s->chunkBuf, sizeof s->chunkBuf);
          delete pl;
          if (efdsLen) {
            IOLockLock(s->lock);
            const bool adm = !s->stopping && s->guest.begin(reqId, cc("Efds"), nowMs());
            IOLockUnlock(s->lock);
            if (adm && sendBytes(s->client, s->chunkBuf, efdsLen)) {
              s->sentFormatDesc = true;
              s->waitingFormatReply = true;
            } else if (adm) {
              IOLockLock(s->lock);
              s->guest.clear();
              IOLockUnlock(s->lock);
            }
          }
        }
        if (!s->sentFormatDesc) {
          // Emitting this packet without its format would corrupt the stream.
          // The common teardown releases the outstanding loan.
          encFailure(s, 173, kDecodeError);
          break;
        }
      }
      if (!s->waitingFormatReply) {
        const uint32_t extraFdsc = cfgLen ? (cfgLen + 512u) : 0u;
        const uint32_t needSbf = avccLen + contract::kEncSbfOverheadBytes + extraFdsc;
        const uint32_t maxSbf = contract::kMaxEncSampleBytes + contract::kEncSbfOverheadBytes +
                                pianovideo::vtenc::kMaxCfgBytes + 512u;
        if (!s->sbfBuf.ensure(needSbf, maxSbf, encAllocData, encFreeData)) {
          encFailure(s, 174, kNoMemory);
          break;
        }
        const uint32_t sbfLen = pianovideo::vtenc::buildSampleBufferV2(
            ptsVal, ptsScale, durVal, durScale, isKey, hevc, pktCfg.width, pktCfg.height,
            cfgLen ? s->cfgBuf : nullptr, cfgLen,
            s->avccBuf.data, avccLen, s->sbfBuf.data, s->sbfBuf.cap);
        if (!sbfLen || !contract::encReplyFitsQueue(sbfLen + contract::kEncMsgOverheadBytes)) {
          IOLog("PianoVideoVT VEnc: Eemt sbuf %u bytes cannot fit queue %u -> error (no silent drop)\n",
                sbfLen, contract::kReplyQueueBytes);
          encFailure(s, 175, kDecodeError);
          break;
        }
        const uint64_t reqId = s->nextRequest++;
        IOLockLock(s->lock);
        const bool adm = !s->stopping && s->guest.begin(reqId, cc("Eemt"), nowMs());
        IOLockUnlock(s->lock);
        bool sent = false;
        if (adm) {
          s->waitingEmitReply = true;
          sent = pianovideo::vtenc::emitEemtFragmented(
              s->uuid, reqId, int64_t(s->pkt.token), 0, isKey ? 1u : 0u,
              s->sbfBuf.data, sbfLen, s->chunkBuf,
              [&](const uint8_t *chunk, uint32_t len, bool) {
                return sendBytes(s->client, chunk, len);
              });
          if (!sent) {
            s->waitingEmitReply = false;
            IOLockLock(s->lock);
            s->guest.clear();
            IOLockUnlock(s->lock);
          }
        }
        if (!sent) {
          IOLog("PianoVideoVT VEnc: Eemt send failed sbuf %u (queue %u) token %llu -> error (no silent drop)\n",
                sbfLen, contract::kReplyQueueBytes, s->pkt.token);
          encFailure(s, 176, kDecodeError);
          break;
        }
      }
    }
    // Submit oldest pending frame
    IOLockLock(s->lock);
    int chosen = -1; uint64_t oldest = UINT64_MAX;
    bool hasPending = false;
    for (unsigned i = 0; i < EncSession::kMaxJobs; ++i) {
      if (s->jobs[i].active && !s->jobs[i].reply.waiting &&
          !s->jobs[i].submitted && s->jobs[i].serial < oldest) {
        chosen = int(i); oldest = s->jobs[i].serial;
      }
      if (s->jobs[i].active) hasPending = true;
    }
    EncJob job = chosen >= 0 ? s->jobs[chosen] : EncJob{};
    IOLockUnlock(s->lock);
    if (chosen >= 0) {
      if (!s->native) { encFailure(s, 160, kBadState); break; }
      int lookupErr = kBadData;
      CachedSurface *slot = encLookupSurface(s, job.surfaceId, &lookupErr);
      if (!slot) { encFailure(s, 161, lookupErr); break; }
      const bool surfIs10 = (slot->meta.format == cc("x420"));
      int fmtErr = 0;
      bool promoted10 = false;
      bool snapStarted = false;
      pianovideo::native::EncConfig submitCfg;
      IOLockLock(s->lock);
      snapStarted = s->nativeStarted;
      if (surfIs10 && !s->cfg.tenBit) {
        if (s->cfg.codec == 3u && piano_video_native_enc10_enabled() && !s->nativeStarted) {
          s->cfg.tenBit = true;
          promoted10 = true;
        } else {
          fmtErr = kUnsupported;
        }
      } else if (s->cfg.tenBit && !surfIs10) {
        fmtErr = kUnsupported;
      }
      submitCfg = s->cfg;
      IOLockUnlock(s->lock);
      if (fmtErr) {
        IOLog("PianoVideoVT VEnc: fmt mismatch id=%u fmt=%08x surfIs10=%u tenBit=%u codec=%u started=%u enc10=%u %ux%u planes=%u p0str=%llu nl=%u/%u err=%d\n",
              job.surfaceId, slot->meta.format, unsigned(surfIs10), unsigned(submitCfg.tenBit),
              submitCfg.codec, unsigned(snapStarted), unsigned(piano_video_native_enc10_enabled()),
              submitCfg.width, submitCfg.height, slot->meta.planes,
              (unsigned long long)slot->meta.plane[0].stride,
              unsigned(slot->meta.plane[0].nonlinear), unsigned(slot->meta.plane[1].nonlinear), fmtErr);
        encFailure(s, 161, fmtErr);
        break;
      }
      if (promoted10) {
        IOLog("PianoVideoVT VEnc: auto-enabled HEVC Main10 (x420) on first frame %ux%u\n",
              submitCfg.width, submitCfg.height);
      }
      if (!lockSurface(*slot, pianovideo::vtsurface::kLockReadOnly)) {
        if (s->guest.type || s->waitingFormatReply || s->waitingEmitReply) {
          // Wait for in-flight guest reply before retrying or emitting a dropped Eemt.
        } else if (s->lockRecovery.onLockFailure()) {
          IOLog("PianoVideoVT VEnc: transient deviceLockSurface failed session %u token %llu surface %u skips %u (consec %u) -> skipping frame\n",
                s->native, job.token, job.surfaceId, s->lockRecovery.totalSkips, s->lockRecovery.consecutiveSkips);
          const uint64_t reqId = s->nextRequest++;
          IOLockLock(s->lock);
          const bool adm = !s->stopping && s->guest.begin(reqId, cc("Eemt"), nowMs());
          if (adm) s->jobs[chosen] = EncJob{};
          IOLockUnlock(s->lock);
          bool sent = false;
          if (adm) {
            s->waitingEmitReply = true;
            s->waitingDroppedEmit = true;
            sent = pianovideo::vtenc::emitEemtFragmented(
                s->uuid, reqId, int64_t(job.token), 0, 3u, nullptr, 0, s->chunkBuf,
                [&](const uint8_t *chunk, uint32_t len, bool) {
                  return sendBytes(s->client, chunk, len);
                });
            if (!sent) {
              s->waitingEmitReply = false;
              s->waitingDroppedEmit = false;
              IOLockLock(s->lock);
              s->guest.clear();
              IOLockUnlock(s->lock);
            }
          }
          if (!sent) {
            encFailure(s, 176, kDecodeError);
            break;
          }
          didWork = true;
        } else {
          IOLog("PianoVideoVT VEnc: persistent deviceLockSurface failures (%u consecutive) session %u surface %u -> failing session\n",
                s->lockRecovery.consecutiveSkips, s->native, job.surfaceId);
          encFailure(s, 161, kNoMemory);
          break;
        }
      } else {
        s->lockRecovery.onSuccess();
        if (pianovideo::direct::needsCacheMaint(piano_video_native_dma_coherent(), slot->cacheable) &&
            slot->allocOffset <= slot->mapLen && slot->meta.size <= slot->mapLen - slot->allocOffset) {
          cleanAndInvalidateSurfaceRange(slot->dst + slot->allocOffset, slot->meta.size);
        }
        const uint8_t *yPtr = slot->dst + slot->allocOffset + slot->meta.plane[0].offset;
        const uint8_t *uvPtr = slot->dst + slot->allocOffset + slot->meta.plane[1].offset;
        const int rc = piano_video_native_enc_submit(
            s->native, yPtr, uint32_t(slot->meta.plane[0].stride),
            uvPtr, uint32_t(slot->meta.plane[1].stride),
            submitCfg.width, submitCfg.height, job.token, &submitCfg, job.forceKey);
        unlockSurface(*slot);
        if (rc < 0) { encFailure(s, 162, rc); break; }
        if (rc == 0) {
          didWork = true;
          IOLockLock(s->lock);
          s->nativeStarted = true;
          if (!s->stopping) s->jobs[chosen].submitted = true;
          IOLockUnlock(s->lock);
        }
      }
    }
    IOLockLock(s->lock);
    const bool finish = s->finishWanted;
    const uint64_t fReq = s->finishRequest;
    const bool hasDeferred = pianovideo::admission::inspect(s->jobs).deferred != 0;
    IOLockUnlock(s->lock);
    if (finish && !hasDeferred && chosen < 0 && !s->pkt.bytes && !s->waitingEmitReply) {
      if (!s->native) {
        IOLockLock(s->lock); s->finishWanted = false; IOLockUnlock(s->lock);
        Header h; h.type = cc("ecfr"); h.request = fReq; memcpy(h.uuid, s->uuid, 16);
        status(s->client, h, s->firstError ? kDecodeError : 0);
      } else {
        if (!s->drainStarted) {
          didWork = true;
          const int rc = piano_video_native_enc_drain(s->native);
          if (rc < 0) { encFailure(s, 171, rc); break; }
          s->drainStarted = true;
        }
        const int ds = piano_video_native_enc_drain_status(s->native);
        if (ds < 0) { encFailure(s, 171, ds); break; }
        if (ds == 1) {
          didWork = true;
          IOLockLock(s->lock); s->finishWanted = false; s->drainStarted = false; IOLockUnlock(s->lock);
          Header h; h.type = cc("ecfr"); h.request = fReq; memcpy(h.uuid, s->uuid, 16);
          status(s->client, h, s->firstError ? kDecodeError : 0);
        }
      }
    }
    if (didWork) continue;
    bool needSleep = false;
    IOLockLock(s->lock);
    needSleep = !s->stopping && !s->firstError && !s->workEvent;
    if (!needSleep) s->workEvent = false;
    IOLockUnlock(s->lock);
    if (needSleep) {
      if (s->native && (hasPending || finish)) {
        const uint32_t waitMs = pianovideo::encode::encWaitMs(piano_video_native_irq_active());
        (void)piano_video_native_irq_wait(irqSeen, waitMs);
      } else {
        IOLockLock(s->lock);
        if (!s->stopping && !s->firstError && !s->workEvent) {
          uint64_t dl = 0;
          clock_interval_to_deadline(100u, kMillisecondScale, &dl); // idle worker wakes immediately on workEvent
          IOLockSleepDeadline(s->lock, &s->workEvent, dl, THREAD_UNINT);
        }
        s->workEvent = false;
        IOLockUnlock(s->lock);
      }
    }
  }
  if (s->pkt.bytes && s->native) { (void)piano_video_native_enc_release(s->native, s->pkt.index); s->pkt = {}; }
  s->closeError = s->native ? piano_video_native_enc_close(s->native) : 0;
  IOLockLock(s->lock);
  s->native = 0; s->stopping = true; s->guest.cancel();
  const bool pendFin = s->finishWanted; const uint64_t finReq = s->finishRequest; s->finishWanted = false;
  IOLockUnlock(s->lock);
  // stopping is visible and no more efrm jobs can be created. Resolve
  // every unpublished transport request exactly once, even on timeout.
  for (;;) {
    IOLockLock(s->lock);
    const int next = pianovideo::admission::inspect(s->jobs).next;
    if (next < 0) { IOLockUnlock(s->lock); break; }
    auto &pending = s->jobs[next];
    Header h; h.type=cc("efrm"); h.request=pending.reply.request;
    memcpy(h.uuid,s->uuid,16);
    pending.reply={}; pending.active=false;
    IOLockUnlock(s->lock);
    status(s->client,h,kDecodeError);
  }
  if (pendFin) { Header h; h.type = cc("ecfr"); h.request = finReq; memcpy(h.uuid, s->uuid, 16); status(s->client, h, kDecodeError); }
  encCloseSurfaces(s);
  encFreeBufs(s);
  piano_video_vt_publish_telemetry();
  IOLockLock(s->lock);
  s->workerRunning = false; IOLockWakeup(s->lock, &s->workerRunning, false);
  IOLockUnlock(s->lock);
  thread_terminate(current_thread());
}
void encTeardown(EncSession *s) {
  IOLockLock(s->lock);
  const bool pendEsta = s->epbaPending;
  const uint64_t estaReq = s->estaRequest;
  s->epbaPending = false; s->epbaRequest = 0; s->estaRequest = 0;
  s->invalidating = true; s->stopping = true; s->workEvent = true;
  IOLockWakeup(s->lock, &s->workEvent, false);
  piano_video_native_irq_kick();
  while (s->workerRunning) {
    uint64_t dl = 0; clock_interval_to_deadline(250u, kMillisecondScale, &dl);
    (void)IOLockSleepDeadline(s->lock, &s->workerRunning, dl, THREAD_UNINT);
    if (s->workerRunning) piano_video_native_irq_kick();
  }
  IOLockUnlock(s->lock);
  if (pendEsta) {
    Header h; h.type = cc("esta"); h.request = estaReq; memcpy(h.uuid, s->uuid, 16);
    status(s->client, h, kDecodeError);
  }
  if (s->native) { s->closeError = piano_video_native_enc_close(s->native); s->native = 0; }
  encCloseSurfaces(s);
  encFreeBufs(s);
}
void encDestroy(EncSession *s) { if (!s) return; encTeardown(s); IOLockFree(s->lock); delete s; }
void encProperties(Client *c, const Header &h, EncSession *s, const char *key, bool copy) {
  Plist *p = new Plist(); if (!p) { status(c, h, kNoMemory); return; }
  uint8_t b[768]; int root = -1;
  if (!copy) {
    root = pianovideo::vtenc::buildEncSupportedProperties(*p);
  } else {
    bool hasCfg = false, running = false;
    pianovideo::native::EncConfig cfgSnap{};
    if (s) {
      IOLockLock(s->lock);
      hasCfg = true;
      cfgSnap = s->cfg;
      running = s->started && !s->stopping;
      IOLockUnlock(s->lock);
    }
    if (!strcmp(key, "UsingHardwareAcceleratedVideoEncoder")) root = p->boolean(running);
    else if (!strcmp(key, "AverageBitRate")) root = p->integer(hasCfg ? cfgSnap.bitrate : 4000000);
    else if (!strcmp(key, "ExpectedFrameRate")) root = p->integer(hasCfg ? cfgSnap.fps : 30);
    else if (!strcmp(key, "MaxKeyFrameInterval")) root = p->integer(hasCfg ? cfgSnap.gop : 60);
    else if (!strcmp(key, "RealTime")) root = p->boolean(hasCfg ? cfgSnap.realTime : true);
    else if (!strcmp(key, "EnableLowLatencyRateControl")) root = p->boolean(hasCfg ? cfgSnap.lowLatencyRc : false);
    else if (!strcmp(key, "ProfileLevel")) {
      const char *pl = (hasCfg && cfgSnap.codec == 3u)
          ? (cfgSnap.tenBit ? "HEVC_Main10_AutoLevel" : "HEVC_Main_AutoLevel")
          : "H264_High_AutoLevel";
      root = p->string(pl);
    }
    else { delete p; status(c, h, -12900); return; }
  }
  Writer w(b, sizeof b); w.header(h.type, FlagReply, h.uuid, h.request);
  w.s32(cc(",err"), 0); w.plist(copy ? cc(",val") : cc(",sup"), *p, root);
  send(c, w, b); delete p;
}
int encStart(EncSession *s, uint64_t estaReq, const uint8_t *m, uint32_t n) {
  IOLockLock(s->lock);
  const bool busy = s->started || s->epbaPending || s->stopping;
  const bool startTenBit = s->cfg.tenBit;
  const uint32_t startCodec = s->cfg.codec;
  const uint32_t startBitrate = s->cfg.bitrate;
  IOLockUnlock(s->lock);
  if (busy) return kBadState;
  uint32_t w = 1280, hgt = 720;
  Param p;
  auto validEncDim = [](uint32_t dw, uint32_t dh) -> bool {
    return dw >= 128u && dh >= 96u && dw <= 4096u && dh <= 4096u &&
           uint64_t(dw) * uint64_t(dh) <= 4096ull * 2176ull && !(dw & 1u) && !(dh & 1u);
  };
  if (param(m, n, cc(",vdi"), p) && p.size >= 8) {
    uint32_t lw = 0, lh = 0; memcpy(&lw, p.value, 4); memcpy(&lh, p.value + 4, 4);
    const uint32_t bw = be32(p.value), bh = be32(p.value + 4);
    if (validEncDim(lw, lh)) { w = lw; hgt = lh; }
    else if (validEncDim(bw, bh)) { w = bw; hgt = bh; }
    else return kUnsupported;
  } else {
    int32_t sw = 0, sh = 0;
    if (paramS32(m, n, cc(",wdt"), sw) && paramS32(m, n, cc(",hgt"), sh) &&
        sw > 0 && sh > 0 && validEncDim(uint32_t(sw), uint32_t(sh))) { w = uint32_t(sw); hgt = uint32_t(sh); }
  }
  if (!validEncDim(w, hgt)) return kUnsupported;
  if (startTenBit && (startCodec != 3u || !piano_video_native_enc10_enabled())) return kUnsupported;
  uint32_t encSid = 0;
  if (piano_video_native_enc_open(&encSid) != 0 || !encSid) return kUnsupported;
  IOLockLock(s->lock);
  s->native = encSid;
  s->cfg.width = w; s->cfg.height = hgt;
  IOLockUnlock(s->lock);
  const bool okAvcc = s->avccBuf.ensure(contract::kDefaultEncAvccBytes, contract::kMaxEncSampleBytes, encAllocData, encFreeData);
  const bool okSbf = s->sbfBuf.ensure(contract::kDefaultEncAvccBytes + contract::kEncSbfOverheadBytes,
                                      contract::kMaxEncSampleBytes + contract::kEncSbfOverheadBytes + pianovideo::vtenc::kMaxCfgBytes + 512u,
                                      encAllocData, encFreeData);
  s->cfgBuf = static_cast<uint8_t *>(IOMallocData(s->cfgCap));
  if (!okAvcc || !okSbf || !s->cfgBuf) {
    encFreeBufs(s);
    piano_video_native_enc_close(s->native); s->native = 0;
    return kNoMemory;
  }

  // Send Epba as a host request and reply to esta when the guest replies to Epba.
  Plist *pl = new Plist();
  if (!pl) {
    encFreeBufs(s);
    piano_video_native_enc_close(s->native); s->native = 0;
    return kNoMemory;
  }
  IOLockLock(s->lock);
  const uint64_t epbaReq = s->nextRequest++;
  s->epbaPending = true;
  s->epbaRequest = epbaReq;
  s->estaRequest = estaReq;
  IOLockUnlock(s->lock);

  uint8_t pb[640];
  const int root = pianovideo::vtenc::buildEpbaAttributes(*pl, w, hgt, startTenBit,
      startCodec == 3u && piano_video_native_enc10_enabled());
  Writer pw(pb, sizeof pb);
  pw.header(cc("Epba"), FlagHostRequest, s->uuid, epbaReq);
  pw.plist(cc(",pba"), *pl, root);
  const bool sent = send(s->client, pw, pb);
  delete pl;
  if (!sent) {
    IOLockLock(s->lock);
    s->epbaPending = false;
    s->epbaRequest = 0;
    s->estaRequest = 0;
    IOLockUnlock(s->lock);
    encFreeBufs(s);
    piano_video_native_enc_close(s->native); s->native = 0;
    return kDecodeError;
  }
  IOLog("PianoVideoVT VEnc: esta %ux%u %ubit codec %u bitrate %u Epba sent req=%llu\n",
        w, hgt, startTenBit ? 10u : 8u, startCodec, startBitrate, epbaReq);
  return 0;
}
}
extern "C" {
bool droidvm_vthost_available(void){return piano_video_native_ready();}
void *droidvm_vthost_client_open(void *transport,bool (*sendFn)(void *,const uint8_t *,uint32_t),
                                bool (*drainedFn)(void *),task_t task,int pid) {
  Client *c=new Client();if(!c)return nullptr;c->lock=IOLockAlloc();if(!c->lock){delete c;return nullptr;}
  c->transport=transport;c->send=sendFn;c->drained=drainedFn;c->task=task;c->pid=pid;return c;
}
void droidvm_vthost_client_close(void *host){
  Client *c=static_cast<Client *>(host);if(!c)return;
  for(auto *&s:c->sessions)if(s){Session *dead=s;s=nullptr;destroy(dead);}
  for(auto *&es:c->encSessions)if(es){EncSession *dead=es;es=nullptr;encDestroy(dead);}
  IOLockFree(c->lock);delete c;
}
int droidvm_vthost_message(void *host,const uint8_t *m,uint32_t n,const uint32_t *ids,unsigned surfaces) {
  Client *c=static_cast<Client *>(host);Header h;if(!c||!m||n>contract::kMaxMessageBytes||!header(m,n,h))return -1;
  if(h.type==cc("dcan")){
    IOLog("PianoVideoVT V5b: dcan received request %llu pid %d bytes %u flags %u\n",h.request,c->pid,n,h.flags);
    if(h.flags!=FlagRequest&&h.flags!=0){
      IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision message-flags status -1 transport-rejected 1 no-answer 1\n",h.request,c->pid);
      return -1;
    }
  }
  if(!contract::message(m,n)){
    if(h.type==cc("dcan"))IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision message-layout status -1 transport-rejected 1 no-answer 1\n",h.request,c->pid);
    return -1;
  }
  if(h.flags==FlagGuestReply){
    IOLockLock(c->lock);
    Session *s=findSession(c,h.uuid);
    if(!s){
      EncSession *es=findEncSession(c,h.uuid);
      if(!es){IOLockUnlock(c->lock);return -1;}
      int32_t err=0;paramS32(m,n,cc(",err"),err);
      if(h.type==cc("Epba")){
        uint64_t estaReq=0;uint8_t uuid[16]={};uint32_t dropSid=0;bool match=false;bool startOk=false;
        thread_t t=nullptr;
        IOLockLock(es->lock);
        match=es->epbaPending&&es->epbaRequest==h.request&&!es->stopping;
        if(match){
          es->epbaPending=false;es->epbaRequest=0;
          estaReq=es->estaRequest;es->estaRequest=0;
          memcpy(uuid,es->uuid,16);
          if(!err){es->started=true;es->workerRunning=true;}
          else{dropSid=es->native;es->native=0;}
        }
        IOLockUnlock(es->lock);
        if(!match){IOLockUnlock(c->lock);return -1;}
        if(!err){
          startOk=(kernel_thread_start(encWorker,es,&t)==KERN_SUCCESS);
          if(startOk)thread_deallocate(t);
          else{
            IOLockLock(es->lock);
            es->started=false;es->workerRunning=false;es->stopping=true;
            dropSid=es->native;es->native=0;
            IOLockUnlock(es->lock);
            err=kNoMemory;
          }
        }
        if(err)encFreeBufs(es);
        IOLockUnlock(c->lock);
        if(dropSid)piano_video_native_enc_close(dropSid);
        Header rep;rep.type=cc("esta");rep.request=estaReq;memcpy(rep.uuid,uuid,16);
        status(c,rep,err);
        IOLog("PianoVideoVT VEnc: Epba reply err=%d esta=%llu worker=%u\n",err,estaReq,unsigned(startOk));
        return 0;
      }
      IOLockLock(es->lock);
      const bool exp=es->guest.matches(h.request,h.type)&&!es->guest.expired(nowMs())&&!es->stopping;
      if(exp){es->replyError=err;es->guest.reply(h.request,h.type);es->workEvent=true;IOLockWakeup(es->lock,&es->workEvent,false);piano_video_native_irq_kick();}
      IOLockUnlock(es->lock);IOLockUnlock(c->lock);
      return exp?0:-1;
    }
    int32_t error=0;paramS32(m,n,cc(",err"),error);Param uuid;bool hasSurface=false;
    if(h.type==cc("Dbuf")&&!error){
      hasSurface=surfaces==1&&param(m,n,cc(",uui"),uuid)&&uuid.type==cc("=uui")&&uuid.size==16;
      if(!hasSurface)error=kDecodeError;
    }
    // Ref: erhai b9aef621 (BSD-2-Clause-Patent). Replies owed for in-flight requests must still
    // be accepted after dinv starts so answerInvalidate() can release the caller without hanging.
    IOLockLock(s->lock);
    const bool isDbuf=(h.type==cc("Dbuf"));
    auto &gSlot=isDbuf?s->dbufGuest:s->guest;
    const bool owed=s->invalidateGate.onGuestReply(h.request,h.type);
    const uint64_t received=nowMs();
    const bool expired=isDbuf?gSlot.expired(received):s->callbackWait.expired(gSlot,received);
    const bool awaited=owed&&!s->stopping&&!expired&&gSlot.reply(h.request,h.type);
    if(awaited){
      if(isDbuf){s->dbufReplyError=error;s->dbufHasSurface=hasSurface;if(hasSurface){s->dbufSurfaceID=ids[0];memcpy(s->dbufUuid,uuid.value,16);}}
      else{s->replyError=error;s->replyHasSurface=hasSurface;if(hasSurface){s->replySurfaceID=ids[0];memcpy(s->replyUuid,uuid.value,16);}}
      s->workEvent=true;IOLockWakeup(s->lock,&s->workEvent,false);
    }
    const unsigned total=s->perfTotal;
    const bool lastPicture=!isDbuf&&h.request==s->pictureRequest;
    const uint32_t replySid=lastPicture?s->pictureSid:s->native;
    const uint64_t elapsed=lastPicture?nowMs()-s->pictureSentMs:0;
    IOLockUnlock(s->lock);
    if(awaited)piano_video_native_irq_kick();
    if(owed)answerInvalidate(s);
    IOLockUnlock(c->lock);
    if(error || total<2 || !awaited)
      IOLog("PianoVideoVT V5a: guest reply %c%c%c%c request %llu status %d surface %u owed %u session %u accepted %u ms %llu\n",int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,error,unsigned(hasSurface),unsigned(owed),replySid,unsigned(awaited),elapsed);
    return owed?0:-1;
  }
  const bool isSample=(h.type==cc("dfrm")||h.type==cc("dtil"));
  const bool isFragment=(h.flags==FlagFragment&&isSample);
  if(!isFragment&&h.flags!=FlagRequest&&h.flags!=0){
    if(h.type==cc("dfrm")){
      IOLog("PianoVideoVT V5a: input rejected malformed-or-unsupported before-DMA 1\n");
      IOLog("PianoVideoVT V5c: dfrm request %llu flags %u decision unsupported-fragment-or-flags transport-error-emit 1 status %d\n",h.request,h.flags,kBadData);
    }
    return kBadData;
  }
  IOLockLock(c->lock);
  Session *s=findSession(c,h.uuid);
  if(h.type==cc("decs")||h.type==cc("encs"))inventory(c,h);
  else if(h.type==cc("dcap"))capabilities(c,h,m,n);
  else if(h.type==cc("+dec")){
    int32_t codec=0;
    const bool codecOk=paramS32(m,n,cc(",cod"),codec)&&(uint32_t(codec)==cc("avc1")||uint32_t(codec)==cc("hvc1")||uint32_t(codec)==cc("hev1")||(uint32_t(codec)==cc("av01")&&piano_video_native_av1_enabled())||(uint32_t(codec)==cc("vp09")&&piano_video_native_vp9_enabled()));
    int freeSlot=-1;
    for(unsigned i=0;i<Client::kMaxSessions;++i)if(!c->sessions[i]){freeSlot=int(i);break;}
    if(s||freeSlot<0||!codecOk)status(c,h,kUnsupported);
    else{
      s=new Session();if(s)s->lock=IOLockAlloc();
      if(!s||!s->lock){delete s;status(c,h,kNoMemory);}
      else{
        s->client=c;s->codecFourcc=uint32_t(codec);memcpy(s->uuid,h.uuid,16);c->sessions[freeSlot]=s;droidvm_vthost_sessions=droidvm_vthost_sessions+1;
        Plist *p=new Plist();if(!p)status(c,h,kNoMemory);else{
          uint8_t b[320];const int key=p->string("VTHostBuildVersion"),value=p->string("PianoVideo native V6 bounded streaming");const int info=p->dict(&key,&value,1);
          Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.u32(cc(",ver"),6);w.plist(cc(",hin"),*p,info);send(c,w,b);delete p;
        }
        s->perfCopyMs=0;s->perfMaxCopyMs=0;s->perfAckMs=0;s->perfWindowStartMs=0;
        IOLog("PianoVideoVT V5a: +dec selected %s pid %d slot %d\n",decoderIdForFourcc(uint32_t(codec)),c->pid,freeSlot);
        IOLog("PianoVideoVT V6p: session-client kernel-lookup 16-slot-map-cache\n");
      }
    }
  }else if(h.type==cc("+enc")){
    bool isHevc=false;uint32_t encFourcc=0;
    const bool codecOk=piano_video_native_enc_enabled()&&pianovideo::vtenc::matchEncOpenCodec(m,n,isHevc,encFourcc);
    int freeSlot=-1;
    for(unsigned i=0;i<Client::kMaxEncSessions;++i)if(!c->encSessions[i]){freeSlot=int(i);break;}
    EncSession *es=findEncSession(c,h.uuid);
    if(es||s||freeSlot<0||!codecOk)status(c,h,kUnsupported);
    else{
      es=new EncSession();if(es)es->lock=IOLockAlloc();
      if(!es||!es->lock){delete es;status(c,h,kNoMemory);}
      else{
        es->client=c;es->codecFourcc=encFourcc;es->cfg.codec=isHevc?3u:1u;
        memcpy(es->uuid,h.uuid,16);c->encSessions[freeSlot]=es;
        droidvm_vthost_enc_sessions=droidvm_vthost_enc_sessions+1;
        piano_video_vt_publish_telemetry();
        Plist *p=new Plist();if(!p)status(c,h,kNoMemory);else{
          uint8_t b[320];const int key=p->string("VTHostBuildVersion"),value=p->string("PianoVideo native VEnc HFI Gen2");const int info=p->dict(&key,&value,1);
          Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.u32(cc(",ver"),6);w.plist(cc(",hin"),*p,info);send(c,w,b);delete p;
        }
        IOLog("PianoVideoVT VEnc: +enc codec %08x pid %d slot %d\n",encFourcc,c->pid,freeSlot);
      }
    }
  }else if(EncSession *es=findEncSession(c,h.uuid)){
    switch(h.type){
      case cc("esta"):{const int rc=encStart(es,h.request,m,n);if(rc)status(c,h,rc);break;}
      case cc("epfr"):status(c,h,0);break;
      case cc("esup"):encProperties(c,h,es,"",false);break;
      case cc("ecop"):{
        Param p;char key[96]="";
        if(param(m,n,cc(",key"),p)&&plistString(p.value,p.size,key,sizeof key))encProperties(c,h,es,key,true);
        else status(c,h,-12900);
        break;
      }
      case cc("eset"):{
        Param kp,vp;char key[96]="";
        if(param(m,n,cc(",key"),kp)&&plistString(kp.value,kp.size,key,sizeof key)&&param(m,n,cc(",val"),vp)){
          int64_t iv=0;bool bv=false;char sv[96]="";int setErr=0;
          IOLockLock(es->lock);
          if(!strcmp(key,"AverageBitRate")&&pianovideo::vtenc::readBplistNumber(vp.value,vp.size,iv)&&iv>0)es->cfg.bitrate=uint32_t(iv);
          else if(!strcmp(key,"ExpectedFrameRate")&&pianovideo::vtenc::readBplistNumber(vp.value,vp.size,iv)&&iv>0)es->cfg.fps=uint32_t(iv);
          else if(!strcmp(key,"MaxKeyFrameInterval")&&pianovideo::vtenc::readBplistNumber(vp.value,vp.size,iv)&&iv>0)es->cfg.gop=uint32_t(iv);
          else if(!strcmp(key,"RealTime")&&plistBool(vp.value,vp.size,bv))es->cfg.realTime=bv;
          else if(!strcmp(key,"EnableLowLatencyRateControl")&&plistBool(vp.value,vp.size,bv)){
            if(!es->nativeStarted)es->cfg.lowLatencyRc=bv;
          }
          else if(!strcmp(key,"ProfileLevel")&&plistString(vp.value,vp.size,sv,sizeof sv)){
            setErr=pianovideo::vtenc::applyEncProfileLevel(
                es->cfg.codec,piano_video_native_enc10_enabled(),es->nativeStarted,es->cfg.tenBit,sv);
          }
          IOLockUnlock(es->lock);
          status(c,h,setErr);
        }else status(c,h,-12900);
        break;
      }
      case cc("emul"):{
        Param pp;pianovideo::vtenc::BplistReader br;int mulErr=0;
        if(!param(m,n,cc(",pro"),pp)||!br.parse(pp.value,pp.size)){
          status(c,h,kBadData);
          break;
        }
        IOLockLock(es->lock);
        const bool dictOk = br.forEachDict(br.topObject,[&](const char *key,uint64_t vRef){
          int64_t iv=0;bool bv=false;char sv[96]="";
          if(!strcmp(key,"AverageBitRate")&&br.asNumber(vRef,iv)&&iv>0)es->cfg.bitrate=uint32_t(iv);
          else if(!strcmp(key,"ExpectedFrameRate")&&br.asNumber(vRef,iv)&&iv>0)es->cfg.fps=uint32_t(iv);
          else if(!strcmp(key,"MaxKeyFrameInterval")&&br.asNumber(vRef,iv)&&iv>0)es->cfg.gop=uint32_t(iv);
          else if(!strcmp(key,"RealTime")&&br.asBool(vRef,bv))es->cfg.realTime=bv;
          else if(!strcmp(key,"EnableLowLatencyRateControl")&&br.asBool(vRef,bv)){
            if(!es->nativeStarted)es->cfg.lowLatencyRc=bv;
          }
          else if(!strcmp(key,"ProfileLevel")&&br.asString(vRef,sv,sizeof sv)){
            const int plErr=pianovideo::vtenc::applyEncProfileLevel(
                es->cfg.codec,piano_video_native_enc10_enabled(),es->nativeStarted,es->cfg.tenBit,sv);
            if(plErr && !mulErr) mulErr=plErr;
          }
          return true;
        });
        IOLockUnlock(es->lock);
        if(!dictOk && !mulErr) mulErr=kBadData;
        status(c,h,mulErr);
        break;
      }
      case cc("efrm"):{
        int64_t frm=0;
        if(!paramS64(m,n,cc(",frm"),frm)||surfaces!=1||!ids[0]){status(c,h,kBadData);break;}
        IOLockLock(es->lock);
        const auto credits=pianovideo::admission::inspect(es->jobs);
        const int freeIdx=credits.free;
        if(freeIdx<0||!es->started||es->stopping||es->firstError||es->finishWanted){
          const bool st=es->started,stp=es->stopping,fin=es->finishWanted;
          const int fe=es->firstError;
          IOLockUnlock(es->lock);
          IOLog("PianoVideoVT VEnc: efrm rejected -12903 (freeIdx=%d started=%u stopping=%u firstError=%d finishWanted=%u)\n",
                freeIdx,unsigned(st),unsigned(stp),fe,unsigned(fin));
          status(c,h,kBadState);
          break;
        }
        EncJob &jb=es->jobs[freeIdx];
        jb=EncJob{};jb.token=uint64_t(frm);jb.serial=++es->jobSerial;jb.surfaceId=ids[0];jb.active=true;
        jb.ptsVal=frm;jb.ptsScale=90000;jb.durVal=3000;jb.durScale=90000;
        jb.forceKey=pianovideo::vtenc::parseForceKeyFrame(m,n);
        Time pts{}, dur{};
        if(paramTime(m,n,cc(",pts"),pts)){jb.ptsVal=pts.value;jb.ptsScale=pts.timescale;}
        if(paramTime(m,n,cc(",dur"),dur)){jb.durVal=dur.value;jb.durScale=dur.timescale;}
        jb.reply={h.request,nowMs(),true};
        if(credits.immediate())(void)encAcceptLocked(es,jb);
        es->workEvent=true;IOLockWakeup(es->lock,&es->workEvent,false);piano_video_native_irq_kick();
        IOLockUnlock(es->lock);
        break;
      }
      case cc("ecfr"):{
        IOLockLock(es->lock);
        const bool ok=es->started&&!es->stopping&&!es->firstError&&!es->finishWanted;
        if(ok){es->finishWanted=true;es->finishRequest=h.request;es->workEvent=true;IOLockWakeup(es->lock,&es->workEvent,false);piano_video_native_irq_kick();}
        IOLockUnlock(es->lock);
        if(!ok)status(c,h,kBadState);
        break;
      }
      case cc("einv"):encTeardown(es);status(c,h,es->closeError?kDecodeError:0);break;
      case cc("-enc"):for(auto *&slot:c->encSessions)if(slot==es){slot=nullptr;break;}encDestroy(es);break;
      default:if(h.flags&FlagRequest)status(c,h,-12900);break;
    }
  }else if(!s){
    if(h.type==cc("dfrm")||h.type==cc("dtil")){IOLockUnlock(c->lock);return kBadState;} // guest transport-error path retires its frame
    const bool sent=(h.flags&FlagRequest)?status(c,h,kBadState):false;
    if(h.type==cc("dcan"))IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision uuid-session status %d can-absent 1 transport %u\n",h.request,c->pid,kBadState,unsigned(sent));
  }
  else switch(h.type){
    case cc("dsta"):status(c,h,start(s,h,m,n,false));break;
    case cc("dsts"):status(c,h,start(s,h,m,n,true));break;
    case cc("dcan"):{
      contract::FormatReport r;const bool valid=descriptor(c,h,m,n,r,&s->scratchConfig);
      IOLockLock(s->lock);const bool active=s->started&&!s->stopping;IOLockUnlock(s->lock);
      const bool can=active&&valid&&s->config.same(s->scratchConfig);uint8_t b[128];Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.s32(cc(",can"),can?1:0);
      const bool sent=send(c,w,b);
      IOLog("PianoVideoVT V5b: dcan request %llu pid %d active %u decision %s status 0 ,can %u transport %u side-effect-free 1\n",h.request,c->pid,unsigned(active),active?r.decision:"inactive-session",unsigned(can),unsigned(sent));
      IOLog("PianoVideoVT V5a: dcan ,can %u side-effect-free 1\n",unsigned(can));break;
    }
    case cc("dfrm"):case cc("dtil"):{
      auto allocFn=[](uint32_t sz)->void*{return IOMalloc(sz);};
      auto freeFn=[](void *p,uint32_t sz){IOFree(p,sz);};
      if(isFragment){
        IOLockLock(s->lock);
        const bool acceptFrag=s->started&&!s->stopping&&!s->firstError&&!s->finishWanted&&
            piano_video_native_mark_idle(s->native,false,&s->lease);
        s->assembling=acceptFrag;
        IOLockUnlock(s->lock);
        if(!acceptFrag){
          s->frag.reset(freeFn);
          IOLockUnlock(c->lock);return kBadState;
        }
        const int frc=s->frag.push(m,n,false,allocFn,freeFn);
        if(frc){
          IOLockLock(s->lock);s->assembling=false;IOLockUnlock(s->lock);
          IOLog("PianoVideoVT: dfrm fragment rejected req=%llu bytes=%u status=%d\n",h.request,n,frc);
          IOLockUnlock(c->lock);return frc;
        }
        break;
      }
      const uint8_t *msg=m;uint32_t msgLen=n;bool usedFrag=false;
      if(s->frag.active()){
        IOLockLock(s->lock);
        const bool acceptFrag=s->assembling&&s->started&&!s->stopping&&!s->firstError&&!s->finishWanted;
        if(!acceptFrag)s->assembling=false;
        IOLockUnlock(s->lock);
        if(!acceptFrag){
          s->frag.reset(freeFn);
          IOLockUnlock(c->lock);return kBadState;
        }
        const int frc=s->frag.push(m,n,true,allocFn,freeFn);
        if(frc){
          IOLockLock(s->lock);s->assembling=false;IOLockUnlock(s->lock);
          IOLog("PianoVideoVT: dfrm final fragment rejected req=%llu bytes=%u status=%d\n",h.request,n,frc);
          IOLockUnlock(c->lock);return frc;
        }
        msg=s->frag.buf;msgLen=s->frag.totalBytes();usedFrag=true;
      }
      contract::InputReport r;
      const int error=queue(s,h.request,msg,msgLen,r,h.type==cc("dtil"),ids,surfaces);
      if(usedFrag)s->frag.reset(freeFn);
      // No work is visible to the worker until its dfrm reply is enqueued.
      // Otherwise an enqueue failure could trigger PV's fallback emit after
      // the worker has already emitted that same frame (especially rejects).
      if(error)IOLockLock(s->lock);
      if(usedFrag)s->assembling=false;
      const bool sync=r.hasToken&&!r.transportReject&&!(r.flags&1u);
      const bool scheduled=error&&r.hasToken&&!r.transportReject&&(r.flags&1)&&s->workerRunning&&!s->stopping&&
        !s->frames.find(uint64_t(r.token))&&s->rejected.count<contract::RejectedFrames::Capacity&&
        piano_video_native_mark_idle(s->native,false,&s->lease);
      if(error&&!scheduled){
        const unsigned nRej=++s->rejectLogCount;
        const bool shouldLog=(nRej<=16)||((nRej&(nRej-1))==0);
        IOLockUnlock(s->lock);IOLockUnlock(c->lock);
        if(shouldLog)
          IOLog("PianoVideoVT: dfrm reject req=%llu decision=%s tok=%lld err=%d dfl=0x%x fop=%u ssiz=%u stia=%u bytes=%u n=%u\n",
                h.request,r.decision,r.token,error,r.flags,unsigned(r.hasFop),unsigned(r.sizesPresent),unsigned(r.timingPresent),r.bytes,nRej);
        return error;
      }
      // Defer async dfrm replies past PublishedWindow (ref: erhai Sm8750VideoVTHost.cpp:993-1004)
      // so selector3 returns without -12903 and Dbuf/Demt ACKs stay routable.
      bool deferred=false;
      bool sent=false;
      if(!error&&!sync){
        auto *f=s->frames.find(uint64_t(r.token));
        deferred=f&&(!s->frames.replyReady()||s->frames.nextAdmission()!=f);
        if(deferred){
          auto &ain=s->inputs[unsigned(f-s->frames.frames)];
          ain.reply=h.request;ain.deadline=nowMs()+pianovideo::stream::kDeferredAdmissionTimeoutMs;
          sent=true;
        }else if(f){
          sent=answerAdmission(s,*f,h.request,h.type);
        }
      }else{
        sent=(!error&&sync)?true:[&](){
          uint8_t b[128];Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),error);w.u32(cc(",inf"),error?2:1);
          return send(c,w,b);
        }();
        if(sent){
          if(scheduled)s->rejected.push(r.token,error);
          else if(!s->stopping)s->frames.publish(uint64_t(r.token));
        }else{
          auto *f=s->frames.find(uint64_t(r.token));if(f)f->phase=pianovideo::stream::Phase::Emitted;
          if(!s->firstError)s->firstError=kDecodeError;
          s->stopping=true; // error-stop: settle all other tokens; fallback owns only this token
        }
      }
      s->workEvent=true;
      IOLockWakeup(s->lock,&s->workEvent,false);
      piano_video_native_irq_kick();
      bool logDfrm=!error?(s->perfTotal<2):false;
      if(error||!sent){
        const unsigned nRej=++s->rejectLogCount;
        logDfrm=(nRej<=16)||((nRej&(nRej-1))==0);
      }
      IOLockUnlock(s->lock);
      if(logDfrm)
        IOLog("PianoVideoVT V6: dfrm request %llu token %llu decision %s status %d sync %u deferred %u reply-enqueued %u published %u\n",
          h.request,uint64_t(r.token),r.decision,error,unsigned(sync),unsigned(deferred),unsigned(sent),unsigned(sent&&!deferred&&!s->stopping));
      if(!deferred&&!sent){IOLockUnlock(c->lock);return kDecodeError;}
      break;
    }
    case cc("dfin"):case cc("dtfi"):{
      s->frag.reset([](void *p,uint32_t sz){IOFree(p,sz);});
      IOLockLock(s->lock);
      s->assembling=false;
      const auto decision=pianovideo::stream::finishDecision(s->started,s->invalidating,s->firstError!=0,
        s->workerRunning,s->stopping,s->finishWanted);
      const bool schedule=decision==pianovideo::stream::FinishDecision::Schedule&&
          piano_video_native_mark_idle(s->native,false,&s->lease);
      if(schedule){s->finishWanted=true;s->finishRequest=h.request;s->finishType=h.type;s->finishDeadline=nowMs()+pianovideo::stream::kJoinFinishTimeoutMs;s->workEvent=true;IOLockWakeup(s->lock,&s->workEvent,false);piano_video_native_irq_kick();}
      IOLockUnlock(s->lock);
      if(!schedule)status(c,h,decision==pianovideo::stream::FinishDecision::Failed?kDecodeError:kBadState);break;
    }
    case cc("dinv"):
      // Do not block the transport thread waiting for guest replies owed after dinv;
      // answerInvalidate() sends the dinv reply once the worker exits and all owed replies arrive.
      IOLockLock(s->lock);s->invalidating=true;s->stopping=true;s->invalidateGate.onInvalidate(h.request);
      s->workEvent=true;IOLockWakeup(s->lock,&s->workEvent,false);IOLockWakeup(s->lock,&s->busy,false);
      IOLockUnlock(s->lock);
      piano_video_native_irq_kick();
      answerInvalidate(s);
      break;
    case cc("-dec"):for(auto *&slot:c->sessions)if(slot==s){slot=nullptr;break;}destroy(s);break;
    case cc("dsup"):properties(c,h,false,s);break;
    case cc("dcop"):{Param p;char key[96]="";if(param(m,n,cc(",key"),p)&&plistString(p.value,p.size,key,sizeof key)&&!strcmp(key,"UsingHardwareAcceleratedVideoDecoder"))properties(c,h,true,s);else status(c,h,-12900);break;}
    case cc("dset"): {
      Param kp, vp; char key[96] = "";
      if (param(m, n, cc(",key"), kp) && plistString(kp.value, kp.size, key, sizeof key) && param(m, n, cc(",val"), vp)) {
        bool bv = false;
        if (!strcmp(key, "RealTime") && plistBool(vp.value, vp.size, bv)) {
          IOLockLock(s->lock);
          s->clock.highRate = s->clock.highRate || bv;
          IOLockUnlock(s->lock);
          status(c, h, 0);
          break;
        }
      }
      status(c, h, -12900);
      break;
    }
    case cc("dmul"): status(c, h, -12900); break;
    default:droidvm_vthost_unknown=droidvm_vthost_unknown+1;droidvm_vthost_last_unknown=h.type;if(h.flags&FlagRequest)status(c,h,-12900);break;
  }
  IOLockUnlock(c->lock);return 0;
}
}
