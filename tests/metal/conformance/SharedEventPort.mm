// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "SharedEventPort.h"
#import "Case.h"
#include <xpc/xpc.h>

// In libxpc's export list, not in its headers.
extern "C" mach_port_t xpc_mach_send_copy_right(xpc_object_t);
extern "C" xpc_object_t xpc_mach_send_create(mach_port_t);

// The coder XPC hands to objects in a message, holding their values instead of sending them.
@interface PortCoder : NSXPCCoder
@property(nonatomic) xpc_object_t port;
@end

@implementation PortCoder
- (void)encodeXPCObject:(xpc_object_t)object forKey:(NSString *)key { self.port = object; }
- (xpc_object_t)decodeXPCObjectOfType:(xpc_type_t)type forKey:(NSString *)key { return self.port; }
- (xpc_object_t)decodeXPCObjectForKey:(NSString *)key { return self.port; }
- (BOOL)allowsKeyedCoding { return YES; }
- (BOOL)requiresSecureCoding { return YES; }
- (BOOL)containsValueForKey:(NSString *)key { return NO; }
// The label, and whatever else there is besides the port, is left behind.
- (void)encodeObject:(id)object forKey:(NSString *)key {}
- (void)encodeInt64:(int64_t)value forKey:(NSString *)key {}
- (void)encodeInteger:(NSInteger)value forKey:(NSString *)key {}
- (id)decodeObjectOfClass:(Class)type forKey:(NSString *)key { return nil; }
- (id)decodeObjectOfClasses:(NSSet<Class> *)types forKey:(NSString *)key { return nil; }
- (id)decodeObjectForKey:(NSString *)key { return nil; }
- (int64_t)decodeInt64ForKey:(NSString *)key { return 0; }
- (NSInteger)decodeIntegerForKey:(NSString *)key { return 0; }
@end

mach_port_t sharedEventPort(MTLSharedEventHandle *handle) {
    PortCoder *coder = [PortCoder new];
    [handle encodeWithCoder:coder];
    require(coder.port, @"the event's handle encodes no port");
    return xpc_mach_send_copy_right(coder.port);
}

MTLSharedEventHandle *sharedEventHandle(mach_port_t port) {
    PortCoder *coder = [PortCoder new];
    coder.port = xpc_mach_send_create(port);
    return [[MTLSharedEventHandle alloc] initWithCoder:coder];
}
