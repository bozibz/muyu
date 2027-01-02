// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>

struct IOMemoryDescriptor {
  void retain();
  void release();
};

struct IOStorageCompletion {
  void *target;
  void (*action)(void *, void *, IOReturn, UInt64);
  void *parameter;
};
