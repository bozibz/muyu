// SPDX-License-Identifier: BSD-2-Clause-Patent
// What Disk Arbitration, APFS and System Information learn about our own disks (the UFS root windows, the Data and project disks).
// A Mac's internal SSD publishes, on its block device, {"Physical Interconnect", "Physical Interconnect Location" = "Internal"} as
// "Protocol Characteristics" and "Medium Type" = "Solid State" in "Device Characteristics". Without the location, Finder shows the
// volumes as external drives with eject buttons; without the medium type, APFS logs "isssd is (0)" and treats the disk as rotational
// (no SSD allocation policy, rotational I/O throttling). Every disk here is flash (UFS) or RAM, so all are solid state.
// The same properties as lenzhang/UniXNU-xiaomipad8pro package/include/PianoDiskIdentity.h (5866934), without its vendor.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>

static inline bool putDiskString(OSDictionary *dict, const char *key, const char *value)
{
  OSString *string = OSString::withCString(value);
  const bool ok = string && dict->setObject(key, string);
  OSSafeReleaseNULL(string);
  return ok;
}

// Call on the block device before registerService, so the IOMedia that IOBlockStorageDriver creates finds the properties.
static inline void markInternalStorage(IOService *disk, const char *interconnect)
{
  OSDictionary *protocol = OSDictionary::withCapacity(2), *device = OSDictionary::withCapacity(1);
  if (protocol && device && putDiskString(protocol, "Physical Interconnect", interconnect) &&
      putDiskString(protocol, "Physical Interconnect Location", "Internal") &&
      putDiskString(device, "Medium Type", "Solid State")) {
    disk->setProperty("Protocol Characteristics", protocol);
    disk->setProperty("Device Characteristics", device);
  }
  OSSafeReleaseNULL(protocol);
  OSSafeReleaseNULL(device);
}
