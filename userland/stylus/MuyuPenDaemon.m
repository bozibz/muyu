// SPDX-License-Identifier: BSD-2-Clause-Patent
// Aqua user-session CoreBluetooth stylus daemon skeleton for Xiaomi Pad 7 Pro (muyu) Focus Pen.
// Ported from onepluspad-2pro-macos (erhai 00e7d461, cd65174b, a6c403d9).
//
// Safe default: BLE scanning/pairing stays gated OFF unless the user explicitly enables
// org.muyu.pen EnableBluetooth=true (matching kernel boot-arg muyu-pen=0 safe default).
// Standard Bluetooth SIG GATT services (HID-over-GATT 0x1812, Battery 0x180F/0x2A19,
// Device Info 0x180A/0x2A26) require a local PenIdentity profile. Proprietary
// vendor GATT UUIDs remain configurable via user defaults (VendorServiceUUID /
// VendorCommandUUID) and are 待对照 muyu 实时 FDT/厂商模块核实 — NEVER hardcoded here.
#import <AppKit/AppKit.h>
#import <CoreBluetooth/CoreBluetooth.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <mach/mach_time.h>
#include <unistd.h>
#include <notify.h>

#include "PenProperties.h"
#include "PenForce.h"

// Bluetooth Core 5.4, Vol 3, Part C, Appendix A: scan_fast_period.
static const NSTimeInterval kScanSeconds = 30.72;

static __kindof CBAttribute *findAttribute(NSArray<CBAttribute *> *attributes, const char *uuid)
{
    if (!uuid || !uuid[0]) {
        return nil;
    }
    CBUUID *wanted = [CBUUID UUIDWithString:@(uuid)];
    CBAttribute *match = nil;
    for (CBAttribute *a in attributes) {
        if (![a.UUID isEqual:wanted]) continue;
        if (match) return nil; // ambiguous service or report map
        match = a;
    }
    return match;
}

// Keep cursor on the built-in panel when the pen enters proximity on a multi-display setup.
static void cursorToBuiltinPanel(void)
{
    CGDirectDisplayID ids[8];
    uint32_t n = 0u;
    CGEventRef now = CGEventCreate(NULL);
    if (now) {
        CGGetDisplaysWithPoint(CGEventGetLocation(now), 1u, ids, &n);
        CFRelease(now);
        if (n > 0u && CGDisplayIsBuiltin(ids[0])) {
            return;
        }
    }
    n = 0u;
    if (CGGetActiveDisplayList(8u, ids, &n) != kCGErrorSuccess) {
        return;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        if (!CGDisplayIsBuiltin(ids[i])) {
            continue;
        }
        const CGRect panel = CGDisplayBounds(ids[i]);
        CGWarpMouseCursorPosition(CGPointMake(CGRectGetMidX(panel), CGRectGetMidY(panel)));
        CGAssociateMouseAndMouseCursorPosition(true);
        break;
    }
}

@interface MuyuPenAgent : NSObject <NSApplicationDelegate, CBCentralManagerDelegate, CBPeripheralDelegate>
- (void)forcePropertyChanged:(io_service_t)service;
- (void)forceServiceEnded:(io_service_t)service;
@end

static void forceInterest(void *context, io_service_t service, natural_t message, void *arg)
{
    (void)arg;
    if (message == kIOMessageServiceIsTerminated)
        [(__bridge MuyuPenAgent *)context forceServiceEnded:service];
    else if (message == kIOMessageServicePropertyChange)
        [(__bridge MuyuPenAgent *)context forcePropertyChanged:service];
}

static bool writeForce(void *ctx, const uint8_t *bytes, size_t len)
{
    const io_service_t touch = *(io_service_t *)ctx;
    if (!touch || len != MUYU_PEN_FORCE_MESSAGE_BYTES) return false;
    CFDataRef packet = CFDataCreate(NULL, bytes, (CFIndex)len);
    if (!packet) return false;
    const kern_return_t status = IORegistryEntrySetCFProperty(touch, CFSTR("MuyuPenForce"), packet);
    CFRelease(packet);
    return status == KERN_SUCCESS;
}

// Fail closed on missing properties, booleans masquerading as numbers,
// truncated sessions, or a driver still waiting for the controller ACK.
static int readForcePolicy(io_service_t touch)
{
    if (!touch) return -1;
    CFTypeRef wire = IORegistryEntryCreateCFProperty(touch, CFSTR("MuyuPenWireEnabled"), NULL, 0);
    const int policy = wire && CFGetTypeID(wire) == CFBooleanGetTypeID() ? CFBooleanGetValue(wire) : -1;
    if (wire) CFRelease(wire);
    return policy;
}

static uint64_t readForceSession(io_service_t touch, bool *enabled)
{
    const bool wire = readForcePolicy(touch) == 1;
    if (enabled) *enabled = wire;
    if (!wire) return 0;
    CFTypeRef token = IORegistryEntryCreateCFProperty(touch, CFSTR("MuyuPenInputSession"), NULL, 0);
    int64_t session = 0;
    const bool valid = token && CFGetTypeID(token) == CFNumberGetTypeID() &&
                       !CFNumberIsFloatType(token) && CFNumberGetValue(token, kCFNumberSInt64Type, &session);
    if (token) CFRelease(token);
    return valid && session > 0 ? (uint64_t)session : 0;
}

@implementation MuyuPenAgent {
    MuyuPenSession session;
    MuyuPenVendorProfile vendorProfile;
    CBCentralManager *central;
    CBPeripheral *peer;
    CBCharacteristic *fwChar;
    CBCharacteristic *batteryChar;
    CBCharacteristic *vendorCmdChar;
    NSTimer *scanEnd;
    NSString *stage;
    NSString *failure;
    unsigned acknowledged;
    BOOL bluetoothOptIn;
    NSUserDefaults *prefs;
    NSArray *connectionSettings;
    NSDictionary *verifiedProfile;
    MuyuPenReconnect reconnect;
    int scanChoice;
    int noticeToken;
    BOOL observingNotice;
    CBCharacteristic *pnpChar;
    CBCharacteristic *mapChar;
    NSData *observedPnp;
    NSData *observedMap;
    NSString *observedFirmware;
    BOOL identityVerified;
    BOOL driverConfirmed;
    BOOL vendorReady;
    BOOL driverActive;
    NSUInteger identityGeneration;
    NSUInteger confirmedGeneration;
    NSUInteger syncGeneration;
    NSUInteger syncRetries;

    // All BLE callbacks, IOKit interests and retry timers run on the main queue.
    MuyuPenForce force;
    CBCharacteristic *forceChar;
    NSArray<CBCharacteristic *> *forceReports;
    CBAttribute *forcePending;
    CBAttribute *forceDraining;
    CBPeripheral *forceDrainPeer;
    NSDictionary *forceDrainProfile;
    MuyuPenForceDrain forceDrain;
    uint64_t forceReferenceGeneration;
    uint64_t forceSubscriptionGeneration;
    BOOL forceDrainNotify;
    BOOL asleep;
    NSString *forceStatus;
    BOOL forceRetryPending;
    BOOL forceBlocked;
    unsigned forceRetries;
    unsigned forceWaits;
    unsigned forceRejected;
    io_service_t forceTouch;
    io_object_t forceInterestToken;
    IONotificationPortRef forcePort;
    mach_timebase_info_data_t forceTimebase;
}

- (void)loadVendorProfile
{
    muyu_pen_vendor_profile_init(&vendorProfile);
    NSUserDefaults *defaults = prefs;
    // Xiaomi Focus Pen vendor GATT service/command UUIDs: 待对照 muyu 实时 FDT/厂商模块核实.
    // Configured optionally via org.muyu.pen defaults once verified on live hardware.
    NSString *svcUuid = [defaults stringForKey:@"VendorServiceUUID"];
    NSString *cmdUuid = [defaults stringForKey:@"VendorCommandUUID"];
    if (svcUuid.length > 0 && cmdUuid.length > 0) {
        snprintf(vendorProfile.service_uuid, sizeof(vendorProfile.service_uuid), "%s", svcUuid.UTF8String);
        snprintf(vendorProfile.command_char_uuid, sizeof(vendorProfile.command_char_uuid), "%s", cmdUuid.UTF8String);
    }
    bluetoothOptIn = [defaults boolForKey:@"EnableBluetooth"];
    connectionSettings = @[@(bluetoothOptIn), [defaults dictionaryForKey:@"PenIdentity"] ?: @{},
                           svcUuid ?: @"", cmdUuid ?: @""];
    NSNumber *choice = [defaults objectForKey:@"ScanType"];
    scanChoice = !choice ? -1 : ([choice isEqual:@1] || [choice isEqual:@2]) ? choice.intValue : 0;
}

- (BOOL)wantsLink
{
    return bluetoothOptIn && scanChoice != 0 && (scanChoice == -1 ||
           [self.identity[@"Type"] isEqual:@(scanChoice)]);
}

- (void)forgetReconnect
{
    muyu_pen_reconnect_reset(&reconnect, false);
    verifiedProfile = nil;
    forceDrain.restarts = 0;
    forceDrain.exhausted = false;
}

- (BOOL)mayRetry:(CBPeripheral *)p
{
    return [self wantsLink] && [p.identifier isEqual:self.rememberedPen] &&
           [verifiedProfile isEqual:self.identity];
}

- (void)retryVerifiedPeer:(CBPeripheral *)p
{
    if (forceDrain.exhausted || asleep) return;
    const unsigned delay = muyu_pen_reconnect_schedule(&reconnect, [self mayRetry:p],
                                                       central.state == CBManagerStatePoweredOn);
    if (!delay) return;
    const uint64_t generation = reconnect.generation;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay * NSEC_PER_MSEC),
                   dispatch_get_main_queue(), ^{
        if (muyu_pen_reconnect_take(&self->reconnect, generation, [self mayRetry:p],
                                    self->central.state == CBManagerStatePoweredOn) && !self->peer) {
            [self connectPeripheral:p];
        }
    });
}

- (void)preferencesChanged
{
    NSArray *oldSettings = connectionSettings;
    const int oldChoice = scanChoice;
    [self loadVendorProfile];
    const BOOL sameProfile = [oldSettings isEqual:connectionSettings];
    if (sameProfile && scanChoice == oldChoice) return;
    [self forgetReconnect];
    if (sameProfile && identityVerified && [self wantsLink]) {
        // "on" and "on <active model>" are the same request. Read back
        // matching properties without interrupting an active stroke.
        verifiedProfile = [self.identity copy];
        muyu_pen_reconnect_reset(&reconnect, true);
        [self syncTouchDriver];
        return;
    }
    [scanEnd invalidate];
    [central stopScan];
    [self clearIdentity];
    if (peer) [central cancelPeripheralConnection:peer];
    peer = nil;
    [self syncTouchDriver];
    if ([self wantsLink]) {
        [self useBluetooth];
        [self seekPen];
    } else {
        [self recordStage:@"disabled by preference" error:nil];
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)note
{
    (void)note;
    muyu_pen_session_init(&session);
    (void)mach_timebase_info(&forceTimebase);
    prefs = [[NSUserDefaults alloc] initWithSuiteName:@"org.muyu.pen"];
    [self loadVendorProfile];
    observingNotice = notify_register_dispatch(MUYU_PEN_PREFS_NOTICE, &noticeToken, dispatch_get_main_queue(),
        ^(int token) {
            if (!self->observingNotice || token != self->noticeToken) return;
            const NSUInteger previous = self->syncGeneration;
            [self->prefs synchronize];
            [self preferencesChanged];
            if (previous == self->syncGeneration && self->identityVerified) [self syncTouchDriver];
        }) == NOTIFY_STATUS_OK;
    [NSNotificationCenter.defaultCenter addObserverForName:NSUserDefaultsDidChangeNotification
                                                    object:prefs queue:NSOperationQueue.mainQueue
                                                 usingBlock:^(NSNotification *change) {
        (void)change;
        [self preferencesChanged];
    }];
    stage = [self wantsLink] ? @"no pen yet" : @"disabled by preference";

    [NSWorkspace.sharedWorkspace.notificationCenter
        addObserverForName:NSWorkspaceWillSleepNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *n) {
                    (void)n;
                    self->asleep = YES;
                    [self->scanEnd invalidate];
                    if (self->central.isScanning) [self->central stopScan];
                    if (self->bluetoothOptIn || self->driverActive) {
                        // Revoke the panel request as well as BLE. Neither
                        // service callbacks nor old retries may reactivate it.
                        [self clearIdentity];
                        [self syncTouchDriver];
                        [self recordStage:@"sleeping, input disabled" error:nil];
                    }
                }];

    [NSWorkspace.sharedWorkspace.notificationCenter
        addObserverForName:NSWorkspaceDidWakeNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *n) {
                    (void)n;
                    self->asleep = NO;
                    if ([self wantsLink] && muyu_pen_link_allowed(&self->forceDrain, self->asleep)) {
                        [self clearIdentity];
                        [self syncTouchDriver];
                        if (self->peer.state == CBPeripheralStateConnected) {
                            self->peer.delegate = self;
                            [self->peer discoverServices:nil];
                        } else if (!self->peer && !self->reconnect.pending)
                            [self seekPen];
                    }
                }];

    [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskTabletProximity
                                           handler:^(NSEvent *event) {
                                               if (self->identityVerified && self->driverActive && event.enteringProximity) {
                                                   cursorToBuiltinPanel();
                                               }
                                           }];

    session.scan_type = MUYU_PEN_SCAN_OFF;
    if ([self wantsLink]) [self useBluetooth];
    if (bluetoothOptIn) [self syncTouchDriver];
    [self recordStage:nil error:nil];
}

- (void)applicationWillTerminate:(NSNotification *)note
{
    (void)note;
    if (observingNotice) {
        observingNotice = NO;
        notify_cancel(noticeToken);
    }
    [self forgetReconnect];
    if (!bluetoothOptIn) return;
    [self clearIdentity];
    [self syncTouchDriver];
    [scanEnd invalidate];
    [central stopScan];
    if (peer) [central cancelPeripheralConnection:peer];
}

- (BOOL)applicationShouldHandleReopen:(NSApplication *)app hasVisibleWindows:(BOOL)visible
{
    (void)app;
    (void)visible;
    [prefs synchronize];
    [self preferencesChanged];
    if ([self wantsLink] && !peer && !reconnect.pending && !central.isScanning) [self seekPen];
    return NO;
}

// Read-only, user-provided evidence from this paired device. Never promote
// a discovered name, generic HID service or a remembered firmware revision.
- (NSDictionary *)identity
{
    return [prefs dictionaryForKey:@"PenIdentity"];
}

- (NSUUID *)rememberedPen
{
    NSString *text = self.identity[@"Identifier"];
    return [text isKindOfClass:NSString.class] ? [[NSUUID alloc] initWithUUIDString:text] : nil;
}

- (void)clearIdentity
{
    ++syncGeneration;
    ++identityGeneration;
    [self stopForce:@"identity not verified"];
    forceRetries = forceWaits = 0;
    forceBlocked = NO;
    identityVerified = driverConfirmed = vendorReady = driverActive = NO;
    observedPnp = observedMap = nil;
    observedFirmware = nil;
    pnpChar = mapChar = fwChar = batteryChar = vendorCmdChar = nil;
    muyu_pen_session_on_disconnect(&session);
    session.scan_type = MUYU_PEN_SCAN_OFF;
    session.firmware[0] = 0;
    acknowledged = 0;
}

- (void)recordStage:(NSString *)now error:(NSError *)error
{
    if (now) {
        stage = now;
    }
    if (error) {
        failure = error.localizedDescription;
    }
    [prefs setObject:@{
        @"Process": @(getpid()),
        @"Radio": @(central ? central.state : CBManagerStateUnknown),
        @"Stage": stage ?: @"",
        @"Name": peer.name ?: @"",
        @"Firmware": @(session.firmware),
        @"Battery": @(session.battery_pct),
        @"Acknowledged": @(acknowledged),
        @"IdentityVerified": @(identityVerified),
        @"DriverPropertiesConfirmed": @(driverConfirmed),
        @"DriverRetries": @(syncRetries),
        @"ForceStatus": forceStatus ?: @"unavailable",
        @"ForceReady": @(force.phase == MUYU_FORCE_READY),
        @"ForceRetries": @(forceRetries),
        @"ForceDrainRestarts": @(forceDrain.restarts),
        @"ForceRejected": @(forceRejected),
        @"ForceWatching": @(forceInterestToken != IO_OBJECT_NULL),
        @"ReconnectAttempts": @(reconnect.attempts),
        @"ObservingPreferences": @(observingNotice),
        @"Error": failure ?: @"",
    } forKey:@"State"];
}

// CoreBluetooth gives callbacks object identity but no request IDs. Keep
// exactly one outstanding descriptor operation, fence reused objects until
// the reply (or confirmed unsubscribe), then discover afresh. Never retain
// a sample across the fence or queue it for a new driver session.
- (void)forgetForceDrainAfterDisconnect:(BOOL)disconnected
{
    if (!muyu_pen_drain_clear(&forceDrain, disconnected)) return;
    forceDraining = nil;
    forceDrainPeer = nil;
    forceDrainProfile = nil;
    forceDrainNotify = NO;
}

- (void)failForceDrain:(uint64_t)generation
{
    const BOOL same = peer && peer == forceDrainPeer && [forceDrainProfile isEqual:self.identity] &&
                      reconnect.eligible && [self mayRetry:peer] &&
                      central.state == CBManagerStatePoweredOn && peer.state == CBPeripheralStateConnected;
    if (!muyu_pen_drain_timeout(&forceDrain, generation, same)) return;
    // Keep the fence and peer until didDisconnect. A late success or
    // another timer for the same peripheral cannot reopen this link.
    [self clearIdentity];
    [self syncTouchDriver];
    [central cancelPeripheralConnection:peer];
    [self recordStage:forceDrain.exhausted ? @"HID retirement retries exhausted" :
                                             @"HID retirement failed, disconnecting verified pen" error:nil];
}

- (void)retireForce:(NSString *)reason
{
    const bool cancel = muyu_pen_force_clear(&force);
    forceStatus = reason;
    forceRetryPending = NO;
    CBService *service = mapChar.service;
    if (!forceDrain.waiting && service && peer && peer.state == CBPeripheralStateConnected &&
        [peer.services indexOfObjectIdenticalTo:service] != NSNotFound &&
        (forcePending || (cancel && forceChar))) {
        forceDrainProfile = [verifiedProfile copy];
        forceDrainPeer = peer;
        forceDrainNotify = cancel;
        forceDraining = cancel ? forceChar : forcePending;
        const uint64_t generation = muyu_pen_drain_arm(&forceDrain);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            [self failForceDrain:generation];
        });
        if (cancel) [peer setNotifyValue:NO forCharacteristic:forceChar];
    }
    forceChar = nil;
    forceReferenceGeneration = forceSubscriptionGeneration = 0;
    forcePending = nil;
    forceReports = nil;
}

- (void)stopForce:(NSString *)reason
{
    [self retireForce:reason];
    if (forceInterestToken) IOObjectRelease(forceInterestToken);
    forceInterestToken = IO_OBJECT_NULL;
    if (forcePort) IONotificationPortDestroy(forcePort);
    forcePort = NULL;
    if (forceTouch) IOObjectRelease(forceTouch);
    forceTouch = IO_OBJECT_NULL;
}

- (BOOL)forceIdentityCurrent
{
    return identityVerified && muyu_pen_link_allowed(&forceDrain, asleep) && peer && [self mayRetry:peer] &&
           peer.state == CBPeripheralStateConnected && central.state == CBManagerStatePoweredOn &&
           muyu_pen_is_in_use(&session, session.scan_type) &&
           mapChar.service.peripheral == peer && pnpChar.service.peripheral == peer;
}

- (BOOL)forceEligible
{
    return driverActive && driverConfirmed && confirmedGeneration == identityGeneration &&
           [self forceIdentityCurrent];
}

- (void)forceServiceEnded:(io_service_t)service
{
    if (!forceTouch || service != forceTouch) return;
    // The retiring service may still return its old registry values. Never
    // use that token while waiting for a replacement touch service.
    driverActive = driverConfirmed = NO;
    [self retireForce:@"touch service terminated"];
    const NSUInteger generation = ++syncGeneration;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (generation != self->syncGeneration || self->forceTouch != service) return;
        [self stopForce:@"awaiting touch service"];
        if ([self forceIdentityCurrent]) [self syncTouchDriver];
    });
}

- (void)forcePropertyChanged:(io_service_t)service
{
    if (!forceTouch || service != forceTouch || ![self forceEligible]) return;
    const uint64_t live = readForceSession(service, NULL);
    if (live == force.session || forceBlocked) return;
    [self retireForce:@"driver session changed"];
    [self syncTouchDriver];
}

- (void)scheduleForceCheck:(unsigned)delay
{
    if (!delay) return;
    const uint64_t serial = force.generation;
    forceRetryPending = YES;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay * NSEC_PER_MSEC),
                   dispatch_get_main_queue(), ^{
        if (!self->forceRetryPending || self->force.generation != serial) return;
        self->forceRetryPending = NO;
        [self syncTouchDriver];
    });
}

- (void)forceFailed:(NSString *)reason retry:(BOOL)retry
{
    [self retireForce:reason];
    const unsigned delay = retry ? muyu_pen_force_delay_ms(&forceRetries) : 0;
    if (delay && [self forceEligible]) [self scheduleForceCheck:delay];
    else forceBlocked = YES;
    [self recordStage:nil error:nil];
}

- (BOOL)drainForce:(CBAttribute *)attribute peer:(CBPeripheral *)p notify:(BOOL)notify error:(NSError *)error
{
    if (!attribute || attribute != forceDraining || forceDrainPeer != p || notify != forceDrainNotify)
        return NO;
    if (forceDrain.cancelling || p != peer) return YES;
    if (error) {
        [self failForceDrain:forceDrain.generation];
        return YES;
    }
    [self forgetForceDrainAfterDisconnect:NO];
    if ([self forceEligible] && !forceRetryPending && !forceBlocked) [self syncTouchDriver];
    return YES;
}

- (void)discoverNextForceReference
{
    forceReferenceGeneration = force.generation;
    forcePending = forceReports[force.resolved];
    [peer discoverDescriptorsForCharacteristic:(CBCharacteristic *)forcePending];
}

- (void)configureForce:(io_service_t)touch
{
    if (!touch || ![self forceEligible]) {
        [self stopForce:identityVerified ? @"driver not active" : @"identity not verified"];
        return;
    }
    if (forceTouch != touch) {
        [self stopForce:@"driver changed"];
        if (IOObjectRetain(touch) != KERN_SUCCESS) {
            [self forceFailed:@"driver unavailable" retry:YES];
            return;
        }
        forceTouch = touch;
        forcePort = IONotificationPortCreate(kIOMainPortDefault);
        if (forcePort) {
            IONotificationPortSetDispatchQueue(forcePort, dispatch_get_main_queue());
            if (IOServiceAddInterestNotification(forcePort, forceTouch, kIOGeneralInterest, forceInterest,
                                                (__bridge void *)self, &forceInterestToken) != KERN_SUCCESS)
                forceInterestToken = IO_OBJECT_NULL;
        }
    }
    bool wire = false;
    const uint64_t token = readForceSession(forceTouch, &wire);
    if (!wire) {
        [self stopForce:@"wire input disabled or unavailable"];
        return;
    }
    if (forceBlocked || forceRetryPending) return;
    if (force.session == token && token) return;
    if (force.session) [self retireForce:@"driver session changed"];
    if (!token) {
        // The hardware ACK may arrive after the property readback. Wait
        // briefly even when interest registration is not supported. The
        // observer stays armed after this bounded fallback expires.
        forceStatus = @"awaiting driver session";
        [self scheduleForceCheck:muyu_pen_force_delay_ms(&forceWaits)];
        return;
    }
    forceWaits = 0;
    if (forceDrain.waiting) {
        forceStatus = @"waiting for previous GATT operation to retire";
        return;
    }
    if (!muyu_pen_force_profile(session.scan_type, observedPnp.bytes, observedPnp.length,
                                observedMap.bytes, observedMap.length)) {
        [self forceFailed:@"unsupported PnP or HID report layout" retry:NO];
        return;
    }
    CBService *hid = findAttribute(peer.services, MUYU_PEN_GATT_HID_SERVICE);
    CBService *info = findAttribute(peer.services, MUYU_PEN_GATT_DEVICE_INFO);
    if (!hid || hid != mapChar.service || !info || info != pnpChar.service ||
        pnpChar != findAttribute(info.characteristics, MUYU_PEN_GATT_PNP_ID) ||
        mapChar != findAttribute(hid.characteristics, MUYU_PEN_GATT_REPORT_MAP)) {
        [self forceFailed:@"verified HID service unavailable" retry:NO];
        return;
    }
    NSMutableArray<CBCharacteristic *> *reports = [NSMutableArray array];
    CBUUID *report = [CBUUID UUIDWithString:@MUYU_PEN_GATT_REPORT];
    for (CBCharacteristic *c in hid.characteristics) {
        if (![c.UUID isEqual:report]) continue;
        if (c.service != hid || reports.count >= MUYU_PEN_FORCE_MAX_REFS) {
            [self forceFailed:@"ambiguous HID reports" retry:NO];
            return;
        }
        [reports addObject:c];
    }
    if (!muyu_pen_force_begin(&force, driverActive, wire, token, session.scan_type, reports.count)) {
        [self forceFailed:@"no usable HID reports" retry:NO];
        return;
    }
    forceReports = [reports copy];
    forceStatus = @"checking HID report references";
    [self discoverNextForceReference];
    const uint64_t serial = force.generation;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (self->force.generation == serial && self->force.phase != MUYU_FORCE_READY)
            [self forceFailed:@"HID subscription timed out" retry:YES];
    });
}

- (void)peripheral:(CBPeripheral *)p didDiscoverDescriptorsForCharacteristic:(CBCharacteristic *)c
             error:(NSError *)error
{
    if ([self drainForce:c peer:p notify:NO error:error]) return;
    if (p != peer || force.phase != MUYU_FORCE_RESOLVING || c != forcePending) return;
    forcePending = nil;
    CBDescriptor *d = findAttribute(c.descriptors, MUYU_PEN_GATT_REPORT_REF);
    if (error || !d || d.characteristic != c || c.service != mapChar.service || ![self forceEligible]) {
        [self forceFailed:@"missing or ambiguous HID Report Reference" retry:NO];
        return;
    }
    forcePending = d;
    [p readValueForDescriptor:d];
}

- (void)peripheral:(CBPeripheral *)p didUpdateValueForDescriptor:(CBDescriptor *)d error:(NSError *)error
{
    if ([self drainForce:d peer:p notify:NO error:error]) return;
    if (p != peer || force.phase != MUYU_FORCE_RESOLVING || d != forcePending) return;
    forcePending = nil;
    CBCharacteristic *c = forceReports[force.resolved];
    NSData *ref = d.value;
    if (error || ![self forceEligible] || d.characteristic != c || c.service != mapChar.service ||
        ![ref isKindOfClass:NSData.class] ||
        !muyu_pen_force_reference(&force, forceReferenceGeneration, force.resolved, ref.bytes, ref.length,
                                  (c.properties & CBCharacteristicPropertyNotify) != 0)) {
        [self forceFailed:@"invalid or duplicate HID Report Reference" retry:NO];
        return;
    }
    if (force.phase == MUYU_FORCE_RESOLVING) {
        [self discoverNextForceReference];
        return;
    }
    CBCharacteristic *target = forceReports[force.target];
    if (target.isNotifying || target.service != mapChar.service) {
        [self forceFailed:@"unowned HID subscription" retry:NO];
        return;
    }
    if (readForceSession(forceTouch, NULL) != force.session) {
        [self forceFailed:@"driver session changed during discovery" retry:YES];
        return;
    }
    forceSubscriptionGeneration = force.generation;
    forceChar = target;
    forceStatus = @"awaiting HID notification confirmation";
    [peer setNotifyValue:YES forCharacteristic:forceChar];
    [self recordStage:nil error:nil];
}

- (void)receiveForce:(CBCharacteristic *)c timestamp:(uint64_t)ticks error:(NSError *)error
{
    if (force.phase != MUYU_FORCE_READY || c != forceChar) return;
    if (error || ![self forceEligible] || !c.isNotifying || c.service != mapChar.service) {
        [self forceFailed:@"HID notification no longer verified" retry:YES];
        return;
    }
    const uint64_t ns = muyu_pen_force_ns(ticks, forceTimebase.numer, forceTimebase.denom);
    NSData *value = c.value;
    const uint64_t live = readForceSession(forceTouch, NULL);
    const MuyuPenForceResult result = muyu_pen_force_send(
        &force, forceSubscriptionGeneration, session.scan_type, live, ns, value.bytes, value.length,
        writeForce, &forceTouch);
    switch (result) {
    case MUYU_FORCE_SENT:
        if (forceRetries || forceDrain.restarts) {
            forceDrain.restarts = 0;
            forceRetries = 0;
            [self recordStage:nil error:nil];
        }
        break;
    case MUYU_FORCE_BAD_INPUT:
        // Report malformed inputs without logging the pressure or the HID payload.
        if (forceRejected < UINT32_MAX) {
            ++forceRejected;
            // Store snapshots at powers of two to bound preference updates.
            if (!(forceRejected & (forceRejected - 1u))) [self recordStage:nil error:nil];
        }
        break;
    case MUYU_FORCE_STALE:
        [self forceFailed:@"stale driver session, sample dropped" retry:YES];
        break;
    case MUYU_FORCE_WRITE_FAILED:
        [self forceFailed:@"pressure property rejected, sample dropped" retry:YES];
        break;
    case MUYU_FORCE_IGNORED:
        break;
    }
}

- (void)syncAttempt:(NSUInteger)generation retry:(NSUInteger)retry
{
    if (generation != syncGeneration) return;
    syncRetries = retry;
    const bool verified = identityVerified && muyu_pen_link_allowed(&forceDrain, asleep);
    int type = muyu_pen_verified_scan(&session, verified, bluetoothOptIn, scanChoice);
    bool active = muyu_pen_is_in_use(&session, type);
    io_service_t touch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MuyuTouchHID"));
    const int policy = active ? readForcePolicy(touch) : 0;
    const bool allowed = muyu_pen_force_guard(policy, [self forceIdentityCurrent], &type, &active,
                                               observedPnp.bytes, observedPnp.length,
                                               observedMap.bytes, observedMap.length);
    if (!allowed) [self stopForce:policy < 0 ? @"wire policy unavailable" : @"wire profile rejected"];
    const bool sameSession = driverConfirmed && confirmedGeneration == identityGeneration;
    driverConfirmed = touch && muyu_pen_sync_request(&touch, muyu_pen_read_matches, muyu_pen_set_checked,
                                                    sameSession, type, active);
    if (driverConfirmed) confirmedGeneration = identityGeneration;
    driverActive = driverConfirmed && active;
    if (allowed) [self configureForce:touch];
    else if (!driverConfirmed) forceStatus = @"wire profile blocked, deactivation unconfirmed";
    if (touch) IOObjectRelease(touch);
    if (!driverConfirmed && retry < 3) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(250u << retry) * NSEC_PER_MSEC),
                       dispatch_get_main_queue(), ^{
            [self syncAttempt:generation retry:retry + 1];
        });
    }
    [self recordStage:nil error:nil];
}

- (void)syncTouchDriver
{
    [self syncAttempt:++syncGeneration retry:0];
}

- (void)executeBatch:(MuyuPenTxBatch)batch
{
    [self syncTouchDriver];
    for (unsigned i = 0u; i < batch.count; ++i) {
        const MuyuPenTxOp *op = &batch.ops[i];
        if (op->kind == MUYU_PEN_TX_READ_FIRMWARE && fwChar) {
            [peer readValueForCharacteristic:fwChar];
        } else if (op->kind == MUYU_PEN_TX_READ_BATTERY && batteryChar) {
            [peer readValueForCharacteristic:batteryChar];
        } else if (op->kind == MUYU_PEN_TX_WRITE_VENDOR && vendorCmdChar && op->frame.size > 0u) {
            NSData *payload = [NSData dataWithBytes:op->frame.bytes length:op->frame.size];
            [peer writeValue:payload forCharacteristic:vendorCmdChar type:CBCharacteristicWriteWithResponse];
        }
    }
}

- (void)useBluetooth
{
    if (!central) {
        central = [[CBCentralManager alloc] initWithDelegate:self queue:nil];
    }
}

- (void)seekPen
{
    if (!muyu_pen_link_allowed(&forceDrain, asleep) || forceDrain.waiting ||
        ![self wantsLink] || peer || reconnect.pending || !central || central.state != CBManagerStatePoweredOn) {
        return;
    }
    NSUUID *wanted = self.rememberedPen;
    if (!wanted) {
        [self recordStage:@"missing verified PenIdentity profile" error:nil];
        return;
    }
    NSArray<CBPeripheral *> *peers = [central retrievePeripheralsWithIdentifiers:@[wanted]];
    if (peers.count == 1 && [peers[0].identifier isEqual:wanted]) {
        [self connectPeripheral:peers[0]];
    } else {
        [self startScan];
    }
}

- (void)startScan
{
    if (![self wantsLink] || !self.rememberedPen || !central || central.state != CBManagerStatePoweredOn || session.docked) {
        return;
    }
    [central scanForPeripheralsWithServices:nil options:nil];
    [scanEnd invalidate];
    scanEnd = [NSTimer scheduledTimerWithTimeInterval:kScanSeconds
                                              repeats:NO
                                                block:^(NSTimer *t) {
                                                    (void)t;
                                                    [self->central stopScan];
                                                }];
    if (!peer) {
        [self recordStage:@"looking for a pen" error:nil];
    }
}

- (void)connectPeripheral:(CBPeripheral *)p
{
    if (!muyu_pen_link_allowed(&forceDrain, asleep) || forceDrain.waiting ||
        ![self wantsLink] || ![p.identifier isEqual:self.rememberedPen]) return;
    if (peer && peer != p) {
        [central cancelPeripheralConnection:peer];
    }
    [self clearIdentity];
    [self syncTouchDriver];
    peer = p;
    [central connectPeripheral:p options:nil];
    [self recordStage:@"waiting for pen to connect" error:nil];
}

- (void)centralManagerDidUpdateState:(CBCentralManager *)manager
{
    if (manager.state != CBManagerStatePoweredOn) {
        [self forgetReconnect];
        [scanEnd invalidate];
        [self forgetForceDrainAfterDisconnect:YES];
        peer.delegate = nil;
        peer = nil;
        [self clearIdentity];
        [self syncTouchDriver];
    }
    [self recordStage:(manager.state == CBManagerStatePoweredOn ? @"no pen yet" : @"Bluetooth unavailable")
                error:nil];
    if (bluetoothOptIn && manager.state == CBManagerStatePoweredOn) {
        [self seekPen];
    }
}

- (void)centralManager:(CBCentralManager *)manager
 didDiscoverPeripheral:(CBPeripheral *)p
     advertisementData:(NSDictionary<NSString *, id> *)data
                  RSSI:(NSNumber *)rssi
{
    (void)manager;
    (void)rssi;
    (void)data;
    if ([self wantsLink] && !peer && !reconnect.pending && central.isScanning &&
        [p.identifier isEqual:self.rememberedPen]) {
        [central stopScan];
        [self connectPeripheral:p];
    }
}

- (void)centralManager:(CBCentralManager *)manager didConnectPeripheral:(CBPeripheral *)p
{
    if (p != peer || ![self wantsLink] || ![p.identifier isEqual:self.rememberedPen]) {
        if (p == peer) [self rejectIdentity:nil];
        return;
    }
    [manager stopScan];
    if (!muyu_pen_link_allowed(&forceDrain, asleep)) return;
    [self clearIdentity];
    [self syncTouchDriver];
    p.delegate = self;
    [p discoverServices:nil];
    [self recordStage:@"connected, discovering GATT services" error:nil];
}

- (void)centralManager:(CBCentralManager *)manager
didFailToConnectPeripheral:(CBPeripheral *)p
                 error:(NSError *)error
{
    (void)manager;
    if (p == peer) {
        [self clearIdentity];
        peer = nil;
        [self syncTouchDriver];
        [self retryVerifiedPeer:p];
        [self recordStage:@"connection failed" error:error];
    }
}

- (void)centralManager:(CBCentralManager *)manager
didDisconnectPeripheral:(CBPeripheral *)p
                 error:(NSError *)error
{
    (void)manager;
    const BOOL retired = p == forceDrainPeer;
    if (retired) [self forgetForceDrainAfterDisconnect:YES];
    if (p != peer) {
        if (retired && !peer && [self wantsLink]) [self seekPen];
        return;
    }
    [self clearIdentity];
    peer = nil;
    [self syncTouchDriver];
    [self retryVerifiedPeer:p];
    [self recordStage:forceDrain.exhausted ? @"HID retirement retries exhausted" : @"disconnected" error:error];
}

- (void)rejectIdentity:(NSError *)error
{
    [self forgetReconnect];
    [self clearIdentity];
    [self syncTouchDriver];
    [self recordStage:@"pen identity unconfirmed, check HID and Device Info access" error:error];
    if (peer) [central cancelPeripheralConnection:peer];
    peer = nil;
}

- (void)verifyIdentity
{
    if (!muyu_pen_link_allowed(&forceDrain, asleep) || !observedPnp || !observedMap || !peer) return;
    NSDictionary *profile = self.identity;
    NSData *pnp = profile[@"PnP"];
    NSData *map = profile[@"ReportMap"];
    NSNumber *model = profile[@"Type"];
    if (![pnp isKindOfClass:NSData.class] || ![map isKindOfClass:NSData.class] ||
        ![model isKindOfClass:NSNumber.class] || CFGetTypeID((__bridge CFTypeRef)model) == CFBooleanGetTypeID() ||
        (![model isEqual:@1] && ![model isEqual:@2]) ||
        !muyu_pen_identity_matches([peer.identifier isEqual:self.rememberedPen], model.intValue,
                                   muyu_pen_infer_scan_type(observedFirmware.UTF8String),
                                   pnp.bytes, pnp.length, map.bytes, map.length,
                                   observedPnp.bytes, observedPnp.length, observedMap.bytes, observedMap.length)) {
        [self rejectIdentity:nil];
        return;
    }
    if (identityVerified) {
        if (session.scan_type != model.intValue) [self rejectIdentity:nil];
        else [self syncTouchDriver];
        return;
    }
    identityVerified = YES;
    verifiedProfile = [profile copy];
    muyu_pen_reconnect_reset(&reconnect, true);
    (void)muyu_pen_session_on_connect(&session, model.intValue, false, false);
    MuyuPenTxBatch batch = muyu_pen_session_on_configure(
        &session, observedFirmware.UTF8String, vendorReady ? &vendorProfile : NULL);
    [prefs setInteger:session.scan_type forKey:@"PenType"];
    failure = nil;
    [self recordStage:@"verified GATT identity" error:nil];
    [self executeBatch:batch];
}

- (void)peripheral:(CBPeripheral *)p didModifyServices:(NSArray<CBService *> *)invalidatedServices
{
    if (!muyu_pen_link_allowed(&forceDrain, asleep) || p != peer ||
        !bluetoothOptIn || !invalidatedServices.count) return;
    [self clearIdentity];
    [self syncTouchDriver];
    [self recordStage:@"GATT services changed, verifying identity" error:nil];
    if (p.state == CBPeripheralStateConnected) [p discoverServices:nil];
}

- (void)peripheral:(CBPeripheral *)p didDiscoverServices:(NSError *)error
{
    if (!muyu_pen_link_allowed(&forceDrain, asleep) || !bluetoothOptIn || p != peer) return;
    CBService *hid = findAttribute(p.services, MUYU_PEN_GATT_HID_SERVICE);
    CBService *info = findAttribute(p.services, MUYU_PEN_GATT_DEVICE_INFO);
    if (error || !hid || !info) {
        [self rejectIdentity:error];
        return;
    }
    [p discoverCharacteristics:nil forService:hid];
    [p discoverCharacteristics:nil forService:info];
    CBService *batt = findAttribute(p.services, MUYU_PEN_GATT_BATTERY_SERVICE);
    if (batt) [p discoverCharacteristics:nil forService:batt];
    if (muyu_pen_vendor_configured(&vendorProfile)) {
        CBService *vendor = findAttribute(p.services, vendorProfile.service_uuid);
        if (vendor && vendor != hid && vendor != info && vendor != batt)
            [p discoverCharacteristics:nil forService:vendor];
    }
}

- (void)peripheral:(CBPeripheral *)p didDiscoverCharacteristicsForService:(CBService *)service error:(NSError *)error
{
    if (!muyu_pen_link_allowed(&forceDrain, asleep) || !bluetoothOptIn || p != peer || service.peripheral != p ||
        [p.services indexOfObjectIdenticalTo:service] == NSNotFound) return;
    if ([service.UUID isEqual:[CBUUID UUIDWithString:@MUYU_PEN_GATT_HID_SERVICE]]) {
        CBCharacteristic *map = findAttribute(service.characteristics, MUYU_PEN_GATT_REPORT_MAP);
        if (error || !map || (mapChar && mapChar != map)) { [self rejectIdentity:error]; return; }
        mapChar = map;
        [p readValueForCharacteristic:mapChar];
        return;
    }
    if ([service.UUID isEqual:[CBUUID UUIDWithString:@MUYU_PEN_GATT_DEVICE_INFO]]) {
        CBCharacteristic *pnp = findAttribute(service.characteristics, MUYU_PEN_GATT_PNP_ID);
        if (error || !pnp || (pnpChar && pnpChar != pnp)) { [self rejectIdentity:error]; return; }
        pnpChar = pnp;
        [p readValueForCharacteristic:pnpChar];
        fwChar = findAttribute(service.characteristics, MUYU_PEN_GATT_FW_REVISION);
        if (fwChar) {
            [p readValueForCharacteristic:fwChar];
        }
        return;
    }
    if ([service.UUID isEqual:[CBUUID UUIDWithString:@MUYU_PEN_GATT_BATTERY_SERVICE]]) {
        batteryChar = findAttribute(service.characteristics, MUYU_PEN_GATT_BATTERY_LEVEL);
        if (batteryChar) {
            [p readValueForCharacteristic:batteryChar];
            if (batteryChar.properties & CBCharacteristicPropertyNotify) {
                [p setNotifyValue:YES forCharacteristic:batteryChar];
            }
        }
        return;
    }
    if (muyu_pen_vendor_configured(&vendorProfile) &&
        [service.UUID isEqual:[CBUUID UUIDWithString:@(vendorProfile.service_uuid)]]) {
        vendorCmdChar = findAttribute(service.characteristics, vendorProfile.command_char_uuid);
        if ([vendorCmdChar.UUID isEqual:[CBUUID UUIDWithString:@MUYU_PEN_GATT_REPORT]]) vendorCmdChar = nil;
        [self recordStage:(vendorCmdChar ? @"subscribing to pen notifications" : @"vendor command characteristic missing")
                    error:error];
        if (vendorCmdChar) {
            [p setNotifyValue:YES forCharacteristic:vendorCmdChar];
        }
    }
}

- (void)peripheral:(CBPeripheral *)p
didUpdateNotificationStateForCharacteristic:(CBCharacteristic *)c
             error:(NSError *)error
{
    if (p == forceDrainPeer && c == forceDraining && forceDrainNotify) {
        // A pending enable may complete first. Only an actual off
        // confirmation retires the subscription without disconnecting.
        if (error || !c.isNotifying) [self drainForce:c peer:p notify:YES error:error];
        return;
    }
    if (!muyu_pen_link_allowed(&forceDrain, asleep) || !bluetoothOptIn || p != peer) return;
    if (c == forceChar) {
        if (error || !c.isNotifying || ![self forceEligible] || c.service != mapChar.service) {
            if (!c.isNotifying) forceChar = nil;
            [self forceFailed:@"HID notification unavailable" retry:YES];
        } else if (force.phase == MUYU_FORCE_SUBSCRIBING) {
            if (!muyu_pen_force_confirm(&force, forceSubscriptionGeneration, readForceSession(forceTouch, NULL), true)) {
                [self forceFailed:@"driver session changed during subscription" retry:YES];
                return;
            }
            forceStatus = @"verified pressure subscription";
            [self recordStage:nil error:nil];
        }
        return;
    }
    if (c != vendorCmdChar) return;
    const BOOL wasReady = vendorReady;
    vendorReady = !error && c.isNotifying;
    if (identityVerified && vendorReady && !wasReady)
        [self executeBatch:muyu_pen_session_activate(&session, &vendorProfile)];
    else if (identityVerified && vendorReady) [self syncTouchDriver];
    else if (error) [self recordStage:@"vendor notifications unavailable" error:error];
}

- (void)peripheral:(CBPeripheral *)p didUpdateValueForCharacteristic:(CBCharacteristic *)c error:(NSError *)error
{
    if (!muyu_pen_link_allowed(&forceDrain, asleep) || !bluetoothOptIn || p != peer) return;
    if (c == forceChar) {
        [self receiveForce:c timestamp:mach_absolute_time() error:error];
        return;
    }
    if ([c.UUID isEqual:[CBUUID UUIDWithString:@MUYU_PEN_GATT_REPORT]]) return;
    if (c == mapChar || c == pnpChar) {
        if (error || !c.value.length) { [self rejectIdentity:error]; return; }
        if (c == mapChar) observedMap = [c.value copy];
        else observedPnp = [c.value copy];
        [self verifyIdentity];
        return;
    }
    if (error) { [self recordStage:nil error:error]; return; }
    if (c == fwChar) {
        observedFirmware = [[NSString alloc] initWithData:c.value encoding:NSUTF8StringEncoding];
        [self verifyIdentity];
        if (identityVerified && observedFirmware.length)
            (void)muyu_pen_session_on_notify(&session, MUYU_PEN_NOTIFY_FIRMWARE, c.value.bytes, c.value.length, NULL);
    } else if (c == batteryChar) {
        (void)muyu_pen_session_on_notify(&session, MUYU_PEN_NOTIFY_BATTERY, c.value.bytes, c.value.length, &vendorProfile);
    } else if (c == vendorCmdChar && identityVerified && vendorReady) {
        // Anti-status-echo invariant (erhai a6c403d9): status notifications return an empty TX batch.
        const bool wasResting = session.rests;
        MuyuPenTxBatch batch = muyu_pen_session_on_notify(
            &session, MUYU_PEN_NOTIFY_STATUS, c.value.bytes, c.value.length, &vendorProfile);
        (void)batch;
        if (wasResting != session.rests) [self syncTouchDriver];
    }
    [self recordStage:nil error:error];
}

- (void)peripheral:(CBPeripheral *)p didWriteValueForCharacteristic:(CBCharacteristic *)c error:(NSError *)error
{
    if (!identityVerified || !vendorReady || p != peer || c != vendorCmdChar) return;
    if (!error) {
        ++acknowledged;
    }
    [self recordStage:nil error:error];
}

@end

int main(void)
{
    @autoreleasepool {
        static MuyuPenAgent *agent;
        agent = [MuyuPenAgent new];
        NSApplication.sharedApplication.delegate = agent;
        [NSApp run];
    }
    return 0;
}
