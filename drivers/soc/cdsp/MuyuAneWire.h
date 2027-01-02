// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

enum {
    MuyuAneOpen = 0,
    MuyuAneClose = 1,
    MuyuAneExecute = 2,
    MuyuAneProgramCreate = 2, // synchronous on ANEDriverRoot only
    MuyuAneOpenBytes = 136,
    MuyuAneCreateBytes = 3464,
    MuyuAneCreateResultBytes = 232,
    MuyuAneOpenStatusOffset = 0x1c,
    MuyuAneController = 2,
    MuyuAneWorker = 0x4d414e45,
    MuyuAneTake = 0x100,
    MuyuAneFinish = 0x101,
};

// The two ranges belong to the calling task. This wire check does not
// grant access to them or validate the model they describe.
typedef struct {
    uint64_t input, inputBytes, output, outputBytes;
} MuyuAneCreateRequest;

static inline int muyu_ane_create_ranges_valid(const MuyuAneCreateRequest *r) {
    if (!r || !r->input || !r->output || !r->inputBytes || !r->outputBytes ||
        r->inputBytes > 65536 || r->outputBytes > 1048576 ||
        r->input > UINT64_MAX - r->inputBytes || r->output > UINT64_MAX - r->outputBytes)
        return 0;
    return r->input + r->inputBytes <= r->output || r->output + r->outputBytes <= r->input;
}

// ANE evaluation layout. Only native submissions may carry a checked shared event.
typedef struct {
    uint64_t program, transaction;
    uint32_t reserved[3], procedure, inputs;
    uint32_t surfaces[255], symbols[255], outputs;
    uint8_t extra[0x410];
    uint64_t events;
} MuyuAneFrame;

typedef struct {
    uint64_t sequence, program, transaction;
    uint32_t input, output;
} MuyuAneJob;

typedef struct {
    uint64_t sequence, calls;
} MuyuAneResult;

static inline int muyu_ane_pair_valid(const MuyuAneFrame *frame) {
    return frame && frame->program && !frame->procedure &&
        frame->inputs == 1 && frame->outputs == 1 && frame->surfaces[0] &&
        frame->surfaces[1] && frame->surfaces[0] != frame->surfaces[1] &&
        !frame->symbols[0] && !frame->symbols[1];
}

static inline int muyu_ane_frame_valid(const MuyuAneFrame *frame) {
    return muyu_ane_pair_valid(frame) && !frame->events;
}

// Separate worker payload for packed BGRA input and ordered FP16 planes.
// Every nonzero slot represents one delivered send right, even on partial
// delivery. Never interpret a port name in the originating task's namespace.
enum { MuyuAneImageOutputs = 16 };
typedef struct {
    uint64_t sequence, program, transaction;
    uint32_t outputCount, input;
    uint32_t outputs[MuyuAneImageOutputs];
} MuyuAneImageJob;

static inline int muyu_ane_image_job_valid(const MuyuAneImageJob *job, uint64_t program, unsigned count) {
    if (!job || !job->sequence || !program || job->program != program || !job->input ||
        !count || count > MuyuAneImageOutputs || job->outputCount != count)
        return 0;
    for (unsigned i = 0; i < MuyuAneImageOutputs; ++i) {
        if (i >= count) {
            if (job->outputs[i]) return 0;
            continue;
        }
        if (!job->outputs[i] || job->outputs[i] == job->input) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (job->outputs[i] == job->outputs[j]) return 0;
    }
    return 1;
}
