/* SPDX-License-Identifier: MIT */
#include "GpuSurfaceCache.h"
#include <libkern/c++/OSObject.h>

/* IOSurface.kext's exported members, called with the object first. A surface's current device cache is the one whose device wrote it last.
 * A CPU lock of the surface makes it nobody's and calls the cache's control function (IOSurface::synchronize_device_caches). */
class IOSurfaceDeviceCache;
class IOSurfaceSharedEvent;
using DeviceCacheControl=void (*)(void *accelerator,IOSurfaceDeviceCache *,unsigned operation,unsigned long long,unsigned long long);
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
static_assert(__builtin_ptrauth_type_discriminator(DeviceCacheControl)==0xf8d7,"IOSurfaceDeviceCache::wait authenticates the pointer with it");
#endif
/* wait(), accelRelease(), signalEventOperation(): called without the surface's lock, which the last release of a cache takes. free() and purge(),
 * 4 and 5, come with it held. */
enum : unsigned {CacheWait=2,CacheRelease=3,CacheSignal=9};
struct CacheSignalRequest {uint64_t operation,value;IOSurfaceSharedEvent *event;IOReturn result;};
/* Retained, and in the surface's list of caches: IOSurface::setPurgeable takes for granted that the current one is, and releases one that is not
 * under the lock its release takes. withSurfaceBufferOnAccelerator() makes a cache without listing it. */
IOSurfaceDeviceCache *cacheOf(OSObject *surface,void *accelerator,unsigned buffer,unsigned plane) __asm("__ZN9IOSurface25deviceCacheForAcceleratorEPvjj");
void cacheSetControl(IOSurfaceDeviceCache *,void *context,DeviceCacheControl) __asm("__ZN20IOSurfaceDeviceCache14setControlFuncEPvPFvS0_PS_jyyE");
int cacheSetCurrent(IOSurfaceDeviceCache *) __asm("__ZN20IOSurfaceDeviceCache10setCurrentEv");
void cacheMemoryValid(IOSurfaceDeviceCache *,bool flush) __asm("__ZN20IOSurfaceDeviceCache20processorDataUpdatedEb");
void eventSignal(IOSurfaceSharedEvent *,uint64_t value) __asm("__ZN20IOSurfaceSharedEvent15signalCompletedEy");

namespace {
GpuDevice *gDevice;
void *gAccelerator;

void control(void *,IOSurfaceDeviceCache *cache,unsigned operation,unsigned long long argument,unsigned long long)
{
    GpuRun run{};
    if(operation==CacheWait)gDevice->waitSurface(cache,UINT64_MAX,&run);
    else if(operation==CacheRelease)reinterpret_cast<OSObject *>(cache)->release();
    else if(operation==CacheSignal) {
        auto *signal=reinterpret_cast<CacheSignalRequest *>(argument);
        signal->result=gDevice->waitSurface(cache,UINT64_MAX,&run);
        if(!signal->result)eventSignal(signal->event,signal->value);
    }
}
void *watch(void *surface)
{
    IOSurfaceDeviceCache *cache=cacheOf(static_cast<OSObject *>(surface),gAccelerator,1,0);   /* buffer 0 is the CPU's */
    if(cache)cacheSetControl(cache,gDevice,control);
    return cache;
}
void written(void *watch)
{
    auto *cache=static_cast<IOSurfaceDeviceCache *>(watch);
    cacheSetCurrent(cache);
    cacheMemoryValid(cache,false);                     /* the GPU writes the surface's own pages: purging them loses the picture */
}
void done(void *surface,void *watch)
{
    if(watch)static_cast<OSObject *>(watch)->release();
    static_cast<OSObject *>(surface)->release();
}
}

void GpuSurfaceCachesStart(GpuDevice *device,void *accelerator,GpuServices *services)
{
    gDevice=device;gAccelerator=accelerator;
    services->surface_watch=watch;services->surface_written=written;services->surface_done=done;
}
