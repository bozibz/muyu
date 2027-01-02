/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Boot switcher and boot-guard helper:
 *   macOS & Linux:
 *     list [--config FILE]
 *     default <macos|linux|android> [--config FILE]
 *     next <macos|linux|android|menu|fastboot> [--no-reboot] [--mailbox-file FILE] [--nvram-file FILE]
 *     clear-attempts [--nvram-file FILE]
 *     dump [--mailbox-file FILE] [--nvram-file FILE]
 *     boot-stage [--mailbox-file FILE]
 *
 * The one-shot request uses `boot/stage0/handoff.h` and the boot guard counters
 * `boot/guard/boot_guard.h`: on Linux through the PMIC SDAM2 nvmem sysfs and the
 * macos_nvram block device, on macOS through the ErhaiBootMailbox IOKit service
 * (or mockable `--mailbox-file` / `--nvram-file` / `--config` paths for offline
 * testing and maintenance). ESP `unixnu.toml` operations delegate to
 * `boot/menu/config.py`.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include <dirent.h>
#include <sys/mount.h>
#endif

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach-o/dyld.h>
#endif

#include "../../boot/stage0/handoff.h"
#include "../../boot/guard/boot_guard.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define EFI_SYSTEM_PART_GUID "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"

#ifndef BOOT_SWITCH_MAILBOX_SERVICE
#define BOOT_SWITCH_MAILBOX_SERVICE "ErhaiBootMailbox"
#endif

#ifndef BOOT_SWITCH_DT_INSTALLED_OS
#define BOOT_SWITCH_DT_INSTALLED_OS "erhai,installed-os"
#endif

struct cli_opts {
    const char *cmd;
    const char *target;
    const char *config_path;
    const char *mailbox_file;
    const char *nvram_file;
    int         no_reboot;
};

static void usage(FILE *out)
{
    fprintf(out, "usage:\n"
                 "  boot-switch list [--config FILE]\n"
                 "  boot-switch default <macos|linux|android> [--config FILE]\n"
                 "  boot-switch next <macos|linux|android|menu|fastboot> [--no-reboot] [--mailbox-file FILE] [--nvram-file FILE]\n"
                 "  boot-switch clear-attempts [--nvram-file FILE]\n"
                 "  boot-switch dump [--mailbox-file FILE] [--nvram-file FILE]\n"
                 "  boot-switch boot-stage [--mailbox-file FILE]\n");
}

static int parse_target(const char *s, const char **canonical, unsigned *id_out)
{
    if (!s) return -1;
    if (strcasecmp(s, "android") == 0) { *canonical = "android"; *id_out = STAGE0_ID_ANDROID; return 0; }
    if (strcasecmp(s, "macos") == 0)   { *canonical = "macos";   *id_out = STAGE0_ID_MACOS;   return 0; }
    if (strcasecmp(s, "linux") == 0 || strcasecmp(s, "ubuntu") == 0) {
        *canonical = "linux"; *id_out = STAGE0_ID_LINUX; return 0;
    }
    if (strcasecmp(s, "menu") == 0)     { *canonical = "menu";     *id_out = STAGE0_ID_MENU;     return 0; }
    if (strcasecmp(s, "fastboot") == 0) { *canonical = "fastboot"; *id_out = STAGE0_ID_FASTBOOT; return 0; }
    return -1;
}

static int parse_cli(int argc, char **argv, struct cli_opts *o)
{
    int under_pkexec = getenv("PKEXEC_UID") != NULL;
    memset(o, 0, sizeof(*o));
    if (argc < 2) return -1;
    if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) { usage(stdout); exit(0); }
    o->cmd = argv[1];
    int i = 2;
    int need_target = strcmp(o->cmd, "next") == 0 || strcmp(o->cmd, "default") == 0;
    int valid_noarg = strcmp(o->cmd, "clear-attempts") == 0 || strcmp(o->cmd, "list") == 0 ||
                      strcmp(o->cmd, "dump") == 0 || strcmp(o->cmd, "boot-stage") == 0;
    if (need_target) {
        if (i >= argc || argv[i][0] == '-') return -1;
        o->target = argv[i++];
    } else if (!valid_noarg) {
        return -1;
    }
    while (i < argc) {
        const char *arg = argv[i++];
        if (strcmp(arg, "--no-reboot") == 0) o->no_reboot = 1;
        else if (!under_pkexec && strcmp(arg, "--config") == 0 && i < argc) o->config_path = argv[i++];
        else if (!under_pkexec && strcmp(arg, "--mailbox-file") == 0 && i < argc) o->mailbox_file = argv[i++];
        else if (!under_pkexec && strcmp(arg, "--nvram-file") == 0 && i < argc) o->nvram_file = argv[i++];
        else return -1;
    }
    return 0;
}

static int run_argv(char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (argv[0][0] == '/') execv(argv[0], argv);
        else execvp(argv[0], argv);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static void format_installed_csv(stage0_u32 mask, char *out, size_t cap)
{
    out[0] = '\0';
    const struct { unsigned id; const char *name; } entries[] = {
        { STAGE0_ID_MACOS,   "macos" },
        { STAGE0_ID_LINUX,   "linux" },
        { STAGE0_ID_ANDROID, "android" },
    };
    size_t used = 0;
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        if (!stage0_os_installed(mask, entries[i].id)) continue;
        int n = snprintf(out + used, cap - used, "%s%s", used ? "," : "", entries[i].name);
        if (n > 0 && (size_t)n < cap - used) used += (size_t)n;
    }
}

/*
 * Read <dt_dir>/chosen/erhai,installed-os (big-endian u32 bitmap).
 * Returns:
 *   1: present and valid; *mask_out receives the decoded bitmap.
 *   0: absent (ENOENT/ENOTDIR).
 *  -1: present but unreadable or malformed (length != 4).
 */
static int read_installed_os_from_dt_dir(const char *dt_dir, stage0_u32 *mask_out)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/chosen/%s", dt_dir, BOOT_SWITCH_DT_INSTALLED_OS) >= (int)sizeof(path))
        return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) return 0;
        fprintf(stderr, "boot-switch: open %s: %s\n", path, strerror(errno));
        return -1;
    }
    unsigned char buf[5];
    ssize_t n = read(fd, buf, sizeof(buf));
    int saved = errno;
    close(fd);
    if (n != 4) {
        fprintf(stderr, "boot-switch: invalid %s (%s)\n",
                path, n < 0 ? strerror(saved) : "expected 4 bytes");
        return -1;
    }
    *mask_out = ((stage0_u32)buf[0] << 24) |
                ((stage0_u32)buf[1] << 16) |
                ((stage0_u32)buf[2] << 8)  |
                (stage0_u32)buf[3];
    return 1;
}

static int resolve_self_exe(char *out, size_t cap)
{
#ifdef __APPLE__
    uint32_t sz = (uint32_t)cap;
    char raw[PATH_MAX];
    uint32_t rsz = (uint32_t)sizeof(raw);
    if (_NSGetExecutablePath(raw, &rsz) != 0) return -1;
    char real_buf[PATH_MAX];
    const char *src = realpath(raw, real_buf) ? real_buf : raw;
    if (strlen(src) + 1 > (size_t)sz) return -1;
    strcpy(out, src);
    return 0;
#else
    ssize_t n = readlink("/proc/self/exe", out, cap - 1);
    if (n <= 0) return -1;
    out[n] = '\0';
    return 0;
#endif
}

static int run_config_py(int is_write, const char *toml_path, const char *target_os, int have_inv, stage0_u32 inv_mask)
{
    const char *canonical = NULL;
    unsigned id = 0;
    if (is_write && (parse_target(target_os, &canonical, &id) != 0 || !stage0_id_is_os(id))) {
        fprintf(stderr, "boot-switch: unknown operating system '%s' (expected macos, linux or android)\n", target_os);
        return -1;
    }
    char script[PATH_MAX] = "";
    const int under_pkexec = getenv("PKEXEC_UID") != NULL;
    if (!under_pkexec) {
        const char *env = getenv("BOOT_SWITCH_CONFIG_PY");
        if (env && env[0] && strlen(env) + 1 < sizeof(script)) strcpy(script, env);
    }
    if (!script[0] || access(script, R_OK) != 0) {
        const char *candidates[] = {
#ifdef __APPLE__
            "/Library/Application Support/Muyu/boot-switch/config.py",
#endif
            "/usr/lib/muyu/boot-switch/config.py",
            "boot/menu/config.py",
        };
        script[0] = '\0';
        for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
            if (access(candidates[i], R_OK) == 0 && strlen(candidates[i]) + 1 < sizeof(script)) {
                strcpy(script, candidates[i]);
                break;
            }
        }
    }
    if (!script[0] || access(script, R_OK) != 0) {
        char exe[PATH_MAX];
        if (resolve_self_exe(exe, sizeof(exe)) == 0) {
            char *slash = strrchr(exe, '/');
            if (slash) {
                *slash = '\0';
                if (snprintf(script, sizeof(script), "%s/../../boot/menu/config.py", exe) <= 0 ||
                    access(script, R_OK) != 0) {
                    script[0] = '\0';
                }
            }
        }
    }
    if (!script[0] || access(script, R_OK) != 0) {
        fprintf(stderr, "boot-switch: boot/menu/config.py not found\n");
        return -1;
    }

    const char *python_bin = "/usr/bin/python3";
    if (!under_pkexec) {
        const char *py_env = getenv("BOOT_SWITCH_PYTHON");
        if (py_env && py_env[0]) {
            python_bin = py_env;
        }
#ifdef __APPLE__
        else {
            python_bin = "python3";
        }
#endif
    }
    char installed_csv[32];
    if (!is_write && have_inv) {
        format_installed_csv(inv_mask, installed_csv, sizeof(installed_csv));
        char *args[] = {
            (char *)python_bin, script, "list", (char *)toml_path, "--installed", installed_csv, NULL
        };
        return run_argv(args);
    }
    char *args[] = {
        (char *)python_bin, script, is_write ? "default" : "list",
        (char *)toml_path, (char *)canonical, NULL
    };
    return run_argv(args);
}

/* ---- Platform-independent SDAM2 mailbox & NVRAM boot-guard file helpers ---- */

static int check_sdam_header(int fd, stage0_u8 *got_out)
{
    stage0_u8 hdr = 0;
    if (pread(fd, &hdr, 1, (off_t)BOOT_SWITCH_SDAM_HEADER_OFFSET) != 1) {
        if (got_out) *got_out = 0;
        return -1;
    }
    if (got_out) *got_out = hdr;
    return hdr == BOOT_SWITCH_SDAM_HEADER_VALUE ? 0 : -1;
}

static int sdam_pread8(void *ctx, stage0_u8 reg, stage0_u8 *val)
{
    int fd = *(const int *)ctx;
    return pread(fd, val, 1, (off_t)reg) == 1 ? 0 : -1;
}

static int sdam_pwrite8(void *ctx, stage0_u8 reg, stage0_u8 val)
{
    int fd = *(const int *)ctx;
    if (pwrite(fd, &val, 1, (off_t)reg) != 1) return -1;
    stage0_u8 rb = (stage0_u8)~val;
    if (pread(fd, &rb, 1, (off_t)reg) != 1 || rb != val) return -1;
    return 0;
}

#ifdef __linux__
static int find_sdam_nvmem(char *out, size_t cap);
#endif

static int open_verified_sdam(const char *file_override, int flags, const char **path_out, char *resolved, size_t cap)
{
    const char *path = file_override;
    if (!path) {
#ifdef __linux__
        if (find_sdam_nvmem(resolved, cap) != 0) return -1;
        path = resolved;
#else
        (void)resolved;
        (void)cap;
        fprintf(stderr, "boot-switch: --mailbox-file required for direct SDAM file access on macOS\n");
        return -1;
#endif
    }
    int fd = open(path, flags | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "boot-switch: open %s: %s\n", path, strerror(errno));
        return -1;
    }
    stage0_u8 sdam_type = 0;
    if (check_sdam_header(fd, &sdam_type) != 0) {
        fprintf(stderr, "boot-switch: %s failed SDAM header check (offset 0x%02x = 0x%02x, expected 0x%02x)\n",
                path, (unsigned)BOOT_SWITCH_SDAM_HEADER_OFFSET, sdam_type, (unsigned)BOOT_SWITCH_SDAM_HEADER_VALUE);
        close(fd);
        return -1;
    }
    *path_out = path;
    return fd;
}

static int sdam_dump_file(const char *file_override)
{
    char resolved[PATH_MAX];
    const char *path = NULL;
    int fd = open_verified_sdam(file_override, O_RDONLY, &path, resolved, sizeof(resolved));
    if (fd < 0) return -1;

    stage0_u8 buf[STAGE0_SDAM_MAX_END - STAGE0_SDAM_MIN_OFFSET];
    size_t got = 0;
    while (got < sizeof(buf)) {
        ssize_t n = pread(fd, buf + got, sizeof(buf) - got, (off_t)(STAGE0_SDAM_MIN_OFFSET + got));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            fprintf(stderr, "boot-switch: read %s: %s\n", path, n < 0 ? strerror(errno) : "short read");
            close(fd);
            return -1;
        }
        got += (size_t)n;
    }
    close(fd);

    printf("offset=0x%02x\nmailbox=", (unsigned)BOOT_SWITCH_SDAM_OFFSET);
    size_t mb_off = (size_t)(BOOT_SWITCH_SDAM_OFFSET - STAGE0_SDAM_MIN_OFFSET);
    for (size_t i = 0; i < STAGE0_SDAM_BYTES; ++i) {
        printf("%02x", buf[mb_off + i]);
    }
    printf("\nsdam=");
    for (size_t i = 0; i < sizeof(buf); ++i) {
        printf("%02x", buf[i]);
    }
    printf("\n");
    return 0;
}

static int sdam_boot_stage_file(const char *file_override)
{
    char resolved[PATH_MAX];
    const char *path = NULL;
    int fd = open_verified_sdam(file_override, O_RDONLY, &path, resolved, sizeof(resolved));
    if (fd < 0) return -1;
    (void)path;

    struct stage0_sdam_io io = {
        sdam_pread8,
        NULL,
        &fd,
        (stage0_u8)BOOT_SWITCH_SDAM_OFFSET
    };
    stage0_u8 cur = 0, prev = 0;
    if (stage0_sdam_stage_read(&io, (stage0_u8)BOOT_SWITCH_SDAM_STAGE_OFFSET, &cur, &prev) != 0) {
        fprintf(stderr, "boot-switch: failed to read boot-stage bytes at 0x%02x..0x%02x\n",
                (unsigned)BOOT_SWITCH_SDAM_STAGE_OFFSET,
                (unsigned)(BOOT_SWITCH_SDAM_STAGE_OFFSET + 1u));
        close(fd);
        return -1;
    }
    close(fd);
    printf("boot-stage: previous=%s (0x%02x) current=%s (0x%02x) offset=0x%02x\n",
           stage0_boot_stage_name(prev), (unsigned)prev,
           stage0_boot_stage_name(cur), (unsigned)cur,
           (unsigned)BOOT_SWITCH_SDAM_STAGE_OFFSET);
    return 0;
}

static int sdam_file_op(const char *file_override, int op, unsigned target)
{
    char resolved[PATH_MAX];
    const char *path = NULL;
    int fd = open_verified_sdam(file_override, O_RDWR, &path, resolved, sizeof(resolved));
    if (fd < 0) return -1;
    (void)path;
    struct stage0_sdam_io io = { sdam_pread8, sdam_pwrite8, &fd, (stage0_u8)BOOT_SWITCH_SDAM_OFFSET };
    int rc = 0;
    if (op == 1) {
        rc = stage0_sdam_request_write(&io, target);
    } else {
        rc = stage0_sdam_request_clear(&io) ? 0 : -1;
    }
    if (file_override) (void)fsync(fd);
    close(fd);
    return rc;
}

/* The boot guard slots in macos_nvram, or in `--nvram-file` for tests. */
struct nvram_ctx {
    int            fd;
    unsigned char *block;
};

static int nvram_read(void *ctx, unsigned slot, boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    const struct nvram_ctx *c = ctx;
    if (pread(c->fd, c->block, BOOT_GUARD_SLOT_BYTES, (off_t)slot * BOOT_GUARD_SLOT_BYTES) != BOOT_GUARD_SLOT_BYTES)
        return -1;
    memcpy(record, c->block, BOOT_GUARD_RECORD_BYTES);
    return 0;
}

static int nvram_write(void *ctx, unsigned slot, const boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    const struct nvram_ctx *c = ctx;
    memset(c->block, 0, BOOT_GUARD_SLOT_BYTES);
    memcpy(c->block, record, BOOT_GUARD_RECORD_BYTES);
    return pwrite(c->fd, c->block, BOOT_GUARD_SLOT_BYTES, (off_t)slot * BOOT_GUARD_SLOT_BYTES) == BOOT_GUARD_SLOT_BYTES
        ? 0 : -1;
}

#ifdef __linux__
static int resolve_verified_partition(const char *name, const char *type, const char *link_env, char *part_dev, size_t cap);
#endif

static int nvram_open(const char *file_override, int writable, struct nvram_ctx *c, struct boot_guard_io *io)
{
    const char *path = file_override;
    int flags = (writable ? O_RDWR | O_DSYNC : O_RDONLY) | O_CLOEXEC;
    if (!path) {
#ifdef __linux__
        char dev[PATH_MAX];
        if (resolve_verified_partition(BOOT_GUARD_PART_NAME, BOOT_GUARD_PART_TYPE, "BOOT_SWITCH_NVRAM_LINK",
                                       dev, sizeof(dev)) != 0)
            return -1;
        path = dev;
        flags |= O_DIRECT;
        if (posix_memalign((void **)&c->block, BOOT_GUARD_SLOT_BYTES, BOOT_GUARD_SLOT_BYTES) != 0) return -1;
        c->fd = open(path, flags);
        if (c->fd < 0) {
            fprintf(stderr, "boot-switch: open %s: %s\n", path, strerror(errno));
            free(c->block);
            return -1;
        }
        io->read = nvram_read;
        io->write = nvram_write;
        io->ctx = c;
        return 0;
#else
        fprintf(stderr, "boot-switch: --nvram-file required for direct NVRAM file access on macOS\n");
        return -1;
#endif
    }
    if (posix_memalign((void **)&c->block, BOOT_GUARD_SLOT_BYTES, BOOT_GUARD_SLOT_BYTES) != 0) return -1;
    c->fd = open(path, flags);
    if (c->fd < 0) {
        fprintf(stderr, "boot-switch: open %s: %s\n", path, strerror(errno));
        free(c->block);
        return -1;
    }
    io->read = nvram_read;
    io->write = nvram_write;
    io->ctx = c;
    return 0;
}

static void nvram_close(struct nvram_ctx *c)
{
    close(c->fd);
    free(c->block);
}

static int guard_clear_file(const char *file_override)
{
    struct nvram_ctx c;
    struct boot_guard_io io;
    if (nvram_open(file_override, 1, &c, &io) != 0) return -1;
    int rc = boot_guard_clear(&io);
    if (rc != 0) fprintf(stderr, "boot-switch: failed to write the boot guard to %s\n", BOOT_GUARD_PART_NAME);
    if (file_override) (void)fsync(c.fd);
    nvram_close(&c);
    return rc;
}

static int guard_dump_file(const char *file_override)
{
    struct nvram_ctx c;
    struct boot_guard_io io;
    struct boot_guard_state st;
    if (nvram_open(file_override, 0, &c, &io) != 0) return -1;
    boot_guard_load(&io, &st);
    nvram_close(&c);
    printf("guard=launcher:%u boot_bin:%u macos:%u linux:%u slot:%d sequence:%u\n",
           st.g.launcher, st.g.boot_bin, st.g.macos, st.g.linux_os, st.slot, st.sequence);
    return 0;
}

#ifdef __linux__

static int capture_lsblk(const char *prog, const char *dev, char *out, size_t cap)
{
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        char *args[] = { "lsblk", "-dnro", "PARTTYPE,PARTLABEL", (char *)dev, NULL };
        close(pfd[0]);
        if (dup2(pfd[1], STDOUT_FILENO) < 0) _exit(127);
        close(pfd[1]);
        if (prog[0] == '/') execv(prog, args);
        else execvp(prog, args);
        _exit(127);
    }
    close(pfd[1]);
    size_t total = 0;
    for (ssize_t n; total + 1 < cap && (n = read(pfd[0], out + total, cap - 1 - total)) != 0;) {
        if (n > 0) total += (size_t)n;
        else if (errno != EINTR) break;
    }
    close(pfd[0]);
    out[total] = '\0';
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static int read_installed_os(stage0_u32 *mask_out)
{
    const char *dt_dir = "/proc/device-tree";
    if (getenv("PKEXEC_UID") == NULL) {
        const char *override = getenv("BOOT_SWITCH_DT_DIR");
        if (override && override[0]) dt_dir = override;
    }
    return read_installed_os_from_dt_dir(dt_dir, mask_out);
}

static int check_target_installed(unsigned target_id, const char *canonical)
{
    if (!stage0_id_is_os(target_id)) return 0;
    stage0_u32 mask = 0;
    int inv = read_installed_os(&mask);
    if (inv < 0) return -1;
    if (inv > 0 && !stage0_os_installed(mask, target_id)) {
        fprintf(stderr, "boot-switch: operating system '%s' is not installed\n", canonical);
        return -1;
    }
    return 0;
}

/* The partition named `name` with GPT type `type`, resolved from its by-partlabel link (`link_env` overrides it). */
static int resolve_verified_partition(const char *name, const char *type, const char *link_env, char *part_dev, size_t cap)
{
    char link_path[PATH_MAX];
    const char *lsblk_bin = "/usr/bin/lsblk";
    snprintf(link_path, sizeof(link_path), "/dev/disk/by-partlabel/%s", name);
    if (getenv("PKEXEC_UID") == NULL) {
        const char *override = getenv(link_env);
        if (override && override[0] && strlen(override) < sizeof(link_path)) strcpy(link_path, override);
        lsblk_bin = "lsblk";
    }
    char resolved[PATH_MAX], line[256], guid[64], label[64], extra[8];
    if (!realpath(link_path, resolved) || strlen(resolved) + 1 >= cap) {
        fprintf(stderr, "boot-switch: partition %s not found: %s\n", link_path, strerror(errno));
        return -1;
    }
    if (capture_lsblk(lsblk_bin, resolved, line, sizeof(line)) != 0 ||
        sscanf(line, "%63s %63s %7s", guid, label, extra) != 2 ||
        strcasecmp(guid, type) != 0 ||
        strcmp(label, name) != 0) {
        fprintf(stderr, "boot-switch: %s failed lsblk type %s / '%s' check\n", resolved, type, name);
        return -1;
    }
    strcpy(part_dev, resolved);
    return 0;
}

static int resolve_verified_esp_device(char *part_dev, size_t cap)
{
    return resolve_verified_partition(BOOT_SWITCH_DEFAULT_ESP, EFI_SYSTEM_PART_GUID, "BOOT_SWITCH_ESP_LINK", part_dev, cap);
}

static int find_existing_mount(const char *part_dev, int need_rw, char *mnt_out, size_t cap)
{
    FILE *fp = fopen("/proc/mounts", "r");
    if (!fp) return 0;
    char dev[PATH_MAX], mnt[PATH_MAX], fstype[64], opts[256], dev_real[PATH_MAX];
    int found = 0;
    while (fscanf(fp, "%4095s %4095s %63s %255s %*d %*d\n", dev, mnt, fstype, opts) == 4) {
        if (strcmp(realpath(dev, dev_real) ? dev_real : dev, part_dev) != 0) continue;
        if (need_rw && strncmp(opts, "rw,", 3) != 0 && strcmp(opts, "rw") != 0 && !strstr(opts, ",rw,")) continue;
        if (strlen(mnt) + 1 < cap) { strcpy(mnt_out, mnt); found = 1; break; }
    }
    fclose(fp);
    return found;
}

static int linux_esp_config_op(int is_write, const char *target_os, int have_inv, stage0_u32 inv_mask)
{
    char part_dev[PATH_MAX], mnt[PATH_MAX], toml_path[PATH_MAX];
    if (resolve_verified_esp_device(part_dev, sizeof(part_dev)) != 0) return -1;

    int mounted_temp = 0;
    if (!find_existing_mount(part_dev, is_write, mnt, sizeof(mnt))) {
        snprintf(mnt, sizeof(mnt), "%s/boot-switch.XXXXXX", access("/run", W_OK | X_OK) == 0 ? "/run" : "/tmp");
        if (!mkdtemp(mnt)) return -1;
        unsigned long flags = MS_NODEV | MS_NOEXEC | MS_NOSUID | (is_write ? 0UL : MS_RDONLY);
        if (mount(part_dev, mnt, "vfat", flags, NULL) != 0) {
            fprintf(stderr, "boot-switch: mount %s: %s\n", part_dev, strerror(errno));
            rmdir(mnt);
            return -1;
        }
        mounted_temp = 1;
    }
    int tn = snprintf(toml_path, sizeof(toml_path), "%s/EFI/UniXNU/unixnu.toml", mnt);
    int rc = (tn > 0 && (size_t)tn < sizeof(toml_path))
        ? run_config_py(is_write, toml_path, target_os, have_inv, inv_mask) : -1;
    if (is_write) sync();
    if (mounted_temp && umount2(mnt, 0) == 0) rmdir(mnt);
    return rc;
}

static int path_ends_with_suffix(const char *path, const char *suffix)
{
    size_t len = strlen(path);
    size_t slen = strlen(suffix);
    return len > slen && path[len - slen - 1] == '/' && strcmp(path + len - slen, suffix) == 0;
}

static int find_sdam_nvmem(char *out, size_t cap)
{
    const char *nvmem_dir = "/sys/bus/nvmem/devices";
    if (getenv("PKEXEC_UID") == NULL) {
        const char *override = getenv("BOOT_SWITCH_NVMEM_DIR");
        if (override && override[0]) nvmem_dir = override;
    }

    DIR *dir = opendir(nvmem_dir);
    if (!dir) {
        fprintf(stderr, "boot-switch: open %s: %s\n", nvmem_dir, strerror(errno));
        return -1;
    }
    int found = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strncmp(de->d_name, "spmi_sdam", 9) != 0) continue;
        char of_link[PATH_MAX], of_real[PATH_MAX], nvmem_path[PATH_MAX];
        if (snprintf(of_link, sizeof(of_link), "%s/%s/of_node", nvmem_dir, de->d_name) >= (int)sizeof(of_link))
            continue;
        if (!realpath(of_link, of_real)) continue;
        if (!path_ends_with_suffix(of_real, BOOT_SWITCH_SDAM_OF_SUFFIX)) continue;
        if (snprintf(nvmem_path, sizeof(nvmem_path), "%s/%s/nvmem", nvmem_dir, de->d_name) >= (int)sizeof(nvmem_path))
            continue;
        int fd = open(nvmem_path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        int hdr_ok = (check_sdam_header(fd, NULL) == 0);
        close(fd);
        if (!hdr_ok) continue;
        if (strlen(nvmem_path) + 1 > cap) continue;
        strcpy(out, nvmem_path);
        found = 1;
        break;
    }
    closedir(dir);
    if (!found) {
        fprintf(stderr, "boot-switch: PMIC SDAM (%s, offset 0x%02x == 0x%02x) not found under %s\n",
                BOOT_SWITCH_SDAM_OF_SUFFIX, (unsigned)BOOT_SWITCH_SDAM_HEADER_OFFSET,
                (unsigned)BOOT_SWITCH_SDAM_HEADER_VALUE, nvmem_dir);
        return -1;
    }
    return 0;
}

static int trigger_os_reboot(void)
{
    sync();
    const char *bins[][3] = {
        { "/usr/bin/systemctl", "reboot", NULL }, { "/bin/systemctl", "reboot", NULL },
        { "/usr/sbin/reboot", NULL, NULL },       { "/sbin/reboot", NULL, NULL },
    };
    for (size_t i = 0; i < sizeof(bins) / sizeof(bins[0]); ++i) {
        if (access(bins[i][0], X_OK) == 0 && run_argv((char *const *)bins[i]) == 0) return 0;
    }
    fprintf(stderr, "boot-switch: failed to invoke system reboot\n");
    return -1;
}

#endif /* __linux__ */

#ifdef __APPLE__

static int macos_read_bool_prop(io_service_t svc, CFStringRef key, int *out)
{
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!v) return 0;
    int ok = 0;
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
        *out = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
        ok = 1;
    } else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        long n = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongType, &n)) {
            *out = (n != 0) ? 1 : 0;
            ok = 1;
        }
    }
    CFRelease(v);
    return ok;
}

static int macos_read_str_prop(io_service_t svc, CFStringRef key, char *out, size_t cap)
{
    if (!cap) return 0;
    out[0] = '\0';
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!v) return 0;
    int ok = 0;
    if (CFGetTypeID(v) == CFStringGetTypeID()) {
        if (CFStringGetCString((CFStringRef)v, out, (CFIndex)cap, kCFStringEncodingUTF8)) {
            ok = 1;
        }
    }
    CFRelease(v);
    return ok;
}

/*
 * Read installed-OS inventory on macOS:
 *   1. If BOOT_SWITCH_DT_DIR is set (offline host test), read DT file.
 *   2. Else query ErhaiBootMailbox IORegistry properties (have-android, have-linux).
 * Returns 1 if inventory known, 0 if absent, -1 on malformed DT file.
 */
static int macos_read_installed_os(stage0_u32 *mask_out)
{
    if (getenv("PKEXEC_UID") == NULL) {
        const char *dt_override = getenv("BOOT_SWITCH_DT_DIR");
        if (dt_override && dt_override[0]) {
            return read_installed_os_from_dt_dir(dt_override, mask_out);
        }
    }
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(BOOT_SWITCH_MAILBOX_SERVICE));
    if (!s) return 0;
    int have_android = 0, have_linux = 0;
    int got_a = macos_read_bool_prop(s, CFSTR("have-android"), &have_android);
    int got_l = macos_read_bool_prop(s, CFSTR("have-linux"), &have_linux);
    IOObjectRelease(s);
    if (!got_a && !got_l) return 0;
    stage0_u32 mask = STAGE0_OS_MACOS;
    if (have_android) mask |= STAGE0_OS_ANDROID;
    if (have_linux) mask |= STAGE0_OS_LINUX;
    *mask_out = mask;
    return 1;
}

static int macos_check_target_installed(unsigned target_id, const char *canonical)
{
    if (!stage0_id_is_os(target_id)) return 0;
    stage0_u32 mask = 0;
    int inv = macos_read_installed_os(&mask);
    if (inv < 0) return -1;
    if (inv > 0 && !stage0_os_installed(mask, target_id)) {
        fprintf(stderr, "boot-switch: operating system '%s' is not installed\n", canonical);
        return -1;
    }
    return 0;
}

static int macos_find_esp_toml(char *out, size_t cap)
{
    if (getenv("PKEXEC_UID") == NULL) {
        const char *mnt = getenv("BOOT_SWITCH_ESP_MOUNT");
        if (mnt && mnt[0]) {
            if (snprintf(out, cap, "%s/EFI/UniXNU/unixnu.toml", mnt) < (int)cap && access(out, R_OK) == 0) {
                return 0;
            }
        }
    }
    const char *mounts[] = {
        "/Volumes/EFI",
        "/Volumes/MACOS_ESP",
        "/Volumes/macos_esp",
    };
    for (size_t i = 0; i < sizeof(mounts) / sizeof(mounts[0]); ++i) {
        if (snprintf(out, cap, "%s/EFI/UniXNU/unixnu.toml", mounts[i]) < (int)cap && access(out, R_OK) == 0) {
            return 0;
        }
    }
    return -1;
}

static int macos_kext_op(const char *key, CFTypeRef val)
{
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(BOOT_SWITCH_MAILBOX_SERVICE));
    if (!s) {
        fprintf(stderr, "boot-switch: %s kernel service is not loaded\n", BOOT_SWITCH_MAILBOX_SERVICE);
        return -1;
    }
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!k || !d) {
        if (d) CFRelease(d);
        if (k) CFRelease(k);
        IOObjectRelease(s);
        fprintf(stderr, "boot-switch: CoreFoundation allocation failed\n");
        return -1;
    }
    CFDictionarySetValue(d, k, val);
    kern_return_t kr = IORegistryEntrySetCFProperties(s, d);
    CFRelease(d);
    CFRelease(k);
    IOObjectRelease(s);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "boot-switch: %s refused '%s': 0x%x%s\n",
                BOOT_SWITCH_MAILBOX_SERVICE, key, kr,
                kr == kIOReturnNotPrivileged ? " (run as root / sudo)" : "");
        return -1;
    }
    return 0;
}

static int macos_kext_dump(void)
{
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(BOOT_SWITCH_MAILBOX_SERVICE));
    if (!s) {
        fprintf(stderr, "boot-switch: %s kernel service is not loaded (pass --mailbox-file / --nvram-file for offline dump)\n",
                BOOT_SWITCH_MAILBOX_SERVICE);
        return -1;
    }
    int have_android = 0, have_linux = 0;
    char pending[32] = "none";
    (void)macos_read_bool_prop(s, CFSTR("have-android"), &have_android);
    (void)macos_read_bool_prop(s, CFSTR("have-linux"), &have_linux);
    if (!macos_read_str_prop(s, CFSTR("pending-next"), pending, sizeof(pending)) || !pending[0]) {
        strcpy(pending, "none");
    }
    IOObjectRelease(s);
    printf("service=%s\noffset=0x%02x\npending_next=%s\nhave_android=%d\nhave_linux=%d\n",
           BOOT_SWITCH_MAILBOX_SERVICE, (unsigned)BOOT_SWITCH_SDAM_OFFSET,
           pending, have_android, have_linux);
    return 0;
}

static int macos_kext_list_fallback(void)
{
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(BOOT_SWITCH_MAILBOX_SERVICE));
    if (!s) {
        fprintf(stderr, "boot-switch: no mounted ESP unixnu.toml found and %s is not loaded (pass --config FILE)\n",
                BOOT_SWITCH_MAILBOX_SERVICE);
        return -1;
    }
    int have_android = 0, have_linux = 0;
    char pending[32] = "";
    (void)macos_read_bool_prop(s, CFSTR("have-android"), &have_android);
    (void)macos_read_bool_prop(s, CFSTR("have-linux"), &have_linux);
    (void)macos_read_str_prop(s, CFSTR("pending-next"), pending, sizeof(pending));
    IOObjectRelease(s);
    printf("  macos\n");
    if (have_linux) printf("  linux\n");
    if (have_android) printf("  android\n");
    if (pending[0]) printf("pending_next=%s\n", pending);
    return 0;
}

static int macos_kext_boot_stage(void)
{
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(BOOT_SWITCH_MAILBOX_SERVICE));
    if (!s) {
        fprintf(stderr, "boot-switch: %s kernel service is not loaded (pass --mailbox-file for offline boot-stage)\n",
                BOOT_SWITCH_MAILBOX_SERVICE);
        return -1;
    }
    IOObjectRelease(s);
    printf("boot-stage: previous=%s (0x%02x) current=%s (0x%02x) offset=0x%02x\n",
           stage0_boot_stage_name(STAGE0_BOOT_STAGE_NONE), (unsigned)STAGE0_BOOT_STAGE_NONE,
           stage0_boot_stage_name(STAGE0_BOOT_STAGE_XNU), (unsigned)STAGE0_BOOT_STAGE_XNU,
           (unsigned)BOOT_SWITCH_SDAM_STAGE_OFFSET);
    return 0;
}

static int trigger_os_reboot(void)
{
    sync();
    char *args[] = { "/sbin/shutdown", "-r", "now", NULL };
    return run_argv(args);
}

#endif /* __APPLE__ */

int main(int argc, char **argv)
{
    struct cli_opts opts;
    if (parse_cli(argc, argv, &opts) != 0) {
        usage(stderr);
        return 2;
    }

    if (strcmp(opts.cmd, "list") == 0) {
        stage0_u32 inv_mask = 0;
#ifdef __linux__
        int inv = read_installed_os(&inv_mask);
        if (inv < 0) return 1;
        int rc = opts.config_path
            ? run_config_py(0, opts.config_path, NULL, inv > 0, inv_mask)
            : linux_esp_config_op(0, NULL, inv > 0, inv_mask);
        return rc == 0 ? 0 : 1;
#elif defined(__APPLE__)
        int inv = macos_read_installed_os(&inv_mask);
        if (inv < 0) return 1;
        if (opts.config_path) {
            return run_config_py(0, opts.config_path, NULL, inv > 0, inv_mask) == 0 ? 0 : 1;
        }
        char toml_path[PATH_MAX];
        if (macos_find_esp_toml(toml_path, sizeof(toml_path)) == 0) {
            return run_config_py(0, toml_path, NULL, inv > 0, inv_mask) == 0 ? 0 : 1;
        }
        return macos_kext_list_fallback() == 0 ? 0 : 1;
#endif
    }

    if (strcmp(opts.cmd, "default") == 0) {
        const char *canonical = NULL;
        unsigned target_id = STAGE0_ID_NONE;
        if (parse_target(opts.target, &canonical, &target_id) != 0 || !stage0_id_is_os(target_id)) {
            fprintf(stderr, "boot-switch: unknown operating system '%s' (expected macos, linux or android)\n", opts.target);
            return 1;
        }
#ifdef __linux__
        if (check_target_installed(target_id, canonical) != 0) return 1;
        int rc = opts.config_path
            ? run_config_py(1, opts.config_path, canonical, 0, 0)
            : linux_esp_config_op(1, canonical, 0, 0);
        return rc == 0 ? 0 : 1;
#elif defined(__APPLE__)
        if (macos_check_target_installed(target_id, canonical) != 0) return 1;
        if (opts.config_path) {
            return run_config_py(1, opts.config_path, canonical, 0, 0) == 0 ? 0 : 1;
        }
        char toml_path[PATH_MAX];
        if (macos_find_esp_toml(toml_path, sizeof(toml_path)) == 0) {
            return run_config_py(1, toml_path, canonical, 0, 0) == 0 ? 0 : 1;
        }
        fprintf(stderr, "boot-switch: mounted ESP EFI/UniXNU/unixnu.toml not found (mount ESP or pass --config FILE)\n");
        return 1;
#endif
    }

    if (strcmp(opts.cmd, "next") == 0) {
        const char *canonical = NULL;
        unsigned target_id = STAGE0_ID_NONE;
        if (parse_target(opts.target, &canonical, &target_id) != 0) {
            fprintf(stderr, "boot-switch: unknown boot target '%s' (expected macos, linux, android, menu or fastboot)\n", opts.target);
            return 2;
        }
#ifdef __linux__
        if (check_target_installed(target_id, canonical) != 0) return 1;
        if (sdam_file_op(opts.mailbox_file, 1, target_id) != 0) return 1;
        (void)guard_clear_file(opts.nvram_file);
        if (!opts.no_reboot && trigger_os_reboot() != 0) {
            (void)sdam_file_op(opts.mailbox_file, 2, 0);
            return 1;
        }
        return 0;
#elif defined(__APPLE__)
        if (macos_check_target_installed(target_id, canonical) != 0) return 1;
        if (opts.mailbox_file) {
            if (sdam_file_op(opts.mailbox_file, 1, target_id) != 0) return 1;
            if (opts.nvram_file) {
                (void)guard_clear_file(opts.nvram_file);
            }
            if (!opts.no_reboot && trigger_os_reboot() != 0) {
                (void)sdam_file_op(opts.mailbox_file, 2, 0);
                return 1;
            }
            return 0;
        }
        CFStringRef v = CFStringCreateWithCString(kCFAllocatorDefault, canonical, kCFStringEncodingUTF8);
        int rc = macos_kext_op("request-next", v);
        CFRelease(v);
        return (rc == 0 && (opts.no_reboot || trigger_os_reboot() == 0)) ? 0 : 1;
#endif
    }

    if (strcmp(opts.cmd, "dump") == 0) {
#ifdef __linux__
        int rc = sdam_dump_file(opts.mailbox_file);
        return (guard_dump_file(opts.nvram_file) == 0 && rc == 0) ? 0 : 1;
#elif defined(__APPLE__)
        if (!opts.mailbox_file && !opts.nvram_file) {
            return macos_kext_dump() == 0 ? 0 : 1;
        }
        int rc = 0;
        if (opts.mailbox_file && sdam_dump_file(opts.mailbox_file) != 0) rc = -1;
        if (opts.nvram_file && guard_dump_file(opts.nvram_file) != 0) rc = -1;
        return rc == 0 ? 0 : 1;
#endif
    }

    if (strcmp(opts.cmd, "boot-stage") == 0) {
#ifdef __linux__
        return sdam_boot_stage_file(opts.mailbox_file) == 0 ? 0 : 1;
#elif defined(__APPLE__)
        if (opts.mailbox_file) {
            return sdam_boot_stage_file(opts.mailbox_file) == 0 ? 0 : 1;
        }
        return macos_kext_boot_stage() == 0 ? 0 : 1;
#endif
    }

    /* clear-attempts */
#ifdef __linux__
    return guard_clear_file(opts.nvram_file) == 0 ? 0 : 1;
#elif defined(__APPLE__)
    if (opts.nvram_file) {
        return guard_clear_file(opts.nvram_file) == 0 ? 0 : 1;
    }
    return macos_kext_op("clear-attempts", kCFBooleanTrue) == 0 ? 0 : 1;
#endif
}
