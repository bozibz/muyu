// SPDX-License-Identifier: BSD-2-Clause-Patent
// Export CodeDirectories from regular files in a read-only mounted image.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint64_t files, images;

static void die(const char *path)
{
    perror(path);
    exit(1);
}

static void invalid(const char *path)
{
    errno = EINVAL;
    die(path);
}

static uint32_t u32(const unsigned char *p, int be)
{
    return be ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]
              : (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

static uint64_t u64(const unsigned char *p, int be)
{
    return be ? (uint64_t)u32(p, 1) << 32 | u32(p + 4, 1)
              : (uint64_t)u32(p + 4, 0) << 32 | u32(p, 0);
}

static void put_be32(unsigned char *p, uint32_t value)
{
    p[0] = value >> 24;
    p[1] = value >> 16;
    p[2] = value >> 8;
    p[3] = value;
}

static void readat(int fd, void *buf, size_t n, uint64_t at, const char *path)
{
    unsigned char *p = buf;
    while (n) {
        ssize_t r = pread(fd, p, n, (off_t)at);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            die(path);
        p += r;
        n -= r;
        at += r;
    }
}

static void emit(const char *path, uint32_t cpu, uint32_t sub, uint32_t type,
                 const void *sig, uint32_t n)
{
    uint32_t h[] = {strlen(path), cpu, sub, type, n};
    if (fwrite(h, sizeof(h), 1, stdout) != 1 ||
        fwrite(path, 1, h[0], stdout) != h[0] ||
        (n && fwrite(sig, 1, n, stdout) != n))
        die("inventory write");
    ++images;
}

static void thin(int fd, const char *path, uint64_t off, uint64_t bytes)
{
    unsigned char h[32];
    if (bytes < 28)
        return;
    readat(fd, h, bytes < 32 ? 28 : 32, off, path);
    uint32_t magic = u32(h, 0);
    int be = magic == 0xcefaedfe || magic == 0xcffaedfe;
    if (magic != 0xfeedface && magic != 0xfeedfacf && !be)
        return;
    unsigned hdr = (magic == 0xfeedfacf || magic == 0xcffaedfe) ? 32 : 28;
    uint32_t commands = u32(h + 16, be), length = u32(h + 20, be);
    uint32_t sigoff = 0, sigsize = 0;
    if ((uint64_t)hdr + length > bytes)
        invalid(path);
    uint64_t at = hdr;
    for (uint32_t i = 0; i < commands; ++i) {
        unsigned char c[16];
        if (at + 8 > (uint64_t)hdr + length)
            invalid(path);
        readat(fd, c, 8, off + at, path);
        uint32_t cmd = u32(c, be), n = u32(c + 4, be);
        if (n < 8 || at + n > (uint64_t)hdr + length)
            invalid(path);
        if (cmd == 0x1d) { // LC_CODE_SIGNATURE
            if (n < 16)
                invalid(path);
            readat(fd, c, 16, off + at, path);
            sigoff = u32(c + 8, be);
            sigsize = u32(c + 12, be);
        }
        at += n;
    }
    if ((uint64_t)sigoff + sigsize > bytes)
        invalid(path);
    unsigned char *sig = sigsize ? malloc(sigsize) : NULL;
    if (sigsize && !sig)
        die("malloc");
    if (sigsize)
        readat(fd, sig, sigsize, off + sigoff, path);

    // CMS certificates and padding do not participate in the CDHash. Export
    // the unchanged CodeDirectories in a compact SuperBlob.
    if (sigsize >= 12 && u32(sig, 1) == 0xfade0cc0) {
        uint32_t total = u32(sig + 4, 1), count = u32(sig + 8, 1), kept = 0;
        if (total > sigsize || 12 + (uint64_t)8 * count > total)
            invalid(path);
        unsigned char *small = calloc(1, sigsize);
        if (!small)
            die("calloc");
        uint32_t end = 12 + 8 * count;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t pos = u32(sig + 16 + 8 * i, 1);
            if ((uint64_t)pos + 8 > total)
                invalid(path);
            uint32_t n = u32(sig + pos + 4, 1);
            if (n < 8 || (uint64_t)pos + n > total)
                invalid(path);
            if (u32(sig + pos, 1) != 0xfade0c02)
                continue;
            if ((uint64_t)end + n > sigsize)
                invalid(path);
            memcpy(small + 12 + 8 * kept, sig + 12 + 8 * i, 4);
            put_be32(small + 16 + 8 * kept, end);
            memcpy(small + end, sig + pos, n);
            end += n;
            ++kept;
        }
        memcpy(small, sig, 4);
        put_be32(small + 4, end);
        put_be32(small + 8, kept);
        emit(path, u32(h + 4, be), u32(h + 8, be), u32(h + 12, be), small, end);
        free(small);
    } else {
        emit(path, u32(h + 4, be), u32(h + 8, be), u32(h + 12, be), sig, sigsize);
    }
    free(sig);
}

static void file(const char *path, uint64_t bytes)
{
    ++files;
    if (bytes < 4)
        return;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        die(path);
    unsigned char h[8];
    readat(fd, h, 4, 0, path);
    uint32_t magic = u32(h, 1);
    if (magic == 0xcafebabe || magic == 0xcafebabf || magic == 0xbebafeca || magic == 0xbfbafeca) {
        if (bytes < 8) {
            close(fd);
            return;
        }
        readat(fd, h, 8, 0, path);
        int be = magic == 0xcafebabe || magic == 0xcafebabf;
        int is64 = magic == 0xcafebabf || magic == 0xbfbafeca;
        uint32_t count = u32(h + 4, be), step = is64 ? 32 : 20;
        // CAFEBABE is also the Java class magic; a fat table must fit the file.
        if (count > 0 && (uint64_t)count * step + 8 <= bytes) {
            for (uint32_t i = 0; i < count; ++i) {
                unsigned char a[32];
                readat(fd, a, step, 8 + (uint64_t)i * step, path);
                uint64_t off = is64 ? u64(a + 8, be) : u32(a + 8, be);
                uint64_t n = is64 ? u64(a + 16, be) : u32(a + 12, be);
                if (off <= bytes && n <= bytes - off)
                    thin(fd, path, off, n);
            }
        }
    } else if (magic == 0xfeedface || magic == 0xfeedfacf || magic == 0xcefaedfe || magic == 0xcffaedfe) {
        thin(fd, path, 0, bytes);
    }
    close(fd);
}

static void walk(const char *path)
{
    DIR *dir = opendir(path);
    if (!dir)
        die(path);
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        char *p = NULL;
        if (asprintf(&p, "%s/%s", path, entry->d_name) < 0)
            die("asprintf");
        struct stat st;
        if (lstat(p, &st))
            die(p);
        if (S_ISDIR(st.st_mode))
            walk(p);
        else if (S_ISREG(st.st_mode))
            file(p, st.st_size);
        free(p);
    }
    closedir(dir);
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return 2;
    if (fwrite("MACHINV1", 8, 1, stdout) != 1)
        die("write");
    for (int i = 1; i < argc; ++i)
        walk(argv[i]);
    uint32_t end[5] = {0};
    if (fwrite(end, sizeof(end), 1, stdout) != 1 || fflush(stdout))
        die("flush");
    fprintf(stderr, "inventory: %llu files, %llu Mach-O slices\n",
            (unsigned long long)files, (unsigned long long)images);
    return 0;
}
