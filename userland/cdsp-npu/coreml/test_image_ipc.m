// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "test_image_ipc.h"
#include "muyu_npu_graph.h"
#include <mach/mach.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
enum { Ready = 3101, Frame = 3102, Done = 3103 };

typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t ports[1 + MuyuAneImageOutputs];
    mach_msg_max_trailer_t trailer;
} FrameMessage;

typedef struct {
    mach_msg_header_t header;
    MuyuAneResult result;
    mach_msg_max_trailer_t trailer;
} Notice;

static mach_port_t newInbox(void) {
    mach_port_t port = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port))
        return MACH_PORT_NULL;
    return port;
}

static BOOL receiveMessage(mach_port_t inbox, mach_msg_header_t *msg, unsigned capacity, unsigned ms) {
    mach_msg_return_t rc = mach_msg(msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, capacity,
                                    inbox, ms, MACH_PORT_NULL);
    if (rc) fprintf(stderr, "receive failed 0x%x\n", rc);
    return rc == MACH_MSG_SUCCESS;
}

static BOOL sendMessage(mach_msg_header_t *msg) {
    mach_msg_return_t rc = mach_msg(msg, MACH_SEND_MSG | MACH_SEND_TIMEOUT, msg->msgh_size,
                                    0, MACH_PORT_NULL, 1000, MACH_PORT_NULL);
    if (rc) fprintf(stderr, "send failed 0x%x\n", rc);
    return rc == MACH_MSG_SUCCESS;
}

static unsigned frameBytes(unsigned count) {
    return offsetof(FrameMessage, ports) + count * sizeof(mach_msg_port_descriptor_t);
}

// Only this short-lived test pair uses an inherited rendezvous port.
// The worker never accepts filenames, modules or model bytes from IPC.
static int runChild(MuyuImageGraph *graph, NSData *header, mach_port_t parent, mach_port_t inbox) {
    Notice ready = {.header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND),
                               .msgh_size = sizeof(mach_msg_header_t), .msgh_remote_port = parent,
                               .msgh_local_port = inbox, .msgh_id = Ready}};
    if (!sendMessage(&ready.header)) return 20;
    FrameMessage f = {0};
    if (!receiveMessage(inbox, &f.header, sizeof(f), 5000)) return 21;
    unsigned count = (unsigned)graph.outputs.count + 1;
    BOOL valid = f.header.msgh_id == Frame && (f.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
                 !f.header.msgh_remote_port && count <= 1 + MuyuAneImageOutputs &&
                 f.header.msgh_size == frameBytes(count) && f.body.msgh_descriptor_count == count;
    for (unsigned i = 0; valid && i < count; ++i)
        valid = f.ports[i].type == MACH_MSG_PORT_DESCRIPTOR &&
                f.ports[i].disposition == MACH_MSG_TYPE_PORT_SEND && MACH_PORT_VALID(f.ports[i].name);
    if (!valid) {
        mach_msg_destroy(&f.header);
        return 22;
    }
    MuyuAneImageJob job = {.sequence = Frame, .program = 1, .outputCount = count - 1, .input = f.ports[0].name};
    for (unsigned i = 1; i < count; ++i)
        job.outputs[i-1] = f.ports[i].name;
    NSError *error = nil;
#ifdef MUYU_CDSP_HOST_MOCK
    MuyuNpuBatch **slot = NULL;
#else
    MuyuNpuBatch *batch = NULL, **slot = &batch;
#endif
    MuyuAneResult result = MuyuConsumeImageJob(&job, 1, graph, header, slot, &error, nil);
#ifndef MUYU_CDSP_HOST_MOCK
    if (muyu_npu_end_batch(slot)) result.calls = 0;
#endif
    if (!result.calls)
        fprintf(stderr, "worker failed: %s\n", error.description.UTF8String ?: "surface or session");
    Notice done = {.header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                              .msgh_size = offsetof(Notice, trailer), .msgh_remote_port = parent,
                              .msgh_id = Done}, .result = result};
    return sendMessage(&done.header) && result.calls ? 0 : 23;
}

int MuyuImageChild(MuyuImageGraph *graph, NSData *header) {
    mach_port_array_t ports = NULL;
    mach_msg_type_number_t count = 0;
    if (mach_ports_lookup(mach_task_self(), &ports, &count)) return 24;
    mach_port_t inbox = newInbox();
    int status = 25;
    if (inbox && count && MACH_PORT_VALID(ports[0]))
        status = runChild(graph, header, ports[0], inbox);
    if (inbox) mach_port_mod_refs(mach_task_self(), inbox, MACH_PORT_RIGHT_RECEIVE, -1);
    for (unsigned i = 0; i < count; ++i)
        if (ports[i]) mach_port_deallocate(mach_task_self(), ports[i]);
    if (count) vm_deallocate(mach_task_self(), (vm_address_t)ports, count * sizeof(*ports));
    return status;
}

static BOOL exchange(mach_port_t inbox, IOSurface *input, NSArray<IOSurface *> *outputs, uint64_t *calls) {
    Notice ready = {0};
    if (!receiveMessage(inbox, &ready.header, sizeof(ready), 5000)) return NO;
    if (ready.header.msgh_id != Ready || ready.header.msgh_size != sizeof(mach_msg_header_t) ||
        (ready.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) || !MACH_PORT_VALID(ready.header.msgh_remote_port)) {
        mach_msg_destroy(&ready.header);
        return NO;
    }
    unsigned count = (unsigned)outputs.count + 1;
    FrameMessage frame = {.header = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                                     .msgh_size = frameBytes(count), .msgh_id = Frame,
                                     .msgh_remote_port = ready.header.msgh_remote_port},
                          .body = {.msgh_descriptor_count = count}};
    BOOL valid = YES;
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    for (unsigned i = 0; i < count; ++i) {
        IOSurface *s = i ? outputs[i-1] : input;
        mach_port_t right = IOSurfaceCreateMachPort((__bridge IOSurfaceRef)s);
        if (!MACH_PORT_VALID(right)) { valid = NO; break; }
        frame.ports[i] = (mach_msg_port_descriptor_t){.name = right, .disposition = MACH_MSG_TYPE_COPY_SEND,
                                                      .type = MACH_MSG_PORT_DESCRIPTOR};
    }
    BOOL sent = valid && sendMessage(&frame.header);
    for (unsigned i = 0; i < count; ++i)
        if (frame.ports[i].name) mach_port_deallocate(mach_task_self(), frame.ports[i].name);
    mach_port_deallocate(mach_task_self(), ready.header.msgh_remote_port);
    Notice done = {0};
#ifdef MUYU_CDSP_HOST_MOCK
    unsigned timeout = 120000;
#else
    unsigned timeout = 15000;
#endif
    if (!sent || !receiveMessage(inbox, &done.header, sizeof(done), timeout)) return NO;
    uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC) - start;
    if (done.header.msgh_id != Done || done.header.msgh_size != offsetof(Notice, trailer) ||
        (done.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) || done.header.msgh_remote_port ||
        done.result.sequence != Frame || !done.result.calls) {
        mach_msg_destroy(&done.header);
        return NO;
    }
    *calls = done.result.calls;
    printf("IPC rights=%u frame=%.3f s\n", count, elapsed / 1e9);
    return elapsed <= (uint64_t)timeout * 1000000;
}

BOOL MuyuImageParent(char **argv, IOSurface *input, NSArray<IOSurface *> *outputs, uint64_t *calls) {
    if (!outputs.count || outputs.count > MuyuAneImageOutputs) return NO;
    mach_port_t inbox = newInbox();
    if (!inbox) return NO;
    BOOL ok = NO;
    if (!mach_port_insert_right(mach_task_self(), inbox, inbox, MACH_MSG_TYPE_MAKE_SEND)) {
        if (!mach_ports_register(mach_task_self(), &inbox, 1)) {
            // Preserve the optional source pair so the child checks its own snapshot.
            char *args[] = {argv[0], argv[1], argv[2], "--worker", "--ipc", NULL, NULL, NULL, NULL};
            if (argv[5]) {
                args[5] = argv[5];
                args[6] = argv[6];
                args[7] = argv[7];
            }
            pid_t child = 0;
            int rc = posix_spawn(&child, argv[0], NULL, NULL, args, environ);
            mach_ports_register(mach_task_self(), NULL, 0);
            if (!rc) {
                ok = exchange(inbox, input, outputs, calls);
                int status;
                pid_t pid;
                do { pid = waitpid(child, &status, 0); } while (pid == -1 && errno == EINTR);
                ok = ok && pid == child && WIFEXITED(status) && !WEXITSTATUS(status);
                printf("parent=%d worker=%d status=%d\n", getpid(), child, pid == child ? status : -1);
            }
        }
        mach_port_deallocate(mach_task_self(), inbox);
    }
    mach_port_mod_refs(mach_task_self(), inbox, MACH_PORT_RIGHT_RECEIVE, -1);
    return ok;
}
