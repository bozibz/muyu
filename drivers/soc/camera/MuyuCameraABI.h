// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuCameraABI.h - Shared C ABI between MuyuCamera kernel service and the
// macOS CoreMediaIO camera extension (userland/camera-extension).
// Zero vendor/GPL dependencies; clients require administrator rights or the
// org.muyu.camera.client entitlement.
#pragma once

#include <stdint.h>

enum {
    kMuyuCameraRear  = 1u,
    kMuyuCameraFront = 2u,
};

// Bayer order of the first two rows (matches muyu_cam_isp::BayerFmt order).
enum {
    kMuyuCameraGrbg = 0u,
    kMuyuCameraBggr = 1u,
    kMuyuCameraRggb = 2u,
    kMuyuCameraGbrg = 3u,
};

#define kMuyuCameraLiveVersion       2u
#define kMuyuCameraSlotBytes         (16u * 1024u * 1024u)
enum { kMuyuCameraSlots = 3u };
#define kMuyuCameraRingBytes         (kMuyuCameraSlots * kMuyuCameraSlotBytes)
#define kMuyuCameraLiveWaitDefaultMs 250u
#define kMuyuCameraClientEntitlement "org.muyu.camera.client"

enum {
    kMuyuCameraLiveStart   = 2u,
    kMuyuCameraLiveStop    = 3u,
    kMuyuCameraLiveInfo    = 4u,
    kMuyuCameraLiveWait    = 5u,
    kMuyuCameraLiveRelease = 6u,
    kMuyuCameraLiveLens    = 7u,
};

enum { kMuyuCameraMemoryRing = 1u };

enum {
    kMuyuCameraStarting  = 1u,
    kMuyuCameraStreaming = 2u,
    kMuyuCameraStopped   = 3u,
    kMuyuCameraFailed    = 4u,
};

typedef struct {
    uint32_t version;
    uint32_t sensor;
} MuyuCameraLiveStartArgs;

typedef struct {
    uint32_t version;
    uint32_t slot;
    uint64_t sequence;
} MuyuCameraLiveReleaseArgs;

typedef struct {
    uint32_t version;
    uint32_t sensor;
    uint32_t slot;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t bayer;
    uint32_t black;
    uint32_t exposure;
    uint32_t gain;
    uint32_t gainUnit;
    uint32_t bytes;
    uint64_t sequence;
    uint64_t sofTicks;
    uint64_t drops;
} MuyuCameraLiveFrame;

enum {
    kMuyuCameraLensMax  = 1023u,
    kMuyuCameraLensKeep = 0xffffffffu, // Query current lens state without moving
};

enum {
    kMuyuCameraLensOff    = 0u,
    kMuyuCameraLensOn     = 1u,
    kMuyuCameraLensFailed = 2u,
};

typedef struct {
    uint32_t version;
    uint32_t position;
} MuyuCameraLiveLensArgs;

typedef struct {
    uint32_t version;
    uint32_t state;
    uint32_t position;
    uint32_t moves;
    uint64_t movedTicks;
    uint8_t  stored[6];
    uint8_t  reserved[2];
} MuyuCameraLiveLensState;

typedef struct {
    uint32_t version;
    uint32_t sensor;
    uint32_t state;
    uint32_t failedStep;
    uint32_t guardFault;
    uint32_t smmuFault;
    uint32_t cleanOff;
    uint32_t aeSamples;
    uint64_t produced;
    uint64_t dropped;
    uint64_t paced;
} MuyuCameraLiveStatus;
