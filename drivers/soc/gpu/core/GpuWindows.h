/* SPDX-License-Identifier: MIT */
#ifndef GPU_WINDOWS_H
#define GPU_WINDOWS_H
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>
#include "../gpu_abi.h"

/* Frozen wire-selector normalization for TurnipMetal on AGXDeviceUserClient:
 * Seatbelt's arm64 IOAccelerator message filter silently allows selectors
 * {0, 2, 5, 6, 7, 8, 9, 10, 14, 15, 16, 17, 21, ...}. Aliases 10/14/15/21 map to
 * BoCreate/QueueCreate/EventCreate/Bind; 16/17 map to Window/WindowImage. */
static inline uint32_t gpuNormalizeTurnipSelector(uint32_t selector)
{
    switch(selector) {
    case 10u: return GpuMethodBoCreate;
    case 14u: return GpuMethodQueueCreate;
    case 15u: return GpuMethodEventCreate;
    case 21u: return GpuMethodBind;
    default: return selector;
    }
}

/* Gap selectors 10..15 have no normalized GpuMethod enum entry and must be rejected
 * with kIOReturnBadArgument inside normalized dispatch. */
static inline bool gpuIsTurnipGapSelector(uint32_t method)
{
    return method>GpuMethodClose && method<GpuMethodWindow;
}

/* Portable OpenGL window table shared between GpuWindowClient (IOKit) and ASan/UBSan host tests.
 * Caller serializes all mutations under an external lock and releases returned SurfaceT* outside it. */
template<class TaskT,class SurfaceT>
struct GpuWindowRecord {
    GpuWindowRecord *next=nullptr;
    TaskT task{};
    GpuWindow window{};
    struct {SurfaceT *surface=nullptr;uint32_t id=0;} images[2]{};
};

template<class TaskT,class SurfaceT>
class GpuWindowStore {
public:
    using Record=GpuWindowRecord<TaskT,SurfaceT>;

    void add(Record *r,TaskT task)
    {
        r->task=task;
        r->window={};
        r->images[0]={};
        r->images[1]={};
        r->next=first_;
        first_=r;
    }

    void remove(Record *r,SurfaceT *dropped[2])
    {
        dropped[0]=nullptr;
        dropped[1]=nullptr;
        for(Record **at=&first_;*at;at=&(*at)->next) {
            if(*at==r) {
                *at=r->next;
                r->next=nullptr;
                break;
            }
        }
        dropImages(r,dropped);
    }

    void setId(Record *r,uint32_t id,uint32_t mode)
    {
        r->window.id=id;
        r->window.mode=mode;
    }

    void setShape(Record *r,int16_t raw_width,int16_t raw_height,SurfaceT *dropped[2])
    {
        dropped[0]=nullptr;
        dropped[1]=nullptr;
        const uint32_t width=raw_width>0?uint32_t(raw_width):1u;
        const uint32_t height=raw_height>0?uint32_t(raw_height):1u;
        if(width!=r->window.width || height!=r->window.height)dropImages(r,dropped);
        r->window.width=width;
        r->window.height=height;
    }

    SurfaceT *imageSurface(const Record *r,uint32_t index) const
    {
        return (r && index<2u)?r->images[index].surface:nullptr;
    }

    IOReturn findWindow(TaskT task,GpuWindow *window) const
    {
        if(!window || window->mode || window->width || window->height)return kIOReturnBadArgument;
        const Record *found=find(task,window->id);
        if(!found)return kIOReturnNotFound;
        *window=found->window;
        return kIOReturnSuccess;
    }

    /* Sets (when new_surface != nullptr) or queries (when new_surface == nullptr) one of the two
     * backing IOSurfaces of a window. Returns any displaced SurfaceT* in *displaced_out for the
     * caller to release outside the lock (on error, *displaced_out receives new_surface). */
    IOReturn setWindowImage(TaskT task,GpuWindowImage *image,SurfaceT *new_surface,SurfaceT **displaced_out)
    {
        if(displaced_out)*displaced_out=new_surface;
        if(!image || image->zero || image->index>=2u)return kIOReturnBadArgument;
        Record *r=find(task,image->id);
        if(!r)return kIOReturnNotFound;
        if(r->window.width!=image->width || r->window.height!=image->height)return kIOReturnNotReady;
        auto &held=r->images[image->index];
        if(new_surface) {
            SurfaceT *old=held.surface;
            held={new_surface,image->surface};
            if(displaced_out)*displaced_out=old;
        } else {
            if(displaced_out)*displaced_out=nullptr;
        }
        image->surface=held.id;
        return kIOReturnSuccess;
    }

private:
    Record *first_=nullptr;

    static void dropImages(Record *r,SurfaceT *dropped[2])
    {
        for(unsigned i=0;i<2u;++i) {
            dropped[i]=r->images[i].surface;
            r->images[i]={nullptr,0u};
        }
    }

    Record *find(TaskT task,uint32_t id) const
    {
        for(Record *one=first_;one;one=one->next)
            if(one->task==task && one->window.id==id && one->window.width)return one;
        return nullptr;
    }
};

#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
class IOService;
class IOUserClient;
class OSDictionary;
class OSObject;

bool GpuWindowsStart();
IOReturn GpuNewWindowClient(IOService *provider,task_t task,void *security,OSDictionary *properties,IOUserClient **handler);
IOReturn GpuFindWindow(task_t task,GpuWindow *window);
IOReturn GpuSetWindowImage(task_t task,GpuWindowImage *image);
OSObject *GpuSurfaceLookUp(task_t task,uint32_t id);
IOReturn GpuSurfacePort(task_t task,OSObject *surface,uint32_t *name);
#endif
#endif
