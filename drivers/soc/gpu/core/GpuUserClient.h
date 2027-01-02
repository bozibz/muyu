/* SPDX-License-Identifier: MIT */
#ifndef GPU_USER_CLIENT_H
#define GPU_USER_CLIENT_H
#include "GpuDevice.h"
#include "GpuWindows.h"
class IOService;
class IOUserClient;
class IOMemoryMap;
class OSDictionary;
struct IOExternalMethodArguments;

/* Per-connection TurnipMetal session owned by the unified AGXDeviceUserClient class when opened
 * with GpuOpenType (0x41330000 | GpuAbiVersion) under muyu-gpu-turnip=1. Keeps one
 * AGXDeviceUserClient MetaClass and one NativeAdrenoGpuPublished provider class across legacy
 * and TurnipMetal A/B modes. */
class GpuTurnipSession final {
    task_t task_=nullptr;
    GpuConnection *connection_=nullptr;
    IOMemoryMap *page_=nullptr;
    uint32_t closed_=0;
    IOReturn call(uint32_t method,const void *in,uint32_t in_bytes,void *out,uint32_t out_bytes);
public:
    GpuTurnipSession()=default;
    ~GpuTurnipSession()=default;
    GpuTurnipSession(const GpuTurnipSession &)=delete;
    GpuTurnipSession &operator=(const GpuTurnipSession &)=delete;
    IOReturn mount(task_t);
    void close();
    void teardown();
    IOReturn externalMethod(uint32_t selector,IOExternalMethodArguments *a);
};

/* Starts the device with IOKit's side of the services (surfaces, mappings) and publishes it: programs can open it from here on. */
IOReturn GpuPublish(GpuDevice *,GpuDeviceConfig);
/* The device once it is published (null when legacy mode is active). */
GpuDevice *GpuPublished();
/* The published NativeAdrenoGpuPublished IOService (null before GpuPublish). */
IOService *GpuPublishedService();
#endif
