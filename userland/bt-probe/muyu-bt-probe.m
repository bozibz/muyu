// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: discovery skeleton adapted from https://github.com/lenzhang/UniXNU-xiaomipad8pro
// commit 2438556c77c90c22c7b76e57eb8b40c44b35f1af (tooling/native/sm8750-bluetooth/probe.m);
// Classic SSP pairing, post-reboot link-key reconnect, CoreBluetooth GATT read, and CoreAudio
// A2DP tone output adapted for muyu (SM8635 / Sm8750Bluetooth).
// Copyright (c) 2026 Leo Zhang and yzddmr6.
#import <CoreAudio/CoreAudio.h>
#import <CoreBluetooth/CoreBluetooth.h>
#import <Foundation/Foundation.h>
#import <IOBluetooth/IOBluetooth.h>
#import <objc/message.h>
#include <ctype.h>
#include <math.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
extern int IOBluetoothPreferenceGetControllerPowerState(void);
extern void IOBluetoothPreferenceSetControllerPowerState(int state);

static NSString *normalizeColonUpper(NSString *raw)
{
    NSMutableString *hex = [NSMutableString stringWithCapacity:12];
    for (NSUInteger i = 0; i < raw.length; ++i) {
        unichar c = [raw characterAtIndex:i];
        if (c < 128 && isxdigit((int)c))
            [hex appendFormat:@"%c", toupper((int)c)];
    }
    if (hex.length != 12)
        return nil;
    return [NSString stringWithFormat:@"%@:%@:%@:%@:%@:%@",
            [hex substringWithRange:NSMakeRange(0, 2)],
            [hex substringWithRange:NSMakeRange(2, 2)],
            [hex substringWithRange:NSMakeRange(4, 2)],
            [hex substringWithRange:NSMakeRange(6, 2)],
            [hex substringWithRange:NSMakeRange(8, 2)],
            [hex substringWithRange:NSMakeRange(10, 2)]];
}

static void pumpRunLoop(double seconds)
{
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:seconds];
    while ([until timeIntervalSinceNow] > 0)
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
}

static void onAlarm(int sig)
{
    (void)sig;
    static const char msg[] = "muyu-bt-probe: ipc_alarm=1\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(6);
}

@interface MuyuBtDelegate : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate, IOBluetoothDevicePairDelegate>
@property(nonatomic, strong) NSMutableSet<NSUUID *> *leSeen;
@property(nonatomic, strong) NSMutableSet<NSString *> *classicSeen;
@property(nonatomic) NSUInteger leReports;
@property(nonatomic) NSUInteger classicReports;
@property(nonatomic) BOOL classicStarted;
@property(nonatomic) BOOL classicComplete;
@property(nonatomic) IOReturn classicError;
@property(nonatomic) BOOL pairDone;
@property(nonatomic) IOReturn pairError;
@property(nonatomic, copy) NSString *leMatch;
@property(nonatomic, strong) CBPeripheral *leTarget;
@property(nonatomic) BOOL leConnected;
@property(nonatomic) BOOL leFailed;
@property(nonatomic) BOOL leDisconnected;
@property(nonatomic) NSUInteger leServicesTotal;
@property(nonatomic) NSUInteger leServicesDiscovered;
@property(nonatomic) NSUInteger leReadsPending;
@property(nonatomic) NSUInteger leReadsDone;
@property(nonatomic) NSUInteger leMaxReadLen;
@property(nonatomic) NSUInteger leMaxWriteNoRsp;
@property(nonatomic) NSUInteger leMaxWriteRsp;
@end

@implementation MuyuBtDelegate
- (void)centralManagerDidUpdateState:(CBCentralManager *)central
{
    printf("muyu-bt-probe: le_state=%ld\n", (long)central.state);
}

- (void)centralManager:(CBCentralManager *)central
 didDiscoverPeripheral:(CBPeripheral *)peripheral
     advertisementData:(NSDictionary<NSString *, id> *)advertisementData
                  RSSI:(NSNumber *)RSSI
{
    self.leReports += 1;
    if (peripheral.identifier)
        [self.leSeen addObject:peripheral.identifier];
    if (!self.leMatch || self.leTarget)
        return;
    NSString *name = peripheral.name ?: @"";
    NSString *advName = [advertisementData[CBAdvertisementDataLocalNameKey] isKindOfClass:[NSString class]]
                            ? (NSString *)advertisementData[CBAdvertisementDataLocalNameKey]
                            : @"";
    NSString *uuidStr = peripheral.identifier ? peripheral.identifier.UUIDString : @"";
    BOOL matched = ([name rangeOfString:self.leMatch options:NSCaseInsensitiveSearch].location != NSNotFound) ||
                   ([advName rangeOfString:self.leMatch options:NSCaseInsensitiveSearch].location != NSNotFound) ||
                   ([uuidStr rangeOfString:self.leMatch options:NSCaseInsensitiveSearch].location != NSNotFound);
    if (!matched)
        return;
    self.leTarget = peripheral;
    peripheral.delegate = self;
    [central stopScan];
    printf("muyu-bt-probe: le_match name=%s adv_name=%s uuid=%s rssi=%d\n",
           name.UTF8String, advName.UTF8String, uuidStr.UTF8String, RSSI ? RSSI.intValue : 0);
    [central connectPeripheral:peripheral options:nil];
}

- (void)centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)peripheral
{
    (void)central;
    self.leConnected = YES;
    self.leMaxWriteNoRsp = [peripheral maximumWriteValueLengthForType:CBCharacteristicWriteWithoutResponse];
    self.leMaxWriteRsp = [peripheral maximumWriteValueLengthForType:CBCharacteristicWriteWithResponse];
    printf("muyu-bt-probe: le_connected=1 uuid=%s max_write_no_rsp=%lu max_write_with_rsp=%lu\n",
           peripheral.identifier.UUIDString.UTF8String,
           (unsigned long)self.leMaxWriteNoRsp, (unsigned long)self.leMaxWriteRsp);
    [peripheral discoverServices:nil];
}

- (void)centralManager:(CBCentralManager *)central
didFailToConnectPeripheral:(CBPeripheral *)peripheral
                 error:(NSError *)error
{
    (void)central;
    (void)peripheral;
    self.leFailed = YES;
    printf("muyu-bt-probe: le_connect_failed=1 error=%s\n",
           error ? error.localizedDescription.UTF8String : "unknown");
}

- (void)centralManager:(CBCentralManager *)central
didDisconnectPeripheral:(CBPeripheral *)peripheral
                 error:(NSError *)error
{
    (void)central;
    (void)peripheral;
    self.leDisconnected = YES;
    printf("muyu-bt-probe: le_disconnected=1 error=%s\n",
           error ? error.localizedDescription.UTF8String : "none");
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error
{
    if (error) {
        self.leFailed = YES;
        printf("muyu-bt-probe: le_services_error=%s\n", error.localizedDescription.UTF8String);
        return;
    }
    self.leServicesTotal = peripheral.services.count;
    printf("muyu-bt-probe: le_services=%lu\n", (unsigned long)self.leServicesTotal);
    for (CBService *svc in peripheral.services)
        [peripheral discoverCharacteristics:nil forService:svc];
}

- (void)peripheral:(CBPeripheral *)peripheral
didDiscoverCharacteristicsForService:(CBService *)service
             error:(NSError *)error
{
    self.leServicesDiscovered += 1;
    if (error) {
        printf("muyu-bt-probe: le_chars_error svc=%s err=%s\n",
               service.UUID.UUIDString.UTF8String, error.localizedDescription.UTF8String);
        return;
    }
    for (CBCharacteristic *ch in service.characteristics) {
        if ((ch.properties & CBCharacteristicPropertyRead) != 0) {
            self.leReadsPending += 1;
            [peripheral readValueForCharacteristic:ch];
        }
    }
}

- (void)peripheral:(CBPeripheral *)peripheral
didUpdateValueForCharacteristic:(CBCharacteristic *)characteristic
             error:(NSError *)error
{
    if (self.leReadsPending > 0)
        self.leReadsPending -= 1;
    self.leMaxWriteNoRsp = [peripheral maximumWriteValueLengthForType:CBCharacteristicWriteWithoutResponse];
    self.leMaxWriteRsp = [peripheral maximumWriteValueLengthForType:CBCharacteristicWriteWithResponse];
    if (error) {
        printf("muyu-bt-probe: le_read_error char=%s err=%s\n",
               characteristic.UUID.UUIDString.UTF8String, error.localizedDescription.UTF8String);
        return;
    }
    NSData *val = characteristic.value;
    self.leReadsDone += 1;
    if (val.length > self.leMaxReadLen)
        self.leMaxReadLen = val.length;
    printf("muyu-bt-probe: le_char_read char=%s len=%lu max_write_no_rsp=%lu max_write_with_rsp=%lu\n",
           characteristic.UUID.UUIDString.UTF8String, (unsigned long)val.length,
           (unsigned long)self.leMaxWriteNoRsp, (unsigned long)self.leMaxWriteRsp);
}

- (void)deviceInquiryStarted:(IOBluetoothDeviceInquiry *)sender
{
    (void)sender;
    self.classicStarted = YES;
    puts("muyu-bt-probe: classic_inquiry_started=1");
}

- (void)deviceInquiryDeviceFound:(IOBluetoothDeviceInquiry *)sender device:(IOBluetoothDevice *)device
{
    (void)sender;
    self.classicReports += 1;
    NSString *addr = device.addressString ? normalizeColonUpper(device.addressString) : nil;
    if (addr && ![self.classicSeen containsObject:addr]) {
        [self.classicSeen addObject:addr];
        printf("muyu-bt-probe: classic_found addr=%s\n", addr.UTF8String);
    }
}

- (void)deviceInquiryComplete:(IOBluetoothDeviceInquiry *)sender error:(IOReturn)error aborted:(BOOL)aborted
{
    (void)sender;
    self.classicComplete = YES;
    self.classicError = error;
    printf("muyu-bt-probe: classic_complete=1 error=0x%08x aborted=%u\n", error, (unsigned)aborted);
}

- (void)devicePairingUserConfirmationRequest:(id)sender numericValue:(BluetoothNumericValue)numericValue
{
    printf("muyu-bt-probe: ssp_confirm=%u\n", (unsigned)numericValue);
    [(IOBluetoothDevicePair *)sender replyUserConfirmation:YES];
}

- (void)devicePairingPINCodeRequest:(id)sender
{
    BluetoothPINCode pin = {{'0', '0', '0', '0'}};
    [(IOBluetoothDevicePair *)sender replyPINCode:4 PINCode:&pin];
}

- (void)devicePairingFinished:(id)sender error:(IOReturn)error
{
    (void)sender;
    self.pairError = error;
    self.pairDone = YES;
}
@end

static void requestAudioProfileConnect(IOBluetoothDevice *dev)
{
    Class mgrCls = NSClassFromString(@"IOBluetoothAudioManager");
    SEL sharedSel = NSSelectorFromString(@"sharedAudioManager");
    SEL connSel = NSSelectorFromString(@"connectToAudioDevice:");
    if (mgrCls && [mgrCls respondsToSelector:sharedSel]) {
        id mgr = ((id (*)(id, SEL))objc_msgSend)(mgrCls, sharedSel);
        if (mgr && [mgr respondsToSelector:connSel])
            ((void (*)(id, SEL, id))objc_msgSend)(mgr, connSel, dev);
    }
}

static AudioDeviceID findBluetoothOutputDevice(NSString *wantHex, NSString **uidOut)
{
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &size) != noErr || !size)
        return kAudioObjectUnknown;
    UInt32 count = size / sizeof(AudioDeviceID);
    AudioDeviceID *devs = calloc(count, sizeof(AudioDeviceID));
    if (!devs)
        return kAudioObjectUnknown;
    AudioDeviceID picked = kAudioObjectUnknown;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, devs) == noErr) {
        for (UInt32 i = 0; i < count; ++i) {
            UInt32 transport = 0, tsize = sizeof(transport);
            AudioObjectPropertyAddress taddr = {
                kAudioDevicePropertyTransportType,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            if (AudioObjectGetPropertyData(devs[i], &taddr, 0, NULL, &tsize, &transport) != noErr)
                continue;
            if (transport != kAudioDeviceTransportTypeBluetooth &&
                transport != kAudioDeviceTransportTypeBluetoothLE)
                continue;
            AudioObjectPropertyAddress saddr = {
                kAudioDevicePropertyStreamConfiguration,
                kAudioObjectPropertyScopeOutput,
                kAudioObjectPropertyElementMain,
            };
            UInt32 bsize = 0;
            if (AudioObjectGetPropertyDataSize(devs[i], &saddr, 0, NULL, &bsize) != noErr ||
                bsize < sizeof(AudioBufferList))
                continue;
            AudioBufferList *abl = malloc(bsize);
            UInt32 outCh = 0;
            if (abl && AudioObjectGetPropertyData(devs[i], &saddr, 0, NULL, &bsize, abl) == noErr) {
                for (UInt32 b = 0; b < abl->mNumberBuffers; ++b)
                    outCh += abl->mBuffers[b].mNumberChannels;
            }
            free(abl);
            if (!outCh)
                continue;
            CFStringRef cfUid = NULL;
            UInt32 usize = sizeof(cfUid);
            AudioObjectPropertyAddress uaddr = {
                kAudioDevicePropertyDeviceUID,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain,
            };
            NSString *uid = @"";
            if (AudioObjectGetPropertyData(devs[i], &uaddr, 0, NULL, &usize, &cfUid) == noErr && cfUid)
                uid = CFBridgingRelease(cfUid);
            NSMutableString *uidHex = [NSMutableString string];
            for (NSUInteger k = 0; k < uid.length; ++k) {
                unichar c = [uid characterAtIndex:k];
                if (c < 128 && isxdigit((int)c))
                    [uidHex appendFormat:@"%c", toupper((int)c)];
            }
            if (!wantHex.length || [uidHex containsString:wantHex]) {
                picked = devs[i];
                if (uidOut)
                    *uidOut = uid;
                break;
            }
        }
    }
    free(devs);
    return picked;
}

static bool writeSineWav(const char *path, long freqHz, long seconds)
{
    const uint32_t rate = 48000;
    const uint32_t samples = rate * (uint32_t)seconds;
    const uint32_t dataBytes = samples * 2;
    const uint32_t riffSize = 36 + dataBytes;
    const uint16_t audioFmt = 1, channels = 1, blockAlign = 2, bitsPerSample = 16;
    const uint32_t fmtLen = 16, byteRate = rate * 2;
    FILE *fp = fopen(path, "wb");
    if (!fp)
        return false;
    fwrite("RIFF", 1, 4, fp);
    fwrite(&riffSize, 4, 1, fp);
    fwrite("WAVEfmt ", 1, 8, fp);
    fwrite(&fmtLen, 4, 1, fp);
    fwrite(&audioFmt, 2, 1, fp);
    fwrite(&channels, 2, 1, fp);
    fwrite(&rate, 4, 1, fp);
    fwrite(&byteRate, 4, 1, fp);
    fwrite(&blockAlign, 2, 1, fp);
    fwrite(&bitsPerSample, 2, 1, fp);
    fwrite("data", 1, 4, fp);
    fwrite(&dataBytes, 4, 1, fp);
    const double step = 2.0 * M_PI * (double)freqHz / (double)rate;
    for (uint32_t i = 0; i < samples; ++i) {
        int16_t s = (int16_t)lrint(19660.0 * sin(step * (double)i));
        fwrite(&s, sizeof(s), 1, fp);
    }
    return fclose(fp) == 0;
}

static int runTone(long freqHz, long seconds, NSString *optAddr)
{
    NSString *wantHex = optAddr
        ? [optAddr stringByReplacingOccurrencesOfString:@":" withString:@""]
        : @"";
    NSString *uid = @"";
    AudioDeviceID btDev = kAudioObjectUnknown;
    for (unsigned pass = 0; pass < 40 && btDev == kAudioObjectUnknown; ++pass) {
        btDev = findBluetoothOutputDevice(wantHex, &uid);
        if (btDev == kAudioObjectUnknown)
            pumpRunLoop(0.25);
    }
    if (btDev == kAudioObjectUnknown) {
        puts("muyu-bt-probe: tone error=no_bluetooth_output_device");
        return 4;
    }
    AudioObjectPropertyAddress defAddr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    AudioDeviceID prevDev = kAudioObjectUnknown;
    UInt32 dsize = sizeof(prevDev);
    (void)AudioObjectGetPropertyData(kAudioObjectSystemObject, &defAddr, 0, NULL, &dsize, &prevDev);
    if (AudioObjectSetPropertyData(kAudioObjectSystemObject, &defAddr, 0, NULL, sizeof(btDev), &btDev) != noErr) {
        puts("muyu-bt-probe: tone error=set_default_output_failed");
        return 4;
    }
    pumpRunLoop(0.5);
    char wav[] = "/tmp/muyu-bt-tone-XXXXXX.wav";
    int fd = mkstemps(wav, 4);
    if (fd < 0) {
        if (prevDev != kAudioObjectUnknown)
            (void)AudioObjectSetPropertyData(kAudioObjectSystemObject, &defAddr, 0, NULL, sizeof(prevDev), &prevDev);
        return 5;
    }
    close(fd);
    int rc = 5;
    if (writeSineWav(wav, freqHz, seconds)) {
        pid_t pid = 0;
        char *const args[] = { "/usr/bin/afplay", wav, NULL };
        if (posix_spawnp(&pid, "/usr/bin/afplay", NULL, NULL, args, environ) == 0) {
            int st = 0;
            if (waitpid(pid, &st, 0) == pid && WIFEXITED(st))
                rc = WEXITSTATUS(st);
        }
    }
    unlink(wav);
    if (prevDev != kAudioObjectUnknown && prevDev != btDev)
        (void)AudioObjectSetPropertyData(kAudioObjectSystemObject, &defAddr, 0, NULL, sizeof(prevDev), &prevDev);
    printf("muyu-bt-probe: tone device_id=%u uid=%s freq=%ld seconds=%ld status=%d\n",
           (unsigned)btDev, uid.UTF8String, freqHz, seconds, rc);
    return rc;
}

static int usage(void)
{
    fputs("usage: muyu-bt-probe --status | --power 0|1 | --unpair ADDR | --scan SEC | "
          "--pair ADDR | --connect ADDR | --le-connect SUBSTR | --tone HZ SEC [ADDR]\n",
          stderr);
    return 2;
}

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc < 2)
            return usage();
        setvbuf(stdout, NULL, _IOLBF, 0);
        signal(SIGALRM, onAlarm);
        alarm(90);

        if (argc >= 4 && !strcmp(argv[1], "--tone")) {
            char *e1 = NULL, *e2 = NULL;
            long hz = strtol(argv[2], &e1, 10);
            long sec = strtol(argv[3], &e2, 10);
            if (!e1 || *e1 || !e2 || *e2 || hz < 100 || hz > 16000 || sec < 1 || sec > 30)
                return usage();
            NSString *addr = argc >= 5
                ? normalizeColonUpper([NSString stringWithUTF8String:argv[4]])
                : nil;
            if (argc >= 5 && !addr)
                return usage();
            return runTone(hz, sec, addr);
        }

        if (CBManager.authorization != CBManagerAuthorizationAllowedAlways) {
            printf("muyu-bt-probe: authorization_denied=%ld\n", (long)CBManager.authorization);
            return 5;
        }
        IOBluetoothHostController *ctrl = [IOBluetoothHostController defaultController];
        NSInteger power = ctrl ? ctrl.powerState : -1;
        printf("muyu-bt-probe: controller=%u power=%ld\n", ctrl != nil, (long)power);
        if (argc == 2 && !strcmp(argv[1], "--status"))
            return power == 1 ? 0 : 3;

        if (argc == 3 && !strcmp(argv[1], "--power")) {
            if (strcmp(argv[2], "0") != 0 && strcmp(argv[2], "1") != 0)
                return usage();
            int val = argv[2][0] == '1' ? 1 : 0;
            int prefBefore = IOBluetoothPreferenceGetControllerPowerState();
            IOBluetoothPreferenceSetControllerPowerState(val);
            for (unsigned i = 0; i < 60; ++i) {
                pumpRunLoop(0.15);
                if (ctrl && (long)ctrl.powerState == (long)val)
                    break;
            }
            long after = ctrl ? (long)ctrl.powerState : -1L;
            printf("muyu-bt-probe: power ctrl=%ld->%ld pref=%d->%d set=%d\n",
                   (long)power, after, prefBefore,
                   IOBluetoothPreferenceGetControllerPowerState(), val);
            return after == (long)val ? 0 : 4;
        }
        if (power != 1)
            return 3;

        if (argc == 3 && !strcmp(argv[1], "--unpair")) {
            NSString *colon = normalizeColonUpper([NSString stringWithUTF8String:argv[2]]);
            if (!colon)
                return usage();
            NSString *dash = [[colon lowercaseString] stringByReplacingOccurrencesOfString:@":" withString:@"-"];
            IOBluetoothDevice *dev = nil;
            for (IOBluetoothDevice *d in [IOBluetoothDevice pairedDevices]) {
                NSString *norm = d.addressString ? normalizeColonUpper(d.addressString) : nil;
                if (norm && [norm isEqualToString:colon]) {
                    dev = d;
                    break;
                }
            }
            if (!dev)
                dev = [IOBluetoothDevice deviceWithAddressString:dash];
            BOOL wasPaired = dev && [dev isPaired];
            if (dev && [dev isConnected]) {
                (void)[dev closeConnection];
                pumpRunLoop(0.4);
            }
            SEL remSel = NSSelectorFromString(@"remove");
            if (dev && [dev respondsToSelector:remSel]) {
                ((void (*)(id, SEL))objc_msgSend)(dev, remSel);
                for (unsigned i = 0; i < 20 && [dev isPaired]; ++i)
                    pumpRunLoop(0.15);
            }
            BOOL stillPaired = dev && [dev isPaired];
            for (IOBluetoothDevice *d in [IOBluetoothDevice pairedDevices]) {
                NSString *norm = d.addressString ? normalizeColonUpper(d.addressString) : nil;
                if (norm && [norm isEqualToString:colon])
                    stillPaired = YES;
            }
            printf("muyu-bt-probe: unpair addr=%s was_paired=%u now_paired=%u\n",
                   colon.UTF8String, (unsigned)wasPaired, (unsigned)stillPaired);
            return stillPaired ? 4 : 0;
        }

        if (argc == 3 && !strcmp(argv[1], "--scan")) {
            char *end = NULL;
            long sec = strtol(argv[2], &end, 10);
            if (!end || *end || sec < 1 || sec > 30)
                return usage();
            MuyuBtDelegate *del = [MuyuBtDelegate new];
            del.leSeen = [NSMutableSet set];
            del.classicSeen = [NSMutableSet set];
            IOBluetoothDeviceInquiry *inq = [IOBluetoothDeviceInquiry inquiryWithDelegate:del];
            inq.updateNewDeviceNames = NO;
            inq.inquiryLength = (uint8_t)sec;
            IOReturn started = [inq start];
            printf("muyu-bt-probe: classic_start=0x%08x window_s=%ld\n", started, sec);
            pumpRunLoop((double)sec + 1.5);
            if (started == kIOReturnSuccess && !del.classicComplete) {
                (void)[inq stop];
                pumpRunLoop(0.5);
            }
            CBCentralManager *central = [[CBCentralManager alloc]
                initWithDelegate:del
                           queue:nil
                         options:@{ CBCentralManagerOptionShowPowerAlertKey : @NO }];
            for (unsigned i = 0; i < 40 && central.state == CBManagerStateUnknown; ++i)
                pumpRunLoop(0.05);
            BOOL leStarted = central.state == CBManagerStatePoweredOn;
            if (leStarted) {
                [central scanForPeripheralsWithServices:nil
                                                options:@{ CBCentralManagerScanOptionAllowDuplicatesKey : @YES }];
                pumpRunLoop((double)sec);
                [central stopScan];
            }
            printf("muyu-bt-probe: scan complete=1 classic_started=%u classic_reports=%lu "
                   "classic_unique=%lu classic_error=0x%08x le_started=%u le_reports=%lu le_unique=%lu\n",
                   (unsigned)del.classicStarted, (unsigned long)del.classicReports,
                   (unsigned long)del.classicSeen.count, del.classicError,
                   (unsigned)leStarted, (unsigned long)del.leReports,
                   (unsigned long)del.leSeen.count);
            inq.delegate = nil;
            central.delegate = nil;
            return (del.classicStarted && del.classicComplete && del.classicError == kIOReturnSuccess) ? 0 : 4;
        }

        if (argc == 3 && !strcmp(argv[1], "--le-connect")) {
            NSString *match = [NSString stringWithUTF8String:argv[2]];
            if (!match || !match.length)
                return usage();
            MuyuBtDelegate *del = [MuyuBtDelegate new];
            del.leSeen = [NSMutableSet set];
            del.leMatch = match;
            CBCentralManager *central = [[CBCentralManager alloc]
                initWithDelegate:del
                           queue:nil
                         options:@{ CBCentralManagerOptionShowPowerAlertKey : @NO }];
            for (unsigned i = 0; i < 40 && central.state == CBManagerStateUnknown; ++i)
                pumpRunLoop(0.05);
            if (central.state != CBManagerStatePoweredOn) {
                printf("muyu-bt-probe: le_connect state=%ld powered_on=0\n", (long)central.state);
                central.delegate = nil;
                return 3;
            }
            [central scanForPeripheralsWithServices:nil
                                            options:@{ CBCentralManagerScanOptionAllowDuplicatesKey : @YES }];
            for (unsigned i = 0; i < 150 && !del.leConnected && !del.leFailed; ++i)
                pumpRunLoop(0.1);
            [central stopScan];
            if (!del.leConnected || del.leFailed) {
                printf("muyu-bt-probe: le_connect matched=%u connected=%u failed=%u\n",
                       del.leTarget != nil, (unsigned)del.leConnected, (unsigned)del.leFailed);
                if (del.leTarget) {
                    [central cancelPeripheralConnection:del.leTarget];
                    del.leTarget.delegate = nil;
                }
                central.delegate = nil;
                return 4;
            }
            NSDate *holdUntil = [NSDate dateWithTimeIntervalSinceNow:35.0];
            while ([holdUntil timeIntervalSinceNow] > 0 && !del.leDisconnected && !del.leFailed)
                pumpRunLoop(0.1);
            BOOL survived = del.leConnected && !del.leDisconnected && !del.leFailed && del.leReadsDone > 0;
            printf("muyu-bt-probe: le_connect_summary survived=%u disconnected=%u reads_done=%lu "
                   "max_read_len=%lu max_write_no_rsp=%lu max_write_with_rsp=%lu\n",
                   (unsigned)survived, (unsigned)del.leDisconnected, (unsigned long)del.leReadsDone,
                   (unsigned long)del.leMaxReadLen, (unsigned long)del.leMaxWriteNoRsp,
                   (unsigned long)del.leMaxWriteRsp);
            if (del.leTarget && !del.leDisconnected) {
                [central cancelPeripheralConnection:del.leTarget];
                pumpRunLoop(0.5);
            }
            if (del.leTarget)
                del.leTarget.delegate = nil;
            central.delegate = nil;
            return survived ? 0 : 4;
        }

        if (argc == 3 && (!strcmp(argv[1], "--pair") || !strcmp(argv[1], "--connect"))) {
            NSString *colon = normalizeColonUpper([NSString stringWithUTF8String:argv[2]]);
            if (!colon)
                return usage();
            NSString *dash = [[colon lowercaseString] stringByReplacingOccurrencesOfString:@":" withString:@"-"];
            IOBluetoothDevice *dev = [IOBluetoothDevice deviceWithAddressString:dash];
            if (!dev)
                return 4;
            if (!strcmp(argv[1], "--pair")) {
                MuyuBtDelegate *del = [MuyuBtDelegate new];
                del.pairError = kIOReturnTimeout;
                IOBluetoothDevicePair *pair = [IOBluetoothDevicePair pairWithDevice:dev];
                pair.delegate = del;
                IOReturn rc = [pair start];
                for (unsigned i = 0; rc == kIOReturnSuccess && !del.pairDone && i < 250; ++i)
                    pumpRunLoop(0.1);
                if (rc == kIOReturnSuccess)
                    rc = del.pairError;
                pair.delegate = nil;
                if (rc == kIOReturnSuccess && ![dev isConnected])
                    rc = [dev openConnection:nil withPageTimeout:0x2000 authenticationRequired:YES];
                if (rc == kIOReturnSuccess) {
                    requestAudioProfileConnect(dev);
                    pumpRunLoop(1.5);
                }
                printf("muyu-bt-probe: pair addr=%s error=0x%08x paired=%u connected=%u\n",
                       colon.UTF8String, rc, (unsigned)[dev isPaired], (unsigned)[dev isConnected]);
                return (rc == kIOReturnSuccess && [dev isPaired] && [dev isConnected]) ? 0 : 4;
            }
            if (![dev isPaired]) {
                printf("muyu-bt-probe: connect addr=%s already_paired=0 error=0xe00002f0 connected=0\n",
                       colon.UTF8String);
                return 4;
            }
            IOReturn rc = [dev isConnected]
                ? kIOReturnSuccess
                : [dev openConnection:nil withPageTimeout:0x2000 authenticationRequired:YES];
            if (rc == kIOReturnSuccess) {
                requestAudioProfileConnect(dev);
                pumpRunLoop(1.5);
            }
            printf("muyu-bt-probe: connect addr=%s already_paired=1 error=0x%08x connected=%u\n",
                   colon.UTF8String, rc, (unsigned)[dev isConnected]);
            return (rc == kIOReturnSuccess && [dev isConnected]) ? 0 : 4;
        }
        return usage();
    }
}
