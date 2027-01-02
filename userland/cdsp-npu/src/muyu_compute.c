// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "MuyuCdspCore.h"
#include "muyu_cdsprpc.h"
#include "hmx_split.h"
#include <stdio.h>
#include <unistd.h>
#include <time.h>
#include <stdatomic.h>
#include <string.h>
#include <pthread.h>

#include "muyu_compute_internal.h"
#include "muyu_compute.h"
#include "muyu_dense3.h"
#include "muyu_dense3_reference.h"
#include "muyu_dense3_ordered.h"
#include "muyu_dense3_pack.h"
#include "muyu_npu_graph.h"
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#define URI "file:///" MODULE "?muyu_vector_handle_invoke&_modver=1.0"

typedef enum { VectorModule, DenseModule, OrderedModule, CompactModule } ModuleKind;

typedef struct {
    muyu_cdsp_session_t *session;
    unsigned char image[32768];
    size_t size, pos;
    muyu_cdsp_buf_t elf, heap;
    ModuleKind kind;
    int leased, released, listener_failed, listener_rc;
} Loader;
static uint32_t get32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static void put32(unsigned char *p, uint32_t v) { memcpy(p, &v, 4); }

// Serve only the preloaded ELF. No DSP-supplied path reaches the host filesystem.
static int respond(Loader *l, muyu_cdsp_request_t q, unsigned char *in, unsigned char *out,
                   uint32_t *written) {
    const char *file = l->kind == CompactModule ? "./" MUYU_DENSE3_COMPACT_MODULE
                       : l->kind == OrderedModule ? "./" MUYU_DENSE3_STEP_MODULE
                       : l->kind == DenseModule ? "./" MUYU_DENSE3_MODULE : "./" MODULE;
    size_t file_bytes = strlen(file)+1;
    unsigned ni = MUYU_RPC_SC_INBUFS(q.sc), no = MUYU_RPC_SC_OUTBUFS(q.sc);
    unsigned char *a[5] = {0}, *b[2] = {0};
    uint32_t z[5] = {0}, y[2] = {0}, off = 0, used = 0;
    if (ni > 5 || no > 2 || (q.sc & 255))
        return 20;
    for (unsigned i = 0; i < ni; i++) {
        if (off + 4 > q.size)
            return 14;
        z[i] = get32(in + off);
        off += 4;
        if (z[i])
            off = (off + 7) & ~7u;
        if (off > q.size || z[i] > q.size - off)
            return 14;
        a[i] = in + off;
        off += z[i];
    }
    if (off + 4 * no > q.size)
        return 14;
    for (unsigned i = 0; i < no; i++) {
        y[i] = get32(in + off);
        off += 4;
        if (used + 4 > 56000)
            return 14;
        put32(out + used, y[i]);
        used += 4;
        if (y[i])
            used = (used + 7) & ~7u;
        if (used > 56000 || y[i] > 56000 - used)
            return 14;
        b[i] = out + used;
        used += y[i];
    }
    if (q.handle == 56 && q.sc == 0x02010100 && z[0] == 32 && y[0] == 16 && get32(a[0] + 8) == 0x1000 &&
        get32(a[0] + 24) == l->heap.size && !get32(a[0] + 28) && l->heap.buf_id && !l->leased) {
        memcpy(b[0] + 8, &l->heap.dsp_va, 8);
        l->leased = 1;
        l->released = 0;
        *written = used;
        return 0;
    }
    if (q.handle == 56 && q.sc == 0x03010000 && z[0] == 16 && l->leased &&
        !memcmp(a[0], &l->heap.dsp_va, 8) && get32(a[0] + 8) == l->heap.size && !get32(a[0] + 12)) {
        l->leased = 0;
        l->released = 1;
        return 0;
    }
    if (!q.handle && q.sc == 0x20200 && z[1] == 9 && !memcmp(a[1], "apps_mem", 9) && y[0] == 8) {
        put32(b[0], 56);
        *written = used;
        return 0;
    }
    if (!q.handle && q.sc == 0x20200 && z[1] == 9 && !memcmp(a[1], "apps_std", 9) && y[0] == 8) {
        put32(b[0], 55);
    } else if (q.handle == 55) {
        unsigned m = MUYU_RPC_SC_METHOD(q.sc);
        if (m == 31 && z[0] >= 4 && get32(a[0]) == 36) {
            if (ni != 5 || y[0] != 8 || !l->elf.buf_id || z[3] != file_bytes ||
                memcmp(a[3], file, z[3]) || z[4] != 2 || memcmp(a[4], "r", 2))
                return 20;
            put32(b[0], l->elf.buf_id);
            put32(b[0] + 4, (uint32_t)l->size);
        } else if (m == 31 && z[0] >= 8 && get32(a[0]) == 35) {
            if (get32(a[0] + 4) != l->elf.buf_id)
                return 14;
            // The session owns the immutable image through module close.
        } else if (m == 19 || m == 0) {
            if (ni < 3 || y[0] != 4 || z[ni - 2] != file_bytes-2 ||
                memcmp(a[ni - 2], file+2, file_bytes-2))
                return 20;
            put32(b[0], 42);
            l->pos = 0;
        } else {
            if (z[0] < 4 || get32(a[0]) != 42)
                return 20;
            switch (m) {
            case 3:
                break;
            case 4: {
                if (y[0] != 8 || no != 2 || z[0] < 8 || get32(a[0] + 4) != y[1])
                    return 14;
                size_t n = l->size - l->pos;
                if (n > y[1])
                    n = y[1];
                memcpy(b[1], l->image + l->pos, n);
                l->pos += n;
                put32(b[0], n);
                put32(b[0] + 4, n < y[1]);
                break;
            }
            case 9: {
                if (z[0] < 12)
                    return 14;
                unsigned base = get32(a[0] + 8);
                if (base > 2)
                    return 14;
                int64_t pos = (int32_t)get32(a[0] + 4);
                if (base == 1)
                    pos += (int64_t)l->pos;
                if (base == 2)
                    pos += (int64_t)l->size;
                if (pos < 0 || (uint64_t)pos > l->size)
                    return 14;
                l->pos = (size_t)pos;
                break;
            }
            case 8:
            case 10:
                if (y[0] < 4)
                    return 14;
                put32(b[0], m == 8 ? l->pos : l->size);
                break;
            default:
                return 20;
            }
        }
    } else
        return 20;
    *written = used;
    return 0;
}

static void *serve(void *opaque) {
    Loader *l = opaque;
    unsigned char reply[56000] = {0}, data[8192];
    uint32_t prev = 0, n = 0;
    int status = -1;
    for (unsigned i = 0; i < 128; i++) {
        muyu_cdsp_request_t q = {0};
        int rc =
            muyu_cdsp_listener_next(l->session, prev, status, reply, n, &q, data, sizeof(data), 30000);
        if (rc) {
            l->listener_rc = rc;
            return NULL;
        }
        memset(reply, 0, sizeof(reply));
        n = 0;
        status = respond(l, q, data, reply, &n);
        prev = q.ctx;
        if (status) {
            fprintf(stderr, "callback h=%x sc=%x status=%d\n", q.handle, q.sc, status);
            l->listener_failed = 1;
        }
    }
    l->listener_failed = 1;
    return NULL;
}

static int hmx_tile(MatrixContext *ctx, unsigned method, unsigned count, uint8_t *a, int8_t *b, uint8_t *c) {
    if (!count || count > HmxGroupLimit || (method != 10 && count != 1))
        return -EINVAL;
    muyu_cdsp_arg_t args[3] = {
        {.ptr = a, .len = 2048*count}, {.ptr = b, .len = 1024*count}, {.ptr = c, .len = 6144*count}};
    muyu_cdsp_invoke_result_t res = {0};
    int rc =
        muyu_cdsp_invoke(ctx->session, ctx->handle, MUYU_RPC_SCALARS_MAKE(method, 2, 1), args, 3000, &res);
    if (rc || res.status || res.dsp_ret) {
        fprintf(stderr, "HMX dot rc=%d status=%d dsp=%d\n", rc, res.status, res.dsp_ret);
        return 1;
    }
    return 0;
}

int hmx_dot(void *opaque, uint8_t *a, int8_t *b, uint8_t *c) {
    return hmx_tile(opaque, 6, 1, a, b, c);
}

static bool listener_pending(void) {
    // The listener must be the sole pending call.
    // Opening the module first can leave the DSP waiting for an unarmed callback.
    MuyuCdspStatus snapshot = {0};
    for (int i = 0; i < 100; ++i) {
        if (muyu_cdsp_query_status(NULL, &snapshot, NULL))
            break;
        if (snapshot.active_invokes)
            return snapshot.active_invokes == 1;
        usleep(2000);
    }
    return false;
}

// A scheduling slice bounds the interval between clock checks. Keep the
// powered module across slices until a time, work or frame limit expires.
enum { BatchFrameLimit = 128, BatchSlice = 512, MappedSlice = 4096, BatchWorkLimit = 65536 };

// Each bank is owned in turn by the packer, the sole RPC worker and
// the ordered merge worker. Counters reset with the bounded session.
enum { PipelineBanks = 3 };
typedef struct {
    muyu_cdsp_buf_t dma;
    HmxSlice slices[HmxMappedLimit];
    __int128 *sums;
    unsigned count;
} MappedBank;

typedef struct {
    pthread_t worker, merger;
    pthread_mutex_t lock;
    pthread_cond_t work, results, space;
    bool stop;
    unsigned submitted, completed, merged;
    int status;
    MappedBank banks[PipelineBanks];
} MappedPipeline;

struct MuyuNpuBatch {
    Loader loader;
    pthread_t thread, owner;
    MatrixContext ctx;
    struct timespec start;
    unsigned remaining, frames;
    HmxGroup group;
    MappedPipeline *pipe;
    muyu_cdsp_buf_t dense_map;
    bool power_requested;
    char *module;
};

static _Atomic uint64_t batch_rpcs;

uint64_t muyu_npu_batch_rpcs(void) {
    return atomic_load(&batch_rpcs);
}

static int batch_products(void *opaque, uint8_t *a, int8_t *b, uint8_t *c, unsigned count) {
    MuyuNpuBatch *batch = opaque;
    // Also attempt release on an ambiguous transport failure.
    batch->power_requested = true;
    int rc = hmx_tile(&batch->ctx, count == 1 ? 8 : 10, count, a, b, c);
    if (!rc)
        atomic_fetch_add(&batch_rpcs, 1);
    return rc;
}

// Method 11 reads the same packed products as method 10. The three
// disjoint DMA ranges are owned by this session until its close.
static int invoke_mapped(MuyuNpuBatch *batch, uint32_t id, unsigned count) {
    if (!id || !count || count > HmxMappedLimit)
        return -EINVAL;
    muyu_cdsp_arg_t args[] = {
        {.buf_id = id, .offset = offsetof(HmxMappedPlanes, left), .len = 2048 * count},
        {.buf_id = id, .offset = offsetof(HmxMappedPlanes, right), .len = 1024 * count},
        {.buf_id = id, .offset = offsetof(HmxMappedPlanes, output), .len = 6144 * count}};
    muyu_cdsp_invoke_result_t res = {0};
    batch->power_requested = true;
    int rc = muyu_cdsp_invoke(batch->ctx.session, batch->ctx.handle, MUYU_RPC_SCALARS_MAKE(11, 2, 1),
                              args, 3000, &res);
    if (rc || res.status || res.dsp_ret) {
        fprintf(stderr, "HMX mapped RPC count=%u fd=%u rc=%d status=%d dsp=%d\n",
                count, id, rc, res.status, (int32_t)res.dsp_ret);
        return -EIO;
    }
    atomic_fetch_add(&batch_rpcs, 1);
    return 0;
}

static void *mapped_worker(void *opaque) {
    MuyuNpuBatch *b = opaque;
    MappedPipeline *p = b->pipe;
    pthread_mutex_lock(&p->lock);
    for (;;) {
        while (p->completed == p->submitted && !p->stop)
            pthread_cond_wait(&p->work, &p->lock);
        if (p->stop)
            break;
        MappedBank *bank = &p->banks[p->completed % PipelineBanks];
        if (!p->status) {
            pthread_mutex_unlock(&p->lock);
            int rc = invoke_mapped(b, bank->dma.buf_id, bank->count);
            pthread_mutex_lock(&p->lock);
            if (rc && !p->status)
                p->status = rc;
        }
        ++p->completed;
        pthread_cond_signal(&p->results);
    }
    pthread_mutex_unlock(&p->lock);
    return NULL;
}

static void *merge_worker(void *opaque) {
    MappedPipeline *p = opaque;
    pthread_mutex_lock(&p->lock);
    for (;;) {
        while (p->merged == p->completed && !p->stop)
            pthread_cond_wait(&p->results, &p->lock);
        if (p->stop)
            break;
        MappedBank *bank = &p->banks[p->merged % PipelineBanks];
        if (!p->status) {
            HmxMappedPlanes *m = bank->dma.cpu_ptr;
            pthread_mutex_unlock(&p->lock);
            int rc = merge_group(bank->slices, m->output, bank->count, bank->sums);
            pthread_mutex_lock(&p->lock);
            if (rc && !p->status)
                p->status = rc;
        }
        ++p->merged;
        pthread_cond_signal(&p->space);
    }
    pthread_mutex_unlock(&p->lock);
    return NULL;
}

static int advance_pipeline(void *opaque, __int128 *sums, bool drain) {
    MuyuNpuBatch *b = opaque;
    MappedPipeline *p = b->pipe;
    HmxGroup *g = &b->group;
    pthread_mutex_lock(&p->lock);
    if (g->count && !p->status) {
        MappedBank *bank = &p->banks[p->submitted % PipelineBanks];
        bank->count = g->count;
        bank->sums = sums;
        ++p->submitted;
        pthread_cond_signal(&p->work);
    }
    g->count = 0;
    // No callback can outlive the graph, even if a later RPC fails
    // while an earlier result is being merged.
    while (p->submitted - p->merged >= PipelineBanks ||
           ((drain || p->status) && p->merged != p->submitted))
        pthread_cond_wait(&p->space, &p->lock);
    MappedBank *next = &p->banks[p->submitted % PipelineBanks];
    g->mapped = next->dma.cpu_ptr;
    g->active = next->slices;
    int rc = p->status;
    pthread_mutex_unlock(&p->lock);
    return rc;
}

static int start_pipeline(MuyuNpuBatch *b, const muyu_cdsp_buf_t banks[PipelineBanks]) {
    MappedPipeline *p = calloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    for (unsigned i = 0; i < PipelineBanks; ++i)
        p->banks[i].dma = banks[i];
    b->pipe = p;
    if (pthread_mutex_init(&p->lock, NULL))
        goto fail;
    if (pthread_cond_init(&p->work, NULL))
        goto mutex;
    if (pthread_cond_init(&p->results, NULL))
        goto work;
    if (pthread_cond_init(&p->space, NULL))
        goto results;
    if (pthread_create(&p->worker, NULL, mapped_worker, b))
        goto space;
    if (pthread_create(&p->merger, NULL, merge_worker, p)) {
        pthread_mutex_lock(&p->lock);
        p->stop = true;
        pthread_cond_signal(&p->work);
        pthread_mutex_unlock(&p->lock);
        pthread_join(p->worker, NULL);
        goto space;
    }
    b->group.mapped = banks[0].cpu_ptr;
    b->group.active = p->banks[0].slices;
    b->group.pipeline = advance_pipeline;
    return 0;
space:
    pthread_cond_destroy(&p->space);
results:
    pthread_cond_destroy(&p->results);
work:
    pthread_cond_destroy(&p->work);
mutex:
    pthread_mutex_destroy(&p->lock);
fail:
    free(p);
    b->pipe = NULL;
    return -EIO;
}

static void stop_pipeline(MuyuNpuBatch *b) {
    MappedPipeline *p = b->pipe;
    if (!p)
        return;
    pthread_mutex_lock(&p->lock);
    p->stop = true;
    pthread_cond_signal(&p->work);
    pthread_cond_signal(&p->results);
    pthread_mutex_unlock(&p->lock);
    pthread_join(p->worker, NULL);
    pthread_join(p->merger, NULL);
    pthread_cond_destroy(&p->space);
    pthread_cond_destroy(&p->results);
    pthread_cond_destroy(&p->work);
    pthread_mutex_destroy(&p->lock);
    free(p);
    b->pipe = NULL;
    b->group.pipeline = NULL;
    b->group.active = NULL;
    b->group.mapped = NULL;
}

static int batch_dot(void *opaque, uint8_t *a, int8_t *b, uint8_t *c) {
    return batch_products(opaque, a, b, c, 1);
}

static int release_power(MuyuNpuBatch *batch) {
    if (!batch->power_requested)
        return 0;
    muyu_cdsp_invoke_result_t res = {0};
    int rc = muyu_cdsp_invoke(batch->ctx.session, batch->ctx.handle, MUYU_RPC_SCALARS_MAKE(9, 0, 0),
                              NULL, 1500, &res);
    if (rc || res.status || res.dsp_ret) {
        fprintf(stderr, "HMX power release rc=%d status=%d dsp=%d\n", rc, res.status, res.dsp_ret);
        return -EIO;
    }
    batch->power_requested = false;
    return 0;
}

static int close_module(MuyuNpuBatch *batch, int verbose) {
    Loader *l = &batch->loader;
    int rc = release_power(batch);
    if (!batch->ctx.handle || muyu_cdsp_remotectl_close(l->session, batch->ctx.handle, NULL, NULL))
        rc = 1;
    muyu_cdsp_invoke_result_t res = {0};
    int32_t dl = 0;
    char err[64] = {0};
    // FastRPC adsp_current_process_exit (method 0) wakes the pending next2.
    // The exiting UserPD owns this handle and destroys it on exit.
    uint32_t process = 0;
    int stop = muyu_cdsp_remotectl_open(l->session, "adsp_current_process", &process, &dl, err,
                                        sizeof(err), &res);
    // Let the listener submit its final heap-release reply before process exit.
    // The module close and next2 submission run on different threads.
    if (!listener_pending())
        fprintf(stderr, "UserPD exit: no sole pending listener\n");
    if (!stop && process && !dl && !res.status && !res.dsp_ret)
        stop = muyu_cdsp_invoke(l->session, process, MUYU_RPC_SCALARS_MAKE(0, 0, 0), NULL, 1500, &res);
    else
        stop = 1;
    if (stop || res.status || res.dsp_ret)
        fprintf(stderr, "UserPD exit failed stop=%d status=%d dsp=%x dl=%x handle=%x\n",
                stop, res.status, res.dsp_ret, dl, process);
    pthread_join(batch->thread, NULL);
    // Accept DSP AEE_EBADSTATE only on a clean shutdown. A timeout always fails.
    if (verbose || (uint32_t)l->listener_rc != 0x8000040du)
        fprintf(stderr, "UserPD exit rc=%d status=%d dsp=%x listener=%x released=%d\n", stop, res.status,
               res.dsp_ret, (uint32_t)l->listener_rc, l->released);
    if (stop || res.status || res.dsp_ret || l->leased || !l->released || l->listener_failed ||
        (uint32_t)l->listener_rc != 0x8000040du)
        rc = 1;
    muyu_cdsp_close(l->session);
    return rc != 0;
}

// The listener keeps a pointer to loader until close_module joins it.
static int open_module(MuyuNpuBatch *batch, const char *path, int verbose) {
    Loader *l = &batch->loader;
    FILE *f = fopen(path, "rb");
    if (!f)
        return 2;
    l->size = fread(l->image, 1, sizeof(l->image), f);
    int valid = feof(f) && !ferror(f) && l->size >= 52 && !memcmp(l->image, "\177ELF", 4);
    fclose(f);
    if (!valid)
        return 2;
    muyu_cdsp_session_config_t cfg = {0};
    cfg.pd_mode = MuyuCdspPdUser;
    cfg.unsigned_pd = true;
    muyu_cdsp_invoke_result_t res = {0};
    int32_t ret = 0, dl = 0;
    uint32_t h = 0;
    char err[64] = {0};
    int rc = muyu_cdsp_open_ex(&cfg, &l->session, &ret);
    if (rc)
        return 3;
    rc = muyu_cdsp_mmap(l->session, l->size, MUYU_CDSP_MEM_FLAG_CONTIG | MUYU_CDSP_MEM_FLAG_DSP_MAP, 0,
                        NULL, &l->elf);
    if (verbose)
        printf("module map rc=%d fd=%u\n", rc, l->elf.buf_id);
    if (rc || !l->elf.cpu_ptr) {
        muyu_cdsp_close(l->session);
        return 5;
    }
    memcpy(l->elf.cpu_ptr, l->image, l->size);
    rc = muyu_cdsp_mmap(l->session, 8192,
                        MUYU_CDSP_MEM_FLAG_CONTIG | MUYU_CDSP_MEM_FLAG_DSP_MAP |
                            MUYU_CDSP_MEM_FLAG_HEAP | MUYU_CDSP_MEM_FLAG_DSP_ONLY,
                        0, NULL, &l->heap);
    if (verbose)
        printf("heap rc=%d va=%llx\n", rc, (unsigned long long)l->heap.dsp_va);
    if (rc || !l->heap.buf_id) {
        muyu_cdsp_close(l->session);
        return 5;
    }
    rc = muyu_cdsp_invoke(l->session, MUYU_RPC_HANDLE_LISTENER, MUYU_RPC_SCALARS_MAKE(3, 0, 0), NULL,
                          1500, &res);
    if (rc || res.status || res.dsp_ret || pthread_create(&batch->thread, NULL, serve, l)) {
        muyu_cdsp_close(l->session);
        return 4;
    }

    if (!listener_pending()) {
        pthread_join(batch->thread, NULL);
        muyu_cdsp_close(l->session);
        return 6;
    }
    const char *uri = l->kind == CompactModule ? MUYU_DENSE3_COMPACT_URI :
                      l->kind == OrderedModule ? MUYU_DENSE3_STEP_URI :
                      l->kind == DenseModule ? MUYU_DENSE3_URI : URI;
    rc = muyu_cdsp_remotectl_open(l->session, uri,
                                  &h, &dl, err, sizeof(err), &res);
    if (verbose)
        printf("open rc=%d h=%x dsp=%x dl=%x err=%.63s\n", rc, h, res.dsp_ret, dl, err);
    if (rc || !h || dl || res.status || res.dsp_ret) {
        close_module(batch, verbose);
        return 1;
    }
    batch->ctx = (MatrixContext){l->session, h};
    return 0;
}

int muyu_with_module(const char *path, module_action action, void *opaque, int verbose) {
    MuyuNpuBatch batch = {0};
    int rc = open_module(&batch, path, verbose);
    if (rc)
        return rc;
    rc = action(&batch.ctx, opaque);
    return close_module(&batch, verbose) || rc;
}

typedef struct {
    const uint16_t *a, *b;
    uint16_t *out;
    size_t m, n, k;
    size_t row, col, depth;
    uint64_t calls;
    const uint16_t *bias;
    bool trans_b, relu, keep_zero_tiles, sparse;
    unsigned work;
    HmxGroup *group;
    __int128 sums[2048];
} Gemm;

static size_t tile_span(size_t remaining) { return remaining < 32 ? remaining : 32; }

// Sparse GEMMs can omit empty tiles whenever at least one K block
// contributes an HMX product. Disjoint support across K blocks also
// produces an entirely zero matrix, even with two nonzero operands.
static bool has_product_block(const Gemm *g) {
    for (size_t base = 0; base < g->k; base += 32) {
        size_t end = base + tile_span(g->k - base);
        bool left = false;
        for (size_t i = 0; !left && i < g->m; ++i)
            for (size_t k = base; k < end; ++k)
                if (g->a[i * g->k + k] & 0x7fff) {
                    left = true;
                    break;
                }
        if (!left)
            continue;
        for (size_t j = 0; j < g->n; ++j)
            for (size_t k = base; k < end; ++k)
                if (g->b[g->trans_b ? j * g->k + k : k * g->n + j] & 0x7fff)
                    return true;
    }
    return false;
}

// Wide vector projections can have only a few active inputs per output.
// Bound the scan and leave denser matrices on the regular tiled path.
static bool sparse_vector(const Gemm *g) {
    if (g->m != 1 || !g->trans_b || g->k < 128 || g->k > 4096 || g->n < 32 || g->n > 4096)
        return false;
    unsigned total = 0;
    for (unsigned j = 0; j < g->n; ++j) {
        unsigned active = 0;
        for (unsigned k = 0; k < g->k; ++k)
            if ((g->b[j * g->k + k] & 0x7fff) && ++active > 32)
                return false;
        total += active;
        if (total > 4 * g->n)
            return false;
    }
    return true;
}

static int store_half(const Gemm *g, size_t row, size_t col, __int128 sum) {
    if (g->bias) {
        uint16_t bits = g->bias[col];
        uint64_t units;
        if (half_units(bits, &units))
            return -EDOM;
        __int128 add = (__int128)units << 24;
        sum += bits & 0x8000 ? -add : add;
    }
    g->out[row * g->n + col] = round_dot(g->relu && sum < 0 ? 0 : sum);
    return 0;
}

// Concatenate the nonzero coefficients of consecutive output columns in
// the K dimension. Gather their input values in exactly the same order.
// Further groups with identical coefficients can share B, each using a
// separate row of A. Input indices need not coincide across those rows.
static int sparse_tiles(Gemm *g, hmx_product product, void *context, unsigned budget) {
    g->work = 0;
    while (g->col < g->n && g->work < budget) {
        _Float16 a[1024] = {0}, b[1024] = {0};
        unsigned widths[32] = {0};
        unsigned rows = 0, cols = 0;
        while (rows < 32) {
            size_t start = g->col + rows * cols;
            if (start >= g->n || (rows && g->n - start < cols))
                break;
            unsigned used = 0, j = 0;
            for (; j < (rows ? cols : tile_span(g->n - start)); ++j) {
                const uint16_t *w = g->b + (start + j) * g->k;
                unsigned count = 0;
                uint16_t values[32], inputs[32];
                for (unsigned k = 0; k < g->k; ++k) {
                    if (!(w[k] & 0x7fff))
                        continue;
                    if (count == 32)
                        return -EINVAL;
                    values[count] = w[k];
                    inputs[count++] = g->a[k];
                }
                if (used + count > 32 || (rows && count != widths[j]))
                    break;
                unsigned t = 0;
                for (; t < count; ++t) {
                    _Float16 *weight = &b[index32(used + t, j)];
                    if (rows && memcmp(weight, &values[t], 2))
                        break;
                    if (!rows)
                        memcpy(weight, &values[t], 2);
                    memcpy(&a[index32(rows, used + t)], &inputs[t], 2);
                }
                if (t < count)
                    break;
                widths[j] = count;
                used += count;
            }
            if (!rows)
                cols = j;
            if (j != cols) {
                // A rejected row must not introduce extra digit planes.
                for (unsigned k = 0; k < 32; ++k)
                    a[index32(rows, k)] = 0;
                break;
            }
            ++rows;
        }
        if (!rows || !cols)
            return -EINVAL;
        unsigned calls;
        memset(g->sums, 0, sizeof(g->sums));
        int rc = accumulate_half_tile(a, b, g->sums, product, context, &calls, true, rows, cols);
        g->calls += calls;
        g->work += calls;
        if (rc)
            return rc;
        for (unsigned i = 0; i < rows; ++i)
            for (unsigned j = 0; j < cols; ++j) {
                rc = store_half(g, 0, g->col + i * cols + j, g->sums[index32(i, j)]);
                if (rc)
                    return rc;
            }
        g->col += rows * cols;
    }
    if (g->col == g->n)
        g->row = 1;
    return 0;
}

// Bound each listener lease. Resume at the next K tile without rounding
// partial sums if a large job needs another session.
static int finish_dense_tile(void *opaque, size_t row, size_t col) {
    Gemm *g = opaque;
    size_t rows = g->m - row < 64 ? g->m - row : 64;
    size_t cols = tile_span(g->n - col);
    // Broadcast each binary16 bias across the rows of the completed tile.
    __int128 bias[32] = {0};
    if (g->bias) {
        for (size_t j = 0; j < cols; ++j) {
            uint16_t bits = g->bias[col + j];
            uint64_t units;
            if (half_units(bits, &units)) return -EDOM;
            __int128 add = (__int128)units << 24;
            bias[j] = bits & 0x8000 ? -add : add;
        }
    }
    for (size_t i = 0; i < rows; ++i) {
        uint16_t *dst = g->out + (row + i) * g->n + col;
        for (size_t j = 0; j < cols; ++j) {
            __int128 sum = g->sums[index32(i, j)] + bias[j];
            dst[j] = round_dot(g->relu && sum < 0 ? 0 : sum);
        }
    }
    memset(g->sums, 0, sizeof(g->sums));
    return 0;
}

// The split engine reads pairs of adjacent rows in one 32-bit word.
// For a complete transposed tile the source weight rows already contain
// K pairs. Transpose those pairs without performing FP16 arithmetic.
static void gather_half_tile(const Gemm *g, size_t rows, size_t cols, size_t depth,
                             _Float16 *a, _Float16 *b) {
#if defined(__ARM_NEON)
    if (g->trans_b && depth == 32 && !(rows % 2) && !(cols % 4)) {
        for (unsigned i = 0; a && i < rows; i += 2) {
            const uint16_t *src = g->a + (g->row + i) * g->k + g->depth;
            for (unsigned k = 0; k < 32; k += 8) {
                uint16x8_t x = vld1q_u16(src + k), y = vld1q_u16(src + g->k + k);
                uint16x8_t pair[] = {vzip1q_u16(x,y), vzip2q_u16(x,y)};
                memcpy(a + index32(i,k), pair, sizeof(pair));
            }
        }
        if (!b) return;
        for (unsigned j = 0; j < cols; j += 4) {
            const uint16_t *src = g->b + (g->col + j) * g->k + g->depth;
            for (unsigned k = 0; k < 32; k += 8) {
                uint32x4x4_t block;
                for (unsigned t = 0; t < 4; ++t)
                    block.val[t] = vreinterpretq_u32_u16(vld1q_u16(src + t*g->k + k));
                uint32_t pairs[16];
                vst4q_u32(pairs, block);
                for (unsigned t = 0; t < 4; ++t)
                    memcpy(b + index32(k + 2*t,j), pairs + 4*t, 16);
            }
        }
        return;
    }
#endif
    for (size_t i = 0; a && i < rows; ++i)
        for (size_t k = 0; k < depth; ++k)
            memcpy(&a[index32(i, k)], &g->a[(g->row + i) * g->k + g->depth + k], 2);
    if (!b) return;
    for (size_t k = 0; k < depth; ++k)
        for (size_t j = 0; j < cols; ++j)
            memcpy(&b[index32(k, j)],
                   &g->b[g->trans_b ? (g->col + j) * g->k + g->depth + k
                                    : (g->depth + k) * g->n + g->col + j],
                   2);
}

static int run_dense_tiles(Gemm *g, hmx_product product, void *context, unsigned budget,
                           HmxWeightTile *weights, HmxActivationTile *inputs, size_t depths) {
    // Charge at least one unit even when a zero tile skips every RPC.
    unsigned used = 0;
    while (g->row < g->m && used < budget) {
        // Signed and unsigned slices both support the same 64-row span.
        size_t rows = g->m - g->row < 64 ? g->m - g->row : 64;
        size_t cols = tile_span(g->n - g->col);
        size_t depth = tile_span(g->k - g->depth);
        _Float16 a[2048] = {0}, b[1024] = {0};
        HmxWeightTile *cache = weights && rows > 32 ?
            &weights[(g->col/32)*depths + g->depth/32] : NULL;
        HmxActivationTile *input = inputs && rows > 32 ? &inputs[g->depth/32] : NULL;
        gather_half_tile(g, rows, cols, depth, input && input->ready ? NULL : a,
                         cache && cache->ready ? NULL : b);
        unsigned calls = 0;
        int rc = accumulate_slices(a, b, g->sums, product, context, &calls,
                                   g->keep_zero_tiles, rows, cols, g->group, cache, input);
        g->calls += calls;
        used += calls ? calls : 1;
        g->work = used;
        if (rc) {
            if (g->group && g->group->pipeline) {
                g->group->count = 0;
                flush_group(g->group, context, g->sums);
            }
            return rc;
        }
        g->depth += depth;
        if (g->depth < g->k)
            continue;
        HmxGroup *group = g->group;
        HmxSlice *last = group && group->count ? &current_slices(group)[group->count - 1] : NULL;
        if (last && group->mapped && !last->finish) {
            last->finish = finish_dense_tile;
            last->destination = g;
            last->row = g->row;
            last->col = g->col;
        } else {
            // Empty tiles have no product to tag. Drain any earlier tiles
            // first so even bias-only results see the correct accumulator.
            rc = flush_group(group, context, g->sums);
            if (!rc)
                rc = finish_dense_tile(g, g->row, g->col);
            if (rc)
                return rc;
        }
        g->depth = 0;
        g->col += cols;
        if (g->col == g->n) {
            g->col = 0;
            g->row += rows;
            if (inputs)
                for (size_t i=0; i<depths; ++i) inputs[i].ready = false;
        }
    }
    // A partial K sum can survive a lease change, pending DMA cannot.
    return flush_group(g->group, context, g->sums);
}

static int run_tiles(Gemm *g, hmx_product product, void *context, unsigned budget) {
    if (g->sparse) return sparse_tiles(g, product, context, budget);
    HmxWeightTile *weights = NULL;
    HmxActivationTile *inputs = NULL;
    size_t depths = (g->k+31)/32;
#if defined(__ARM_NEON)
    // Cache only within this work slice. No entry can survive an operator
    // change or a resumed invocation. DMA banks receive their own copies.
    size_t columns = (g->n+31)/32;
    if (g->group && g->group->mapped && g->m-g->row > 96 && depths && columns &&
        depths <= 64/columns && budget > depths*columns)
        weights = calloc(depths*columns, sizeof(*weights));
    // Reuse the same row block across output columns, at most 32 K
    // blocks. Resuming a slice always starts with an empty cache.
    if (g->group && g->group->mapped && g->m-g->row > 32 && columns>1 &&
        depths && depths<=32 && budget>depths)
        inputs = calloc(depths, sizeof(*inputs));
#endif
    int rc = run_dense_tiles(g, product, context, budget, weights, inputs, depths);
    free(inputs);
    free(weights);
    return rc;
}

static int run_gemm(MatrixContext *ctx, void *opaque) { return run_tiles(opaque, hmx_dot, ctx, 512); }

typedef struct {
    const int8_t *a, *b;
    int32_t *out;
    size_t m, n, k, row, col, depth;
    uint64_t calls;
    const int32_t *bias;
    bool trans_b, relu;
    int64_t sums[2048];
    int error;
} SignedGemm;

// HMX multiplies unsigned activations by signed weights. Shift each live
// activation by 128 and subtract the corresponding column sum once per tile.
// Only the live K range contributes. The padded weights are zero.
static int signed_tiles(SignedGemm *g, hmx_product product, void *ctx, unsigned budget) {
    while (g->row < g->m && budget--) {
        size_t rows = g->m - g->row < 64 ? g->m - g->row : 64;
        size_t cols = tile_span(g->n - g->col), depth = tile_span(g->k - g->depth);
        uint8_t left[2048] = {0}, planes[6144];
        int8_t right[1024] = {0};
        int correction[32] = {0};
        for (size_t i = 0; i < rows; ++i)
            for (size_t k = 0; k < depth; ++k)
                left[index8(i, k)] = 128 + g->a[(g->row + i) * g->k + g->depth + k];
        for (size_t k = 0; k < depth; ++k)
            for (size_t j = 0; j < cols; ++j) {
                int8_t w = g->b[g->trans_b ? (g->col + j) * g->k + g->depth + k
                                           : (g->depth + k) * g->n + g->col + j];
                right[index8(k, j)] = w;
                correction[j] += 128 * w;
            }
        ++g->calls;
        int rc = product(ctx, left, right, planes);
        if (rc)
            return rc;
        for (size_t i = 0; i < rows; ++i)
            for (size_t j = 0; j < cols; ++j)
                g->sums[i * 32 + j] += unpack_dot(planes, index8(i, j)) - correction[j];
        g->depth += depth;
        if (g->depth < g->k)
            continue;
        for (size_t i = 0; i < rows; ++i)
            for (size_t j = 0; j < cols; ++j) {
                int64_t dot = g->sums[i * 32 + j];
                if (g->bias)
                    dot += g->bias[g->col + j];
                if (g->relu && dot < 0)
                    dot = 0;
                if (dot < INT32_MIN || dot > INT32_MAX)
                    return -ERANGE;
                g->out[(g->row + i) * g->n + g->col + j] = (int32_t)dot;
            }
        memset(g->sums, 0, sizeof(g->sums));
        g->depth = 0;
        g->col += cols;
        if (g->col == g->n) {
            g->col = 0;
            g->row += rows;
        }
    }
    return 0;
}

static int run_signed(MatrixContext *ctx, void *opaque) {
    SignedGemm *g = opaque;
    g->error = signed_tiles(g, hmx_dot, ctx, 512);
    return g->error;
}

static int finite_array(const uint16_t *p, size_t count) {
    unsigned invalid = 0;
    for (size_t i = 0; i < count; ++i)
        invalid |= (p[i] & 0x7c00) == 0x7c00;
    return !invalid;
}

static pthread_mutex_t exclusive = PTHREAD_MUTEX_INITIALIZER;

// All ones, then signed rows and columns. Neither product contains zeros.
static int check_engines(MatrixContext *ctx, void *opaque) {
    muyu_compute_caps_t *caps = opaque;
    uint8_t left[2048], planes[6144];
    int8_t right[1024];
    for (unsigned pattern = 0; pattern < 2; ++pattern) {
        for (unsigned i = 0; i < 64; ++i)
            for (unsigned j = 0; j < 32; ++j) {
                left[index8(i, j)] = pattern ? 192 + i : 1;
                if (i < 32)
                    right[index8(i, j)] = pattern ? (j & 1 ? -128 : 127) : 1;
            }
        if (hmx_dot(ctx, left, right, planes))
            return 1;
        for (unsigned i = 0; i < 64; ++i)
            for (unsigned j = 0; j < 32; ++j)
                caps->hmx_int_matches +=
                    unpack_dot(planes, index8(i, j)) == 32 * left[index8(i, 0)] * right[index8(0, j)];

        for (unsigned hvx = 0; hvx <= 1; ++hvx) {
            unsigned width = hvx ? 64 : 32;
            uint16_t a[1024], b[2048], c[2048];
            memset(c, 0xa5, sizeof(c));
            for (unsigned i = 0; i < 32; ++i) {
                for (unsigned j = 0; j < 32; ++j)
                    a[hvx ? i * 32 + j : index32(i, j)] = (pattern && (i & 1)) ? 0xbc00 : 0x3c00;
                for (unsigned j = 0; j < width; ++j)
                    b[hvx ? i * width + j : index32(i, j)] = (pattern && (j & 1)) ? 0xbc00 : 0x3c00;
            }
            muyu_cdsp_arg_t args[3] = {{.ptr = a, .len = sizeof(a)},
                                       {.ptr = b, .len = width * 64},
                                       {.ptr = c, .len = width * 64}};
            muyu_cdsp_invoke_result_t res = {0};
            unsigned method = hvx ? 7 : 3;
            int rc = muyu_cdsp_invoke(ctx->session, ctx->handle, MUYU_RPC_SCALARS_MAKE(method, 2, 1),
                                      args, 3000, &res);
            if (rc || res.status || res.dsp_ret)
                return 1;
            for (unsigned i = 0; i < 32; ++i)
                for (unsigned j = 0; j < width; ++j) {
                    uint16_t got = c[hvx ? i * width + j : index32(i, j)];
                    uint16_t want = pattern && ((i ^ j) & 1) ? 0xd000 : 0x5000;
                    if (hvx)
                        caps->hvx_qf_matches += got == want;
                    else {
                        caps->hmx_half_matches += got == want;
                        caps->hmx_half_zeros += (got & 0x7fff) == 0;
                    }
                }
        }
    }
    return 0;
}

int muyu_compute_probe(const char *module, muyu_compute_caps_t *caps) {
    if (!caps)
        return -EINVAL;
    memset(caps, 0, sizeof(*caps));
    if (!module || !*module)
        return -EINVAL;
    muyu_compute_caps_t result = {0};
    pthread_mutex_lock(&exclusive);
    int rc = muyu_with_module(module, check_engines, &result, 0);
    pthread_mutex_unlock(&exclusive);
    if (rc)
        return -EIO;
    *caps = result;
    return 0;
}

int muyu_hmx_gemm_f16_split(const char *module, uint32_t m, uint32_t n, uint32_t k, const uint16_t *a,
                            size_t a_count, const uint16_t *b, size_t b_count, uint16_t *c,
                            size_t c_count, uint64_t *calls) {

    if (calls)
        *calls = 0;
    if (!module || !*module || !m || !n || !k || !a || !b || !c)
        return -EINVAL;
    if (m > SIZE_MAX / 2 / k || k > SIZE_MAX / 2 / n || m > SIZE_MAX / 2 / n)
        return -EOVERFLOW;
    size_t na = (size_t)m * k, nb = (size_t)k * n, nc = (size_t)m * n;
    if (na > a_count || nb > b_count || nc > c_count)
        return -EINVAL;
    if (!finite_array(a, na) || !finite_array(b, nb))
        return -EDOM;
    Gemm g = {.a = a, .b = b, .m = m, .n = n, .k = k};
    g.out = malloc(nc * sizeof(*c));
    if (!g.out)
        return -ENOMEM;
    int rc = 0;
    pthread_mutex_lock(&exclusive);
    while (g.row < g.m) {
        if (muyu_with_module(module, run_gemm, &g, 0)) {
            rc = -EIO;
            break;
        }
    }
    pthread_mutex_unlock(&exclusive);
    if (calls)
        *calls = g.calls;
    if (!rc)
        memcpy(c, g.out, nc * sizeof(*c));
    free(g.out);
    return rc;
}

int muyu_hmx_gemm_i8(const char *module, uint32_t m, uint32_t n, uint32_t k, const int8_t *a,
                     size_t a_count, const int8_t *b, size_t b_count, int32_t *c, size_t c_count,
                     uint64_t *calls) {
    if (calls)
        *calls = 0;
    if (!module || !*module || !m || !n || !k || !a || !b || !c)
        return -EINVAL;
    if (m > SIZE_MAX / k || k > SIZE_MAX / n || m > SIZE_MAX / sizeof(*c) / n)
        return -EOVERFLOW;
    size_t nc = (size_t)m * n;
    if ((size_t)m * k > a_count || (size_t)k * n > b_count || nc > c_count)
        return -EINVAL;
    SignedGemm g = {.a = a, .b = b, .m = m, .n = n, .k = k};
    g.out = malloc(nc * sizeof(*c));
    if (!g.out)
        return -ENOMEM;
    int rc = 0;
    pthread_mutex_lock(&exclusive);
    while (g.row < g.m) {
        if (muyu_with_module(module, run_signed, &g, 0)) {
            rc = g.error == -ERANGE ? -ERANGE : -EIO;
            break;
        }
    }
    pthread_mutex_unlock(&exclusive);
    if (calls)
        *calls = g.calls;
    if (!rc)
        memcpy(c, g.out, nc * sizeof(*c));
    free(g.out);
    return rc;
}

// Each graph tensor has one producer at most. Keep results private across
// session boundaries so a later failure cannot publish a partial inference.
typedef struct {
    void *external;
    void *staged;
    int producer;
} GraphSlot;

typedef struct {
    const MuyuNpuGraphHdr *hdr;
    const MuyuNpuGraphTensor *tensors;
    const MuyuNpuGraphOp *ops;
    HmxGroup *group;
    GraphSlot slots[MUYU_NPU_GRAPH_MAX_TENSORS];
    MuyuNpuExecution stats;
    union {
        Gemm half;
        SignedGemm integer;
    } tile;
    bool started;
    int error;
    unsigned remaining;
} GraphRun;

static bool graph_shape(const MuyuNpuGraphTensor *t, unsigned dtype, uint32_t rows, uint32_t cols) {
    return t->dtype == dtype && t->dims[0] == rows && t->dims[1] == cols;
}

static bool gelu_valid(const MuyuNpuGraphOp *op, const MuyuNpuGraphTensor *tensors) {
    if (op->flags || op->reserved || op->n_inputs != 1 || op->act != MUYU_NPU_ACT_GELU ||
        op->params[0] < MUYU_GELU_EXACT || op->params[0] > MUYU_GELU_SIGMOID)
        return false;
    for (unsigned i = 1; i < 12; ++i)
        if (op->params[i]) return false;
    const MuyuNpuGraphTensor *out = tensors + op->out;
    unsigned rows = out->dims[0], cols = out->dims[1];
    return rows && rows <= 8192 && cols && cols <= 4096 && rows * cols <= 4194304 &&
           graph_shape(tensors + op->in[0], MUYU_NPU_DTYPE_FP16, rows, cols) &&
           graph_shape(out, MUYU_NPU_DTYPE_FP16, rows, cols);
}

static int gelu_step(unsigned mode, const uint16_t *src, uint16_t *dst, size_t count) {
    if (!finite_array(src, count)) return -EDOM;
    for (size_t i = 0; i < count; ++i) {
        _Float16 value;
        memcpy(&value, src+i, 2);
        double x = value;
        // Keep the intermediate in double. The previous GEMM output has
        // already rounded to binary16 at the MIL tensor boundary.
        double y;
        if (mode == MUYU_GELU_EXACT)
            y = 0.5*x*erfc(-x*0.70710678118654752440);
        else if (mode == MUYU_GELU_TANH)
            y = 0.5*x*(1.0+tanh(0.79788456080286535588*(x+0.044715*x*x*x)));
        else if (mode == MUYU_GELU_SIGMOID) {
            double e = exp(-1.702*fabs(x));
            y = x < 0 ? x*e/(1+e) : x/(1+e);
        } else return -EINVAL;
        value = (_Float16)y;
        memcpy(dst+i, &value, 2);
    }
    return 0;
}

// Host reduction across the channels of each row. Subtract the maximum
// before exponentiation, and round only the normalized result to binary16.
static bool softmax_valid(const MuyuNpuGraphOp *op, const MuyuNpuGraphTensor *tensors) {
    unsigned rows = op->params[0], cols = op->params[1];
    if (op->flags || op->act || op->reserved || op->n_inputs != 1 ||
        !rows || rows > 8192 || !cols || cols > 4096 || rows * cols > 4194304)
        return false;
    for (unsigned i = 2; i < 12; ++i)
        if (op->params[i])
            return false;
    return graph_shape(tensors + op->in[0], MUYU_NPU_DTYPE_FP16, rows, cols) &&
           graph_shape(tensors + op->out, MUYU_NPU_DTYPE_FP16, rows, cols);
}

static int softmax_step(const MuyuNpuGraphOp *op, const uint16_t *src, uint16_t *dst) {
    unsigned cols = op->params[1];
    if (!finite_array(src, op->params[0] * cols))
        return -EDOM;
    double *exps = malloc(cols * sizeof(*exps));
    if (!exps)
        return -ENOMEM;
    for (unsigned row = 0; row < op->params[0]; ++row) {
        double peak = -65504.0, sum = 0;
        for (unsigned c = 0; c < cols; ++c) {
            _Float16 value;
            memcpy(&value, src + row * cols + c, 2);
            exps[c] = value;
            if (exps[c] > peak)
                peak = exps[c];
        }
        for (unsigned c = 0; c < cols; ++c) {
            exps[c] = exp(exps[c] - peak);
            sum += exps[c];
        }
        for (unsigned c = 0; c < cols; ++c) {
            _Float16 result = exps[c] / sum;
            memcpy(dst + row * cols + c, &result, 2);
        }
    }
    free(exps);
    return 0;
}

static bool flatten_op(const MuyuNpuGraphOp *op) {
    return op->opcode == MUYU_NPU_GOP_RESHAPE_CPY || op->opcode == MUYU_NPU_GOP_TRANSPOSE;
}

static bool spatial_op(const MuyuNpuGraphOp *op) {
    return flatten_op(op) || op->opcode == MUYU_NPU_GOP_IM2COL || op->opcode == MUYU_NPU_GOP_POOL;
}

static bool spatial_valid(const MuyuNpuGraphOp *op, const MuyuNpuGraphTensor *tensors) {
    unsigned h = op->params[0], w = op->params[1], c = op->params[2], mode = op->params[3];
    bool pool = op->opcode == MUYU_NPU_GOP_POOL;
    if (op->flags || op->act || op->reserved || op->n_inputs != 1 ||
        !c || c > 4096 || h > 256 || w > 64 || h * w > 8192 || !h || !w)
        return false;
    for (unsigned i = 4; i < 12; ++i)
        if (op->params[i])
            return false;
    if (flatten_op(op))
        return !mode && h*w*c <= 4096 &&
               graph_shape(tensors + op->in[0], MUYU_NPU_DTYPE_FP16, h*w, c) &&
               graph_shape(tensors + op->out, MUYU_NPU_DTYPE_FP16, 1, h*w*c);
    if (pool && (mode == MUYU_POOL_GLOBAL_AVG || mode == MUYU_POOL_GLOBAL_MAX))
        return graph_shape(tensors + op->in[0], MUYU_NPU_DTYPE_FP16, h * w, c) &&
               graph_shape(tensors + op->out, MUYU_NPU_DTYPE_FP16, 1, c);
    bool point = !pool && mode == MUYU_PATCH_POINT_STRIDE2;
    unsigned span = point || (mode & MUYU_PATCH_MATCH_SIZE) ? 1 : 3;
    unsigned step = mode & MUYU_PATCH_STRIDE2 ? 2 : 1;
    if (pool ? ((mode != MUYU_POOL_MAX && mode != MUYU_POOL_AVG) || h % 2 || w % 2)
             : ((mode > 3 && !point) || h < span || w < span || (!point && c * 9 > 4096)))
        return false;
    unsigned rows = pool ? h * w / 4 : ((h - span) / step + 1) * ((w - span) / step + 1);
    unsigned cols = pool || point ? c : c * 9;
    return rows * cols <= 4194304 &&
           graph_shape(tensors + op->in[0], MUYU_NPU_DTYPE_FP16, h * w, c) &&
           graph_shape(tensors + op->out, MUYU_NPU_DTYPE_FP16, rows, cols);
}

// Preserve half bits during packing. Reduce four finite binary16 values
// in exact 2^-24 units, then round the mean once (2^-48 dot units).
static int spatial_step(const MuyuNpuGraphOp *op, const uint16_t *src, uint16_t *dst) {
    unsigned h = op->params[0], w = op->params[1], channels = op->params[2];
    bool pool = op->opcode == MUYU_NPU_GOP_POOL;
    if (op->opcode == MUYU_NPU_GOP_RESHAPE_CPY) {
        memcpy(dst, src, 2*h*w*channels);
        return 0;
    }
    if (op->opcode == MUYU_NPU_GOP_TRANSPOSE) {
        for (unsigned c = 0; c < channels; ++c)
            for (unsigned i = 0; i < h*w; ++i)
                dst[c*h*w+i] = src[i*channels+c];
        return 0;
    }
    if (pool && op->params[3] == MUYU_POOL_GLOBAL_MAX) {
        for (unsigned c = 0; c < channels; ++c) {
            int64_t peak = INT64_MIN;
            uint16_t best = 0;
            for (unsigned row = 0; row < h * w; ++row) {
                uint16_t v = src[row * channels + c];
                uint64_t units;
                if (half_units(v, &units))
                    return -EDOM;
                int64_t value = v & 0x8000 ? -(int64_t)units : (int64_t)units;
                if (value > peak) {
                    peak = value;
                    best = v;
                }
            }
            dst[c] = best;
        }
        return 0;
    }
    if (pool && op->params[3] == MUYU_POOL_GLOBAL_AVG) {
        // At most 8192 finite halves in 2^-24 units fit in signed 54 bits.
        // Truncating at 2^-48 preserves which side of a half ULP the
        // rational mean lies on, since the denominator is at most 8192.
        for (unsigned c = 0; c < channels; ++c) {
            int64_t sum = 0;
            for (unsigned row = 0; row < h * w; ++row) {
                uint16_t v = src[row * channels + c];
                uint64_t units;
                if (half_units(v, &units))
                    return -EDOM;
                sum += v & 0x8000 ? -(int64_t)units : (int64_t)units;
            }
            dst[c] = round_dot((__int128)sum * (1 << 24) / (h * w));
        }
        return 0;
    }
    bool same = !pool && (op->params[3] & MUYU_PATCH_MATCH_SIZE);
    unsigned size = pool ? 2 : (op->params[3] == MUYU_PATCH_POINT_STRIDE2 ? 1 : 3);
    unsigned step = pool || (op->params[3] & MUYU_PATCH_STRIDE2) ? 2 : 1;
    unsigned span = same ? 1 : size;
    // SAME_UPPER places any odd extra zero at the right or bottom.
    unsigned top = same && (step == 1 || h % 2), left = same && (step == 1 || w % 2);
    for (unsigned y = 0; y + span <= h; y += step)
        for (unsigned x = 0; x + span <= w; x += step)
            for (unsigned c = 0; c < channels; ++c) {
                int64_t sum = 0, peak = INT64_MIN;
                uint16_t best = 0;
                for (unsigned j = 0; j < size; ++j)
                    for (unsigned i = 0; i < size; ++i) {
                        unsigned row = y + j - top, col = x + i - left;
                        uint16_t v = row < h && col < w ? src[(row * w + col) * channels + c] : 0;
                        uint64_t units;
                        if (half_units(v, &units))
                            return -EDOM;
                        if (!pool) {
                            *dst++ = v;
                            continue;
                        }
                        int64_t value = v & 0x8000 ? -(int64_t)units : (int64_t)units;
                        sum += value;
                        if (value > peak) {
                            best = v;
                            peak = value;
                        }
                    }
                if (pool)
                    *dst++ = op->params[3] == MUYU_POOL_MAX ? best : round_dot((__int128)sum * (1 << 22));
            }
    return 0;
}

static bool add_valid(const MuyuNpuGraphOp *op, const MuyuNpuGraphTensor *tensors) {
    if (op->flags || op->reserved || op->n_inputs != 2 || op->params[0] != MUYU_EW_ADD ||
        (op->act != MUYU_NPU_ACT_NONE && op->act != MUYU_NPU_ACT_RELU))
        return false;
    for (unsigned j = 1; j < 12; ++j)
        if (op->params[j])
            return false;
    const MuyuNpuGraphTensor *out = tensors + op->out;
    return out->dtype == MUYU_NPU_DTYPE_FP16 &&
           graph_shape(tensors + op->in[0], out->dtype, out->dims[0], out->dims[1]) &&
           graph_shape(tensors + op->in[1], out->dtype, out->dims[0], out->dims[1]);
}

static int add_step(const uint16_t *a, const uint16_t *b, uint16_t *out, size_t count, bool relu) {
    for (size_t i = 0; i < count; ++i) {
        uint64_t x, y;
        if (half_units(a[i], &x) || half_units(b[i], &y))
            return -EDOM;
        int64_t sum = (a[i] & 0x8000 ? -(int64_t)x : (int64_t)x) +
                      (b[i] & 0x8000 ? -(int64_t)y : (int64_t)y);
        out[i] = relu && sum < 0 ? 0 : round_dot((__int128)sum * (1 << 24));
    }
    return 0;
}

static int prepare_graph(GraphRun *g, const MuyuNpuBinding *buffers, uint32_t count,
                         const MuyuHexagonCapabilities *caps) {
    const MuyuNpuGraphHdr *h = g->hdr;
    if (muyu_npu_graph_validate(h, g->tensors, g->ops, caps, count, NULL) != MUYU_NPU_GRAPH_OK)
        return -EINVAL;
    if (h->arena_bytes || h->flags || h->reserved)
        return -ENOTSUP;
    for (unsigned i = 0; i < h->n_tensors; ++i) {
        const MuyuNpuGraphTensor *t = &g->tensors[i];
        if (t->loc != MUYU_NPU_TLOC_EXT_BUF || t->dims[2] || t->dims[3])
            return -ENOTSUP;
        size_t elem = t->dtype == MUYU_NPU_DTYPE_INT8    ? 1
                      : t->dtype == MUYU_NPU_DTYPE_INT32 ? 4
                      : t->dtype == MUYU_NPU_DTYPE_FP16  ? 2
                                                         : 0;
        const MuyuNpuBinding *buf = &buffers[t->ext_idx];
        if (!elem || !buf->data || !t->dims[0] || !t->dims[1] || t->byte_size % elem ||
            (uint64_t)t->dims[0] * t->dims[1] != t->byte_size / elem || t->byte_offset > buf->bytes ||
            t->byte_size > buf->bytes - t->byte_offset ||
            (uintptr_t)buf->data > UINTPTR_MAX - (uint64_t)t->byte_offset - t->byte_size)
            return -EINVAL;
        uintptr_t addr = (uintptr_t)buf->data + t->byte_offset;
        if (addr % elem)
            return -EINVAL;
        for (unsigned j = 0; j < i; ++j) {
            uintptr_t other = (uintptr_t)g->slots[j].external;
            if (addr < other + g->tensors[j].byte_size && other < addr + t->byte_size)
                return -EINVAL;
        }
        g->slots[i].external = (uint8_t *)buf->data + t->byte_offset;
        g->slots[i].producer = -1;
    }
    for (unsigned i = 0; i < h->n_ops; ++i) {
        const MuyuNpuGraphOp *op = &g->ops[i];
        if (spatial_op(op) || op->opcode == MUYU_NPU_GOP_BINARY_EW ||
            op->opcode == MUYU_NPU_GOP_SOFTMAX || op->opcode == MUYU_NPU_GOP_UNARY_ACT) {
            bool valid = op->opcode == MUYU_NPU_GOP_UNARY_ACT ? gelu_valid(op, g->tensors) :
                         op->opcode == MUYU_NPU_GOP_SOFTMAX ? softmax_valid(op, g->tensors) :
                         spatial_op(op) ? spatial_valid(op, g->tensors) : add_valid(op, g->tensors);
            if (!valid || g->slots[op->out].producer >= 0)
                return -EINVAL;
            g->slots[op->out].producer = (int)i;
            continue;
        }
        bool half = op->opcode == MUYU_NPU_GOP_GEMM_F16;
        if ((!half && op->opcode != MUYU_NPU_GOP_GEMM_W8A8) ||
            (op->flags &
             ~(MUYU_NPU_OP_FLAG_TRANSB | MUYU_NPU_OP_FLAG_REQUIRE_HMX | MUYU_NPU_OP_FLAG_HAS_BIAS)) ||
            (op->act != MUYU_NPU_ACT_NONE && op->act != MUYU_NPU_ACT_RELU) || op->reserved)
            return -ENOTSUP;
        for (unsigned j = 3; j < 12; ++j)
            if (op->params[j])
                return -ENOTSUP;
        bool bias = op->flags & MUYU_NPU_OP_FLAG_HAS_BIAS;
        bool trans = op->flags & MUYU_NPU_OP_FLAG_TRANSB;
        unsigned in = half ? MUYU_NPU_DTYPE_FP16 : MUYU_NPU_DTYPE_INT8;
        unsigned out = half ? MUYU_NPU_DTYPE_FP16 : MUYU_NPU_DTYPE_INT32;
        uint32_t m = op->params[0], n = op->params[1], k = op->params[2];
        if (op->n_inputs != (bias ? 3 : 2) || g->slots[op->out].producer >= 0 ||
            !graph_shape(&g->tensors[op->in[0]], in, m, k) ||
            !graph_shape(&g->tensors[op->in[1]], in, trans ? n : k, trans ? k : n) ||
            !graph_shape(&g->tensors[op->out], out, m, n) ||
            (bias && !graph_shape(&g->tensors[op->in[2]], out, 1, n)))
            return -EINVAL;
        g->slots[op->out].producer = (int)i;
    }
    for (unsigned i = 0; i < h->n_ops; ++i)
        for (unsigned j = 0; j < g->ops[i].n_inputs; ++j)
            if (g->slots[g->ops[i].in[j]].producer >= (int)i)
                return -EINVAL;
    for (unsigned i = 0; i < h->n_tensors; ++i) {
        GraphSlot *s = &g->slots[i];
        const MuyuNpuGraphTensor *t = &g->tensors[i];
        if (s->producer >= 0) {
            s->staged = malloc(t->byte_size);
            if (!s->staged)
                return -ENOMEM;
        } else if (t->dtype == MUYU_NPU_DTYPE_FP16 && !finite_array(s->external, t->byte_size / 2)) {
            return -EDOM;
        }
    }
    return 0;
}

static const void *graph_input(const GraphRun *g, unsigned id) {
    return g->slots[id].staged ? g->slots[id].staged : g->slots[id].external;
}

static int graph_steps(GraphRun *g, hmx_product product, void *ctx, unsigned budget) {
    while (budget && g->stats.completed_ops < g->hdr->n_ops) {
        const MuyuNpuGraphOp *op = &g->ops[g->stats.completed_ops];
        if (spatial_op(op) || op->opcode == MUYU_NPU_GOP_BINARY_EW ||
            op->opcode == MUYU_NPU_GOP_SOFTMAX || op->opcode == MUYU_NPU_GOP_UNARY_ACT) {
            const void *a = graph_input(g, op->in[0]);
            void *out = g->slots[op->out].staged;
            int rc = op->opcode == MUYU_NPU_GOP_UNARY_ACT ?
                     gelu_step(op->params[0], a, out, g->tensors[op->out].byte_size / 2) :
                     op->opcode == MUYU_NPU_GOP_SOFTMAX ? softmax_step(op, a, out) :
                     spatial_op(op) ? spatial_step(op, a, out)
                                    : add_step(a, graph_input(g, op->in[1]), out,
                                               g->tensors[op->out].byte_size / 2, op->act == MUYU_NPU_ACT_RELU);
            if (rc)
                return rc;
            ++g->stats.completed_ops;
            continue;
        }
        bool half = op->opcode == MUYU_NPU_GOP_GEMM_F16;
        if (!g->started) {
            const void *a = graph_input(g, op->in[0]), *b = graph_input(g, op->in[1]);
            const void *bias = op->n_inputs == 3 ? graph_input(g, op->in[2]) : NULL;
            void *out = g->slots[op->out].staged;
            unsigned m = op->params[0], n = op->params[1], k = op->params[2];
            bool trans = op->flags & MUYU_NPU_OP_FLAG_TRANSB, relu = op->act == MUYU_NPU_ACT_RELU;
            if (half) {
                // A preceding layer can overflow to infinity at its output.
                if (!finite_array(a, (size_t)m * k) || !finite_array(b, (size_t)k * n) ||
                    (bias && !finite_array(bias, n)))
                    return -EDOM;
                g->tile.half = (Gemm){.a = a,
                                      .b = b,
                                      .bias = bias,
                                      .out = out,
                                      .m = m,
                                      .n = n,
                                      .k = k,
                                      .trans_b = trans,
                                      .relu = relu};
                if (op->flags & MUYU_NPU_OP_FLAG_REQUIRE_HMX) {
                    g->tile.half.sparse = sparse_vector(&g->tile.half);
                    if (!g->tile.half.sparse) {
                        Gemm *t = &g->tile.half;
                        t->keep_zero_tiles = !has_product_block(t);
                        // An empty digit plane may repeat an identical 64-row
                        // panel thousands of times. Submit the complete first
                        // panel, including every K and N tile. Never infer a
                        // value from the sparsity check or bypass a DSP error.
                        if (t->keep_zero_tiles && m > 64 &&
                            !memcmp(t->a, t->a + 64 * t->k, (m - 64) * t->k * sizeof(*t->a)))
                            t->m = 64;
                    }
                }
            } else {
                g->tile.integer = (SignedGemm){.a = a,
                                               .b = b,
                                               .bias = bias,
                                               .out = out,
                                               .m = m,
                                               .n = n,
                                               .k = k,
                                               .trans_b = trans,
                                               .relu = relu};
            }
            g->started = true;
        }
        int rc;
        bool done;
        unsigned used;
        if (half) {
            Gemm *t = &g->tile.half;
            t->group = g->group;
            uint64_t before = t->calls;
            rc = run_tiles(t, product, ctx, budget);
            g->stats.hmx_calls += t->calls - before;
            used = t->work;
            done = t->row == t->m;
        } else {
            SignedGemm *t = &g->tile.integer;
            uint64_t before = t->calls;
            rc = signed_tiles(t, product, ctx, budget);
            used = (unsigned)(t->calls - before);
            g->stats.hmx_calls += used;
            done = t->row == t->m;
        }
        if (rc)
            return rc < 0 ? rc : -EIO;
        budget = used < budget ? budget - used : 0;
        if (!done)
            break;
        if (half && g->tile.half.m < op->params[0]) {
            // The mapped bank has drained. Replicate only the rounded,
            // biased result in staged storage, including any partial tail.
            const Gemm *t = &g->tile.half;
            for (size_t row = t->m; row < op->params[0]; row += t->m) {
                size_t rows = op->params[0] - row;
                if (rows > t->m) rows = t->m;
                memcpy(t->out + row * t->n, t->out, rows * t->n * sizeof(*t->out));
            }
        }
        ++g->stats.completed_ops;
        g->started = false;
    }
    g->remaining = budget;
    return 0;
}

static int graph_session(MatrixContext *ctx, void *opaque) {
    GraphRun *g = opaque;
    ++g->stats.sessions;
    g->error = graph_steps(g, hmx_dot, ctx, 512);
    return g->error;
}

static void finish_graph(GraphRun *g, bool publish) {
    for (unsigned i = 0; i < g->hdr->n_tensors; ++i) {
        GraphSlot *slot = &g->slots[i];
        if (publish && slot->staged)
            memcpy(slot->external, slot->staged, g->tensors[i].byte_size);
        free(slot->staged);
    }
}

static _Atomic uint64_t clean_batch_exits;

uint64_t muyu_npu_clean_batch_exits(void) {
    return atomic_load(&clean_batch_exits);
}

// Only the single-threaded system worker opts into holding exclusive
// between frames. It drains the batch on idle, model switch and shutdown.
int muyu_npu_end_batch(MuyuNpuBatch **slot) {
    if (!slot || !*slot)
        return 0;
    MuyuNpuBatch *b = *slot;
    if (!pthread_equal(b->owner, pthread_self()))
        return -EPERM;
    *slot = NULL;
    stop_pipeline(b);
    int rc = close_module(b, 0);
    if (!rc)
        atomic_fetch_add(&clean_batch_exits, 1);
    fprintf(stderr, "UserPD batch frames=%u listener=0x%08x released=%d status=%d\n",
            b->frames, (unsigned)b->loader.listener_rc, b->loader.released, rc);
    free(b->module);
    free(b);
    pthread_mutex_unlock(&exclusive);
    return rc ? -EIO : 0;
}

static bool batch_expired(const MuyuNpuBatch *b, struct timespec now) {
    return !b->remaining || b->frames >= BatchFrameLimit ||
           now.tv_sec - b->start.tv_sec > 2 ||
           (now.tv_sec - b->start.tv_sec == 2 && now.tv_nsec >= b->start.tv_nsec);
}

// Caller owns this slot. The listener and its exact module name are
// fixed before the thread starts, and stay alive until end_batch joins it.
static int open_batch(MuyuNpuBatch **slot, const char *module, struct timespec now, unsigned budget,
                      ModuleKind kind) {
    MuyuNpuBatch *b = calloc(1, sizeof(*b));
    if (!b) return -ENOMEM;
    b->module = strdup(module);
    if (!b->module) {
        free(b);
        return -ENOMEM;
    }
    if (pthread_mutex_trylock(&exclusive)) {
        free(b->module);
        free(b);
        return -EBUSY;
    }
    b->loader.kind = kind;
    if (open_module(b, b->module, 0)) {
        pthread_mutex_unlock(&exclusive);
        free(b->module);
        free(b);
        return -EIO;
    }
    b->owner = pthread_self();
    b->start = now;
    b->remaining = budget;
    *slot = b;
    return 0;
}

static int batch_graph(MuyuNpuBatch **slot, const char *module, GraphRun *g, bool mapped) {
    if (*slot && !pthread_equal((*slot)->owner, pthread_self()))
        return -EPERM;
    while (g->stats.completed_ops < g->hdr->n_ops) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now))
            return -EIO;
        if (*slot && ((*slot)->loader.kind != VectorModule || batch_expired(*slot, now) || strcmp(module, (*slot)->module) ||
                      mapped != ((*slot)->group.mapped != NULL))) {
            if (muyu_npu_end_batch(slot))
                return -EIO;
        }
        if (!*slot) {
            int opened = open_batch(slot, module, now, mapped ? BatchWorkLimit : BatchSlice, VectorModule);
            if (opened) return opened;
            MuyuNpuBatch *b = *slot;
            if (mapped) {
                muyu_cdsp_buf_t banks[PipelineBanks] = {0};
                for (unsigned i = 0; i < PipelineBanks; ++i) {
                    int rc = muyu_cdsp_mmap(b->ctx.session, sizeof(HmxMappedPlanes),
                                            MUYU_CDSP_MEM_FLAG_CONTIG | MUYU_CDSP_MEM_FLAG_DSP_MAP,
                                            0, NULL, &banks[i]);
                    if (rc || !banks[i].buf_id || !banks[i].cpu_ptr || banks[i].size < sizeof(HmxMappedPlanes))
                        return -EIO;
                    for (unsigned j = 0; j < i; ++j)
                        if (banks[j].buf_id == banks[i].buf_id || banks[j].cpu_ptr == banks[i].cpu_ptr)
                            return -EIO;
                }
                int rc = start_pipeline(b, banks);
                if (rc)
                    return rc;
            }
            ++g->stats.sessions;
        }
        MuyuNpuBatch *b = *slot;
        b->group.submit = mapped ? NULL : batch_products;
        g->group = &b->group;
        unsigned slice = mapped ? MappedSlice : BatchSlice;
        unsigned budget = b->remaining < slice ? b->remaining : slice;
        int rc = graph_steps(g, batch_dot, b, budget);
        g->group = NULL;
        if (rc)
            return rc;
        b->remaining -= budget - g->remaining;
        if (g->stats.completed_ops == g->hdr->n_ops)
            ++b->frames;
        if ((!b->remaining || b->frames >= BatchFrameLimit) && muyu_npu_end_batch(slot))
            return -EIO;
    }
    return 0;
}

static int execute_graph_impl(MuyuNpuBatch **slot, bool mapped, const char *module, const MuyuNpuGraphHdr *hdr,
                           const MuyuNpuGraphTensor *tensors, size_t tensor_count,
                           const MuyuNpuGraphOp *ops, size_t op_count, const MuyuNpuBinding *buffers,
                           size_t buffer_count, MuyuNpuExecution *execution) {
    if (execution)
        memset(execution, 0, sizeof(*execution));
    if ((mapped && !slot) || !module || !*module || !hdr || !tensors || !ops || !buffers || hdr->n_tensors != tensor_count ||
        tensor_count > MUYU_NPU_GRAPH_MAX_TENSORS || hdr->n_ops != op_count ||
        op_count > MUYU_NPU_GRAPH_MAX_OPS || buffer_count > UINT32_MAX)
        return -EINVAL;
    MuyuCdspStatus status;
    if (muyu_cdsp_query_status(NULL, &status, NULL))
        return -ENODEV;
    MuyuHexagonCapabilities caps = muyu_hexagon_caps_from_status(&status, 0, 0, 0);
    if (!caps.hmx_supported)
        return -ENOTSUP;
    GraphRun *g = calloc(1, sizeof(*g));
    if (!g)
        return -ENOMEM;
    g->hdr = hdr;
    g->tensors = tensors;
    g->ops = ops;
    int rc = prepare_graph(g, buffers, (uint32_t)buffer_count, &caps);
    if (!rc && slot) {
        rc = batch_graph(slot, module, g, mapped);
    } else if (!rc) {
        pthread_mutex_lock(&exclusive);
        while (g->stats.completed_ops < hdr->n_ops) {
            if (muyu_with_module(module, graph_session, g, 0)) {
                rc = g->error ? g->error : -EIO;
                break;
            }
        }
        pthread_mutex_unlock(&exclusive);
    }
    if (execution)
        *execution = g->stats;
    finish_graph(g, !rc);
    free(g);
    return rc;
}

int muyu_npu_execute_graph(const char *module, const MuyuNpuGraphHdr *hdr,
                           const MuyuNpuGraphTensor *tensors, size_t tensor_count,
                           const MuyuNpuGraphOp *ops, size_t op_count, const MuyuNpuBinding *buffers,
                           size_t buffer_count, MuyuNpuExecution *execution) {
    return muyu_npu_execute_batch(NULL, module, hdr, tensors, tensor_count, ops, op_count,
                                  buffers, buffer_count, execution);
}

int muyu_npu_execute_batch(MuyuNpuBatch **slot, const char *module, const MuyuNpuGraphHdr *hdr,
                           const MuyuNpuGraphTensor *tensors, size_t tensor_count,
                           const MuyuNpuGraphOp *ops, size_t op_count, const MuyuNpuBinding *buffers,
                           size_t buffer_count, MuyuNpuExecution *execution) {
    int rc = execute_graph_impl(slot, false, module, hdr, tensors, tensor_count, ops, op_count,
                                buffers, buffer_count, execution);
    if (rc && slot)
        muyu_npu_end_batch(slot);
    return rc;
}

int muyu_npu_execute_mapped_batch(MuyuNpuBatch **slot, const char *module, const MuyuNpuGraphHdr *hdr,
                           const MuyuNpuGraphTensor *tensors, size_t tensor_count,
                           const MuyuNpuGraphOp *ops, size_t op_count, const MuyuNpuBinding *buffers,
                           size_t buffer_count, MuyuNpuExecution *execution) {
    int rc = execute_graph_impl(slot, true, module, hdr, tensors, tensor_count, ops, op_count,
                                buffers, buffer_count, execution);
    if (rc && slot)
        muyu_npu_end_batch(slot);
    return rc;
}

// Three dense projections share one DMA mapping. Never send a pathname,
// arbitrary operator or caller-provided offset to the companion module.
_Static_assert(sizeof(MuyuDense3Request) == 32896 && sizeof(MuyuDense3Reply) == 16512, "dense3 ABI");
_Static_assert(offsetof(MuyuDense3Map, matrix) % MuyuDense3Page == 0 &&
                   offsetof(MuyuDense3Map, reply) % MuyuDense3Page == 0,
               "dense3 DMA alignment");
_Static_assert(offsetof(MuyuDense3CompactMap, matrix) == offsetof(MuyuDense3Map, matrix) &&
                   offsetof(MuyuDense3CompactMap, reply) == 8 * MuyuDense3Page &&
                   sizeof(MuyuDense3CompactMap) == 8 * MuyuDense3Page + sizeof(MuyuDense3Reply),
               "compact dense3 DMA alignment");

MuyuDense3Plan *muyu_dense3_prepare(const MuyuDense3Layer layers[3]) { return dense3_prepare(layers); }

void muyu_dense3_free(MuyuDense3Plan *plan) { free(plan); }

static int dense3_run(MuyuNpuBatch *b, const MuyuDense3Plan *plan, const uint16_t *input,
                      MuyuDense3Reply *reply, unsigned *work) {
    uint8_t *mapping = b->dense_map.cpu_ptr;
    const uint32_t id = b->dense_map.buf_id;
    const bool compact = b->loader.kind == CompactModule;
    const bool ordered = b->loader.kind == OrderedModule;
    const uint32_t version = compact ? MuyuDense3CompactVersion :
                             ordered ? MuyuDense3StepVersion : MuyuDense3Version;
    const uint32_t method = compact ? MuyuDense3CompactMethod :
                            ordered ? MuyuDense3StepMethod : MuyuDense3Method;
    const uint32_t replyOffset = compact ? offsetof(MuyuDense3CompactMap, reply) : offsetof(MuyuDense3Map, reply);
    MuyuDense3Request *request = (MuyuDense3Request *)mapping;
    uint8_t *matrix = mapping + offsetof(MuyuDense3Map, matrix);
    // Monotonic across batch and model changes, including failed attempts.
    static _Atomic uint32_t lastSequence;
    uint32_t sequence;
    do {
        sequence = atomic_fetch_add(&lastSequence, 1) + 1;
    } while (!sequence);
    memcpy(request->x, input, sizeof(request->x));
    request->magic = MuyuDense3Magic;
    request->version = version;
    request->sequence = sequence;
    memset(request->reserved, 0, sizeof(request->reserved));
    uint32_t coefficientBytes = sizeof(plan->packed);
    if (compact) coefficientBytes = dense3_compact_pack(matrix, plan->packed);
    else memcpy(matrix, plan->packed, coefficientBytes);
    memset(mapping + replyOffset, 0xff, sizeof(*reply));
    muyu_cdsp_arg_t args[] = {
        {.buf_id = id, .offset = 0, .len = sizeof(*request)},
        {.buf_id = id, .offset = offsetof(MuyuDense3Map, matrix), .len = coefficientBytes},
        {.buf_id = id, .offset = replyOffset, .len = sizeof(*reply)}};
    muyu_cdsp_invoke_result_t result = {0};
    b->power_requested = true;
    int rc = muyu_cdsp_invoke(b->ctx.session, b->ctx.handle, MUYU_RPC_SCALARS_MAKE(method, 2, 1),
                              args, 3000, &result);
    if (rc || result.status || result.dsp_ret) return -EIO;
    atomic_fetch_add(&batch_rpcs, 1);
    // Validate and publish the same private copy, never a second DMA read.
    memcpy(reply, mapping + replyOffset, sizeof(*reply));
    if (reply->magic != MuyuDense3Magic || reply->version != version || reply->sequence != sequence)
        return -EPROTO;
    for (unsigned i = 0; i < 26; ++i)
        if (reply->reserved[i]) return -EPROTO;
    unsigned products = 0;
    for (unsigned i = 0; i < 3; ++i) {
        // Method 13 uses one product per column or one per exact
        // 16-column group. Method 12 uses 8 blocks of 1 to 6 digits.
        unsigned columns = i == 2 ? 4 : 8;
        unsigned count = reply->products[i];
        if (compact) {
            if (count != MuyuDense3CompactTiles) return -EPROTO;
        } else if (ordered) {
            if (count != 16 * columns && count != 256 * columns) return -EPROTO;
        } else if (count % columns || count < 8 * columns || count > 8 * columns * (i ? 5 : 6))
            return -EPROTO;
        products += count;
    }
    // The compact count was checked per layer above. Its independent
    // reference is the same ascending-column FP16 FMA as method 13.
    rc = (compact || ordered)
             ? dense3_ordered_reference(plan, input, reply->y, NULL, compact ? NULL : reply->products)
             : dense3_reference(plan, input, reply->y, NULL, reply->products);
    if (!rc) *work = products;
    return rc;
}

enum { OrderedWorkLimit = 256 * (8 + 8 + 4) };

static int dense3_session(MuyuNpuBatch **slot, const char *module, ModuleKind kind) {
    MuyuCdspStatus status;
    if (muyu_cdsp_query_status(NULL, &status, NULL)) return -ENODEV;
    MuyuHexagonCapabilities caps = muyu_hexagon_caps_from_status(&status, 0, 0, 0);
    if (!caps.hmx_supported) return -ENODEV;
    if (caps.vtcm_size_bytes < MuyuDense3Vtcm) return -ENOTSUP;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return -EIO;
    const unsigned maxWork = kind == DenseModule ? 8 * (8 * 6 + 8 * 5 + 4 * 5) : OrderedWorkLimit;
    if (*slot && ((*slot)->loader.kind != kind || batch_expired(*slot, now) || strcmp(module, (*slot)->module) ||
                  (*slot)->remaining < maxWork)) {
        if (muyu_npu_end_batch(slot)) return -EIO;
    }
    if (!*slot) {
        int rc = open_batch(slot, module, now, BatchWorkLimit, kind);
        if (rc) return rc;
        MuyuNpuBatch *b = *slot;
        muyu_cdsp_buf_t *dma = &b->dense_map;
        size_t size = kind == CompactModule ? sizeof(MuyuDense3CompactMap) : sizeof(MuyuDense3Map);
        rc = muyu_cdsp_mmap(b->ctx.session, size,
                            MUYU_CDSP_MEM_FLAG_CONTIG | MUYU_CDSP_MEM_FLAG_DSP_MAP, MuyuDense3Page, NULL, dma);
        if (rc || !dma->buf_id || !dma->cpu_ptr || dma->size < size ||
            ((uintptr_t)dma->cpu_ptr & 127) || dma->buf_id == b->loader.elf.buf_id ||
            dma->buf_id == b->loader.heap.buf_id) {
            return -EIO;
        }
    }
    return 0;
}

static int dense3_predict(MuyuNpuBatch **slot, const char *module, const MuyuDense3Plan *plan,
                          const uint16_t *input, size_t inputs, uint16_t *output, size_t outputs,
                          uint64_t *products, ModuleKind kind) {
    if (products) *products = 0;
    if (!slot) return -EINVAL;
    if (*slot && !pthread_equal((*slot)->owner, pthread_self())) return -EPERM;
    int rc;
    if (!module || !module[0] || !plan || !input || !output || inputs != MuyuDense3Inputs ||
        outputs != MuyuDense3Outputs || (((uintptr_t)input | (uintptr_t)output) & 1))
        rc = -EINVAL;
    else if (!finite_array(input, inputs))
        rc = -EDOM;
    else
        rc = dense3_session(slot, module, kind);
    if (rc) return muyu_npu_end_batch(slot) ? -EIO : rc;
    MuyuNpuBatch *b = *slot;
    MuyuDense3Reply reply;
    unsigned work = 0;
    rc = dense3_run(b, plan, input, &reply, &work);
    if (rc) return muyu_npu_end_batch(slot) ? -EIO : rc;
    // Method 14 still performs the full ordered HVX reduction. Preserve
    // the conservative batch lifetime while reporting only actual HMX tiles.
    b->remaining -= kind == CompactModule ? OrderedWorkLimit : work;
    ++b->frames;
    if ((!b->remaining || b->frames >= BatchFrameLimit) && muyu_npu_end_batch(slot)) return -EIO;
    memcpy(output, reply.y, sizeof(reply.y));
    if (products) *products = work;
    return 0;
}

int muyu_dense3_predict(MuyuNpuBatch **slot, const char *module, const MuyuDense3Plan *plan,
                        const uint16_t *input, size_t inputs, uint16_t *output, size_t outputs,
                        uint64_t *products) {
    return dense3_predict(slot, module, plan, input, inputs, output, outputs, products, DenseModule);
}

int muyu_dense3_predict_ordered(MuyuNpuBatch **slot, const char *module, const MuyuDense3Plan *plan,
                                const uint16_t *input, size_t inputs, uint16_t *output, size_t outputs,
                                uint64_t *products) {
    return dense3_predict(slot, module, plan, input, inputs, output, outputs, products, OrderedModule);
}

int muyu_dense3_predict_compact(MuyuNpuBatch **slot, const char *module, const MuyuDense3Plan *plan,
                                const uint16_t *input, size_t inputs, uint16_t *output, size_t outputs,
                                uint64_t *products) {
    return dense3_predict(slot, module, plan, input, inputs, output, outputs, products, CompactModule);
}
