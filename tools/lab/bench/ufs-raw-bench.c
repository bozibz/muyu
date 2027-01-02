// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * ufs-raw-bench: bare-metal storage benchmark using incompressible deterministic
 * per-block buffers, F_NOCACHE (bypassing page cache & zero-page compression),
 * optional multi-threaded queue depth (--qd N), and per-block checksum verification.
 *
 * Build on macOS / arm64e target (16K-aligned ad-hoc signature for 16K kernels):
 *   clang -arch arm64e -O2 -Wall -Wextra -Werror -pthread -o tools/bench/out/ufs-raw-bench tools/bench/ufs-raw-bench.c
 *   codesign --force --sign - --pagesize 16384 tools/bench/out/ufs-raw-bench
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define PAGE_ALIGN 16384UL
#define RAND_BLOCK_BYTES 4096UL
#define RAND_BLOCK_WORDS (RAND_BLOCK_BYTES / sizeof(uint64_t))
#define MAX_QD 64U

#define PHASE_SEQ  1U
#define PHASE_RNDW 4U

typedef struct {
    const char *path;
    uint64_t size_mb;
    uint64_t block_kb;
    uint64_t rand_ops;
    uint64_t max_sec;
    uint64_t seed;
    uint32_t qd;
    int verify;
    int nocache;
    int fullfsync;
    int keep;
    int json_only;
    const char *json_out;
} config_t;

typedef struct {
    uint64_t bytes;
    uint64_t ops;
    double elapsed_s;
    double mb_s;
    double iops;
    double lat_avg_us;
    double lat_p50_us;
    double lat_p95_us;
    int timed_out;
} phase_result_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint32_t count;
    uint32_t waiting;
    uint32_t generation;
    int aborted;
} sync_barrier_t;

static int barrier_init(sync_barrier_t *b, uint32_t count) {
    if (pthread_mutex_init(&b->mu, NULL) != 0) return -1;
    if (pthread_cond_init(&b->cv, NULL) != 0) {
        pthread_mutex_destroy(&b->mu);
        return -1;
    }
    b->count = count;
    b->waiting = 0;
    b->generation = 0;
    b->aborted = 0;
    return 0;
}

static void barrier_reset(sync_barrier_t *b) {
    pthread_mutex_lock(&b->mu);
    b->waiting = 0;
    b->generation = 0;
    b->aborted = 0;
    pthread_mutex_unlock(&b->mu);
}

static void barrier_abort(sync_barrier_t *b) {
    pthread_mutex_lock(&b->mu);
    b->aborted = 1;
    pthread_cond_broadcast(&b->cv);
    pthread_mutex_unlock(&b->mu);
}

static void barrier_destroy(sync_barrier_t *b) {
    pthread_cond_destroy(&b->cv);
    pthread_mutex_destroy(&b->mu);
}

static int barrier_wait(sync_barrier_t *b) {
    pthread_mutex_lock(&b->mu);
    if (b->aborted) {
        pthread_mutex_unlock(&b->mu);
        return -1;
    }
    uint32_t gen = b->generation;
    if (++b->waiting == b->count) {
        b->waiting = 0;
        b->generation++;
        pthread_cond_broadcast(&b->cv);
    } else {
        while (gen == b->generation && !b->aborted) {
            pthread_cond_wait(&b->cv, &b->mu);
        }
    }
    int aborted = b->aborted;
    pthread_mutex_unlock(&b->mu);
    return aborted ? -1 : 0;
}

static inline uint64_t mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static inline uint64_t xorshift64star(uint64_t *state) {
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static inline uint64_t block_key(uint64_t seed, uint32_t phase, uint64_t blk_idx, uint32_t gen) {
    uint64_t h = seed ^ ((uint64_t)phase * 0x517CC1B727220A95ULL);
    h ^= blk_idx * 0xD6E8FEB86659FD93ULL;
    h ^= (uint64_t)gen * 0xA0761D6478BD642FULL;
    return mix64(h);
}

static inline uint64_t block_checksum_words(const uint64_t *w) {
    uint64_t c = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < RAND_BLOCK_WORDS - 1; i++) {
        c ^= w[i];
        c = (c << 13) | (c >> 51);
        c *= 0x100000001B3ULL;
    }
    return c;
}

static void init_template_4k(uint64_t tmpl[RAND_BLOCK_WORDS], uint64_t seed) {
    uint64_t s = seed ? seed : 0x9E3779B97F4A7C15ULL;
    for (size_t i = 0; i < RAND_BLOCK_WORDS; i++) {
        tmpl[i] = xorshift64star(&s);
    }
}

static void fill_block_4k(uint8_t *buf, const uint64_t tmpl[RAND_BLOCK_WORDS],
                          uint64_t seed, uint32_t phase, uint64_t blk_idx, uint32_t gen) {
    uint64_t *w = (uint64_t *)buf;
    const uint64_t key = block_key(seed, phase, blk_idx, gen);
    w[0] = key;
    w[1] = mix64(key ^ 1ULL);
    for (size_t i = 2; i < RAND_BLOCK_WORDS - 2; i++) {
        w[i] = tmpl[i] ^ key;
    }
    w[RAND_BLOCK_WORDS - 2] = mix64(key ^ (RAND_BLOCK_WORDS - 2));
    w[RAND_BLOCK_WORDS - 1] = block_checksum_words(w);
}

static int verify_block_4k(const uint8_t *buf, const uint64_t tmpl[RAND_BLOCK_WORDS],
                           uint64_t seed, uint32_t phase, uint64_t blk_idx, uint32_t gen,
                           const char *label) {
    const uint64_t *w = (const uint64_t *)buf;
    const uint64_t key = block_key(seed, phase, blk_idx, gen);
    const uint64_t exp1 = mix64(key ^ 1ULL);
    const uint64_t exp_pen = mix64(key ^ (RAND_BLOCK_WORDS - 2));
    if (w[0] != key || w[1] != exp1 || w[RAND_BLOCK_WORDS - 2] != exp_pen) {
        fprintf(stderr,
                "ERROR: CORRUPTION in %s at blk=%" PRIu64 " (off=%" PRIu64 ") phase=%u gen=%u: "
                "header/footer mismatch got=[0x%016" PRIx64 ",0x%016" PRIx64 ",0x%016" PRIx64 "] "
                "exp=[0x%016" PRIx64 ",0x%016" PRIx64 ",0x%016" PRIx64 "]\n",
                label, blk_idx, blk_idx * RAND_BLOCK_BYTES, phase, gen,
                w[0], w[1], w[RAND_BLOCK_WORDS - 2], key, exp1, exp_pen);
        return -1;
    }
    for (size_t i = 2; i < RAND_BLOCK_WORDS - 2; i++) {
        const uint64_t exp = tmpl[i] ^ key;
        if (w[i] != exp) {
            fprintf(stderr,
                    "ERROR: CORRUPTION in %s at blk=%" PRIu64 " word=%zu (off=%" PRIu64 ") phase=%u gen=%u: "
                    "got=0x%016" PRIx64 " exp=0x%016" PRIx64 "\n",
                    label, blk_idx, i, blk_idx * RAND_BLOCK_BYTES + i * 8ULL, phase, gen, w[i], exp);
            return -1;
        }
    }
    const uint64_t got_csum = w[RAND_BLOCK_WORDS - 1];
    const uint64_t exp_csum = block_checksum_words(w);
    if (got_csum != exp_csum) {
        fprintf(stderr,
                "ERROR: CORRUPTION in %s at blk=%" PRIu64 " checksum mismatch: "
                "got=0x%016" PRIx64 " exp=0x%016" PRIx64 "\n",
                label, blk_idx, got_csum, exp_csum);
        return -1;
    }
    return 0;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) != 0) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static void compute_lat_stats(uint64_t *lats, uint64_t count, phase_result_t *res) {
    if (count == 0) {
        res->lat_avg_us = 0.0;
        res->lat_p50_us = 0.0;
        res->lat_p95_us = 0.0;
        return;
    }
    uint64_t sum = 0;
    for (uint64_t i = 0; i < count; i++) {
        sum += lats[i];
    }
    qsort(lats, (size_t)count, sizeof(uint64_t), cmp_u64);
    uint64_t p50_idx = (count * 50ULL) / 100ULL;
    uint64_t p95_idx = (count * 95ULL) / 100ULL;
    if (p50_idx >= count) p50_idx = count - 1;
    if (p95_idx >= count) p95_idx = count - 1;
    res->lat_avg_us = ((double)sum / (double)count) / 1000.0;
    res->lat_p50_us = (double)lats[p50_idx] / 1000.0;
    res->lat_p95_us = (double)lats[p95_idx] / 1000.0;
}

static int sync_fd(int fd, int fullfsync) {
#ifdef F_FULLFSYNC
    if (fullfsync) {
        if (fcntl(fd, F_FULLFSYNC) == 0) {
            return 0;
        }
    }
#else
    (void)fullfsync;
#endif
    return fsync(fd);
}

static int pwrite_all(int fd, const uint8_t *buf, size_t len, uint64_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, buf + done, len - done, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int pread_all(int fd, uint8_t *buf, size_t len, uint64_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, buf + done, len - done, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

typedef struct {
    int fd;
    uint32_t qd;
    int verify;
    uint64_t seed;
    uint64_t total_bytes;
    uint64_t total_chunks;
    size_t block_bytes;
    uint64_t num_4k_blocks;
    uint64_t rand_ops;
    uint64_t max_ns;
    const uint64_t *tmpl;
    uint32_t *blk_phase;   /* owned exclusively per block during RNDW via blk % qd == tid */
    uint32_t *blk_gen;
    uint64_t *lats;        /* preallocated rand_ops array, partitioned across threads */
    sync_barrier_t barrier;
    _Atomic uint64_t next_chunk;
    _Atomic uint64_t t_start_ns;
    _Atomic int failed;
    _Atomic int timed_out;
    _Atomic uint64_t verify_errors;
    _Atomic uint64_t checksum_xor;
    _Atomic uint64_t bytes_done;
    _Atomic uint64_t ops_done;
    _Atomic uint64_t verified_rndw_blocks;
} shared_ctx_t;

typedef struct {
    shared_ctx_t *ctx;
    uint32_t tid;
    uint8_t *buf;
    uint64_t op_start;
    uint64_t op_cap;
    uint64_t ops_done;
} worker_arg_t;

static void *seq_write_worker(void *raw) {
    worker_arg_t *w = (worker_arg_t *)raw;
    shared_ctx_t *c = w->ctx;
    uint64_t my_bytes = 0;

    if (barrier_wait(&c->barrier) != 0) return NULL;
    if (w->tid == 0) {
        atomic_store_explicit(&c->t_start_ns, now_ns(), memory_order_release);
    }
    if (barrier_wait(&c->barrier) != 0) return NULL;

    for (;;) {
        if (atomic_load_explicit(&c->failed, memory_order_relaxed)) break;
        const uint64_t chunk_idx = atomic_fetch_add_explicit(&c->next_chunk, 1ULL, memory_order_relaxed);
        if (chunk_idx >= c->total_chunks) break;
        const uint64_t off = chunk_idx * (uint64_t)c->block_bytes;
        size_t len = c->block_bytes;
        if (c->total_bytes - off < len) len = (size_t)(c->total_bytes - off);
        const uint64_t base_blk = off / RAND_BLOCK_BYTES;
        const size_t n_blks = len / RAND_BLOCK_BYTES;
        for (size_t b = 0; b < n_blks; b++) {
            const uint64_t blk = base_blk + b;
            fill_block_4k(w->buf + b * RAND_BLOCK_BYTES, c->tmpl, c->seed, PHASE_SEQ, blk, 1U);
            c->blk_phase[blk] = PHASE_SEQ;
            c->blk_gen[blk] = 1U;
        }
        if (pwrite_all(c->fd, w->buf, len, off) != 0) {
            fprintf(stderr, "ERROR: seq write failed at off=%" PRIu64 " (tid=%u): %s\n",
                    off, w->tid, strerror(errno));
            atomic_store_explicit(&c->failed, 1, memory_order_release);
            break;
        }
        my_bytes += len;
    }
    atomic_fetch_add_explicit(&c->bytes_done, my_bytes, memory_order_relaxed);
    return NULL;
}

static void *seq_read_worker(void *raw) {
    worker_arg_t *w = (worker_arg_t *)raw;
    shared_ctx_t *c = w->ctx;
    uint64_t my_bytes = 0;
    uint64_t my_csum = 0;

    if (barrier_wait(&c->barrier) != 0) return NULL;
    if (w->tid == 0) {
        atomic_store_explicit(&c->t_start_ns, now_ns(), memory_order_release);
    }
    if (barrier_wait(&c->barrier) != 0) return NULL;

    for (;;) {
        if (atomic_load_explicit(&c->failed, memory_order_relaxed)) break;
        const uint64_t chunk_idx = atomic_fetch_add_explicit(&c->next_chunk, 1ULL, memory_order_relaxed);
        if (chunk_idx >= c->total_chunks) break;
        const uint64_t off = chunk_idx * (uint64_t)c->block_bytes;
        size_t len = c->block_bytes;
        if (c->total_bytes - off < len) len = (size_t)(c->total_bytes - off);
        if (pread_all(c->fd, w->buf, len, off) != 0) {
            fprintf(stderr, "ERROR: seq read failed at off=%" PRIu64 " (tid=%u): %s\n",
                    off, w->tid, strerror(errno));
            atomic_store_explicit(&c->failed, 1, memory_order_release);
            break;
        }
        if (c->verify) {
            const uint64_t base_blk = off / RAND_BLOCK_BYTES;
            const size_t n_blks = len / RAND_BLOCK_BYTES;
            for (size_t b = 0; b < n_blks; b++) {
                const uint64_t blk = base_blk + b;
                if (verify_block_4k(w->buf + b * RAND_BLOCK_BYTES, c->tmpl, c->seed,
                                    c->blk_phase[blk], blk, c->blk_gen[blk], "seq_read") != 0) {
                    atomic_fetch_add_explicit(&c->verify_errors, 1ULL, memory_order_relaxed);
                    atomic_store_explicit(&c->failed, 1, memory_order_release);
                    atomic_fetch_add_explicit(&c->bytes_done, my_bytes, memory_order_relaxed);
                    atomic_fetch_xor_explicit(&c->checksum_xor, my_csum, memory_order_relaxed);
                    return NULL;
                }
            }
        }
        const uint64_t *p64 = (const uint64_t *)w->buf;
        my_csum ^= p64[0];
        if (len >= RAND_BLOCK_BYTES) {
            my_csum ^= p64[(len / sizeof(uint64_t)) - 1];
        }
        my_bytes += len;
    }
    atomic_fetch_add_explicit(&c->bytes_done, my_bytes, memory_order_relaxed);
    atomic_fetch_xor_explicit(&c->checksum_xor, my_csum, memory_order_relaxed);
    return NULL;
}

static void *rand_read_worker(void *raw) {
    worker_arg_t *w = (worker_arg_t *)raw;
    shared_ctx_t *c = w->ctx;
    uint64_t prng = mix64(c->seed ^ ((uint64_t)(w->tid + 1U) * 0x9E3779B97F4A7C15ULL) ^ 0xCAFEBABEULL);
    if (!prng) prng = 1ULL;
    uint64_t my_csum = 0;
    uint64_t done = 0;

    if (barrier_wait(&c->barrier) != 0) return NULL;
    if (w->tid == 0) {
        atomic_store_explicit(&c->t_start_ns, now_ns(), memory_order_release);
    }
    if (barrier_wait(&c->barrier) != 0) return NULL;
    const uint64_t t0 = atomic_load_explicit(&c->t_start_ns, memory_order_acquire);

    for (uint64_t i = 0; i < w->op_cap; i++) {
        if (atomic_load_explicit(&c->failed, memory_order_relaxed)) break;
        const uint64_t blk = xorshift64star(&prng) % c->num_4k_blocks;
        const uint64_t off = blk * RAND_BLOCK_BYTES;
        const uint64_t op0 = now_ns();
        const ssize_t n = pread(c->fd, w->buf, RAND_BLOCK_BYTES, (off_t)off);
        const uint64_t op1 = now_ns();
        if (n != (ssize_t)RAND_BLOCK_BYTES) {
            fprintf(stderr, "ERROR: rand pread failed at blk=%" PRIu64 " off=%" PRIu64 " (tid=%u): %s\n",
                    blk, off, w->tid, n < 0 ? strerror(errno) : "short read");
            atomic_store_explicit(&c->failed, 1, memory_order_release);
            break;
        }
        if (c->verify) {
            if (verify_block_4k(w->buf, c->tmpl, c->seed,
                                c->blk_phase[blk], blk, c->blk_gen[blk], "rand_read_4k") != 0) {
                atomic_fetch_add_explicit(&c->verify_errors, 1ULL, memory_order_relaxed);
                atomic_store_explicit(&c->failed, 1, memory_order_release);
                break;
            }
        }
        my_csum ^= *(const uint64_t *)w->buf;
        c->lats[w->op_start + done] = op1 - op0;
        done++;
        if (c->max_ns > 0 && (op1 - t0) >= c->max_ns) {
            atomic_store_explicit(&c->timed_out, 1, memory_order_relaxed);
            break;
        }
    }
    w->ops_done = done;
    atomic_fetch_add_explicit(&c->ops_done, done, memory_order_relaxed);
    atomic_fetch_xor_explicit(&c->checksum_xor, my_csum, memory_order_relaxed);
    return NULL;
}

static void *rand_write_worker(void *raw) {
    worker_arg_t *w = (worker_arg_t *)raw;
    shared_ctx_t *c = w->ctx;
    uint64_t prng = mix64(c->seed ^ ((uint64_t)(w->tid + 1U) * 0xBF58476D1CE4E5B9ULL) ^ 0xFEEDFACEULL);
    if (!prng) prng = 1ULL;
    const uint64_t stride = (uint64_t)c->qd;
    const uint64_t slots = (c->num_4k_blocks - w->tid + stride - 1ULL) / stride;
    uint64_t done = 0;

    if (barrier_wait(&c->barrier) != 0) return NULL;
    if (w->tid == 0) {
        atomic_store_explicit(&c->t_start_ns, now_ns(), memory_order_release);
    }
    if (barrier_wait(&c->barrier) != 0) return NULL;
    const uint64_t t0 = atomic_load_explicit(&c->t_start_ns, memory_order_acquire);

    for (uint64_t i = 0; i < w->op_cap; i++) {
        if (atomic_load_explicit(&c->failed, memory_order_relaxed)) break;
        /* Stripe random blocks across threads (blk % qd == tid) so concurrent threads never race
         * on the same 4 KiB block and post-write verification is 100% deterministic. */
        const uint64_t blk = (xorshift64star(&prng) % slots) * stride + w->tid;
        const uint64_t off = blk * RAND_BLOCK_BYTES;
        const uint32_t gen = c->blk_gen[blk] + 1U;
        fill_block_4k(w->buf, c->tmpl, c->seed, PHASE_RNDW, blk, gen);
        c->blk_phase[blk] = PHASE_RNDW;
        c->blk_gen[blk] = gen;

        const uint64_t op0 = now_ns();
        const ssize_t n = pwrite(c->fd, w->buf, RAND_BLOCK_BYTES, (off_t)off);
        const uint64_t op1 = now_ns();
        if (n != (ssize_t)RAND_BLOCK_BYTES) {
            fprintf(stderr, "ERROR: rand pwrite failed at blk=%" PRIu64 " off=%" PRIu64 " (tid=%u): %s\n",
                    blk, off, w->tid, n < 0 ? strerror(errno) : "short write");
            atomic_store_explicit(&c->failed, 1, memory_order_release);
            break;
        }
        c->lats[w->op_start + done] = op1 - op0;
        done++;
        if (c->max_ns > 0 && (op1 - t0) >= c->max_ns) {
            atomic_store_explicit(&c->timed_out, 1, memory_order_relaxed);
            break;
        }
    }
    w->ops_done = done;
    atomic_fetch_add_explicit(&c->ops_done, done, memory_order_relaxed);
    return NULL;
}

static void *verify_all_worker(void *raw) {
    worker_arg_t *w = (worker_arg_t *)raw;
    shared_ctx_t *c = w->ctx;
    uint64_t my_rndw_verified = 0;

    for (;;) {
        if (atomic_load_explicit(&c->failed, memory_order_relaxed)) break;
        const uint64_t chunk_idx = atomic_fetch_add_explicit(&c->next_chunk, 1ULL, memory_order_relaxed);
        if (chunk_idx >= c->total_chunks) break;
        const uint64_t off = chunk_idx * (uint64_t)c->block_bytes;
        size_t len = c->block_bytes;
        if (c->total_bytes - off < len) len = (size_t)(c->total_bytes - off);
        if (pread_all(c->fd, w->buf, len, off) != 0) {
            fprintf(stderr, "ERROR: post-rand-write verify read failed at off=%" PRIu64 ": %s\n",
                    off, strerror(errno));
            atomic_store_explicit(&c->failed, 1, memory_order_release);
            break;
        }
        const uint64_t base_blk = off / RAND_BLOCK_BYTES;
        const size_t n_blks = len / RAND_BLOCK_BYTES;
        for (size_t b = 0; b < n_blks; b++) {
            const uint64_t blk = base_blk + b;
            if (verify_block_4k(w->buf + b * RAND_BLOCK_BYTES, c->tmpl, c->seed,
                                c->blk_phase[blk], blk, c->blk_gen[blk], "post_rand_write") != 0) {
                atomic_fetch_add_explicit(&c->verify_errors, 1ULL, memory_order_relaxed);
                atomic_store_explicit(&c->failed, 1, memory_order_release);
                atomic_fetch_add_explicit(&c->verified_rndw_blocks, my_rndw_verified, memory_order_relaxed);
                return NULL;
            }
            if (c->blk_phase[blk] == PHASE_RNDW) my_rndw_verified++;
        }
    }
    atomic_fetch_add_explicit(&c->verified_rndw_blocks, my_rndw_verified, memory_order_relaxed);
    return NULL;
}

static int run_threads(shared_ctx_t *ctx, worker_arg_t *workers, void *(*fn)(void *),
                       uint64_t *out_t0, uint64_t *out_t1) {
    pthread_t threads[MAX_QD];
    barrier_reset(&ctx->barrier);
    atomic_store_explicit(&ctx->next_chunk, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&ctx->bytes_done, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&ctx->ops_done, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&ctx->timed_out, 0, memory_order_relaxed);
    atomic_store_explicit(&ctx->t_start_ns, 0ULL, memory_order_relaxed);
    uint32_t started = 0;
    for (uint32_t i = 0; i < ctx->qd; i++) {
        if (pthread_create(&threads[i], NULL, fn, &workers[i]) != 0) {
            fprintf(stderr, "ERROR: pthread_create(%u) failed: %s\n", i, strerror(errno));
            atomic_store_explicit(&ctx->failed, 1, memory_order_release);
            barrier_abort(&ctx->barrier);
            break;
        }
        started++;
    }
    for (uint32_t i = 0; i < started; i++) {
        pthread_join(threads[i], NULL);
    }
    if (out_t0) *out_t0 = atomic_load_explicit(&ctx->t_start_ns, memory_order_acquire);
    if (out_t1) *out_t1 = now_ns();
    return (started == ctx->qd && !atomic_load_explicit(&ctx->failed, memory_order_acquire)) ? 0 : -1;
}

static uint64_t compact_lats(uint64_t *lats, const worker_arg_t *workers, uint32_t qd) {
    uint64_t dst = 0;
    for (uint32_t i = 0; i < qd; i++) {
        const uint64_t n = workers[i].ops_done;
        if (n > 0 && dst != workers[i].op_start) {
            memmove(lats + dst, lats + workers[i].op_start, (size_t)n * sizeof(uint64_t));
        }
        dst += n;
    }
    return dst;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  --path PATH        Directory or target file path (default: /tmp)\n"
        "  --size-mb N        Sequential R/W size & rand extent in MiB (default: 256)\n"
        "  --block-kb N       Sequential I/O block size in KiB, multiple of 4 (default: 1024)\n"
        "  --qd N             Queue depth / concurrent worker threads, 1..64 (default: 1)\n"
        "  --rand-ops N       Random 4 KiB ops per R/W phase (default: 4096)\n"
        "  --max-sec S        Max seconds per random phase, 0=unlimited (default: 60)\n"
        "  --seed HEX_OR_DEC  PRNG seed (non-zero)\n"
        "  --verify           Verify every 4 KiB block checksum & payload (default)\n"
        "  --no-verify        Skip readback payload verification\n"
        "  --nocache          Use F_NOCACHE to bypass page cache (default)\n"
        "  --cache            Allow page cache\n"
        "  --fullfsync        Use F_FULLFSYNC instead of fsync\n"
        "  --keep             Do not unlink test file on exit\n"
        "  --json             Print JSON only to stdout\n"
        "  --json-out FILE    Write JSON report to FILE\n"
        "  --help, -h         Show this help\n",
        prog);
}

static int parse_u64(const char *s, uint64_t *out) {
    if (!s || !*s) return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

static int parse_args(int argc, char **argv, config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->path = "/tmp";
    cfg->size_mb = 256;
    cfg->block_kb = 1024;
    cfg->rand_ops = 4096;
    cfg->max_sec = 60;
    cfg->seed = 0x9E3779B97F4A7C15ULL;
    cfg->qd = 1;
    cfg->verify = 1;
    cfg->nocache = 1;
    cfg->fullfsync = 0;
    cfg->keep = 0;
    cfg->json_only = 0;
    cfg->json_out = NULL;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(argv[0]);
            return 1;
        } else if (strcmp(arg, "--path") == 0 && i + 1 < argc) {
            cfg->path = argv[++i];
        } else if (strcmp(arg, "--size-mb") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &cfg->size_mb) != 0 || cfg->size_mb == 0) {
                fprintf(stderr, "ERROR: invalid --size-mb\n");
                return 2;
            }
        } else if (strcmp(arg, "--block-kb") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &cfg->block_kb) != 0 || cfg->block_kb < 4 || (cfg->block_kb % 4) != 0) {
                fprintf(stderr, "ERROR: invalid --block-kb (must be >= 4 and multiple of 4)\n");
                return 2;
            }
        } else if (strcmp(arg, "--qd") == 0 && i + 1 < argc) {
            uint64_t qd = 0;
            if (parse_u64(argv[++i], &qd) != 0 || qd == 0 || qd > MAX_QD) {
                fprintf(stderr, "ERROR: invalid --qd (must be 1..%u)\n", MAX_QD);
                return 2;
            }
            cfg->qd = (uint32_t)qd;
        } else if (strcmp(arg, "--rand-ops") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &cfg->rand_ops) != 0) {
                fprintf(stderr, "ERROR: invalid --rand-ops\n");
                return 2;
            }
        } else if (strcmp(arg, "--max-sec") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &cfg->max_sec) != 0) {
                fprintf(stderr, "ERROR: invalid --max-sec\n");
                return 2;
            }
        } else if (strcmp(arg, "--seed") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &cfg->seed) != 0 || cfg->seed == 0) {
                fprintf(stderr, "ERROR: invalid --seed (must be non-zero)\n");
                return 2;
            }
        } else if (strcmp(arg, "--verify") == 0) {
            cfg->verify = 1;
        } else if (strcmp(arg, "--no-verify") == 0) {
            cfg->verify = 0;
        } else if (strcmp(arg, "--nocache") == 0) {
            cfg->nocache = 1;
        } else if (strcmp(arg, "--cache") == 0) {
            cfg->nocache = 0;
        } else if (strcmp(arg, "--fullfsync") == 0) {
            cfg->fullfsync = 1;
        } else if (strcmp(arg, "--keep") == 0) {
            cfg->keep = 1;
        } else if (strcmp(arg, "--json") == 0) {
            cfg->json_only = 1;
        } else if (strcmp(arg, "--json-out") == 0 && i + 1 < argc) {
            cfg->json_out = argv[++i];
        } else {
            fprintf(stderr, "ERROR: unknown or incomplete option: %s\n", arg);
            print_usage(argv[0]);
            return 2;
        }
    }
    return 0;
}

static void emit_json(FILE *fp, const config_t *cfg, const char *target_file,
                      int nocache_active, uint64_t checksum, uint64_t verify_errors,
                      uint64_t verified_rndw_blocks,
                      const phase_result_t *seq_w, const phase_result_t *seq_r,
                      const phase_result_t *rnd_r, const phase_result_t *rnd_w) {
    fprintf(fp, "{\n");
    fprintf(fp, "  \"tool\": \"ufs-raw-bench\",\n");
    fprintf(fp, "  \"target_file\": \"%s\",\n", target_file);
    fprintf(fp, "  \"size_mb\": %" PRIu64 ",\n", cfg->size_mb);
    fprintf(fp, "  \"block_kb\": %" PRIu64 ",\n", cfg->block_kb);
    fprintf(fp, "  \"qd\": %u,\n", cfg->qd);
    fprintf(fp, "  \"verify\": %s,\n", cfg->verify ? "true" : "false");
    fprintf(fp, "  \"verify_errors\": %" PRIu64 ",\n", verify_errors);
    fprintf(fp, "  \"verified_rndw_blocks\": %" PRIu64 ",\n", verified_rndw_blocks);
    fprintf(fp, "  \"nocache_requested\": %s,\n", cfg->nocache ? "true" : "false");
    fprintf(fp, "  \"nocache_active\": %s,\n", nocache_active ? "true" : "false");
    fprintf(fp, "  \"fullfsync\": %s,\n", cfg->fullfsync ? "true" : "false");
    fprintf(fp, "  \"seed\": \"0x%016" PRIx64 "\",\n", cfg->seed);
    fprintf(fp, "  \"read_checksum\": \"0x%016" PRIx64 "\",\n", checksum);
    fprintf(fp, "  \"seq_write\": { \"bytes\": %" PRIu64 ", \"elapsed_s\": %.6f, \"mb_s\": %.2f },\n",
            seq_w->bytes, seq_w->elapsed_s, seq_w->mb_s);
    fprintf(fp, "  \"seq_read\": { \"bytes\": %" PRIu64 ", \"elapsed_s\": %.6f, \"mb_s\": %.2f },\n",
            seq_r->bytes, seq_r->elapsed_s, seq_r->mb_s);
    fprintf(fp, "  \"rand_read_4k\": { \"ops\": %" PRIu64 ", \"bytes\": %" PRIu64 ", \"elapsed_s\": %.6f, \"iops\": %.1f, \"mb_s\": %.2f, \"lat_avg_us\": %.2f, \"lat_p50_us\": %.2f, \"lat_p95_us\": %.2f, \"timed_out\": %s },\n",
            rnd_r->ops, rnd_r->bytes, rnd_r->elapsed_s, rnd_r->iops, rnd_r->mb_s,
            rnd_r->lat_avg_us, rnd_r->lat_p50_us, rnd_r->lat_p95_us,
            rnd_r->timed_out ? "true" : "false");
    fprintf(fp, "  \"rand_write_4k\": { \"ops\": %" PRIu64 ", \"bytes\": %" PRIu64 ", \"elapsed_s\": %.6f, \"iops\": %.1f, \"mb_s\": %.2f, \"lat_avg_us\": %.2f, \"lat_p50_us\": %.2f, \"lat_p95_us\": %.2f, \"timed_out\": %s }\n",
            rnd_w->ops, rnd_w->bytes, rnd_w->elapsed_s, rnd_w->iops, rnd_w->mb_s,
            rnd_w->lat_avg_us, rnd_w->lat_p50_us, rnd_w->lat_p95_us,
            rnd_w->timed_out ? "true" : "false");
    fprintf(fp, "}\n");
}

int main(int argc, char **argv) {
    config_t cfg;
    int parse_rc = parse_args(argc, argv, &cfg);
    if (parse_rc != 0) {
        return parse_rc == 1 ? 0 : parse_rc;
    }

    char target_file[PATH_MAX];
    struct stat st;
    if (stat(cfg.path, &st) == 0 && S_ISDIR(st.st_mode)) {
        int n = snprintf(target_file, sizeof(target_file), "%s/.ufs-raw-bench.%ld.bin",
                         cfg.path, (long)getpid());
        if (n <= 0 || (size_t)n >= sizeof(target_file)) {
            fprintf(stderr, "ERROR: path too long\n");
            return 2;
        }
    } else {
        int n = snprintf(target_file, sizeof(target_file), "%s", cfg.path);
        if (n <= 0 || (size_t)n >= sizeof(target_file)) {
            fprintf(stderr, "ERROR: path too long\n");
            return 2;
        }
    }

    if (cfg.size_mb > UINT64_MAX / (1024ULL * 1024ULL)) {
        fprintf(stderr, "ERROR: --size-mb overflows uint64\n");
        return 2;
    }
    if (cfg.block_kb > SIZE_MAX / 1024UL) {
        fprintf(stderr, "ERROR: --block-kb overflows size_t\n");
        return 2;
    }
    if (cfg.max_sec > UINT64_MAX / 1000000000ULL) {
        fprintf(stderr, "ERROR: --max-sec overflows uint64 nanoseconds\n");
        return 2;
    }
    const uint64_t total_bytes = cfg.size_mb * 1024ULL * 1024ULL;
    const size_t block_bytes = (size_t)(cfg.block_kb * 1024ULL);
    const uint64_t num_4k_blocks = total_bytes / RAND_BLOCK_BYTES;
    if (num_4k_blocks == 0 || num_4k_blocks < cfg.qd) {
        fprintf(stderr, "ERROR: size too small for --qd %u\n", cfg.qd);
        return 2;
    }
    const uint64_t total_chunks = (total_bytes + block_bytes - 1ULL) / block_bytes;

    uint64_t tmpl[RAND_BLOCK_WORDS];
    init_template_4k(tmpl, cfg.seed);

    int fd = open(target_file, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        fprintf(stderr, "ERROR: open(%s) failed: %s\n", target_file, strerror(errno));
        return 1;
    }

    int nocache_active = 0;
#ifdef F_NOCACHE
    if (cfg.nocache) {
        if (fcntl(fd, F_NOCACHE, 1) == 0) {
            nocache_active = 1;
        } else {
            fprintf(stderr, "WARNING: fcntl(F_NOCACHE, 1) failed: %s\n", strerror(errno));
        }
    }
#endif

    int rc = 0;
    int barrier_ready = 0;
    shared_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.fd = fd;
    ctx.qd = cfg.qd;
    ctx.verify = cfg.verify;
    ctx.seed = cfg.seed;
    ctx.total_bytes = total_bytes;
    ctx.total_chunks = total_chunks;
    ctx.block_bytes = block_bytes;
    ctx.num_4k_blocks = num_4k_blocks;
    ctx.rand_ops = cfg.rand_ops;
    ctx.max_ns = cfg.max_sec * 1000000000ULL;
    ctx.tmpl = tmpl;

    worker_arg_t workers[MAX_QD];
    memset(workers, 0, sizeof(workers));

    phase_result_t seq_w = {0}, seq_r = {0}, rnd_r = {0}, rnd_w = {0};

    ctx.blk_phase = (uint32_t *)calloc((size_t)num_4k_blocks, sizeof(uint32_t));
    ctx.blk_gen = (uint32_t *)calloc((size_t)num_4k_blocks, sizeof(uint32_t));
    if (!ctx.blk_phase || !ctx.blk_gen) {
        fprintf(stderr, "ERROR: calloc block tracking tables failed\n");
        rc = 1;
        goto cleanup;
    }
    if (cfg.rand_ops > 0) {
        ctx.lats = (uint64_t *)calloc((size_t)cfg.rand_ops, sizeof(uint64_t));
        if (!ctx.lats) {
            fprintf(stderr, "ERROR: calloc latency array failed\n");
            rc = 1;
            goto cleanup;
        }
    }
    if (barrier_init(&ctx.barrier, cfg.qd) != 0) {
        fprintf(stderr, "ERROR: barrier_init failed\n");
        rc = 1;
        goto cleanup;
    }
    barrier_ready = 1;

    uint64_t op_cursor = 0;
    for (uint32_t i = 0; i < cfg.qd; i++) {
        void *raw_buf = NULL;
        if (posix_memalign(&raw_buf, PAGE_ALIGN, block_bytes) != 0 || !raw_buf) {
            fprintf(stderr, "ERROR: posix_memalign(%zu) failed for worker %u\n", block_bytes, i);
            rc = 1;
            goto cleanup;
        }
        workers[i].ctx = &ctx;
        workers[i].tid = i;
        workers[i].buf = (uint8_t *)raw_buf;
        const uint64_t base = cfg.rand_ops / cfg.qd;
        const uint64_t rem = cfg.rand_ops % cfg.qd;
        workers[i].op_start = op_cursor;
        workers[i].op_cap = base + (i < rem ? 1ULL : 0ULL);
        op_cursor += workers[i].op_cap;
    }

    /* Phase 1: Sequential Write (+ sync) */
    {
        uint64_t t0 = 0, t1 = 0;
        if (run_threads(&ctx, workers, seq_write_worker, &t0, &t1) != 0) {
            rc = 1;
            goto cleanup;
        }
        if (sync_fd(fd, cfg.fullfsync) != 0) {
            fprintf(stderr, "ERROR: fsync after seq write failed: %s\n", strerror(errno));
            rc = 1;
            goto cleanup;
        }
        t1 = now_ns();
        seq_w.bytes = atomic_load_explicit(&ctx.bytes_done, memory_order_relaxed);
        seq_w.elapsed_s = (t1 > t0) ? (double)(t1 - t0) / 1e9 : 0.0;
        seq_w.mb_s = seq_w.elapsed_s > 0.0 ? ((double)seq_w.bytes / (1024.0 * 1024.0)) / seq_w.elapsed_s : 0.0;
    }

    /* Phase 2: Sequential Read (+ full per-4K checksum verification when --verify) */
    {
        uint64_t t0 = 0, t1 = 0;
        if (run_threads(&ctx, workers, seq_read_worker, &t0, &t1) != 0) {
            rc = 1;
            goto cleanup;
        }
        seq_r.bytes = atomic_load_explicit(&ctx.bytes_done, memory_order_relaxed);
        seq_r.elapsed_s = (t1 > t0) ? (double)(t1 - t0) / 1e9 : 0.0;
        seq_r.mb_s = seq_r.elapsed_s > 0.0 ? ((double)seq_r.bytes / (1024.0 * 1024.0)) / seq_r.elapsed_s : 0.0;
    }

    /* Phase 3: Random 4 KiB Read IOPS (+ per-4K checksum verification when --verify) */
    if (cfg.rand_ops > 0) {
        uint64_t t0 = 0, t1 = 0;
        if (run_threads(&ctx, workers, rand_read_worker, &t0, &t1) != 0) {
            rc = 1;
            goto cleanup;
        }
        const uint64_t done_ops = compact_lats(ctx.lats, workers, cfg.qd);
        rnd_r.ops = done_ops;
        rnd_r.bytes = done_ops * RAND_BLOCK_BYTES;
        rnd_r.elapsed_s = (t1 > t0) ? (double)(t1 - t0) / 1e9 : 0.0;
        rnd_r.iops = rnd_r.elapsed_s > 0.0 ? (double)done_ops / rnd_r.elapsed_s : 0.0;
        rnd_r.mb_s = rnd_r.elapsed_s > 0.0 ? ((double)rnd_r.bytes / (1024.0 * 1024.0)) / rnd_r.elapsed_s : 0.0;
        rnd_r.timed_out = atomic_load_explicit(&ctx.timed_out, memory_order_relaxed);
        compute_lat_stats(ctx.lats, done_ops, &rnd_r);
    }

    /* Phase 4: Random 4 KiB Write IOPS (+ sync) */
    if (cfg.rand_ops > 0) {
        uint64_t t0 = 0, t1 = 0;
        if (run_threads(&ctx, workers, rand_write_worker, &t0, &t1) != 0) {
            rc = 1;
            goto cleanup;
        }
        if (sync_fd(fd, cfg.fullfsync) != 0) {
            fprintf(stderr, "ERROR: fsync after rand write failed: %s\n", strerror(errno));
            rc = 1;
            goto cleanup;
        }
        t1 = now_ns();
        const uint64_t done_ops = compact_lats(ctx.lats, workers, cfg.qd);
        rnd_w.ops = done_ops;
        rnd_w.bytes = done_ops * RAND_BLOCK_BYTES;
        rnd_w.elapsed_s = (t1 > t0) ? (double)(t1 - t0) / 1e9 : 0.0;
        rnd_w.iops = rnd_w.elapsed_s > 0.0 ? (double)done_ops / rnd_w.elapsed_s : 0.0;
        rnd_w.mb_s = rnd_w.elapsed_s > 0.0 ? ((double)rnd_w.bytes / (1024.0 * 1024.0)) / rnd_w.elapsed_s : 0.0;
        rnd_w.timed_out = atomic_load_explicit(&ctx.timed_out, memory_order_relaxed);
        compute_lat_stats(ctx.lats, done_ops, &rnd_w);

        /* Phase 4b: Verify every single 4 KiB block (including every random overwrite) after sync. */
        if (cfg.verify) {
            if (run_threads(&ctx, workers, verify_all_worker, NULL, NULL) != 0) {
                rc = 1;
                goto cleanup;
            }
        }
    }

    const uint64_t checksum = atomic_load_explicit(&ctx.checksum_xor, memory_order_relaxed);
    const uint64_t verify_errors = atomic_load_explicit(&ctx.verify_errors, memory_order_relaxed);
    const uint64_t verified_rndw_blocks = atomic_load_explicit(&ctx.verified_rndw_blocks, memory_order_relaxed);

    if (verify_errors != 0) {
        rc = 1;
    }

    if (cfg.json_out) {
        FILE *jf = fopen(cfg.json_out, "w");
        if (!jf) {
            fprintf(stderr, "ERROR: fopen(%s) failed: %s\n", cfg.json_out, strerror(errno));
            rc = 1;
            goto cleanup;
        }
        emit_json(jf, &cfg, target_file, nocache_active, checksum, verify_errors,
                  verified_rndw_blocks, &seq_w, &seq_r, &rnd_r, &rnd_w);
        fclose(jf);
    }

    if (cfg.json_only) {
        emit_json(stdout, &cfg, target_file, nocache_active, checksum, verify_errors,
                  verified_rndw_blocks, &seq_w, &seq_r, &rnd_r, &rnd_w);
    } else {
        printf("=== ufs-raw-bench ===\n");
        printf("file: %s (size=%" PRIu64 " MiB, block=%" PRIu64 " KiB, qd=%u, verify=%d, nocache=%d, fullfsync=%d)\n",
               target_file, cfg.size_mb, cfg.block_kb, cfg.qd, cfg.verify, nocache_active, cfg.fullfsync);
        printf("seq_write:     %8.2f MB/s  (%.3f s, %" PRIu64 " bytes)\n",
               seq_w.mb_s, seq_w.elapsed_s, seq_w.bytes);
        printf("seq_read:      %8.2f MB/s  (%.3f s, %" PRIu64 " bytes, csum=0x%016" PRIx64 ")\n",
               seq_r.mb_s, seq_r.elapsed_s, seq_r.bytes, checksum);
        printf("rand_read_4k:  %8.1f IOPS  (%6.2f MB/s, ops=%" PRIu64 "%s, avg=%.1f us, p50=%.1f us, p95=%.1f us)\n",
               rnd_r.iops, rnd_r.mb_s, rnd_r.ops, rnd_r.timed_out ? " TIMEOUT" : "",
               rnd_r.lat_avg_us, rnd_r.lat_p50_us, rnd_r.lat_p95_us);
        printf("rand_write_4k: %8.1f IOPS  (%6.2f MB/s, ops=%" PRIu64 "%s, avg=%.1f us, p50=%.1f us, p95=%.1f us)\n",
               rnd_w.iops, rnd_w.mb_s, rnd_w.ops, rnd_w.timed_out ? " TIMEOUT" : "",
               rnd_w.lat_avg_us, rnd_w.lat_p50_us, rnd_w.lat_p95_us);
        printf("verify:        errors=%" PRIu64 " (rndw_blocks_verified=%" PRIu64 ")\n",
               verify_errors, verified_rndw_blocks);
        printf("--- JSON ---\n");
        emit_json(stdout, &cfg, target_file, nocache_active, checksum, verify_errors,
                  verified_rndw_blocks, &seq_w, &seq_r, &rnd_r, &rnd_w);
    }

cleanup:
    for (uint32_t i = 0; i < cfg.qd; i++) {
        free(workers[i].buf);
    }
    if (barrier_ready) barrier_destroy(&ctx.barrier);
    free(ctx.lats);
    free(ctx.blk_gen);
    free(ctx.blk_phase);
    close(fd);
    if (!cfg.keep) {
        unlink(target_file);
    }
    return rc;
}
