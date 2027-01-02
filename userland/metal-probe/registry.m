// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <zlib.h>

static id jsonValue(id value, BOOL compact)
{
    if ([value isKindOfClass:NSData.class]) {
        return compact
            ? @{@"bytes": @([value length])}
            : @{@"data64": [value base64EncodedStringWithOptions:0]};
    }
    if ([value isKindOfClass:NSDictionary.class]) {
        NSMutableDictionary *out = [NSMutableDictionary dictionary];
        for (id key in value) out[[key description]] = jsonValue(value[key], compact);
        return out;
    }
    if ([value isKindOfClass:NSSet.class]) value = [value allObjects];
    if ([value isKindOfClass:NSArray.class]) {
        NSMutableArray *out = [NSMutableArray array];
        for (id item in value) [out addObject:jsonValue(item, compact)];
        return out;
    }
    return ([value isKindOfClass:NSString.class] || [value isKindOfClass:NSNumber.class])
        ? value : [value description];
}

static NSDictionary *node(io_registry_entry_t entry)
{
    io_string_t path = {0};
    IORegistryEntryGetPath(entry, kIOServicePlane, path);
    NSMutableArray *chain = [NSMutableArray array];
    NSString *cls = CFBridgingRelease(IOObjectCopyClass(entry));
    while (cls && ![chain containsObject:cls]) {
        [chain addObject:cls];
        cls = CFBridgingRelease(IOObjectCopySuperclassForClass((__bridge CFStringRef)cls));
    }
    CFMutableDictionaryRef properties = NULL;
    kern_return_t kr = IORegistryEntryCreateCFProperties(entry, &properties, NULL, 0);
    return @{
        @"path": @(path),
        @"classes": chain,
        @"propertiesStatus": @(kr),
        @"properties": CFBridgingRelease(properties) ?: @{},
    };
}

static NSData *json(id value)
{
    return [NSJSONSerialization dataWithJSONObject:value options:NSJSONWritingSortedKeys error:NULL];
}

static BOOL fits(NSData *data)
{
    return data && data.length + 5 * ((data.length + 99) / 100) + 96 <= 3072;
}

void reportRegistry(io_service_t service)
{
    io_registry_entry_t parent = IO_OBJECT_NULL;
    kern_return_t kr = IORegistryEntryGetParentEntry(service, kIOServicePlane, &parent);
    NSDictionary *snapshot = @{
        @"accelerator": node(service),
        @"parentStatus": @(kr),
        @"parent": parent ? node(parent) : @{},
    };
    if (parent) IOObjectRelease(parent);
    NSData *data = json(jsonValue(snapshot, NO));
    const char *format = "json";
    BOOL complete = YES;
    if (!fits(data) && data) {
        uLongf n = compressBound(data.length);
        NSMutableData *compressed = [NSMutableData dataWithLength:n];
        if (compress2(compressed.mutableBytes, &n, data.bytes, data.length, Z_BEST_COMPRESSION) == Z_OK) {
            compressed.length = n;
            data = [compressed base64EncodedDataWithOptions:0];
            format = "zlib+base64";
        }
    }
    if (!fits(data)) {
        complete = NO;
        format = "json-data-lengths";
        data = json(jsonValue(snapshot, YES));
    }
    if (!fits(data)) {
        format = "json-keys";
        NSMutableDictionary *keys = [NSMutableDictionary dictionary];
        for (NSString *key in @[@"accelerator", @"parent"]) {
            NSDictionary *entry = snapshot[key];
            keys[key] = @{
                @"classes": entry[@"classes"] ?: @[],
                @"keys": [entry[@"properties"] allKeys] ?: @[],
            };
        }
        data = json(keys);
    }
    if (!fits(data)) {
        fprintf(stderr, "METAL-REG complete=0 error=key-list-exceeds-budget\n");
        return;
    }
    fprintf(stderr, "METAL-REG begin format=%s complete=%d bytes=%zu\n",
            format, complete, (size_t)data.length);
    const uint8_t *bytes = data.bytes;
    for (NSUInteger pos = 0; pos < data.length; pos += 100) {
        fprintf(stderr, "MR %.*s\n",
                (int)MIN((NSUInteger)100, data.length - pos),
                (const char *)bytes + pos);
    }
    fputs("METAL-REG end\n", stderr);
}
