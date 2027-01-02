// SPDX-License-Identifier: BSD-2-Clause-Patent
// One stream, two plans, explicit HAL session close on each change. No
// fallback: report "unavailable" when the requested engine cannot be reached.
#include "muyu_cdsprpc.h"
#include "muyu_dense3.h"
#include "muyu_dense3_fixture.h"
#include "dense3_accounting.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { Repetitions = 16, Warm = 4 };
static int idle(const MuyuCdspStatus *s) {
    return !s->active_contexts && !s->active_buffers && !s->active_invokes && !s->mapped_bytes;
}
static int64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    return (int64_t)t.tv_sec * INT64_C(1000000000) + t.tv_nsec;
}
static uint64_t checksum(const uint16_t *v) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (unsigned i = 0; i < MuyuDense3Outputs; ++i)
        h = (h ^ v[i]) * UINT64_C(1099511628211);
    return h;
}
typedef struct {
    uint16_t x[MuyuDense3Inputs], y[MuyuDense3Outputs], matrix[MuyuDense3Coefficients], bias[MuyuDense3Width];
} Tensors;
typedef struct {
    uint32_t seed, completed;
    int64_t setup_ns, first_ns, close_ns, times[Repetitions];
    uint64_t hash, work;
    int close_status;
} Trial;

static int run_seed(Trial *run, const char *module, int smoke) {
    Tensors *data = calloc(1, sizeof *data);
    if (!data) return -ENOMEM;
    muyu_dense3_fixture(run->seed, data->x, data->matrix);
    MuyuDense3Layer layers[3] = {0};
    for (unsigned i = 0; i < 3; ++i) {
        unsigned n = i == 2 ? MuyuDense3Last : MuyuDense3Width;
        layers[i] = (MuyuDense3Layer){data->matrix + i*MuyuDense3Width*MuyuDense3Width,
                                      data->bias, n*MuyuDense3Width, n};
    }
    const int64_t begin = now_ns();
    MuyuDense3Plan *plan = muyu_dense3_prepare(layers);
    run->setup_ns = now_ns() - begin;
    if (!plan) {
        free(data);
        return -EINVAL;
    }
    MuyuNpuBatch *session = NULL;
    int rc = 0;
    unsigned warm = smoke ? 1 : Warm, count = smoke ? 2 : Repetitions;
    for (unsigned i = 0; i < warm + count; ++i) {
        uint64_t work = 0;
        memset(data->y, 0xff, sizeof data->y);
        const int64_t t0 = now_ns();
        // The production API validates the sequence, per-layer product
        // counts and every FP16 output with a separate exact CPU reference.
        rc = muyu_dense3_predict(&session, module, plan, data->x, MuyuDense3Inputs,
                                data->y, MuyuDense3Outputs, &work);
        const int64_t ns = now_ns() - t0;
        if (rc) break;
        uint64_t hash = checksum(data->y);
        if (t0 < 0 || ns <= 0 || !work || (i && (hash != run->hash || work != run->work))) {
            rc = -EILSEQ;
            break;
        }
        run->hash = hash;
        run->work = work;
        if (!i) run->first_ns = ns;
        if (i >= warm) run->times[run->completed++] = ns;
    }
    int64_t release = now_ns();
    run->close_status = muyu_npu_end_batch(&session);
    run->close_ns = now_ns() - release;
    muyu_dense3_free(plan);
    free(data);
    if (session || run->close_status || release < 0 || run->close_ns < 0) return -EIO;
    return rc;
}

static Dense3Counters counters(MuyuCdspStats stats) {
    Dense3Counters snapshot = {.driver = stats, .rpc = muyu_npu_batch_rpcs(),
                               .exits = muyu_npu_clean_batch_exits()};
    muyu_cdsp_retry_counts(&snapshot.listener_retries, &snapshot.remote_retries);
    return snapshot;
}

int muyu_dense3_device_probe(const char *module, int smoke) {
    if (!module || !module[0]) return 2;
    MuyuCdspStatus status = {0};
    MuyuCdspStats before = {0}, after = {0};
    int rc = muyu_cdsp_query_status(NULL,&status,&before);
    if (!rc && (status.boot_state != MuyuCdspBootReady || !(status.flags & MUYU_CDSP_STATUS_FLAG_HMX_PRESENT)
                || !(status.flags & MUYU_CDSP_STATUS_FLAG_GLINK_UP) || status.vtcm_size_bytes < MuyuDense3Vtcm))
        rc = -ENODEV;
    if (!rc && !idle(&status)) rc = -EBUSY;
    if (rc) {
        printf("{\"result\":\"unavailable\",\"status\":%d,\"boot_state\":%u,\"flags\":%u,"
               "\"active_contexts\":%u,\"active_invokes\":%u,\"hmx_proven\":false}\n",
               rc,status.boot_state,status.flags,status.active_contexts,status.active_invokes);
        return 3;
    }
    Dense3Counters initial = counters(before);
    Trial runs[2] = {{.seed=735u},{.seed=8635u}};
    for (unsigned i = 0; !rc && i < 2; ++i) rc = run_seed(runs+i,module,smoke);
    int query = muyu_cdsp_query_status(NULL,&status,&after);
    Dense3Counters final = counters(after);
    const uint64_t expected = 2 * (smoke ? 3u : Warm + Repetitions);
    const Dense3Delta d = query ? (Dense3Delta){0} : dense3_delta(&initial, &final, expected);
    if (!rc && (query || status.boot_state != MuyuCdspBootReady || !idle(&status) ||
                after.fault_count != before.fault_count || after.invoke_ok < before.invoke_ok ||
                after.invoke_ok - before.invoke_ok < runs[0].completed + runs[1].completed ||
                after.mmap_total < before.mmap_total || after.munmap_total < before.munmap_total ||
                after.mmap_total - before.mmap_total != after.munmap_total - before.munmap_total ||
                runs[0].hash == runs[1].hash)) rc = -EIO;
#ifdef MUYU_CDSP_HOST_MOCK
    const char *backend = "mock", *proven = "false";
    const bool transport_clean = false;
#else
    const char *backend = "cdsp-hmx", *proven = rc ? "false" : "true";
    const bool transport_clean = !rc && d.clean;
#endif
    printf("{\"result\":\"%s\",\"status\":%d,\"backend\":\"%s\",\"hmx_proven\":%s,"
           "\"smoke\":%s,\"post_query\":%d,\"idle_after\":%s,\"calls_before\":%" PRIu64
           ",\"calls_after\":%" PRIu64 ",\"samples_include_reference\":true,\"seeds\":[",
           rc ? "failed" : "verified", rc, backend, proven, smoke ? "true":"false",query,
           !query && idle(&status) ? "true":"false",before.invoke_ok,after.invoke_ok);
    for (unsigned i=0; i<2; ++i) {
        Trial *r = runs+i;
        printf("%s{\"seed\":%u,\"setup_ns\":%" PRId64 ",\"first_ns\":%" PRId64
               ",\"close_status\":%d,\"close_ns\":%" PRId64 ",\"hash\":\"%016" PRIx64
               "\",\"products_per_inference\":%" PRIu64 ",\"wall_ns\":[",
               i ? "," : "",r->seed,r->setup_ns,r->first_ns,r->close_status,r->close_ns,r->hash,r->work);
        for (unsigned j=0;j<r->completed;++j) printf("%s%" PRId64, j ? "," : "",r->times[j]);
        printf("]}");
    }
    printf("],\"transport_clean\":%s,\"accounting\":", transport_clean ? "true" : "false");
    if (!d.comparable) {
        puts("null}");
    } else {
        printf("{\"total\":%" PRIu64 ",\"ok\":%" PRIu64 ",\"nonzero\":%" PRIu64
               ",\"faults\":%" PRIu64 ",\"gate_rejections\":%" PRIu64
               ",\"maps\":%" PRIu64 ",\"unmaps\":%" PRIu64 ",\"predictions\":%" PRIu64
               ",\"clean_exits\":%" PRIu64 ",\"listener_retries\":%" PRIu64
               ",\"remote_retries\":%" PRIu64 ",\"balanced\":%s,\"unmatched_nonzero\":",
               d.total,d.ok,d.nonzero,d.faults,d.rejections,d.maps,d.unmaps,d.rpc,d.exits,
               d.listener_retries,d.remote_retries,d.balanced ? "true" : "false");
        if (d.classified) printf("%" PRIu64, d.unmatched);
        else printf("null");
        puts("}}");
    }
    return rc ? 4 : 0;
}

#ifdef MUYU_DENSE3_TEST_MAIN
#include "dense3_mock.h"
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    dense3_mock_begin();
    int rc = muyu_dense3_device_probe(argv[1],1);
    dense3_mock_end();
    return rc;
}
#endif
