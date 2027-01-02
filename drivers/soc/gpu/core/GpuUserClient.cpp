/* SPDX-License-Identifier: MIT */
#include "GpuUserClient.h"
#include "GpuSurfaceCache.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <string.h>
#include <sys/kernel_types.h>

extern "C" {
void proc_name(int pid,char *,int);
int proc_selfpid(void);
proc_t current_proc(void);
int csproc_get_platform_binary(proc_t);
const char *cs_identity_get(proc_t);
IOService *native_adreno_create_published_service(void);
}
/* IOSurface.kext's exported members, called with the object first. */
OSObject *surfaceLookUp(OSObject *root,uint32_t id,task_t) __asm("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");
IOReturn surfacePort(OSObject *root,task_t,OSObject *surface,uint32_t *name) __asm("__ZN13IOSurfaceRoot28copyPortNameForSurfaceInTaskEP4taskP9IOSurfacePj");
IOMemoryDescriptor *surfaceMemory(const OSObject *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint64_t surfaceOffset(const OSObject *) __asm("__ZNK9IOSurface14getAllocOffsetEv");
uint64_t surfaceBytes(const OSObject *) __asm("__ZNK9IOSurface12getAllocSizeEv");

namespace {
GpuDevice *gDevice;
IOService *gService;
IOService *gSurfaceRoot;
IOLock *gWindowsLock;
GpuWindowStore<task_t,OSObject> gWindows;

constexpr uint32_t kPciVendorQualcomm=0x5143u;

void setLe32Property(IOService *svc,const char *key,uint32_t value)
{
    const uint8_t bytes[4]={uint8_t(value),uint8_t(value>>8),uint8_t(value>>16),uint8_t(value>>24)};
    if(OSData *data=OSData::withBytes(bytes,sizeof bytes)) {
        svc->setProperty(key,data);
        data->release();
    }
}

bool callerIsRenderServer()
{
    proc_t process=current_proc();
    const char *id=process && csproc_get_platform_binary(process)?cs_identity_get(process):nullptr;
    return id && !strcmp(id,"com.apple.WindowServer");
}

OSObject *surfaceRoot()
{
    IOService *root=__atomic_load_n(&gSurfaceRoot,__ATOMIC_ACQUIRE);
    if(root)return root;
    OSDictionary *match=IOService::nameMatching("IOSurfaceRoot");
    root=match?IOService::copyMatchingService(match):nullptr;
    if(match)match->release();
    if(!root || !root->metaCast("IOSurfaceRoot")) {OSSafeReleaseNULL(root);return nullptr;}
    IOService *none=nullptr;
    if(!__atomic_compare_exchange_n(&gSurfaceRoot,&none,root,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {root->release();root=none;}
    return root;
}

bool findSurface(void *task,uint32_t id,void **surface,IOMemoryDescriptor **memory,uint64_t *offset,uint64_t *bytes)
{
    OSObject *found=GpuSurfaceLookUp(static_cast<task_t>(task),id);
    if(!found)return false;
    *memory=surfaceMemory(found);*offset=surfaceOffset(found);*bytes=surfaceBytes(found);
    if(!*memory || !*bytes) {found->release();return false;}
    *surface=found;
    return true;
}
IOMemoryMap *mapIn(IOMemoryDescriptor *memory,void *task,bool cached,uint64_t *address)
{
    IOMemoryMap *map=memory->createMappingInTask(static_cast<task_t>(task),0,kIOMapAnywhere|(cached?0:kIOMapWriteCombineCache));
    if(map)*address=map->getAddress();
    return map;
}
void unmap(IOMemoryMap *map) {map->release();}
void pageDone(void *page) {static_cast<IOBufferMemoryDescriptor *>(page)->release();}
}

OSObject *GpuSurfaceLookUp(task_t task,uint32_t id)
{
    OSObject *root=surfaceRoot();
    return root?surfaceLookUp(root,id,task):nullptr;
}
IOReturn GpuSurfacePort(task_t task,OSObject *surface,uint32_t *name)
{
    OSObject *root=surfaceRoot();
    return root?surfacePort(root,task,surface,name):kIOReturnNotReady;
}

/* OpenGL window client opened by macOS IOAccelSurface (GpuWindowOpenType = 0x20). */
class GpuWindowClient final : public IOUserClient {
    OSDeclareFinalStructors(GpuWindowClient)
public:
    enum Method : uint32_t {SetId=7,SetShape=9,Control=16};
    enum : uint32_t {ControlImagePort=0x14};
    struct Shape {uint32_t rects;int16_t x,y,width,height;};

    GpuWindowRecord<task_t,OSObject> record_{};

    void open(task_t owner)
    {
        IOLockLock(gWindowsLock);
        gWindows.add(&record_,owner);
        IOLockUnlock(gWindowsLock);
    }
    void detachWindow()
    {
        IOLock *lock=__atomic_load_n(&gWindowsLock,__ATOMIC_ACQUIRE);
        if(!lock)return;
        OSObject *dropped[2]={nullptr,nullptr};
        IOLockLock(lock);
        gWindows.remove(&record_,dropped);
        IOLockUnlock(lock);
        OSSafeReleaseNULL(dropped[0]);
        OSSafeReleaseNULL(dropped[1]);
    }
    IOReturn clientClose() APPLE_KEXT_OVERRIDE
    {
        detachWindow();
        terminate();
        return kIOReturnSuccess;
    }
    void free() APPLE_KEXT_OVERRIDE
    {
        detachWindow();
        IOUserClient::free();
    }
    IOReturn externalMethod(uint32_t selector,IOExternalMethodArguments *a,IOExternalMethodDispatch *,OSObject *,void *) APPLE_KEXT_OVERRIDE
    {
        if(!a || a->scalarInputCount!=2 || !a->scalarInput || a->structureInputDescriptor || a->structureOutputDescriptor)return kIOReturnBadArgument;
        const uint64_t *in=a->scalarInput;
        switch(selector) {
        case SetId:
            IOLockLock(gWindowsLock);
            gWindows.setId(&record_,uint32_t(in[0]),uint32_t(in[1]));
            IOLockUnlock(gWindowsLock);
            return kIOReturnSuccess;
        case SetShape: {
            Shape shape;
            if(!a->structureInput || a->structureInputSize<sizeof shape)return kIOReturnBadArgument;
            memcpy(&shape,a->structureInput,sizeof shape);
            OSObject *dropped[2]={nullptr,nullptr};
            IOLockLock(gWindowsLock);
            gWindows.setShape(&record_,shape.width,shape.height,dropped);
            IOLockUnlock(gWindowsLock);
            OSSafeReleaseNULL(dropped[0]);
            OSSafeReleaseNULL(dropped[1]);
            return kIOReturnSuccess;
        }
        case Control: {
            if(in[0]!=ControlImagePort)return kIOReturnUnsupported;
            if(in[1]>=2 || a->scalarOutputCount!=1 || !a->scalarOutput)return kIOReturnBadArgument;
            IOLockLock(gWindowsLock);
            OSObject *surface=gWindows.imageSurface(&record_,uint32_t(in[1]));
            if(surface)surface->retain();
            IOLockUnlock(gWindowsLock);
            if(!surface)return kIOReturnNotReady;
            uint32_t name=0;
            const IOReturn status=GpuSurfacePort(record_.task,surface,&name);
            surface->release();
            a->scalarOutput[0]=name;
            return status;
        }
        default: return kIOReturnUnsupported;
        }
    }
};
OSDefineMetaClassAndFinalStructors(GpuWindowClient,IOUserClient)

bool GpuWindowsStart()
{
    if(__atomic_load_n(&gWindowsLock,__ATOMIC_ACQUIRE))return true;
    IOLock *fresh=IOLockAlloc();
    if(!fresh)return false;
    IOLock *none=nullptr;
    if(!__atomic_compare_exchange_n(&gWindowsLock,&none,fresh,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))IOLockFree(fresh);
    return true;
}
IOReturn GpuFindWindow(task_t task,GpuWindow *window)
{
    if(!GpuWindowsStart())return kIOReturnNotReady;
    IOLockLock(gWindowsLock);
    const IOReturn status=gWindows.findWindow(task,window);
    IOLockUnlock(gWindowsLock);
    return status;
}
IOReturn GpuSetWindowImage(task_t task,GpuWindowImage *image)
{
    if(!GpuWindowsStart())return kIOReturnNotReady;
    if(!image || image->zero || image->index>=2u)return kIOReturnBadArgument;
    OSObject *surface=image->surface?GpuSurfaceLookUp(task,image->surface):nullptr;
    if(image->surface && !surface)return kIOReturnBadArgument;
    OSObject *displaced=nullptr;
    IOLockLock(gWindowsLock);
    const IOReturn status=gWindows.setWindowImage(task,image,surface,&displaced);
    IOLockUnlock(gWindowsLock);
    OSSafeReleaseNULL(displaced);
    return status;
}
IOReturn GpuNewWindowClient(IOService *provider,task_t task,void *security,OSDictionary *properties,IOUserClient **handler)
{
    if(!handler)return kIOReturnBadArgument;
    *handler=nullptr;
    if(!GpuWindowsStart())return kIOReturnNoMemory;
    auto *client=new GpuWindowClient;
    if(!client)return kIOReturnNoMemory;
    if(!client->initWithTask(task,security,GpuWindowOpenType,properties) || !client->attach(provider)) {
        client->release();
        return kIOReturnNoResources;
    }
    if(!client->start(provider)) {
        client->detach(provider);
        client->release();
        return kIOReturnNoResources;
    }
    client->open(task);
    *handler=client;
    return kIOReturnSuccess;
}

/* An event on its way to another task: what the send right names. */
class GpuEventPort final : public OSObject {
    OSDeclareFinalStructors(GpuEventPort)
public:
    GpuTimeline *timeline=nullptr;                     /* counted */
    /* Takes the caller's reference. */
    static GpuEventPort *with(GpuTimeline *event)
    {
        auto *port=new GpuEventPort;
        if(!port || !port->init()) {event->release();OSSafeReleaseNULL(port);return nullptr;}
        port->timeline=event;
        return port;
    }
    void free() APPLE_KEXT_OVERRIDE {if(timeline)timeline->release();OSObject::free();}
};
OSDefineMetaClassAndFinalStructors(GpuEventPort,OSObject)

IOReturn GpuTurnipSession::mount(task_t task)
{
    task_=task;
    if(!gDevice || gDevice->lost())return kIOReturnNotResponding;
    /* GpuPageBytes is 16384 B (1:1 with a 16 KiB XNU host page on TGran16=1). Align to host CPU page size. */
    auto *page=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut,GpuPageBytes,GpuCpuPageBytes());
    if(!page)return kIOReturnNoMemory;
    memset(page->getBytesNoCopy(),0,GpuPageBytes);
    char name[32]={};
    proc_name(proc_selfpid(),name,sizeof name);        /* for the log lines */
    connection_=gDevice->open(static_cast<GpuPage *>(page->getBytesNoCopy()),page,proc_selfpid(),name,callerIsRenderServer());
    if(!connection_) {page->release();return kIOReturnNoMemory;}
    return (page_=page->createMappingInTask(task,0,kIOMapAnywhere|kIOMapReadOnly))?kIOReturnSuccess:kIOReturnNoMemory;
}
void GpuTurnipSession::close()
{
    if(__atomic_exchange_n(&closed_,1,__ATOMIC_ACQ_REL))return;
    if(connection_ && gDevice)gDevice->close(connection_);
}
void GpuTurnipSession::teardown()
{
    close();
    if(connection_ && gDevice) {
        gDevice->forget(connection_);
        connection_=nullptr;
    }
    OSSafeReleaseNULL(page_);
}
IOReturn GpuTurnipSession::externalMethod(uint32_t selector,IOExternalMethodArguments *a)
{
    if(!a || a->scalarInputCount || a->scalarOutputCount || a->structureInputDescriptor || a->structureOutputDescriptor)
        return kIOReturnBadArgument;
    return call(selector,a->structureInput,a->structureInputSize,a->structureOutput,a->structureOutputSize);
}
IOReturn GpuTurnipSession::call(uint32_t method,const void *in,uint32_t in_bytes,void *out,uint32_t out_bytes)
{
    enum : uint16_t {Arrays=UINT16_MAX};               /* a header and its arrays, which the device measures */
    static const struct {uint16_t in,out;} sizes[GpuMethodCount]={
        [GpuMethodInfo]={0,sizeof(GpuInfo)},
        [GpuMethodBoCreate]={sizeof(GpuBoCreate),sizeof(GpuBoCreated)},
        [GpuMethodBoState]={sizeof(GpuBoState),sizeof(GpuBoState)},
        [GpuMethodQueueCreate]={0,sizeof(GpuQueueCreated)},
        [GpuMethodEventCreate]={sizeof(GpuEventCreate),sizeof(GpuEventCreated)},
        [GpuMethodEventExport]={sizeof(GpuHandle),sizeof(GpuPort)},
        [GpuMethodEventSignal]={sizeof(GpuPoint),0},
        [GpuMethodSubmit]={Arrays,sizeof(GpuSubmitted)},
        [GpuMethodWait]={Arrays,0},
        [GpuMethodClose]={sizeof(GpuHandle),0},
        [GpuMethodWindow]={sizeof(GpuWindow),sizeof(GpuWindow)},
        [GpuMethodWindowImage]={sizeof(GpuWindowImage),sizeof(GpuWindowImage)},
        [GpuMethodBind]={Arrays,sizeof(GpuSubmitted)},
    };
    if(method>=GpuMethodCount)return kIOReturnUnsupported;
    if(gpuIsTurnipGapSelector(method))return kIOReturnBadArgument;
    if((sizes[method].in!=Arrays && in_bytes!=sizes[method].in) || out_bytes!=sizes[method].out)return kIOReturnBadArgument;
    const auto request=[in]<class T>(T *v) {memcpy(v,in,sizeof *v);};
    const auto reply=[out](const auto &v) {memcpy(out,&v,sizeof v);return kIOReturnSuccess;};
    IOReturn status;
    switch(method) {
    case GpuMethodInfo: {
        GpuInfo info;
        gDevice->info(connection_,&info);
        info.page=page_->getAddress();
        return reply(info);
    }
    case GpuMethodBoCreate: {
        GpuBoCreate create;
        GpuBoCreated created;
        request(&create);
        status=gDevice->createBo(connection_,task_,create,&created);
        return status?status:reply(created);
    }
    case GpuMethodBoState: {
        GpuBoState state;
        request(&state);
        status=gDevice->setBoState(connection_,state,&state.state);
        return status?status:reply(state);
    }
    case GpuMethodQueueCreate: {
        GpuQueueCreated created;
        status=gDevice->createQueue(connection_,&created);
        return status?status:reply(created);
    }
    case GpuMethodEventCreate: {
        GpuEventCreate create;
        GpuEventCreated created;
        request(&create);
        if(create.zero || (create.port && create.initial))return kIOReturnBadArgument;
        OSObject *named=nullptr;
        if(create.port && IOUserClient::copyObjectForPortNameInTask(task_,create.port,&named)!=kIOReturnSuccess)
            return kIOReturnBadArgument;
        auto *port=OSDynamicCast(GpuEventPort,named);
        status=create.port && !port?kIOReturnBadArgument:gDevice->createEvent(connection_,port?port->timeline:nullptr,create.initial,&created);
        OSSafeReleaseNULL(named);
        return status?status:reply(created);
    }
    case GpuMethodEventExport: {
        GpuHandle event;
        request(&event);
        GpuTimeline *timeline=gDevice->copyEvent(connection_,event.handle);
        if(!timeline)return kIOReturnBadArgument;
        auto *port=GpuEventPort::with(timeline);
        if(!port)return kIOReturnNoMemory;
        GpuPort name{};
        status=IOUserClient::copyPortNameForObjectInTask(task_,port,&name.name);
        port->release();
        return status?status:reply(name);
    }
    case GpuMethodEventSignal: {
        GpuPoint point;
        request(&point);
        return gDevice->signal(connection_,point);
    }
    case GpuMethodSubmit: {
        GpuSubmitted submitted;
        status=gDevice->submit(connection_,in,in_bytes,&submitted.value);
        return status?status:reply(submitted);
    }
    case GpuMethodWait: return gDevice->wait(connection_,in,in_bytes);
    case GpuMethodClose: {
        GpuHandle object;
        request(&object);
        return gDevice->closeHandle(connection_,object.handle);
    }
    case GpuMethodWindow: {
        GpuWindow window;
        request(&window);
        status=GpuFindWindow(task_,&window);
        return status?status:reply(window);
    }
    case GpuMethodWindowImage: {
        GpuWindowImage image;
        request(&image);
        status=GpuSetWindowImage(task_,&image);
        return status?status:reply(image);
    }
    case GpuMethodBind:
        /* Fail-closed on A735 until SMMU PRR registers are verified on live hardware: 待对照 muyu 实时 FDT/厂商模块核实 */
        return kIOReturnUnsupported;
    default:
        return kIOReturnBadArgument;
    }
}

IOReturn GpuPublish(GpuDevice *device,GpuDeviceConfig config)
{
    IOService *service=native_adreno_create_published_service();
    if(!GpuWindowsStart() || !service || !service->init() || !service->attach(IOService::getPlatform())) {
        OSSafeReleaseNULL(service);
        return kIOReturnNoMemory;
    }
    service->setName("NativeAdrenoGpu");
    GpuSurfaceCachesStart(device,service,&config.services);
    config.services.surface=findSurface;
    config.services.map=mapIn;config.services.unmap=unmap;config.services.page_done=pageDone;
    const IOReturn status=device->start(config);
    if(status) {service->detach(IOService::getPlatform());service->release();return status;}
    gService=service;
    setLe32Property(service,"vendor-id",kPciVendorQualcomm);
    if(config.info.chip_id)setLe32Property(service,"device-id",config.info.chip_id);
    /* Matches chenyuhao0628/legion-y700-gen4-macos MIT hunk (Unreal Engine device_type="sgx" discovery).
     * Note: AppleARMIODevice base class is not present in this tree, so IOService is preserved. */
    if(OSData *dt=OSData::withBytes("sgx",sizeof "sgx")) {
        service->setProperty("device_type",dt);
        dt->release();
    }
    __atomic_store_n(&gDevice,device,__ATOMIC_RELEASE);
    service->registerService();
    return kIOReturnSuccess;
}
GpuDevice *GpuPublished() {return __atomic_load_n(&gDevice,__ATOMIC_ACQUIRE);}
IOService *GpuPublishedService() {return __atomic_load_n(&gService,__ATOMIC_ACQUIRE);}
