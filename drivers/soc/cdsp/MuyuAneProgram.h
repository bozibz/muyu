// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "MuyuAneWire.h"
#include <string.h>

enum { MuyuAneRegisterModel = 0x102, MuyuAneCreatePath = 2436, MuyuAneKeyBytes = 64 };
typedef struct {
    uint64_t program;
    char key[MuyuAneKeyBytes];
    uint32_t inputChannels, outputChannels;
} MuyuAneRegistration;

static inline int muyu_ane_key_valid(const char *key) {
    for (unsigned i = 0; i < MuyuAneKeyBytes; i++)
        if (!(key[i] >= '0' && key[i] <= '9') && !(key[i] >= 'A' && key[i] <= 'F'))
            return 0;
    return 1;
}

// macOS 27.3: parse only the bounded in-line asset name. Do not open the
// path, follow nested pointers, or use a prefix match on the model key.
static inline int muyu_ane_model_key(const uint8_t *input, size_t size, char *key) {
    if (!input || !key || size != MuyuAneCreateBytes) return 0;
    const char *p = (const char *)input + MuyuAneCreatePath;
    const char *end = p + (size - MuyuAneCreatePath);
    const char prefix[] = "/Library/Caches/com.apple.aned/";
    const char subdir[] = "ModelAssetsCache/";
    const char tail[] = "/model.hwx";
    if (memcmp(p, prefix, sizeof(prefix) - 1)) return 0;
    p += sizeof(prefix) - 1;
    for (unsigned part = 0; part < 2; ++part) {
        if (part) {
            if ((size_t)(end - p) < sizeof(subdir) || memcmp(p, subdir, sizeof(subdir) - 1)) return 0;
            p += sizeof(subdir) - 1;
        }
        const char *start = p;
        while (p < end && *p && *p != '/') ++p;
        if (p == end || *p != '/' || p == start || *start == '.') return 0;
        ++p;
    }
    if ((size_t)(end - p) < 2 * MuyuAneKeyBytes + 1 + sizeof(tail) ||
        !muyu_ane_key_valid(p) || p[MuyuAneKeyBytes] != '/' ||
        !muyu_ane_key_valid(p + MuyuAneKeyBytes + 1) ||
        memcmp(p + 2 * MuyuAneKeyBytes + 1, tail, sizeof(tail))) return 0;
    memcpy(key, p, MuyuAneKeyBytes);
    return 1;
}

// macOS 27.3 ANEServices first asks for the buffer/procedure counts.
// User space allocates the variable-sized descriptor table in a second call.
typedef struct {
    uint64_t program;
    uint8_t reserved0[0x48 - 8];
    uint32_t inputs;
    uint8_t reserved1[0x90 - 0x4c];
    uint32_t outputs, procedures;
    uint8_t reserved2[0xd8 - 0x98];
    uint64_t table, tableBytes;
} MuyuAneCreateInfo;

enum { MuyuAnePopulate = 3, MuyuAnePrepare = 4, MuyuAneUnprepare = 5, MuyuAneDestroy = 6 };

typedef struct {
    uint64_t program, reserved, options, intermediate;
    uint32_t fields[6];
} MuyuAnePrepareInfo;

typedef struct {
    uint32_t bytes;
    uint8_t reserved[40];
    char name[512];
    uint8_t layout[104];
} MuyuAneBufferInfo;

typedef struct {
    char name[512];
    uint32_t index;
    uint32_t inputIndices[255], inputs;
    uint32_t outputIndices[255], outputs;
    uint8_t reserved[0xb40 - 0xa04];
} MuyuAneProcedureInfo;

typedef struct {
    MuyuAneBufferInfo input, output;
    MuyuAneProcedureInfo procedure;
} MuyuAneProgramTable;

typedef struct {
    uint32_t height, width;
} MuyuAneSpatial;

// HWX tensor types. Row alignment is in bytes, independent of the element type.
enum { MuyuAneFP16 = 5, MuyuAneFP32 = 6 };

static inline uint32_t muyu_ane_element_bytes(uint32_t type) {
    return type == MuyuAneFP16 ? 2 : type == MuyuAneFP32 ? 4 : 0;
}

static inline uint32_t muyu_ane_typed_row_bytes(uint32_t width, uint32_t type) {
    // Rank-two H17g inputs can be 16-wide multiples. Keep the logical
    // width in the descriptor and align each physical row to 64 bytes.
    if (width > 1024 || (width > 64 && width % 16)) return 0;
    return (width * muyu_ane_element_bytes(type) + 63) & ~63u;
}

static inline uint32_t muyu_ane_row_bytes(uint32_t width) {
    return muyu_ane_typed_row_bytes(width, MuyuAneFP16);
}

static inline uint32_t muyu_ane_typed_plane_bytes(uint32_t channels, MuyuAneSpatial plane, uint32_t type) {
    if (plane.width > 64 && (channels != 1 || plane.height > 256)) return 0;
    uint32_t row = muyu_ane_typed_row_bytes(plane.width, type);
    if (!channels || channels > 4096 || !row || !plane.height ||
        plane.height > 4194304 / row / channels) return 0;
    return channels * plane.height * row;
}

static inline uint32_t muyu_ane_plane_bytes(uint32_t channels, MuyuAneSpatial plane) {
    return muyu_ane_typed_plane_bytes(channels, plane, MuyuAneFP16);
}

static inline int muyu_ane_typed_plane_info(MuyuAneBufferInfo *v, uint32_t channels,
                                            MuyuAneSpatial plane, uint32_t type) {
    v->bytes = muyu_ane_typed_plane_bytes(channels, plane, type);
    if (!v->bytes) return 0;
    const uint32_t shape[] = {type, 1, channels, plane.height, plane.width, 1};
    uint32_t row = muyu_ane_typed_row_bytes(plane.width, type);
    const uint64_t strides[] = {v->bytes, plane.height * row, row, muyu_ane_element_bytes(type), v->bytes};
    memcpy(v->layout, shape, sizeof(shape));
    memcpy(v->layout + 44, strides, sizeof(strides));
    return 1;
}

static inline int muyu_ane_plane_info(MuyuAneBufferInfo *v, uint32_t channels, MuyuAneSpatial plane) {
    return muyu_ane_typed_plane_info(v, channels, plane, MuyuAneFP16);
}

static inline int muyu_ane_program_table(MuyuAneProgramTable *table, const MuyuAneRegistration *model) {
    if (!table || !model || !model->program || !model->inputChannels || model->inputChannels > 4096 ||
        !model->outputChannels || model->outputChannels > 4096) return 0;
    memset(table, 0, sizeof(*table));
    const MuyuAneSpatial vector = {1, 1};
    muyu_ane_plane_info(&table->input, model->inputChannels, vector);
    muyu_ane_plane_info(&table->output, model->outputChannels, vector);
    memcpy(table->input.name, "pixels", sizeof("pixels"));
    memcpy(table->output.name, "scores@output", sizeof("scores@output"));
    memcpy(table->procedure.name, "net", sizeof("net"));
    table->procedure.inputs = table->procedure.outputs = 1;
    return 1;
}

// Automatic workers get a load request (program zero) or a frame. A
// completion is accepted only for the outstanding sequence and cache key.
enum { MuyuAneAutoTake = 0x103, MuyuAneLoaded = 0x104, MuyuAneNameBytes = 128 };
typedef struct {
    MuyuAneJob job;
    char key[MuyuAneKeyBytes];
    char asset[(unsigned)MuyuAneCreateBytes - MuyuAneCreatePath];
} MuyuAneAutoJob;

typedef struct {
    char input[MuyuAneNameBytes], output[MuyuAneNameBytes], procedure[MuyuAneNameBytes];
} MuyuAneNames;

typedef struct {
    uint64_t sequence;
    MuyuAneRegistration model;
    MuyuAneNames names;
} MuyuAneLoadedInfo;

// A separate selector keeps the original vector-only worker ABI intact.
// Same reply size, distinct selector so old kernels cannot bind FP32 as FP16.
enum { MuyuAneLoadedSpatial = 0x105, MuyuAneLoadedSpatialFP32 = 0x106 };
typedef struct {
    MuyuAneLoadedInfo base;
    MuyuAneSpatial input, output;
} MuyuAneSpatialReply;

static inline int muyu_ane_name_valid(const char *name) {
    for (unsigned i = 0; i < MuyuAneNameBytes; ++i) {
        if (!name[i]) return i > 0;
        if ((unsigned char)name[i] < 32 || (unsigned char)name[i] >= 127) return 0;
    }
    return 0;
}

static inline int muyu_ane_load_valid(const MuyuAneAutoJob *request, const MuyuAneLoadedInfo *reply) {
    return request && reply && !request->job.program && request->job.sequence == reply->sequence &&
           reply->model.program && !memcmp(request->key, reply->model.key, MuyuAneKeyBytes) &&
           reply->model.inputChannels && reply->model.inputChannels <= 4096 &&
           reply->model.outputChannels && reply->model.outputChannels <= 4096 &&
           muyu_ane_name_valid(reply->names.input) && muyu_ane_name_valid(reply->names.output) &&
           muyu_ane_name_valid(reply->names.procedure);
}

// Image programs use an interleaved BGRA input and one or more planar
// FP16 outputs. Keep their geometry separate from batched linear tensors.
enum { MuyuAneBGRA = 3 };
typedef struct {
    char name[MuyuAneNameBytes];
    uint32_t height, width, channels;
} MuyuAneImageTensor;

typedef struct {
    char procedure[MuyuAneNameBytes];
    uint32_t outputs;
    MuyuAneImageTensor input, output[MuyuAneImageOutputs];
} MuyuAneImageLayout;

// Usage 1 may preflight IOSurfaces before executing a native program.
// Usage 2 has an unrelated Unprepare operation at the same selector.
enum { MuyuAneMapRequest = 5, MuyuAneUnmapRequest = 6 };
typedef struct {
    uint32_t surface, symbol, reserved, direction;
    uint64_t extra;
} MuyuAneMapEntry;

typedef struct {
    MuyuAneMapEntry entries[128];
    uint64_t reserved, program;
    uint32_t count, procedure;
    uint64_t extra;
    uint64_t tag; // Caller-owned, varies between sessions. Echo without interpretation.
} MuyuAneMapRequestInfo;

static inline int muyu_ane_map_order(const MuyuAneMapRequestInfo *r, unsigned outputs,
                                     uint32_t *ids) {
    if (!r || !ids || !r->program || r->reserved || r->extra ||
        r->procedure || !outputs || outputs > MuyuAneImageOutputs || r->count != outputs + 1u) return 0;
    memset(ids, 0, (outputs + 1u) * sizeof(*ids));
    for (unsigned i = 0; i < r->count; ++i) {
        const MuyuAneMapEntry *e = &r->entries[i];
        if (!e->surface || e->reserved || e->extra) return 0;
        unsigned index;
        if (e->direction == 1 && !e->symbol) index = 0;
        else if (e->direction == 2 && e->symbol < outputs) index = 1 + e->symbol;
        else return 0;
        if (ids[index]) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (r->entries[j].surface == e->surface) return 0;
        ids[index] = e->surface;
    }
    return 1;
}

// Only keep IDs for the matching unmap. Execution always resolves fresh
// task-scoped references and never relies on this record for access.
typedef struct {
    uint64_t program;
    unsigned outputs;
    uint32_t ids[1 + MuyuAneImageOutputs];
} MuyuAneSurfaceSet;

static inline int muyu_ane_same_set(const MuyuAneSurfaceSet *set, const MuyuAneMapRequestInfo *r) {
    uint32_t ids[1 + MuyuAneImageOutputs];
    return set && r && set->program == r->program && muyu_ane_map_order(r, set->outputs, ids) &&
        !memcmp(ids, set->ids, (set->outputs + 1u) * sizeof(*ids));
}

static inline size_t muyu_ane_image_table_size(unsigned outputs) {
    return outputs && outputs <= MuyuAneImageOutputs
        ? (outputs + 1) * sizeof(MuyuAneBufferInfo) + sizeof(MuyuAneProcedureInfo) : 0;
}

static inline uint32_t muyu_ane_image_bytes(const MuyuAneImageTensor *t, int input) {
    if (!t || !t->height || !t->width || !t->channels || t->channels > 4096 ||
        t->height > 9999 || t->width > 9999 || !muyu_ane_name_valid(t->name))
        return 0;
    if (input && (t->channels != 4 || t->width > 2048 || t->height > 2048)) return 0;
    uint32_t row = input ? 4 * t->width : (2 * t->width + 63u) & ~63u;
    uint64_t bytes = (uint64_t)row * t->height * (input ? 1 : t->channels);
    return bytes <= 64u * 1024 * 1024 ? (uint32_t)bytes : 0;
}

static inline int muyu_ane_image_layout_valid(const MuyuAneImageLayout *layout) {
    if (!layout || !muyu_ane_image_table_size(layout->outputs) ||
        !muyu_ane_name_valid(layout->procedure) || !muyu_ane_image_bytes(&layout->input, 1)) return 0;
    uint64_t total = 0;
    for (unsigned i = 0; i < layout->outputs; ++i) {
        const MuyuAneImageTensor *t = &layout->output[i];
        uint32_t bytes = muyu_ane_image_bytes(t, 0);
        if (!bytes || (total += bytes) > 64u * 1024 * 1024 || !strcmp(t->name, layout->input.name)) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (!strcmp(t->name, layout->output[j].name)) return 0;
    }
    return 1;
}

// Caller provides an aligned allocation for exactly N+1 buffers followed
// by the procedure. No variable-sized descriptor is placed on the kernel stack.
static inline int muyu_ane_image_table(void *table, size_t size, const MuyuAneImageLayout *layout) {
    if (!table || ((uintptr_t)table & 3u) || !muyu_ane_image_layout_valid(layout) ||
        size != muyu_ane_image_table_size(layout->outputs)) return 0;
    memset(table, 0, size);
    uint8_t *buffers = (uint8_t *)table;
    MuyuAneProcedureInfo *proc = (MuyuAneProcedureInfo *)(buffers + (1 + layout->outputs) * sizeof(MuyuAneBufferInfo));
    memcpy(proc->name, layout->procedure, strlen(layout->procedure) + 1);
    proc->inputs = 1;
    proc->outputs = layout->outputs;
    for (unsigned i = 0; i <= layout->outputs; ++i) {
        const MuyuAneImageTensor *t = i ? &layout->output[i-1] : &layout->input;
        // Each direction stores parallel arrays of sizes, auxiliary
        // fields, names and layouts. Only a singleton is a packed record.
        unsigned n = i ? layout->outputs : 1, j = i ? i-1 : 0;
        uint8_t *base = buffers + (i ? sizeof(MuyuAneBufferInfo) : 0);
        uint32_t bytes = muyu_ane_image_bytes(t, !i);
        memcpy(base + j * sizeof(bytes), &bytes, sizeof(bytes));
        char *names = (char *)base + n * __builtin_offsetof(MuyuAneBufferInfo, name);
        memcpy(names + j * sizeof(((MuyuAneBufferInfo *)0)->name), t->name, strlen(t->name) + 1);
        uint8_t *desc = base + n * __builtin_offsetof(MuyuAneBufferInfo, layout)
                            + j * sizeof(((MuyuAneBufferInfo *)0)->layout);
        const uint32_t shape[] = {i ? (uint32_t)MuyuAneFP16 : (uint32_t)MuyuAneBGRA,
                                  1, t->channels, t->height, t->width, 1};
        uint32_t plane = i ? bytes / t->channels : bytes;
        const uint64_t strides[] = {bytes, plane, plane / t->height, i ? 2u : 4u, bytes};
        memcpy(desc, shape, sizeof(shape));
        memcpy(desc + 44, strides, sizeof(strides));
        if (i) proc->outputIndices[i-1] = i-1;
    }
    return 1;
}

// Opt-in automatic worker ABI. Legacy AutoTake never receives image jobs.
// MultiTake uses the same packet. For a load (program == 0) only,
// transaction identifies the replaceable slot. Frame transactions and
// program handles are unchanged. Older workers remain single-slot.
enum { MuyuAneImageTake = 0x107, MuyuAneLoadedImage = 0x108,
       MuyuAneMultiTake = 0x109, MuyuAneSlots = 3 };

// Guarded workers request publication exactly once, after computing and
// locking their destinations. Legacy MultiTake keeps its original contract.
enum { MuyuAneGuardedTake = 0x10d, MuyuAneBeginWrite = 0x10e, MuyuAneObservedTake = 0x10f };

static inline int muyu_ane_can_publish(const MuyuAneJob *job, uint64_t sequence,
                                       int guarded, int running) {
    return guarded && running && job->program && sequence && job->sequence == sequence;
}

static inline int muyu_ane_can_finish(const MuyuAneJob *job, const MuyuAneResult *result,
                                      int guarded, int running, int writing) {
    return job->program && job->sequence == result->sequence &&
        ((running && (!guarded || !result->calls)) || (guarded && writing));
}

// Core ML handles outlive a worker cache entry. Keep the wire ABI and
// resident graph budget independent of the number of open programs.
enum { MuyuAneHandles = 16 };

// Service-gate protected. Each caller keeps its record alive until it
// removes it, including on interruption, timeout or client disconnect.
typedef struct {
    const void *client;
    int cancelled;
} MuyuAneWaiter;
typedef struct {
    MuyuAneWaiter *entries[MuyuAneHandles];
    unsigned count;
} MuyuAneAdmission;

static inline int muyu_ane_enqueue(MuyuAneAdmission *q, MuyuAneWaiter *w) {
    if (!w->client || w->cancelled || q->count >= MuyuAneHandles) return 0;
    q->entries[q->count++] = w;
    return 1;
}

static inline int muyu_ane_turn(const MuyuAneAdmission *q, const MuyuAneWaiter *w, int idle) {
    return idle && q->count && q->entries[0] == w && !w->cancelled;
}

static inline void muyu_ane_leave(MuyuAneAdmission *q, const MuyuAneWaiter *w) {
    for (unsigned i=0; i<q->count; ++i) {
        if (q->entries[i] != w) continue;
        for (++i; i<q->count; ++i) q->entries[i-1] = q->entries[i];
        q->entries[--q->count] = NULL;
        return;
    }
}

static inline void muyu_ane_cancel(MuyuAneAdmission *q, const void *client) {
    for (unsigned i=0; i<q->count; ++i)
        if (!client || q->entries[i]->client == client) q->entries[i]->cancelled = 1;
}

typedef struct {
    uint64_t handle, worker, used;
} MuyuAneResident;

static inline unsigned muyu_ane_resident_slot(const MuyuAneResident *cache, uint64_t handle) {
    unsigned victim = 0;
    for (unsigned i = 0; i < MuyuAneSlots; ++i) {
        if (handle && cache[i].handle == handle) return i;
        if (!cache[i].handle || (cache[victim].handle && cache[i].used < cache[victim].used))
            victim = i;
    }
    return victim;
}

static inline unsigned muyu_ane_find_program(const uint64_t *ids, uint64_t program) {
    if (program)
        for (unsigned i = 0; i < MuyuAneSlots; ++i)
            if (ids[i] == program) return i;
    return MuyuAneSlots;
}
typedef struct {
    MuyuAneAutoJob base;
    MuyuAneImageJob image;
} MuyuAneImageDelivery;

// Only an explicitly observing, privileged guarded worker receives the
// immediate submitter of a tensor job. It may be a framework proxy. Never
// derive it from a client-supplied program path, transaction or user token.
typedef struct {
    uint64_t sequence;
    uint32_t pid, callback;
} MuyuAneOrigin;
typedef struct {
    MuyuAneImageDelivery payload;
    MuyuAneOrigin origin;
} MuyuAneObservedDelivery;

static inline int muyu_ane_origin_valid(MuyuAneOrigin origin, const MuyuAneJob *job) {
    return job && job->program && job->sequence && origin.sequence == job->sequence &&
           origin.pid && origin.pid <= INT32_MAX && origin.callback <= 1;
}

typedef struct {
    uint64_t sequence, program;
    char key[MuyuAneKeyBytes];
    MuyuAneImageLayout layout;
} MuyuAneImageReply;

static inline int muyu_ane_image_reply_valid(const MuyuAneAutoJob *load, const MuyuAneImageReply *reply) {
    return load && reply && !load->job.program && load->job.sequence &&
        load->job.sequence == reply->sequence && reply->program &&
        muyu_ane_key_valid(reply->key) && !memcmp(load->key, reply->key, MuyuAneKeyBytes) &&
        reply->layout.outputs > 1 && muyu_ane_image_layout_valid(&reply->layout);
}

// Core ML may submit output ports in dictionary order. Resolve the complete
// permutation before the driver retains any surfaces or publishes a job.
static inline int muyu_ane_image_symbols(const MuyuAneFrame *f, unsigned outputs,
                                         uint32_t ordered[MuyuAneImageOutputs]) {
    if (!f || !f->program || f->procedure || f->inputs != 1 ||
        outputs < 2 || outputs > MuyuAneImageOutputs || f->outputs != outputs) return 0;
    if (f->symbols[0]) return 0;
    uint32_t seen = 0;
    for (unsigned i = 0; i <= outputs; ++i) {
        if (!f->surfaces[i]) return 0;
        if (i) {
            uint32_t symbol = f->symbols[i];
            if (symbol >= outputs || (seen & (1u << symbol))) return 0;
            seen |= 1u << symbol;
            if (ordered) ordered[symbol] = f->surfaces[i];
        }
        for (unsigned j = 0; j < i; ++j)
            if (f->surfaces[j] == f->surfaces[i]) return 0;
    }
    return 1;
}

static inline int muyu_ane_image_frame_ports(const MuyuAneFrame *f, unsigned outputs,
                                             uint32_t ordered[MuyuAneImageOutputs]) {
    return f && !f->events && muyu_ane_image_symbols(f, outputs, ordered);
}

// Copy only the counts and the first signal record from the submitting
// task. The ABI reserves 64 48-byte records for input dependencies.
enum { MuyuAneSignalOffset = 8 + 64 * 48, MuyuAneCallbackWords = 13 };
typedef struct { uint32_t waits, signals; } MuyuAneEventCounts;
typedef struct { uint32_t port, kind; uint64_t value; } MuyuAneSignal;
static inline int muyu_ane_signal_valid(MuyuAneSignal signal) {
    return signal.port && !signal.kind && signal.value;
}
static inline int muyu_ane_single_signal(uint64_t address, MuyuAneEventCounts counts) {
    return address && !(address & 7) && address <= UINT64_MAX - MuyuAneSignalOffset - sizeof(MuyuAneSignal) &&
           !counts.waits && counts.signals == 1;
}

// An ordinary tensor graph has two distinct, symbol-zero surfaces. The
// driver has already copied the event header from the submitting task.
// An empty list needs only normal IOKit completion. Never drop a wait or
// accept a non-empty signal list on the synchronous path.
static inline int muyu_ane_tensor_frame(const MuyuAneFrame *f, uint64_t sync,
                                        MuyuAneEventCounts counts) {
    if (!muyu_ane_pair_valid(f) || sync > 1 || counts.waits) return 0;
    if (counts.signals) return !sync && muyu_ane_single_signal(f->events, counts);
    return !(f->events & 7) && f->events <= UINT64_MAX - sizeof(counts);
}

// A preflight identifies the exact program and the ordered input/output
// pair. In either case the driver must reacquire both current-task rights.
static inline int muyu_ane_tensor_binding(const MuyuAneSurfaceSet *set, const MuyuAneFrame *f) {
    if (!set || !muyu_ane_pair_valid(f)) return 0;
    if (!set->program) return !set->outputs && !set->ids[0] && !set->ids[1];
    return set->program == f->program && set->outputs == 1 &&
           set->ids[0] == f->surfaces[0] && set->ids[1] == f->surfaces[1];
}

static inline void muyu_ane_completion_words(uint64_t program, uint64_t transaction, uint64_t *out) {
    const uint64_t words[MuyuAneCallbackWords] = {
        // The receiver indexes by transaction first. The two identifiers
        // use opposite word order in this notification.
        0, (uint32_t)transaction, transaction >> 32, program >> 32, (uint32_t)program,
        3, 2, 0, 4, 0, 0, 0, 0
    };
    memcpy(out, words, sizeof(words));
}

// Match the prepared set by symbol, independent of dictionary order.
// The caller still acquires current-task surface references for the frame.
static inline int muyu_ane_mapped_image_matches(const MuyuAneSurfaceSet *set,
                                               const MuyuAneFrame *f, const uint32_t *ordered) {
    return set && f && ordered && f->program && f->program == set->program &&
        f->inputs == 1 && f->outputs >= 2 && f->outputs <= MuyuAneImageOutputs &&
        f->outputs == set->outputs && f->surfaces[0] == set->ids[0] &&
        !memcmp(ordered, set->ids + 1, sizeof(*ordered) * f->outputs);
}

static inline int muyu_ane_image_frame_valid(const MuyuAneFrame *f, unsigned outputs) {
    return muyu_ane_image_frame_ports(f, outputs, NULL);
}

// Orientation HWX v9 has one procedure per enumerated width in lexical
// order. Each owns a pair of inputs and a single output. For frame
// deliveries only, base.key[0] carries procedure + 1 (zero for images).
enum { MuyuAneLoadedOrientation = 0x10a, MuyuAneLoadedLatin = 0x10b, MuyuAneOrientCount = 22 };
typedef struct {
    uint64_t sequence, program;
    char key[MuyuAneKeyBytes];
} MuyuAneOrientReply;

static inline unsigned muyu_ane_orient_width(unsigned p) {
    static const uint16_t widths[] = {1024,128,1280,1536,1792,192,2048,2304,256,2560,2816,
                                      320,384,448,512,576,640,704,768,832,896,960};
    return p < MuyuAneOrientCount ? widths[p] : 0;
}

// Espresso runs only the convolutional prefix of the CJ graph on ANE.
// The first procedure is the default, then the lexical configuration names.
enum { MuyuAneLoadedCJ = 0x10c, MuyuAneCJCount = 61, MuyuAneCJChannels = 192 };
static inline unsigned muyu_ane_cj_width(unsigned p) {
    static const uint16_t widths[] = {
        100,1000,100,1050,1100,1150,1200,1250,1300,1350,1400,1450,1500,150,1550,1600,
        1650,1700,1750,1800,1850,1900,1950,2000,200,2050,2100,2150,2200,2250,2300,
        2350,2400,2450,2500,250,2550,2600,2650,2700,2750,2800,2850,2900,2950,3000,
        300,350,400,450,500,550,600,650,700,750,800,850,900,950,9
    };
    return p < sizeof(widths)/sizeof(widths[0]) ? widths[p] : 0;
}
static inline unsigned muyu_ane_cj_bytes(unsigned p, unsigned slot) {
    unsigned w = muyu_ane_cj_width(p);
    if (slot > 1) return 0;
    return slot ? 4*((w+3)/4)*384 : 4*32*((w+31)/32)*64;
}

static inline uint32_t muyu_ane_orient_bytes(unsigned p, unsigned slot, unsigned classes) {
    if (classes == MuyuAneCJChannels) return muyu_ane_cj_bytes(p,slot);
    unsigned w = muyu_ane_orient_width(p);
    if (!w || slot > 2 || (classes != 34 && classes != 439)) return 0;
    return slot == 0 ? w*256 : slot == 1 ? 1280000u : w*(classes == 34 ? 128 : 896);
}

static inline size_t muyu_ane_orient_table_size(void) {
    return MuyuAneOrientCount * (3*sizeof(MuyuAneBufferInfo) + sizeof(MuyuAneProcedureInfo));
}

static inline int muyu_ane_orient_table(void *table, size_t size, unsigned classes) {
    if (classes != 34 && classes != 439) return 0;
    if (!table || ((uintptr_t)table & 3u) || size != muyu_ane_orient_table_size()) return 0;
    memset(table,0,size);
    uint8_t *base = (uint8_t *)table;
    MuyuAneProcedureInfo *procedures = (MuyuAneProcedureInfo *)(base + 3*MuyuAneOrientCount*sizeof(MuyuAneBufferInfo));
    for (unsigned p = 0; p < MuyuAneOrientCount; ++p) {
        MuyuAneProcedureInfo *proc = procedures + p;
        unsigned w = muyu_ane_orient_width(p);
        memcpy(proc->name,"main_ane_",9);
        for (unsigned i = w >= 1000 ? 13 : 12, x = w; x; x /= 10)
            proc->name[--i] = (char)('0' + x%10);
        proc->index = p;
        proc->inputs = 2;
        proc->outputs = 1;
        proc->inputIndices[0] = 2*p;
        proc->inputIndices[1] = 2*p+1;
        proc->outputIndices[0] = p;
        for (unsigned j = 0; j < 3; ++j) {
            const char *name = j == 0 ? "img_input" : j == 1 ? "pe_pe_to_fp16" : "output_label_prob_map_ane@output";
            unsigned n = j == 2 ? MuyuAneOrientCount : 2*MuyuAneOrientCount;
            unsigned idx = j == 2 ? p : 2*p+j;
            uint8_t *group = base + (j == 2 ? 2*MuyuAneOrientCount*sizeof(MuyuAneBufferInfo) : 0);
            uint32_t bytes = muyu_ane_orient_bytes(p,j,classes);
            memcpy(group + 4*idx,&bytes,4);
            memcpy(group + n*__builtin_offsetof(MuyuAneBufferInfo,name) + idx*512,name,strlen(name)+1);
            uint8_t *desc = group + n*__builtin_offsetof(MuyuAneBufferInfo,layout) + idx*104;
            uint32_t shape[][6] = {{5,4,1,32,w,1},{5,1,5000,1,128,1},{5,1,4,w/4,classes,1}};
            uint32_t sample = bytes / shape[j][1], plane = sample / shape[j][2];
            uint64_t strides[] = {sample,plane,plane/shape[j][3],2,sample};
            memcpy(desc,shape[j],sizeof(shape[j]));
            memcpy(desc+44,strides,sizeof(strides));
        }
    }
    return 1;
}

static inline int muyu_ane_orient_ids(unsigned p, const uint32_t *symbols, const uint32_t *surfaces,
                                      uint32_t *ids) {
    if (p >= MuyuAneOrientCount || !symbols || !surfaces || !ids || !surfaces[0] || !surfaces[1] ||
        !surfaces[2] || surfaces[0] == surfaces[1] || surfaces[0] == surfaces[2] || surfaces[1] == surfaces[2])
        return 0;
    const unsigned first = 2*p;
    if (symbols[2] != p || symbols[0] < first || symbols[0] > first+1 ||
        symbols[1] < first || symbols[1] > first+1 || symbols[1] == symbols[0]) return 0;
    ids[0] = surfaces[symbols[0] - first];
    ids[1] = surfaces[symbols[1] - first];
    ids[2] = surfaces[2];
    return 1;
}

static inline int muyu_ane_orient_map(const MuyuAneMapRequestInfo *r, uint32_t *ids, unsigned *procedure) {
    if (!r || !ids || !procedure || !r->program || r->reserved || r->extra || r->count != 3) return 0;
    unsigned n = 0, m = 0;
    uint32_t symbols[3] = {}, surfaces[3] = {};
    for (unsigned i = 0; i < 3; ++i) {
        const MuyuAneMapEntry *e = r->entries+i;
        if (e->reserved || e->extra) return 0;
        unsigned j;
        if (e->direction == 1 && n < 2) j = n++;
        else if (e->direction == 2 && !m) { j = 2; m = 1; }
        else return 0;
        symbols[j] = e->symbol;
        surfaces[j] = e->surface;
    }
    *procedure = r->procedure;
    return muyu_ane_orient_ids(*procedure,symbols,surfaces,ids);
}

static inline size_t muyu_ane_cj_table_size(void) {
    return MuyuAneCJCount*(2*sizeof(MuyuAneBufferInfo)+sizeof(MuyuAneProcedureInfo));
}
static inline int muyu_ane_cj_table(void *table, size_t size) {
    if (!table || ((uintptr_t)table & 3u) || size != muyu_ane_cj_table_size()) return 0;
    memset(table,0,size);
    const unsigned n = MuyuAneCJCount;
    uint8_t *base = (uint8_t *)table;
    MuyuAneProcedureInfo *proc = (MuyuAneProcedureInfo *)(base+2*n*sizeof(MuyuAneBufferInfo));
    for (unsigned p=0; p<n; ++p) {
        unsigned w = muyu_ane_cj_width(p);
        if (!p) memcpy(proc[p].name,"0@default",10);
        else {
            const char prefix[] = "0@img_input_1_4_1_32_";
            memcpy(proc[p].name,prefix,sizeof(prefix)-1);
            unsigned i = sizeof(prefix)-1 + (w>=1000 ? 4 : w>=100 ? 3 : 1);
            proc[p].name[i] = '_';
            for (unsigned x=w; x; x/=10) proc[p].name[--i] = (char)('0'+x%10);
        }
        proc[p].index = proc[p].inputIndices[0] = proc[p].outputIndices[0] = p;
        proc[p].inputs = proc[p].outputs = 1;
        for (unsigned j=0; j<2; ++j) {
            uint8_t *group = base + j*n*sizeof(MuyuAneBufferInfo);
            const char *name = j ? "output.3@output" : "img_input";
            uint32_t bytes = muyu_ane_cj_bytes(p,j);
            memcpy(group+4*p,&bytes,4);
            memcpy(group+n*__builtin_offsetof(MuyuAneBufferInfo,name)+512*p,name,strlen(name)+1);
            uint8_t *desc = group+n*__builtin_offsetof(MuyuAneBufferInfo,layout)+104*p;
            uint32_t shape[] = {5,4,1,j ? w/4 : 32u,j ? 192u : w,1};
            uint64_t strides[] = {bytes/4,bytes/4,j ? 384u : bytes/128,2,bytes/4};
            memcpy(desc,shape,sizeof(shape));
            memcpy(desc+44,strides,sizeof(strides));
        }
    }
    return 1;
}

static inline int muyu_ane_cj_ids(unsigned p, const uint32_t *symbols, const uint32_t *surfaces, uint32_t *ids) {
    if (p >= MuyuAneCJCount || !symbols || !surfaces || !ids || symbols[0]!=p || symbols[1]!=p ||
        !surfaces[0] || !surfaces[1] || surfaces[0]==surfaces[1]) return 0;
    ids[0]=surfaces[0]; ids[1]=surfaces[1]; ids[2]=0;
    return 1;
}
// A synchronous CJ request can carry an allocated but empty event list.
// Counts must have been copied from the submitting task before taking the gate.
// A real signal is only supported on the callback path.
static inline int muyu_ane_sequence_frame(const MuyuAneFrame *f, unsigned channels, uint64_t mode,
                                          MuyuAneEventCounts counts, uint32_t *ids) {
    if (!f || !f->program || mode > 1 || f->outputs != 1 || counts.waits) return 0;
    const int cj = channels == MuyuAneCJChannels;
    if (!cj && channels != 34 && channels != 439) return 0;
    if (f->events && ((f->events & 7) || f->events > UINT64_MAX-sizeof(counts))) return 0;
    if (counts.signals) {
        if (mode || !muyu_ane_single_signal(f->events,counts)) return 0;
    } else if (!cj && (!mode || f->events)) return 0;
    return cj ? f->inputs == 1 && muyu_ane_cj_ids(f->procedure,f->symbols,f->surfaces,ids) :
                f->inputs == 2 && muyu_ane_orient_ids(f->procedure,f->symbols,f->surfaces,ids);
}

static inline int muyu_ane_sequence_map(const MuyuAneMapRequestInfo *r, uint32_t *ids,
                                         unsigned *procedure, unsigned channels) {
    if (channels != MuyuAneCJChannels) return muyu_ane_orient_map(r,ids,procedure);
    if (!r || !procedure || !r->program || r->reserved || r->extra || r->count != 2) return 0;
    uint32_t symbols[2] = {}, surfaces[2] = {};
    for (unsigned i=0; i<2; ++i) {
        const MuyuAneMapEntry *e = r->entries+i;
        if (e->reserved || e->extra || e->direction<1 || e->direction>2) return 0;
        surfaces[e->direction-1]=e->surface;
        symbols[e->direction-1]=e->symbol;
    }
    *procedure=r->procedure;
    return muyu_ane_cj_ids(*procedure,symbols,surfaces,ids);
}
