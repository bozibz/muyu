// SPDX-License-Identifier: BSD-2-Clause-Patent
// CLI for muyu FrameTrace rings: on | off | dump | capture | drag | analyze.
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __APPLE__
#include <mach/mach_time.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#endif

#include "FrameTraceAnalyze.h"

static void usage(void) {
    fprintf(stderr,
            "Usage:\n"
            "  muyu-trace on\n"
            "  muyu-trace off\n"
            "  muyu-trace dump <gpu.bin> <disp.bin>\n"
            "  muyu-trace capture [seconds=10] [prefix=muyu-trace] [refresh_hz=120]\n"
            "  muyu-trace drag [seconds=5] [new-directory=finger-drag]\n"
            "  muyu-trace analyze <gpu.bin|-> <disp.bin|-> [refresh_hz=120]\n");
}

static int parse_pos_double(const char *s, double *out) {
    if (!s || !*s) return -1;
    errno = 0;
    char *end = NULL;
    double v = strtod(s, &end);
    if (errno != 0 || end == s || *end != '\0' || !(v > 0.0)) return -1;
    *out = v;
    return 0;
}

static int read_entire_file(const char *path, uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (!path || strcmp(path, "-") == 0) return 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "muyu-trace: open '%s': %s\n", path, strerror(errno));
        return -1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fprintf(stderr, "muyu-trace: fseek '%s': %s\n", path, strerror(errno));
        fclose(fp);
        return -1;
    }
    long sz = ftell(fp);
    if (sz < 0) {
        fprintf(stderr, "muyu-trace: ftell '%s': %s\n", path, strerror(errno));
        fclose(fp);
        return -1;
    }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc(sz ? (size_t)sz : 1u);
    if (!buf) {
        fprintf(stderr, "muyu-trace: out of memory reading '%s'\n", path);
        fclose(fp);
        return -1;
    }
    if (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        fprintf(stderr, "muyu-trace: read '%s' failed\n", path);
        free(buf);
        fclose(fp);
        return -1;
    }
    fclose(fp);
    *out_buf = buf;
    *out_len = (size_t)sz;
    return 0;
}

static int analyze_raw_buffers(const uint8_t *gbuf, size_t glen,
                               const uint8_t *dbuf, size_t dlen,
                               double refresh_hz) {
    ErhaiTraceHeader gh = {0}, dh = {0};
    ErhaiTraceEntry *ge = NULL, *de = NULL;
    size_t gn = 0, dn = 0;
    int gw = 0, dw = 0;
    if (gbuf) {
        int rc = erhaiTraceDecode(gbuf, glen, &gh, &ge, &gn, &gw);
        if (rc != 0) {
            fprintf(stderr, "muyu-trace: invalid GPU trace buffer (err %d)\n", rc);
            return 1;
        }
    }
    if (dbuf) {
        int rc = erhaiTraceDecode(dbuf, dlen, &dh, &de, &dn, &dw);
        if (rc != 0) {
            free(ge);
            fprintf(stderr, "muyu-trace: invalid display trace buffer (err %d)\n", rc);
            return 1;
        }
    }
    uint32_t numer = dh.denom ? dh.numer : (gh.denom ? gh.numer : 1u);
    uint32_t denom = dh.denom ? dh.denom : (gh.denom ? gh.denom : 1u);
    ErhaiTraceSummary sum;
    int rc = erhaiTraceAnalyzeEntries(ge, gn, gw, de, dn, dw, numer, denom, refresh_hz, &sum);
    if (rc == 0) erhaiPrintTraceSummaryJson(stdout, &sum);
    else fprintf(stderr, "muyu-trace: analyze failed (err %d)\n", rc);
    free(ge);
    free(de);
    return rc ? 1 : 0;
}

#ifdef __APPLE__
static int write_entire_file(const char *path, const uint8_t *buf, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "muyu-trace: open '%s' for write: %s\n", path, strerror(errno));
        return -1;
    }
    int ok = (len == 0) || (fwrite(buf, 1, len, fp) == len);
    if (fclose(fp) != 0) ok = 0;
    if (!ok) fprintf(stderr, "muyu-trace: write '%s' failed\n", path);
    return ok ? 0 : -1;
}

static int sysctl_set_int(const char *name, int val) {
    if (sysctlbyname(name, NULL, NULL, &val, sizeof(val)) != 0) {
        fprintf(stderr, "muyu-trace: sysctl %s=%d failed: %s\n", name, val, strerror(errno));
        return -1;
    }
    return 0;
}

static int sysctl_read_blob(const char *name, uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    size_t sz = 0;
    if (sysctlbyname(name, NULL, &sz, NULL, 0) != 0 || sz == 0) {
        fprintf(stderr, "muyu-trace: sysctl %s size query failed: %s\n", name, strerror(errno));
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) {
        fprintf(stderr, "muyu-trace: out of memory allocating %zu bytes for %s\n", sz, name);
        return -1;
    }
    size_t got = sz;
    if (sysctlbyname(name, buf, &got, NULL, 0) != 0) {
        fprintf(stderr, "muyu-trace: sysctl %s read failed: %s\n", name, strerror(errno));
        free(buf);
        return -1;
    }
    *out_buf = buf;
    *out_len = got;
    return 0;
}

static volatile sig_atomic_t interrupted;

static void sleep_seconds(double s) {
    struct timespec ts;
    ts.tv_sec = (time_t)s;
    ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    while (!interrupted && nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

static int cmd_on(void) {
    int rc = 0;
    if (sysctl_set_int("machdep.erhai_trace_gpu_on", 1) != 0) rc = 1;
    if (sysctl_set_int("machdep.erhai_trace_display_on", 1) != 0) rc = 1;
    return rc;
}

static int cmd_off(void) {
    int rc = 0;
    if (sysctl_set_int("machdep.erhai_trace_gpu_on", 0) != 0) rc = 1;
    if (sysctl_set_int("machdep.erhai_trace_display_on", 0) != 0) rc = 1;
    return rc;
}

static int cmd_dump(const char *gpu_path, const char *disp_path) {
    uint8_t *gbuf = NULL, *dbuf = NULL;
    size_t glen = 0, dlen = 0;
    int rc = 0;
    if (sysctl_read_blob("machdep.erhai_trace_gpu", &gbuf, &glen) != 0 ||
        sysctl_read_blob("machdep.erhai_trace_display", &dbuf, &dlen) != 0) {
        rc = 1;
    } else if (write_entire_file(gpu_path, gbuf, glen) != 0 ||
               write_entire_file(disp_path, dbuf, dlen) != 0) {
        rc = 1;
    }
    free(gbuf);
    free(dbuf);
    return rc;
}

static int cmd_capture(double seconds, const char *prefix, double refresh_hz) {
    char gpath[512], dpath[512];
    int gn = snprintf(gpath, sizeof(gpath), "%s.gpu.bin", prefix);
    int dn = snprintf(dpath, sizeof(dpath), "%s.disp.bin", prefix);
    if (gn <= 0 || (size_t)gn >= sizeof(gpath) || dn <= 0 || (size_t)dn >= sizeof(dpath)) {
        fprintf(stderr, "muyu-trace: prefix too long\n");
        return 2;
    }
    if (cmd_on() != 0) {
        (void)cmd_off();
        return 1;
    }
    sleep_seconds(seconds);
    if (cmd_off() != 0) return 1;
    uint8_t *gbuf = NULL, *dbuf = NULL;
    size_t glen = 0, dlen = 0;
    int rc = 1;
    if (sysctl_read_blob("machdep.erhai_trace_gpu", &gbuf, &glen) == 0 &&
        sysctl_read_blob("machdep.erhai_trace_display", &dbuf, &dlen) == 0 &&
        write_entire_file(gpath, gbuf, glen) == 0 &&
        write_entire_file(dpath, dbuf, dlen) == 0) {
        rc = analyze_raw_buffers(gbuf, glen, dbuf, dlen, refresh_hz);
    }
    free(gbuf);
    free(dbuf);
    return rc;
}

static void interrupt_drag(int sig) {
    interrupted = sig;
}

static int save_blob(const char *name, const char *path) {
    if (strcmp(name, "machdep.muyu_touch_stats") == 0) {
        // Decimal counters can grow between the size query and the actual read.
        uint8_t stats[2048];
        size_t n = sizeof(stats);
        if (sysctlbyname(name, stats, &n, NULL, 0) != 0) {
            fprintf(stderr, "%s unavailable: %s\n", name, strerror(errno));
            return 1;
        }
        if (n && stats[n - 1] == 0) --n;
        return write_entire_file(path, stats, n) != 0;
    }
    uint8_t *buf = NULL;
    size_t len = 0;
    if (sysctl_read_blob(name, &buf, &len)) return 1;
    int rc = write_entire_file(path, buf, len);
    free(buf);
    return rc != 0;
}

// Passive capture only. Start touch last and stop it first, with margins for
// delayed reports and DPU completion. Never take over an already active ring.
static int cmd_drag(double seconds, const char *dir) {
    static const char *const control[] = {
        "machdep.erhai_trace_gpu_on", "machdep.erhai_trace_display_on", "machdep.muyu_trace_touch_on"
    };
    for (unsigned i = 0; i < 3; ++i) {
        int active = 0;
        size_t len = sizeof(active);
        if (sysctlbyname(control[i], &active, &len, NULL, 0) != 0) {
            fprintf(stderr, "%s unavailable: %s\n", control[i], strerror(errno));
            return 1;
        }
        if (active || len != sizeof(active)) {
            fprintf(stderr, "Refusing to reset busy or incompatible ring %s\n", control[i]);
            return 1;
        }
    }
    if (mkdir(dir, 0700) || chdir(dir)) {
        perror(dir);
        return 1;
    }
    if (save_blob("machdep.muyu_touch_stats", "touch.before.txt")) return 1;
    if (signal(SIGINT, interrupt_drag) == SIG_ERR || signal(SIGTERM, interrupt_drag) == SIG_ERR ||
        signal(SIGHUP, interrupt_drag) == SIG_ERR) return 1;
    fprintf(stderr, "Drag one window by its title bar with ONE finger now. Keep moving for %.1f s.\n", seconds + 2);
    sleep_seconds(1.0);
    int rc = 0;
    unsigned started = 0;
    while (!interrupted && started < 3) {
        if (sysctl_set_int(control[started], 1)) { rc = 1; break; }
        ++started;
    }
    uint64_t start = 0, end = 0;
    if (!rc && !interrupted) {
        sleep_seconds(0.15);
        start = mach_absolute_time();
        sleep_seconds(seconds);
        end = mach_absolute_time();
        sleep_seconds(0.15);
    }
    while (started) {
        --started;
        if (sysctl_set_int(control[started], 0) && sysctl_set_int(control[started], 0)) rc = 1;
    }
    if (rc || interrupted) return 1;
    rc |= save_blob("machdep.muyu_touch_stats", "touch.after.txt");
    rc |= save_blob("machdep.muyu_trace_touch", "cap.touch.bin");
    rc |= save_blob("machdep.erhai_trace_display", "cap.disp.bin");
    rc |= save_blob("machdep.erhai_trace_gpu", "cap.gpu.bin");
    if (rc) return 1;
    char window[160];
    int n = snprintf(window, sizeof(window), "{\"start\":%llu,\"end\":%llu}\n",
                     (unsigned long long)start, (unsigned long long)end);
    if (n <= 0 || (size_t)n >= sizeof(window) ||
        write_entire_file("cap.window.json", (const uint8_t *)window, (size_t)n)) return 1;
    fprintf(stderr, "Saved %s. Analyze with tools/bench/finger_drag.py on the host.\n", dir);
    return 0;
}
#endif

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "analyze") == 0) {
        if (argc < 4 || argc > 5) {
            usage();
            return 2;
        }
        double refresh_hz = 120.0;
        if (argc == 5 && parse_pos_double(argv[4], &refresh_hz) != 0) {
            fprintf(stderr, "muyu-trace: invalid refresh_hz '%s'\n", argv[4]);
            return 2;
        }
        uint8_t *gbuf = NULL, *dbuf = NULL;
        size_t glen = 0, dlen = 0;
        if (read_entire_file(argv[2], &gbuf, &glen) != 0 ||
            read_entire_file(argv[3], &dbuf, &dlen) != 0) {
            free(gbuf);
            free(dbuf);
            return 1;
        }
        int rc = analyze_raw_buffers(gbuf, glen, dbuf, dlen, refresh_hz);
        free(gbuf);
        free(dbuf);
        return rc;
    }
#ifdef __APPLE__
    if (strcmp(cmd, "drag") == 0) {
        double seconds = 5.0;
        if (argc > 4 || (argc >= 3 && parse_pos_double(argv[2], &seconds)) ||
            seconds < 1.0 || seconds > 10.0) {
            usage();
            return 2;
        }
        return cmd_drag(seconds, argc >= 4 ? argv[3] : "finger-drag");
    }
    if (strcmp(cmd, "on") == 0) {
        if (argc != 2) { usage(); return 2; }
        return cmd_on();
    }
    if (strcmp(cmd, "off") == 0) {
        if (argc != 2) { usage(); return 2; }
        return cmd_off();
    }
    if (strcmp(cmd, "dump") == 0) {
        if (argc != 4) { usage(); return 2; }
        return cmd_dump(argv[2], argv[3]);
    }
    if (strcmp(cmd, "capture") == 0) {
        if (argc > 5) { usage(); return 2; }
        double seconds = 10.0;
        const char *prefix = "muyu-trace";
        double refresh_hz = 120.0;
        if (argc >= 3 && parse_pos_double(argv[2], &seconds) != 0) {
            fprintf(stderr, "muyu-trace: invalid seconds '%s'\n", argv[2]);
            return 2;
        }
        if (argc >= 4) prefix = argv[3];
        if (argc >= 5 && parse_pos_double(argv[4], &refresh_hz) != 0) {
            fprintf(stderr, "muyu-trace: invalid refresh_hz '%s'\n", argv[4]);
            return 2;
        }
        return cmd_capture(seconds, prefix, refresh_hz);
    }
#else
    if (strcmp(cmd, "on") == 0 || strcmp(cmd, "off") == 0 || strcmp(cmd, "drag") == 0 ||
        strcmp(cmd, "dump") == 0 || strcmp(cmd, "capture") == 0) {
        fprintf(stderr, "muyu-trace: '%s' requires macOS sysctlbyname\n", cmd);
        return 1;
    }
#endif
    usage();
    return 2;
}
