// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Events.h"
#include "Notifications.h"

#include <mach/mach_time.h>

namespace {

uint64_t deadlineAfter(uint64_t milliseconds) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    if (milliseconds > UINT64_MAX / NSEC_PER_MSEC / base.denom) return UINT64_MAX;
    return mach_absolute_time() + milliseconds * NSEC_PER_MSEC * base.denom / base.numer;
}

struct NotificationKernel {
    using Event = AdrenoEvent *;
    using Alarm = adreno::Event *;
    static constexpr size_t mostPoints = adreno::mostWaitPoints - 1;        // and the alarm

    adreno::Device *gpu;

    uint64_t value(AdrenoEvent *event) const { return adreno::value(event->_event); }
    adreno::Event *makeAlarm() const { return adreno::makeEvent(gpu, 0); }
    void ring(adreno::Event *alarm, uint64_t value) const { adreno::signal(gpu, alarm, value); }
    template <typename Points> bool sleep(const Points &wanted, adreno::Event *alarm, uint64_t rung) const {
        std::vector<adreno::EventPoint> points = {{alarm, rung}};
        for (const auto &one : wanted) points.push_back({one.event->_event, one.value});
        return adreno::waitAny(gpu, points);
    }
    void start(std::function<void()> run) const { startThread("Metal shared events", std::move(run)); }
};

// The process's, as the device is.
Notifications<NotificationKernel> &notifications(adreno::Device *gpu) {
    static auto *all = new Notifications<NotificationKernel>({gpu});
    return *all;
}

}  // namespace

@implementation AdrenoEvent {
    AdrenoDevice *__unsafe_unretained _device;
    mach_port_t _port;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device event:(adreno::Event *)event {
    if (!(self = [super init]) || !event) return nil;
    _device = device;
    _event = event;
    return self;
}
- (instancetype)initWithDevice:(AdrenoDevice *)device {
    return [self initWithDevice:device event:adreno::makeEvent(device->_gpu, 0)];
}
- (instancetype)initWithDevice:(AdrenoDevice *)device port:(mach_port_t)port label:(NSString *)label {
    self = [self initWithDevice:device event:adreno::openEvent(device->_gpu, port)];
    self.label = label;
    return self;
}

- (void)dealloc {
    if (_event) adreno::freeEvent(_device->_gpu, _event);
    if (_port) mach_port_deallocate(mach_task_self(), _port);
}

- (id<MTLDevice>)device { return _device; }
- (uint64_t)signaledValue { return adreno::value(_event); }
- (void)setSignaledValue:(uint64_t)value { adreno::signal(_device->_gpu, _event, value); }
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {
    return adreno::wait(_device->_gpu, _event, value, deadlineAfter(milliseconds));
}

- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {
    if (!block) return;
    // QuartzCore passes IOSurface's listener, which has the queue without an accessor.
    dispatch_queue_t queue = [(NSObject *)listener valueForKey:@"dispatchQueue"];
    if (!queue) queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    if (!notifications(_device->_gpu).add(self, value, [=] { dispatch_async(queue, ^{ block(self, self.signaledValue); }); }))
        logRefusal(@"a notification of a shared event: out of memory");
}

- (mach_port_t)eventPort {
    @synchronized(self) {
        if (!_port) _port = adreno::exportEvent(_device->_gpu, _event);
        return _port;
    }
}
- (uint64_t)labelTraceID { return 0; }
- (MTLSharedEventHandle *)newSharedEventHandle { return [[MTLSharedEventHandle alloc] initWithSharedEvent:self]; }
- (BOOL)supportsRollback { return NO; }
- (BOOL)enableBarrier { return NO; }
- (void)setEnableBarrier:(BOOL)enable {}

REFUSED_OBJECT(IOSurfaceSharedEvent)

@end

@implementation AdrenoFence {
    AdrenoDevice *__unsafe_unretained _device;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device {
    if ((self = [super init])) _device = device;
    return self;
}
- (id<MTLDevice>)device { return _device; }

@end
