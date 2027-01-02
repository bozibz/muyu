// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuAneCache.h"
#include "muyu_npu_graph.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/acl.h>
#include <errno.h>
#include <unistd.h>

// Open a single component at a time. Reject links, devices and files writable
// by other users. The loader never runs code from a model directory.
static int ownedDirectory(int parent, const char *name, uid_t owner) {
    int fd = openat(parent, name, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) || st.st_uid != owner || (st.st_mode & 022))) {
        close(fd);
        return -1;
    }
    return fd;
}

static int directory(int parent, const char *name) {
    return ownedDirectory(parent, name, 0);
}

static NSData *ownedSnapshot(int parent, const char *name, size_t limit, BOOL header, uid_t owner) {
    int fd = openat(parent, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return nil;
    struct stat st;
    NSMutableData *data = nil;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == owner && !(st.st_mode & 022) &&
        (!owner || (st.st_nlink == 1 && !(st.st_mode & 0111))) &&
        st.st_size > 0 && (header || (uint64_t)st.st_size <= limit)) {
        size_t size = MIN((size_t)st.st_size, limit);
        data = [NSMutableData dataWithLength:size];
        if (pread(fd, data.mutableBytes, size, 0) != (ssize_t)size)
            data = nil;
    }
    close(fd);
    return data;
}

static NSData *snapshot(int parent, const char *name, size_t limit, BOOL header) {
    return ownedSnapshot(parent, name, limit, header, 0);
}

// Only read compiler metadata for the requested cache entry. Validate both
// the length-delimited commands and each command-local string offset.
static const char *field(const uint8_t *p, size_t size, uint32_t offset) {
    if (offset < 136 || offset >= size)
        return NULL;
    const char *s = (const char *)p + offset;
    if (!memchr(s, 0, size - offset) || !muyu_ane_name_valid(s))
        return NULL;
    return s;
}

static BOOL readTypedLayout(NSData *header, unsigned inputCount, unsigned outputCount,
                          MuyuAneSpatial in, MuyuAneSpatial out,
                          NSString *input, NSString *output, MuyuAneNames *names, unsigned type, BOOL native, BOOL residual) {
    if (!names || !input.length || !output.length || header.length < 32)
        return NO;
    uint32_t h[8];
    memcpy(h, header.bytes, sizeof(h));
    if (h[0] != 0xbeefface || h[1] != 0x80 || !h[4] || h[4] > 128 || h[5] > header.length - 32)
        return NO;
    size_t remaining = h[5];
    const uint8_t *p = (const uint8_t *)header.bytes + 32;
    unsigned seen = 0;
    MuyuAneNames parsed = {};
    for (uint32_t i = 0; i < h[4]; ++i) {
        if (remaining < 8)
            return NO;
        uint32_t t[34] = {};
        memcpy(t, p, 8);
        size_t size = t[1];
        if (size < 8 || size > remaining)
            return NO;
        if (t[0] == 4) {
            if (size < sizeof(t))
                return NO;
            memcpy(t, p, sizeof(t));
            // The H17g compiler uses procedure record 4 with HWX subtype 9.

            // Some FP16 residual programs carry eight extra words in
            // this command. Require its exact extent and procedure name.
            static const char procedure[16] = "main_ane";
            BOOL extended = residual && type==MuyuAneFP16 && t[3]==554 && size==2248 &&
                !memcmp(p+size-sizeof(procedure),procedure,sizeof(procedure));
            if ((!native && t[2] == 1) ||
                (h[2] == 9 && h[3] == 2 && t[2] == 4 && (t[3] == 546 || extended))) {
                if (seen & 4)
                    return NO;
                seen |= 4;
            } else if (t[2] == 3) {
                const unsigned role = t[5];
                if ((role != 1 && role != 2) || (seen & role))
                    return NO;
                unsigned channels = role == 1 ? inputCount : outputCount;
                MuyuAneSpatial plane = role == 1 ? in : out;
                uint32_t bytes = muyu_ane_typed_plane_bytes(channels, plane, type);
                if (!bytes || t[9] != type || t[10] != 1 ||
                    t[11] != channels || t[12] != plane.height || t[13] != plane.width || t[14] != 1)
                    return NO;
                uint32_t row = muyu_ane_typed_row_bytes(plane.width, type);
                const uint64_t strides[] = {bytes, row * plane.height, row, muyu_ane_element_bytes(type), bytes};
                if (memcmp(t + 20, strides, sizeof(strides)) || t[30] != 1 ||
                    t[32] != bytes || t[33])
                    return NO;
                const char *proc = field(p, size, t[6]);
                const char *symbol = field(p, size, t[8]);
                const char *feature = field(p, size, t[31]);
                NSString *expected = role == 1 ? input : output;
                if (!proc || !symbol || !feature ||
                    ![expected isEqual:[NSString stringWithUTF8String:feature]] ||
                    (parsed.procedure[0] && strcmp(parsed.procedure, proc)))
                    return NO;
                strlcpy(parsed.procedure, proc, MuyuAneNameBytes);
                strlcpy(role == 1 ? parsed.input : parsed.output, symbol, MuyuAneNameBytes);
                seen |= role;
            } else {
                return NO;
            }
        }
        p += size;
        remaining -= size;
    }
    if (remaining || seen != 7)
        return NO;
    *names = parsed;
    return YES;
}

BOOL MuyuReadTensorLayout(NSData *header, unsigned inputCount, unsigned outputCount,
                          MuyuAneSpatial in, MuyuAneSpatial out,
                          NSString *input, NSString *output, MuyuAneNames *names) {
    return readTypedLayout(header,inputCount,outputCount,in,out,input,output,names,MuyuAneFP16,NO,NO);
}

static NSData *readMetadata(int base, const MuyuAneAutoJob *request, char *client, char *variant, NSData **imageSource, BOOL sequence) {
    char path[sizeof(request->asset)];
    memcpy(path, request->asset, sizeof(path));
    const char prefix[] = "/Library/Caches/com.apple.aned/";
    if (memcmp(path, prefix, sizeof(prefix) - 1) || !memchr(path, 0, sizeof(path)))
        return nil;
    char *tail = path + sizeof(prefix) - 1;
    int fd = dup(base);
    for (unsigned i = 0; fd >= 0 && i < 5; ++i) {
        char *name = strsep(&tail, "/");
        if (!name || !*name || *name == '.' || (i == 1 && strcmp(name, "ModelAssetsCache")) ||
            (i >= 3 && (strlen(name) != MuyuAneKeyBytes || !muyu_ane_key_valid(name))) ||
            (i == 3 && memcmp(name, request->key, MuyuAneKeyBytes))) {
            close(fd);
            return nil;
        }
        if (i == 2 && strlcpy(client, name, 256) >= 256) {
            close(fd);
            return nil;
        }
        if (i == 4) strlcpy(variant, name, MuyuAneKeyBytes + 1);
        int next = directory(fd, name);
        close(fd);
        fd = next;
    }
    if (fd < 0)
        return nil;
    NSData *data = tail && !strcmp(tail, "model.hwx") ? snapshot(fd, tail, sequence ? 8 * 1024 * 1024 : 128 * 1024, !sequence) : nil;
    // Large rank-two models keep their complete packed matrices past
    // the small header snapshot. Only expand a bound native compiler asset.
    char source[MuyuAneKeyBytes+1] = {};
    if (!sequence && data.length == 128*1024 && (MuyuNativeSourceKey(data,request->asset,source) ||
        (!imageSource && MuyuProgramSourceKey(data,client,variant,source))))
        data = snapshot(fd,tail,(imageSource ? 32 : 8)*1024*1024,NO);
    if (imageSource && data) *imageSource = snapshot(fd, "model.src", 1024, NO);
    close(fd);
    return data;
}

static NSData *metadata(int base, const MuyuAneAutoJob *request, char *client, char *variant, NSData **imageSource) {
    return readMetadata(base,request,client,variant,imageSource,NO);
}

// aned preserves the caller UID on some Espresso copies. Only consider
// these under the private system cache, never an application-supplied path.
static BOOL privateCache(int root) {
    struct stat st;
    if (fstat(root, &st) || st.st_uid || (st.st_mode & 0777) != 0700) return NO;
    acl_t acl = acl_get_fd_np(root, ACL_TYPE_EXTENDED);
    if (!acl) return errno == ENOENT;
    acl_free(acl);
    return NO;
}

// A shared-system image may outlive its per-user compiler clone. Read only
// the original system bundle named by the root-owned sibling model.src.
NSArray<NSString *> *MuyuImageSourceComponents(NSData *source) {
    if (!source.length || source.length > 1024 || memchr(source.bytes, 0, source.length)) return nil;
    NSString *path = [[NSString alloc] initWithData:source encoding:NSASCIIStringEncoding];
    if (!path) return nil;
    NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:
        @"^/System/Library/PrivateFrameworks/([A-Za-z0-9_]{1,128}\\.framework)/Resources/"
        @"([A-Za-z0-9_][A-Za-z0-9_.-]{0,127}\\.mlmodelc\\.bundle)$" options:0 error:NULL];
    NSTextCheckingResult *m = [re firstMatchInString:path options:0 range:NSMakeRange(0,path.length)];
    if (!m || m.range.length != path.length) return nil;
    return @[[path substringWithRange:[m rangeAtIndex:1]], [path substringWithRange:[m rangeAtIndex:2]]];
}

static BOOL fixedLink(int parent, const char *name, const char *target) {
    char value[64];
    struct stat st;
    if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) || st.st_uid || !S_ISLNK(st.st_mode)) return NO;
    ssize_t n = readlinkat(parent, name, value, sizeof(value));
    return n == (ssize_t)strlen(target) && !memcmp(value, target, n);
}

static int systemImageDirectory(NSArray<NSString *> *names) {
    // Validate the framework aliases and walk the actual directories
    // ourselves. No source string is used as an absolute open path.
    int fd = directory(AT_FDCWD, "/System");
    for (NSString *component in @[@"Library", @"PrivateFrameworks", names[0], @"Versions",
                                   @"A", @"Resources", names[1]]) {
        if (fd < 0) return -1;
        if (([component isEqual:@"Versions"] && !fixedLink(fd,"Resources","Versions/Current/Resources")) ||
            ([component isEqual:@"A"] && !fixedLink(fd,"Current","A"))) {
            close(fd);
            return -1;
        }
        int next = directory(fd, component.UTF8String);
        close(fd);
        fd = next;
    }
    return fd;
}

// The compiler records different cache paths in LC 8. Removing that command
// shifts the symbol/string tables and text relocations, but never the text
// or kernel segments. Normalize only those offsets and the zero padding.
// Both assets must separately pass MuyuNativeSourceKey for their own paths.
static NSData *imagePrefix(NSData *data) {
    if (data.length < 32 || data.length > 32*1024*1024) return nil;
    const uint8_t *src = data.bytes;
    uint32_t h[8];
    memcpy(h, src, sizeof(h));
    if (h[0] != 0xbeefface || h[1] != 128 || h[2] != 9 || h[3] != 2 ||
        h[4] > 128 || h[5] > 128*1024 || h[5] > data.length-32) return nil;
    unsigned pos = 32, end = 32+h[5], note = 0, skip = 0, symbols = 0, text = 0;
    for (unsigned i = 0; i < h[4]; ++i) {
        uint32_t cmd[2];
        if (end-pos < 8) return nil;
        memcpy(cmd, src+pos, 8);
        if (cmd[1] < 8 || cmd[1] > end-pos) return nil;
        if (cmd[0] == 8) {
            if (note || cmd[1] < 16 || memcmp(src+pos+8,"ANEC v1\n",8)) return nil;
            note = pos;
            skip = cmd[1];
        } else if (cmd[0] == 2) {
            if (symbols || cmd[1] != 24) return nil;
            symbols = pos;
        } else if (cmd[0] == 25 && cmd[1] >= 24 && !memcmp(src+pos+8,"__TEXT",7)) {
            if (text || cmd[1] < 152 || memcmp(src+pos+72,"__text",7)) return nil;
            text = pos;
        }
        pos += cmd[1];
    }
    if (pos != end || !note || !symbols || !text) return nil;
    uint32_t sym[4], section[4];
    memcpy(sym, src+symbols+8, sizeof(sym));
    memcpy(section, src+text+120, sizeof(section));
    uint32_t start = section[0];
    if (start < end || start > 1024*1024 || start >= data.length || sym[0] != end ||
        (uint64_t)end + 16ull*sym[1] != sym[2] || (uint64_t)sym[2]+sym[3] > section[2] ||
        (uint64_t)section[2]+8ull*section[3] > start) return nil;
    NSUInteger used = section[2]+8ull*section[3];
    for (NSUInteger i = used; i < start; ++i) if (src[i]) return nil;
    NSMutableData *prefix = [NSMutableData dataWithBytes:src length:start];
    uint8_t *dst = prefix.mutableBytes;
    h[5] -= skip;
    sym[0] -= skip;
    sym[2] -= skip;
    section[2] -= skip;
    memcpy(dst, h, sizeof(h));
    memcpy(dst+symbols+8, sym, sizeof(sym));
    memcpy(dst+text+120, section, sizeof(section));
    memmove(dst+note, dst+note+skip, used-note-skip);
    memset(dst+used-skip, 0, start-used+skip);
    return prefix;
}

BOOL MuyuSameImageProgram(NSData *a, NSData *b) {
    if (a.length != b.length) return NO;
    NSData *prefix = imagePrefix(a);
    return prefix && [prefix isEqualToData:imagePrefix(b)] &&
        !memcmp((const uint8_t *)a.bytes+prefix.length, (const uint8_t *)b.bytes+prefix.length,
                a.length-prefix.length);
}

static DIR *listing(int fd) {
    if (fd < 0) return NULL;
    DIR *dir = fdopendir(fd);
    if (!dir) close(fd);
    return dir;
}

// Never open the user's clone. Look only in the same OS build's private,
// root-owned shared cache. Bound both directory enumeration and full reads.
static NSData *sharedImageSource(int root, const char *asset, NSData *hwx) {
    const char prefix[] = "/Library/Caches/com.apple.aned/";
    const char *version = asset+sizeof(prefix)-1;
    const char *slash = strchr(version, '/');
    char build[64];
    if (!slash || slash == version || (size_t)(slash-version) >= sizeof(build)) return nil;
    memcpy(build, version, slash-version);
    build[slash-version] = 0;
    const char shared[] = "com.apple.SHARED_SYSTEM_MODELS";
    int fd = directory(root, build);
    if (fd < 0) return nil;
    int cache = directory(fd, "ModelAssetsCache");
    close(fd);
    if (cache < 0) return nil;
    DIR *models = listing(directory(cache, shared));
    close(cache);
    if (!models) return nil;
    NSData *result = nil;
    unsigned entries = 0, reads = 0;
    struct dirent *m, *v;
    while (!result && entries++ < 256 && reads < 4 && (m = readdir(models))) {
        DIR *variants = listing(MuyuOpenKeyDirectory(dirfd(models), m->d_name, 0));
        if (!variants) continue;
        while (!result && entries++ < 256 && reads < 4 && (v = readdir(variants))) @autoreleasepool {
            int candidate = MuyuOpenKeyDirectory(dirfd(variants), v->d_name, 0);
            if (candidate < 0) continue;
            struct stat st;
            NSData *other = nil, *source = nil;
            if (!fstatat(candidate,"model.hwx",&st,AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode) &&
                !st.st_uid && st.st_size == (off_t)hwx.length) {
                ++reads;
                source = snapshot(candidate,"model.src",1024,NO);
                if (MuyuImageSourceComponents(source))
                    other = snapshot(candidate,"model.hwx",hwx.length,NO);
            }
            close(candidate);
            if (!other) continue;
            char path[sizeof(((MuyuAneAutoJob *)0)->asset)], key[MuyuAneKeyBytes+1];
            int n = snprintf(path,sizeof(path),"%s%s/ModelAssetsCache/%s/%s/%s/model.hwx",
                             prefix,build,shared,m->d_name,v->d_name);
            if (n > 0 && (size_t)n < sizeof(path) && MuyuNativeSourceKey(other,path,key) &&
                MuyuSameImageProgram(hwx,other)) result = source;
        }
        closedir(variants);
    }
    closedir(models);
    return result;
}

BOOL MuyuSystemImageFiles(const MuyuAneAutoJob *request, NSData **asset, NSData **mil, NSData **weights) {
    if (!request || !asset || !mil || !weights || !muyu_ane_key_valid(request->key)) return NO;
    int root = directory(AT_FDCWD, "/Library/Caches/com.apple.aned");
    if (root < 0) return NO;
    char client[256] = {}, variant[MuyuAneKeyBytes+1] = {}, key[MuyuAneKeyBytes+1] = {};
    NSData *source = nil;
    NSData *hwx = privateCache(root) ? metadata(root, request, client, variant, &source) : nil;
    if (!hwx || !MuyuNativeSourceKey(hwx, request->asset, key)) {
        close(root);
        return NO;
    }
    if (strcmp(client, "com.apple.SHARED_SYSTEM_MODELS")) {
        // Application-scoped E5 bundles may only contain a MIL hash.
        // Use the exact compiler input from the ANEC command, never a
        // user cache path from model.src. Require root ownership throughout.
        int clones = directory(root, "clones");
        int parent = clones < 0 ? -1 : MuyuOpenKeyDirectory(clones, key, 0);
        if (clones >= 0) close(clones);
        int model = parent < 0 ? -1 : directory(parent, "ane_mil_model");
        if (parent >= 0) close(parent);
        if (model >= 0) {
            close(root);
            NSData *program = snapshot(model, "model.mil", 1024*1024, NO);
            NSData *blob = snapshot(model, "weights1.bin", 16*1024*1024, NO);
            close(model);
            if (!blob || program.length < 13 || memcmp(program.bytes,"program(1.3)\n",13)) return NO;
            *asset = hwx;
            *mil = program;
            *weights = blob;
            return YES;
        }
        source = sharedImageSource(root, request->asset, hwx);
    }
    close(root);
    NSArray<NSString *> *names = MuyuImageSourceComponents(source);
    if (!names) return NO;

    int fd = systemImageDirectory(names);
    if (fd < 0) return NO;
    NSData *program = snapshot(fd,"model.mil",1024*1024,NO);
    int store = directory(fd,"weights");
    close(fd);
    if (store < 0) return NO;
    NSData *blob = snapshot(store,"weight.bin",16*1024*1024,NO);
    close(store);
    if (!blob || program.length < 13 || memcmp(program.bytes,"program(1.2)\n",13)) return NO;
    *asset = hwx;
    *mil = program;
    *weights = blob;
    return YES;
}

BOOL MuyuEspressoCloneMatches(NSData *plist, const char *key, const char *name) {
    if (!plist || !key || !name || !muyu_ane_key_valid(key) ||
        name[0] == '.' || strchr(name, '/') || strlen(name) < 10 ||
        strcmp(name + strlen(name) - 9, ".mlmodelc")) return NO;
    NSDictionary *doc = [NSPropertyListSerialization propertyListWithData:plist options:0 format:NULL error:NULL];
    if (![doc isKindOfClass:NSDictionary.class] || ![doc[@"Version"] isEqual:@"1.0.9"]) return NO;
    NSDictionary *info = doc[@"ModelDebugInformation"], *net = doc[@"net"];
    if (![info isKindOfClass:NSDictionary.class] || ![net isKindOfClass:NSDictionary.class]) return NO;
    NSArray *modules = info[@"ModuleInformation"], *weights = net[@"Weights"];
    if (![modules isKindOfClass:NSArray.class] || modules.count != 1 ||
        ![modules[0] isKindOfClass:NSDictionary.class] ||
        ![modules[0][@"ModuleBundleName"] isEqual:@"com.apple.EspressoFramework"] ||
        ![weights isKindOfClass:NSArray.class] || !weights.count) return NO;
    char expected[512];
    int n = snprintf(expected, sizeof(expected),
        "/Library/Caches/com.apple.aned/clones/%.*s/%s/model.espresso.weights", MuyuAneKeyBytes, key, name);
    if (n <= 0 || (size_t)n >= sizeof(expected)) return NO;
    NSString *path = [NSString stringWithUTF8String:expected];
    return path && [weights[0] isEqual:path] &&
        (weights.count == 1 || (weights.count == 2 && [weights[1] isEqual:@"net.additional.weights"]));
}

static int compilerDirectory(int root, const char *client, const char *variant, NSData *header);

static int cloneDirectory(int root, const char *key, const char *client, const char *variant,
                          NSData *header, uid_t *owner) {
    char idString[MuyuAneKeyBytes + 1] = {};
    memcpy(idString, key, MuyuAneKeyBytes);
    int clones = directory(root, "clones");
    if (clones < 0)
        return -1;
    int fd = MuyuOpenKeyDirectory(clones, idString, 0);
    close(clones);
    if (fd < 0)
        return -1;
    DIR *list = fdopendir(fd);
    if (!list) {
        close(fd);
        return -1;
    }
    int model = -1;
    struct dirent *entry;
    while ((entry = readdir(list))) {
        const char *name = entry->d_name;
        if (*name == '.' || strlen(name) < 10 || strcmp(name + strlen(name) - 9, ".mlmodelc"))
            continue;
        if (model >= 0) {
            close(model);
            model = -1;
            break;
        }
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(st.st_mode)) break;
        if (st.st_uid) {
            if (st.st_uid < 501 || !privateCache(root)) break;
            int compiler = compilerDirectory(root, client, variant, header);
            if (compiler < 0) break;
            NSData *plist = snapshot(compiler, "net.plist", 65536, NO);
            close(compiler);
            if (!MuyuEspressoCloneMatches(plist, key, name)) break;
        }
        *owner = st.st_uid;
        model = ownedDirectory(fd, name, *owner);
        if (model < 0)
            break;
    }
    closedir(list);
    return model;
}

// ML Program assets use a different clone key. The compiler retains its
// lowered graph under tmp/<client>/<compile key>/<asset variant>. Treat the
// variant as a search filter only. Match the graph and ALL constants to HWX.
static NSData *sectionData(NSData *header, BOOL kernel) {
    if (header.length < 32) return nil;
    const uint8_t *p = header.bytes;
    uint32_t h[8];
    memcpy(h, p, 32);
    if (h[0] != 0xbeefface || h[1] != 0x80 || h[4] > 128 || h[5] > header.length - 32) return nil;
    if (kernel && (h[2] != 9 || h[3] != 2)) return nil;
    size_t pos = 32, end = 32 + h[5];
    NSData *found = nil;
    for (unsigned i = 0; i < h[4]; i++) {
        uint32_t cmd[2];
        if (end - pos < 8) return nil;
        memcpy(cmd, p + pos, 8);
        if (cmd[1] < 8 || cmd[1] > end - pos) return nil;
        if (cmd[0] == 25) {
            if (cmd[1] < 72) return nil;
            uint32_t count;
            memcpy(&count, p + pos + 64, 4);
            if (count > (cmd[1] - 72) / 80) return nil;
            for (unsigned j = 0; j < count; j++) {
                const uint8_t *s = p + pos + 72 + j * 80;
                if (kernel) {
                    if (memcmp(s, "__kern_0", 9) || memcmp(s + 16, "__KERN_0", 9)) continue;
                } else if (memcmp(s, "__const", 8) || memcmp(s + 16, "__TEXT", 7)) continue;
                uint64_t length;
                uint32_t offset;
                memcpy(&length, s + 40, 8);
                memcpy(&offset, s + 48, 4);
                if (found || offset < end || offset > header.length || length > header.length - offset)
                    return nil;
                found = [header subdataWithRange:NSMakeRange(offset, length)];
            }
        }
        pos += cmd[1];
    }
    return pos == end ? found : nil;
}

NSData *MuyuTextConstants(NSData *header) {
    return sectionData(header, NO);
}

// Byte offsets are relative to the start of the two bounded snapshots.
// Concat appends a scalar one to the input. The other observed lowering
// stores an explicit bias vector directly after the coefficient matrix.
static BOOL matchStage(NSData *constants, NSData *weights, unsigned k, unsigned n, BOOL concat,
                       unsigned *hw, unsigned src, unsigned one) {
    if (!k || k > 64 || !n || n > 64) return NO;
    unsigned rows = k + concat, bytes = 2 * (k + 1) * n;
    if (weights.length < src + bytes) return NO;
    const uint8_t *a = constants.bytes, *b = weights.bytes;
    if (concat) {
        if (weights.length < one + 2 || constants.length < *hw + 64 ||
            b[one] || b[one + 1] != 0x3c || memcmp(a + *hw, b + one, 2)) return NO;
        *hw += 64;
    }
    // H11 interleaves input rows within each aligned block. Check every
    // live lane including bias, without treating alignment bytes as data.
    unsigned lanes = !concat ? 8 : k <= 32 ? 3 : 1;
    unsigned biasBytes = concat ? 0 : muyu_ane_row_bytes(n);
    unsigned pitch = (2 * n * lanes + 63) & ~63u;
    unsigned packed = pitch * ((rows + lanes - 1) / lanes);
    if (constants.length < *hw + packed + biasBytes) return NO;
    for (unsigned row = 0; row <= k; row++) {
        for (unsigned col = 0; col < n; col++) {
            unsigned offset = src + 2 * (row * n + col);
            unsigned dst = row == rows ? packed + 2 * col :
                row / lanes * pitch + 2 * (col * lanes + row % lanes);
            if ((b[offset + 1] & 0x7c) == 0x7c || memcmp(a + *hw + dst, b + offset, 2)) return NO;
        }
    }
    *hw += packed + biasBytes;
    return YES;
}

static BOOL programUnit(NSDictionary *unit, NSString *name, NSString *kind, id bottom, NSDictionary *params) {
    if (![unit isKindOfClass:NSDictionary.class] || ![unit[@"EspressoLayerName"] isKindOfClass:NSString.class])
        return NO;
    NSMutableDictionary *expected = [@{@"Name":name, @"UnescapedName":name, @"Type":kind, @"Bottom":bottom,
        @"UnescapedBottom":bottom, @"OutputType":@"Float16", @"Params":params,
        @"EspressoLayerName":unit[@"EspressoLayerName"]} mutableCopy];
    if ([kind isEqual:@"Concat"] || [kind isEqual:@"MatrixMultiplication"])
        expected[@"OutputChannels"] = @1;
    return [unit isEqual:expected];
}

static NSDictionary *constantSpec(NSString *name, unsigned rows, unsigned cols, unsigned offset) {
    return @{@"ConstantByteOffset":@(offset), @"ConstantChannels":@(rows), @"ConstantHeight":@1,
        @"ConstantIndex":@1, @"ConstantInterleave":@1, @"ConstantName":name, @"ConstantType":@"Float16",
        @"ConstantWidth":@(cols), @"ConstantRowStride":@(2*cols), @"ConstantPlaneStride":@(2*cols)};
}

NSArray *MuyuLinearChain(NSDictionary *net, NSData *constants, NSData *weights, NSMutableArray *widths) {
    if (![net isKindOfClass:NSDictionary.class] || !constants || !weights || !widths || widths.count) return nil;
    NSArray *keys = @[@"Inputs", @"Outputs", @"Units", @"Constants", @"Weights"];
    NSMutableSet *names = [NSMutableSet setWithArray:keys];
    for (NSString *key in keys) {
        NSArray *list = net[key];
        if (![list isKindOfClass:NSArray.class] || !list.count || list.count > 3 * MuyuDenseLimit) return nil;
        for (id item in list) {
            if (![item isKindOfClass:NSString.class] || ![item length]) return nil;
            if ([key isEqual:@"Weights"]) continue;
            if ([names containsObject:item] || ![net[item] isKindOfClass:NSDictionary.class]) return nil;
            [names addObject:item];
        }
    }
    NSArray *units = net[@"Units"], *blobs = net[@"Constants"];
    NSUInteger depth = blobs.count / 2;
    if (names.count != net.count || !depth || depth > MuyuDenseLimit || blobs.count != 2 * depth ||
        units.count != 3 * depth - 1 || [net[@"Inputs"] count] != 1 || [net[@"Outputs"] count] != 1 ||
        [net[@"Weights"] count] != 2 || ![net[@"Weights"][1] isEqual:@"net.additional.weights"]) return nil;
    NSString *x = net[@"Inputs"][0], *y = net[@"Outputs"][0], *current = x;
    NSNumber *input = net[x][@"InputWidth"];
    if (![input isKindOfClass:NSNumber.class]) return nil;
    unsigned k = input.unsignedIntValue, hw = 0;
    if (weights.length > 65536 || constants.length > 128 * 1024) return nil;
    NSMutableSet *remaining = [NSMutableSet setWithArray:blobs];
    NSMutableIndexSet *occupied = [NSMutableIndexSet indexSet];
    unsigned one = UINT_MAX;
    NSNumber *stride = @(muyu_ane_row_bytes(k));
    if (![net[x] isEqual:@{@"BatchSize":@1, @"InputChannels":@1, @"InputHeight":@1, @"InputInterleave":@1,
               @"InputType":@"Float16", @"InputWidth":@(k), @"InputPlaneStride":stride, @"InputRowStride":stride}])
        return nil;
    NSMutableArray *data = [NSMutableArray array], *dims = [NSMutableArray arrayWithObject:input];
    for (unsigned i = 0; i < depth; ++i) {
        NSString *first = units[3*i], *second = units[3*i+1];
        BOOL concat = [net[first][@"Type"] isEqual:@"Concat"];
        // Constants are sorted by name while HWX follows execution order.
        // Resolve each edge by name, including layers numbered 10 and above.
        NSArray *lhs = net[first][@"Bottom"], *rhs = net[second][@"Bottom"];
        if (![lhs isKindOfClass:NSArray.class] || ![rhs isKindOfClass:NSArray.class] ||
            lhs.count != 2 || rhs.count != 2) return nil;
        NSString *w = concat ? rhs[1] : lhs[1], *b = concat ? lhs[1] : rhs[1];
        if (![remaining containsObject:w] || ![remaining containsObject:b] || [w isEqual:b]) return nil;
        [remaining removeObject:w];
        [remaining removeObject:b];
        if (concat) {
            if (!programUnit(net[first], first, @"Concat", @[current,b], @{@"Dimension":@"Width"}) ||
                !programUnit(net[second], second, @"MatrixMultiplication", @[first,w], @{})) return nil;
        } else if (!programUnit(net[first], first, @"MatrixMultiplication", @[current,w], @{}) ||
                   !programUnit(net[second], second, @"ElementWise", @[first,b], @{@"Type":@"Add"})) return nil;
        current = second;
        if (i + 1 < depth) {
            current = units[3*i+2];
            if (!programUnit(net[current], current, @"Neuron", second, @{@"Type":@"ReLU"})) return nil;
        }
        NSNumber *out = net[w][@"ConstantWidth"];
        if (![out isKindOfClass:NSNumber.class]) return nil;
        unsigned n = out.unsignedIntValue;
        NSNumber *offset = net[w][@"ConstantByteOffset"], *scalar = net[b][@"ConstantByteOffset"];
        if (![offset isKindOfClass:NSNumber.class] || ![scalar isKindOfClass:NSNumber.class]) return nil;
        unsigned start = offset.unsignedIntValue;
        if (start > weights.length || start % 4) return nil;
        if (concat && one == UINT_MAX) {
            one = scalar.unsignedIntValue;
            if (one > weights.length || one % 4 || [occupied intersectsIndexesInRange:NSMakeRange(one, 2)]) return nil;
            [occupied addIndexesInRange:NSMakeRange(one, 2)];
        }
        if (!matchStage(constants, weights, k, n, concat, &hw, start, one) ||
            ![net[w] isEqual:constantSpec(w, k+concat, n, start)] ||
            ![net[b] isEqual:constantSpec(b, 1, concat ? 1 : n, concat ? one : start + 2*k*n)]) return nil;
        NSRange range = NSMakeRange(start, 2 * (k + 1) * n);
        if ([occupied intersectsIndexesInRange:range]) return nil;
        [occupied addIndexesInRange:range];
        NSMutableData *matrix = [NSMutableData dataWithLength:2*k*n];
        for (unsigned r = 0; r < k; ++r)
            for (unsigned c = 0; c < n; ++c)
                memcpy((uint8_t *)matrix.mutableBytes + 2*(c*k+r),
                       (const uint8_t *)weights.bytes + start + 2*(r*n+c), 2);
        [data addObject:matrix];
        [data addObject:[weights subdataWithRange:NSMakeRange(start + 2*k*n, 2*n)]];
        [dims addObject:@(n)];
        k = n;
    }
    stride = @(muyu_ane_row_bytes(k));
    // Only two alignment bytes may follow the shared Float16 one.
    if (one != UINT_MAX && one + 2 < weights.length)
        [occupied addIndexesInRange:NSMakeRange(one + 2, 2)];
    if (remaining.count || hw != constants.length || occupied.count != weights.length ||
        ![net[y] isEqual:@{@"Bottom":current, @"OutputInterleave":@1, @"OutputType":@"Float16",
                           @"OutputPlaneStride":stride, @"OutputRowStride":stride}]) return nil;
    [widths addObjectsFromArray:dims];
    return data;
}

// The compiler distributes dense filters across eight 64-byte aligned
// records. Leading records receive one extra lane for a partial group.
// Grouped convolutions instead alternate groups at each local filter index.
// Eight-channel stride-two depthwise HWX uses one 64-byte record per
// channel. Rebuild it from the compact weights, including all zero padding.
static BOOL depthwiseRecord(const uint8_t *record, const uint8_t *weights,
                            const uint8_t *bias) {
    static const int taps[4][4] = {{0,2,6,8},{1,-1,7,-1},{3,5,-1,-1},{4,-1,-1,-1}};
    uint8_t expected[64] = {};
    if ((bias[1] & 0x7c) == 0x7c) return NO;
    memcpy(expected, bias, 2);
    unsigned pos = 6;
    for (unsigned block = 0; block < 4; ++block) {
        unsigned mask = pos++;
        for (unsigned j = 0; j < 4; ++j) {
            int tap = taps[block][j];
            if (tap < 0) continue;
            const uint8_t *v = weights + 2*tap;
            if ((v[1] & 0x7c) == 0x7c) return NO;
            if (!v[0] && !v[1]) continue;
            expected[mask] |= 1u << (2*j);
            memcpy(expected + pos, v, 2);
            pos += 2;
        }
    }
    expected[4] = pos - 6;
    return !memcmp(record, expected, sizeof(expected));
}

NSArray *MuyuConvData(NSData *constants, NSData *weights, unsigned inputs,
                      const MuyuConvFilter *filters, const MuyuSpatialStage *stages, unsigned depth) {
    if (!inputs || !filters || !depth || depth > MuyuDenseLimit ||
        weights.length > 65536 || constants.length > 128*1024) return nil;
    const uint8_t *src = weights.bytes, *dst = constants.bytes;
    unsigned base = 0, hw = 0;
    unsigned original = inputs;
    NSMutableArray *data = [NSMutableArray array];
    for (unsigned layer = 0; layer < depth; ++layer) {
        unsigned srcIndex = stages ? MuyuStageInput(stages, layer) : layer;
        if (srcIndex > layer) return nil;
        inputs = srcIndex ? filters[srcIndex-1].outputs : original;
        MuyuConvFilter f = filters[layer];
        unsigned groups = f.groups, n = f.outputs, kernel = f.kernel;
        if (inputs > 4096 || n < 8 || n > 64 || !groups || inputs % groups || n % groups ||
            (kernel != 1 && kernel != 3) || inputs*kernel*kernel > 4096) return nil;
        unsigned cols = inputs*kernel*kernel, k = cols/groups, bias = f.bias ? 1 : 0;
        unsigned size = 2*k*n, length = size + 2*bias*n;
        if (base + length > weights.length) return nil;
        BOOL grouped = groups > 1 && !(inputs == groups && n == groups);
        // In a stride-two HWX each channel contains four sub-kernels
        // ordered by row and column parity. Odd extents are zero filled.
        BOOL down = stages && (stages[layer].patchFlags & MUYU_PATCH_STRIDE2);
        unsigned side = (kernel + 1) / 2;
        unsigned packed = down ? (inputs / groups) * 4 * side * side : k;
        unsigned records = grouped ? n : 8, alignment = grouped ? 32 : 64;
        unsigned perGroup = n/groups, channel = 0;
        NSMutableData *matrix = [NSMutableData dataWithLength:2*cols*n];
        for (unsigned r = 0; r < records; ++r) {
            unsigned lanes = n/records + (r < n%records);
            unsigned pitch = (2*lanes*(packed+bias) + alignment-1) & ~(alignment-1);
            if (hw + pitch > constants.length) return nil;
            for (unsigned j = 0; j < lanes; ++j, ++channel) {
                unsigned c = grouped ? (r % groups)*perGroup + r/groups : channel;
                if (down && inputs == groups && n == groups) {
                    if (n != 8 || kernel != 3 || !bias ||
                        !depthwiseRecord(dst + hw, src + base + 2*c*k, src + base + size + 2*c))
                        return nil;
                } else {
                    // A present bias precedes the interleaved CHW coefficients.
                    for (unsigned i = 0; i < packed+bias; ++i) {
                        unsigned lane = hw + 2*(lanes*i+j);
                        unsigned index = i < bias ? 0 : i-bias;
                        if (down && i >= bias) {
                            unsigned block = index / (side*side);
                            unsigned y = 2*(index/side % side) + (block/2 % 2);
                            unsigned x = 2*(index % side) + (block % 2);
                            if (y >= kernel || x >= kernel) {
                                if (dst[lane] || dst[lane+1]) return nil;
                                continue;
                            }
                            index = (block/4*kernel + y)*kernel + x;
                        }
                        unsigned offset = base + 2*(i < bias ? n*k+c : c*k+index);
                        if ((src[offset+1] & 0x7c) == 0x7c || memcmp(src+offset, dst+lane, 2)) return nil;
                    }
                }
                memcpy((uint8_t *)matrix.mutableBytes + 2*(c*cols + c/perGroup*k),
                       src + base + 2*c*k, 2*k);
            }
            hw += pitch;
        }
        [data addObject:matrix];
        [data addObject:bias ? [weights subdataWithRange:NSMakeRange(base+size, 2*n)] :
                               [NSMutableData dataWithLength:2*n]];
        base += length;
    }
    return base == weights.length && hw == constants.length ? data : nil;
}

static unsigned positiveDimension(id number) {
    if (![number isKindOfClass:NSNumber.class]) return 0;
    unsigned value = [number unsignedIntValue];
    return value <= 4096 && [number isEqual:@(value)] ? value : 0;
}

static BOOL convUnit(NSDictionary *net, NSString *name, NSString *bottom, MuyuConvFilter f,
                     unsigned offset, BOOL depthwise, BOOL same, unsigned step, MuyuAneSpatial input) {
    NSMutableDictionary *unit = [net[name] mutableCopy];
    [unit removeObjectForKey:@"OutputChannels"];
    if (f.groups > 1) [unit removeObjectForKey:@"NumGroups"];
    NSMutableDictionary *params = [@{@"KernelGroupReuse":@NO, @"KernelHeight":@(f.kernel),
        @"KernelIndex":@1, @"KernelMode":@"Dense", @"KernelOffset":@(offset), @"KernelType":@"Float16",
        @"KernelWidth":@(f.kernel), @"Step":@[@(step),@(step)], @"Type":depthwise ? @"ChannelWiseConv" : @"Conv"} mutableCopy];
    if (same) {
        // SAME_UPPER places an odd extra tap at the bottom or right.
        unsigned top = step == 1 || input.height % 2;
        unsigned left = step == 1 || input.width % 2;
        [params addEntriesFromDictionary:@{@"PaddingMode":@"Zero", @"PadTop":@(top), @"PadBot":@1,
                                           @"PadLeft":@(left), @"PadRight":@1}];
    }
    return programUnit(unit, name, @"Conv", bottom, params);
}

static BOOL poolStage(NSDictionary *net, NSString *name, NSString *bottom,
                      MuyuSpatialStage *stage, unsigned *h, unsigned *w) {
    if (programUnit(net[name], name, @"Pooling", bottom, @{@"Type":@"Avg", @"KernelHeight":@(*h),
          @"KernelWidth":@(*w), @"Step":@[@1,@1], @"AverageCountExcludePadding":@NO})) {
        stage->globalPool = MUYU_POOL_GLOBAL_AVG;
        *h = *w = 1;
        return YES;
    }
    if (programUnit(net[name], name, @"Pooling", bottom, @{@"Type":@"Max", @"KernelHeight":@(*h),
          @"KernelWidth":@(*w), @"Step":@[@1,@1]})) {
        stage->globalPool = MUYU_POOL_GLOBAL_MAX;
        *h = *w = 1;
        return YES;
    }
    if (*h % 2 || *w % 2) return NO;
    if (programUnit(net[name], name, @"Pooling", bottom,
                    @{@"Type":@"Max", @"KernelHeight":@2, @"KernelWidth":@2, @"Step":@[@2,@2]}))
        stage->poolAfter = MUYU_POOL_MAX;
    else if (programUnit(net[name], name, @"Pooling", bottom, @{@"Type":@"Avg", @"KernelHeight":@2,
             @"KernelWidth":@2, @"Step":@[@2,@2], @"AverageCountExcludePadding":@NO}))
        stage->poolAfter = MUYU_POOL_AVG;
    else return NO;
    *h /= 2;
    *w /= 2;
    return YES;
}

static BOOL programLists(NSDictionary *net, unsigned limit) {
    if (![net isKindOfClass:NSDictionary.class]) return NO;
    NSArray *units = net[@"Units"];
    if (![units isKindOfClass:NSArray.class] || !units.count || units.count > limit ||
        net.count != units.count + 6) return NO;
    NSMutableSet *seen = [NSMutableSet set];
    for (NSString *key in @[@"Inputs", @"Outputs", @"Units", @"Weights"]) {
        NSArray *items = net[key];
        NSUInteger count = [key isEqual:@"Units"] ? units.count : [key isEqual:@"Weights"] ? 2 : 1;
        if (![items isKindOfClass:NSArray.class] || items.count != count) return NO;
        for (id item in items) {
            if (![item isKindOfClass:NSString.class] || ![item length]) return NO;
            if ([key isEqual:@"Weights"]) continue;
            if ([seen containsObject:item] || ![net[item] isKindOfClass:NSDictionary.class]) return NO;
            [seen addObject:item];
        }
    }
    if (![net[@"Weights"][1] isEqual:@"net.additional.weights"]) return NO;
    return YES;
}

BOOL MuyuConvChain(NSDictionary *net, MuyuConvPlan *plan) {
    if (!plan || !programLists(net,4*MuyuDenseLimit)) return NO;
    NSArray *units = net[@"Units"];
    NSString *current = net[@"Inputs"][0], *y = net[@"Outputs"][0];
    NSDictionary *input = net[current];
    unsigned k = positiveDimension(input[@"InputChannels"]);
    unsigned h = positiveDimension(input[@"InputHeight"]), w = positiveDimension(input[@"InputWidth"]);
    if (!k || !h || h > 256 || !w || w > 64 || h*w > 8192) return NO;
    unsigned row = muyu_ane_row_bytes(w);
    if (![input isEqual:@{@"BatchSize":@1, @"InputChannels":@(k), @"InputHeight":@(h), @"InputInterleave":@1,
          @"InputType":@"Float16", @"InputWidth":@(w), @"InputPlaneStride":@(row*h), @"InputRowStride":@(row)}])
        return NO;
    MuyuConvPlan parsed = {.input = {h,w}, .inputs = k};
    NSMutableArray *history = [NSMutableArray arrayWithObject:current];
    MuyuAneSpatial shapes[MuyuDenseLimit + 1] = {{h,w}};
    uint32_t ancestors[MuyuDenseLimit + 1] = {};
    unsigned offset = 0, pos = 0;
    while (pos < units.count) {
        if (parsed.depth == MuyuDenseLimit) return NO;
        NSString *name = units[pos++];
        NSDictionary *unit = net[name], *params = unit[@"Params"];
        if (![params isKindOfClass:NSDictionary.class]) return NO;
        if (![unit[@"Bottom"] isKindOfClass:NSString.class]) return NO;
        NSUInteger src = [history indexOfObject:unit[@"Bottom"]];
        if (src == NSNotFound) return NO;
        current = history[src];
        k = src ? parsed.filters[src-1].outputs : parsed.inputs;
        h = shapes[src].height;
        w = shapes[src].width;
        uint32_t used = ancestors[src] | (1u << parsed.depth);
        unsigned n = positiveDimension(unit[@"OutputChannels"]);
        unsigned groups = positiveDimension(unit[@"NumGroups"] ?: @1);
        unsigned kernel = positiveDimension(params[@"KernelWidth"]);
        BOOL same = params[@"PaddingMode"] != nil;
        if (n < 8 || n > 64 || !groups || k % groups || n % groups ||
            (kernel != 1 && kernel != 3) || (same && kernel != 3) || k*kernel*kernel > 4096) return NO;
        MuyuConvFilter f = {.kernel = kernel, .outputs = n, .groups = groups};
        BOOL down = [params[@"Step"] isEqual:@[@2,@2]];
        unsigned step = down ? 2 : 1;
        if (!convUnit(net, name, current, f, offset, groups == k && k == n, same, step, shapes[src])) return NO;
        unsigned span = same ? 1 : kernel;
        if (h < span || w < span) return NO;
        h = (h - span) / step + 1;
        w = (w - span) / step + 1;
        MuyuSpatialStage *stage = &parsed.stages[parsed.depth];
        stage->source = (unsigned)src + 1;
        stage->kernel = kernel;
        stage->patchFlags = (same ? MUYU_PATCH_MATCH_SIZE : 0) | (down ? MUYU_PATCH_STRIDE2 : 0);
        offset += 2*k*kernel*kernel*n/groups;
        current = name;
        if (pos < units.count && [net[units[pos]][@"Type"] isEqual:@"GOC"]) {
            name = units[pos++];
            if (!programUnit(net[name], name, @"GOC", current, @{@"BiasScaleGroupData":@{@"BiasCount":@(n),
                @"BiasIndex":@1, @"BiasOffset":@(offset), @"BiasType":@"Float16"}})) return NO;
            f.bias = YES;
            offset += 2*n;
            current = name;
        }
        if (offset > 65536) return NO;
        if (pos < units.count && [net[units[pos]][@"Type"] isEqual:@"Neuron"]) {
            name = units[pos++];
            if (!programUnit(net[name], name, @"Neuron", current, @{@"Type":@"ReLU"})) return NO;
            parsed.reluMask |= 1u << parsed.depth;
            current = name;
        }
        if (pos < units.count && [net[units[pos]][@"Type"] isEqual:@"Pooling"]) {
            name = units[pos++];
            if (!poolStage(net, name, current, stage, &h, &w)) return NO;
            current = name;
        }
        // Only completed stage outputs and the original input remain in the
        // evaluator's history. Never substitute a fused intermediate.
        if (pos < units.count && [net[units[pos]][@"Type"] isEqual:@"ElementWise"]) {
            name = units[pos++];
            NSArray *edges = net[name][@"Bottom"];
            if (stage->globalPool || ![edges isKindOfClass:NSArray.class] || edges.count != 2 ||
                !programUnit(net[name], name, @"ElementWise", edges, @{@"Type":@"Add"})) return NO;
            id source = [edges[0] isEqual:current] ? edges[1] : [edges[1] isEqual:current] ? edges[0] : nil;
            if (![source isKindOfClass:NSString.class]) return NO;
            NSUInteger index = [history indexOfObject:source];
            if (index == NSNotFound || shapes[index].height != h || shapes[index].width != w ||
                (index ? parsed.filters[index-1].outputs : parsed.inputs) != n) return NO;
            used |= ancestors[index];
            stage->skip = (unsigned)index + 1;
            current = name;
            if (pos < units.count && [net[units[pos]][@"Type"] isEqual:@"Neuron"]) {
                name = units[pos++];
                if (!programUnit(net[name], name, @"Neuron", current, @{@"Type":@"ReLU"})) return NO;
                stage->skipRelu = 1;
                current = name;
            }
            // Only global reduction runs after the residual and its ReLU.
            // A local pool would execute before the add in the evaluator.
            if (pos < units.count && [net[units[pos]][@"Type"] isEqual:@"Pooling"]) {
                name = units[pos++];
                if (!poolStage(net, name, current, stage, &h, &w) || !stage->globalPool) return NO;
                current = name;
            }
        }
        [history addObject:current];
        shapes[parsed.depth+1] = (MuyuAneSpatial){h,w};
        parsed.filters[parsed.depth++] = f;
        ancestors[parsed.depth] = used;
    }
    // Every convolution must contribute to the single declared output.
    if (ancestors[parsed.depth] != (1u << parsed.depth) - 1) return NO;
    row = muyu_ane_row_bytes(w);
    if (![net[y] isEqual:@{@"Bottom":current, @"OutputInterleave":@1, @"OutputType":@"Float16",
          @"OutputPlaneStride":@(row*h), @"OutputRowStride":@(row)}]) return NO;
    parsed.output = (MuyuAneSpatial){h,w};
    *plan = parsed;
    return YES;
}

// H17g stores this dense layout as groups of four output channels
// interleaved at each CHW coefficient. Do not use the H11 bias packing.
NSArray *MuyuH17ConvData(NSData *kernel, NSData *weights, const MuyuConvPlan *plan) {
    if (!plan || plan->depth != 1 || !plan->inputs || plan->inputs > 4096) return nil;
    MuyuConvFilter f = plan->filters[0];
    if (f.bias || f.groups != 1 || f.kernel != 3 || plan->stages[0].patchFlags ||
        f.outputs < 8 || f.outputs > 64 || f.outputs % 4) return nil;
    unsigned cols = 9*plan->inputs, bytes = 2*cols*f.outputs;
    if (bytes > 65536 || kernel.length != bytes || weights.length != bytes) return nil;
    const uint8_t *src = weights.bytes, *dst = kernel.bytes;
    for (unsigned row = 0; row < f.outputs; ++row)
        for (unsigned i = 0; i < cols; ++i) {
            unsigned from = 2*(row*cols+i), to = 2*((row/4*cols+i)*4+row%4);
            if ((src[from+1] & 0x7c) == 0x7c || memcmp(src+from, dst+to, 2)) return nil;
        }
    return @[weights, [NSMutableData dataWithLength:2*f.outputs]];
}

// The clone key need not equal the asset key. Only accept a single ANEC
// command with a source under clones and the exact requested output asset.
static BOOL nativeKey(NSData *header, const char *asset, char *key, unsigned maxCommands) {
    if (!asset || !key || header.length < 32 || strpbrk(asset, "\r\n\t")) return NO;
    uint32_t h[8];
    memcpy(h,header.bytes,32);
    if (h[0]!=0xbeefface || h[1]!=0x80 || h[2]!=9 || h[3]!=2 ||
        h[4]>maxCommands || h[5]>header.length-32) return NO;
    NSUInteger pos=32, end=32+h[5];
    const uint8_t *bytes=header.bytes;
    BOOL found=NO;
    for (unsigned i=0; i<h[4]; ++i) {
        uint32_t cmd[2];
        if (end-pos<8) return NO;
        memcpy(cmd,bytes+pos,8);
        if (cmd[1]<8 || cmd[1]>end-pos) return NO;
        if (cmd[0]==8) {
            if (found || cmd[1]<16 || memcmp(bytes+pos+8,"ANEC v1\n",8)) return NO;
            const char *start=(const char *)bytes+pos+8;
            size_t len=cmd[1]-8;
            const char *nul=memchr(start,0,len);
            if (!nul) return NO;
            for (size_t j=nul-start; j<len; ++j) if (start[j]) return NO;
            const char prefix[]="\n\t-i /Library/Caches/com.apple.aned/clones/";
            const char *p=strstr(start,"\n\t-i ");
            if (!p || strncmp(p,prefix,sizeof(prefix)-1) || strstr(p+1,"\n\t-i ")) return NO;
            p+=sizeof(prefix)-1;
            if (nul-p<MuyuAneKeyBytes || !muyu_ane_key_valid(p)) return NO;
            char suffix[sizeof(((MuyuAneAutoJob *)0)->asset)+64];
            int n=snprintf(suffix,sizeof(suffix),"/ane_mil_model/model.mil\n\t-o %s.tmp\n",asset);
            if (n<0 || (size_t)n>=sizeof(suffix) || strcmp(p+MuyuAneKeyBytes,suffix) ||
                strstr(start,"\n\t-o ")!=strstr(p,"\n\t-o ")) return NO;
            memcpy(key,p,MuyuAneKeyBytes);
            key[MuyuAneKeyBytes]=0;
            found=YES;
        }
        pos+=cmd[1];
    }
    return found && pos==end;
}

BOOL MuyuNativeSourceKey(NSData *header, const char *asset, char *key) {
    return nativeKey(header,asset,key,128);
}

// The sequence compiler emits one procedure and three buffers per width.
// Its command table exceeds the normal 128 KiB image header. Restrict the
// larger snapshot and user-owned clone handling to the reviewed system sources.
BOOL MuyuOrientationFiles(const MuyuAneAutoJob *request, NSData **asset, NSData **mil, NSData **weights) {
    if (!request || !asset || !mil || !weights || !muyu_ane_key_valid(request->key)) return NO;
    int root = directory(AT_FDCWD,"/Library/Caches/com.apple.aned");
    if (root < 0) return NO;
    char client[256] = {}, variant[MuyuAneKeyBytes+1] = {}, key[MuyuAneKeyBytes+1] = {};
    NSData *src = nil;
    NSData *hwx = privateCache(root) ? readMetadata(root,request,client,variant,&src,YES) : nil;
    NSArray *parts = MuyuImageSourceComponents(src);
    if ([parts isEqual:@[@"TextRecognition.framework",@"cr_tr_model_cj_v3.mlmodelc.bundle"]]) {
        close(root);
        int source = systemImageDirectory(parts);
        if (source < 0) return NO;
        NSData *net = snapshot(source,"model.espresso.net",1024*1024,NO);
        NSData *blob = snapshot(source,"model.espresso.weights",16*1024*1024,NO);
        close(source);
        if (!net || !blob) return NO;
        *asset = hwx;
        *mil = net;
        *weights = blob;
        return YES;
    }
    BOOL supported = [parts isEqual:@[@"TextRecognition.framework",@"cr_orientation_model_v1_e5.mlmodelc.bundle"]] ||
        [parts isEqual:@[@"TextRecognition.framework",@"cr_tr_model_latincyrillic_v3_e5.mlmodelc.bundle"]];
    int clones = supported &&
        nativeKey(hwx,request->asset,key,512) ? directory(root,"clones") : -1;
    close(root);
    if (clones < 0) return NO;
    int parent = MuyuOpenKeyDirectory(clones,key,0);
    close(clones);
    if (parent < 0) return NO;
    struct stat st;
    int fd = -1;
    if (!fstatat(parent,"ane_mil_model",&st,AT_SYMLINK_NOFOLLOW) && S_ISDIR(st.st_mode) &&
        (!st.st_uid || st.st_uid >= 501)) fd = ownedDirectory(parent,"ane_mil_model",st.st_uid);
    close(parent);
    if (fd < 0) return NO;
    NSData *program = ownedSnapshot(fd,"model.mil",1024*1024,NO,st.st_uid);
    NSData *blob = ownedSnapshot(fd,"weights1.bin",8*1024*1024,NO,st.st_uid);
    close(fd);
    if (!program || !blob) return NO;
    *asset = hwx;
    *mil = program;
    *weights = blob;
    return YES;
}

static NSString *nativeStrides(unsigned c, unsigned h, unsigned w) {
    unsigned row=muyu_ane_typed_row_bytes(w,MuyuAneFP32)/4;
    return [NSString stringWithFormat:@"[%u, %u, %u, 1]",c*h*row,h*row,row];
}

// H17g prefixes each group of a GELU projection with a 128-byte
// lookup record. EXACT and TANH share the same compiler table, so the
// bound MIL operation determines the arithmetic used by the worker.
static const uint16_t *geluTable(unsigned mode) {
    static const uint16_t gaussian[64] = {
        0xc466,0x7c00,0x0000,0x7c00,0x0000,0x8e8a,0x9230,0x9757,
        0x9bf0,0xa011,0xa3bf,0xa6ec,0xa9bf,0xac75,0xae67,0xb03d,
        0xb11e,0xb184,0xb104,0xaecf,0x922d,0x3098,0x357e,0x389f,
        0x3ab8,0x3c78,0x3d9a,0x3eb9,0x3fd2,0x4072,0x40f8,0x417c,
        0x41fe,0x427f,0x4300,0x4380,0x4400,0x0000,0x0000,0x3c00,
        0x0000,0x0002,0x0001,0x0000,0x0000,0x0000,0x0000,0x0000,
    };
    static const uint16_t sigmoid[64] = {
        0xc500,0x7c00,0x0000,0x7c00,0x9c5b,0x9e7b,0xa095,0xa281,
        0xa495,0xa66b,0xa872,0xaa16,0xac18,0xad67,0xaeed,0xb044,
        0xb0f7,0xb14e,0xb0dd,0xaebb,0x9296,0x30a2,0x3592,0x38ad,
        0x3ac2,0x3c77,0x3d91,0x3eaa,0x3fbe,0x4068,0x40ee,0x4173,
        0x41f7,0x427a,0x42fb,0x437d,0x43fe,0x9c5b,0xa572,0x3c00,
        0x9c00,0x0002,0x0001,0x0000,0x0000,0x0000,0x0000,0x0000,
    };
    return mode==MUYU_GELU_SIGMOID ? sigmoid : gaussian;
}

// H17g stores consecutive groups of output lanes in input-major order.
// Larger matrices alternate groups from the lower and upper output halves.
static BOOL matchPackedKernel(NSData *kernel, NSUInteger *offset, NSData *matrix,
                              NSData *bias, unsigned k, unsigned n, unsigned groups, unsigned maxBankLanes, unsigned gelu) {
    if (!n || n > 1024 || !k || k > 4096 || !groups || groups > n || !maxBankLanes ||
        (n % groups && n/groups >= maxBankLanes) ||
        matrix.length != 2*k*n || bias.length != 2*n || *offset > kernel.length)
        return NO;
    const uint8_t *src = matrix.bytes, *b = bias.bytes;
    BOOL hasBias = NO;
    for (unsigned r=0; r<n; ++r) {
        if ((b[2*r+1] & 0x7c) == 0x7c) return NO;
        if (b[2*r] || b[2*r+1]) hasBias = YES;
    }
    // Divide narrow linear heads across at most 16 groups. Extra
    // columns occupy the first groups, each with its own 64-byte pitch.
    // Multi-bank heads use equal groups, possibly with a short final bank.
    NSUInteger length = 0;
    unsigned extra = n%groups;
    for (unsigned block=0; block<groups; ++block) {
        unsigned lanes = n/groups + (block < extra);
        unsigned payload = 2*lanes*(k+hasBias);
        unsigned pitch = (payload+63) & ~63u;
        if (gelu) {
            if (128 > kernel.length-*offset-length ||
                memcmp((const uint8_t *)kernel.bytes+*offset+length,geluTable(gelu),128)) return NO;
            length+=128;
        }
        if (pitch > kernel.length-*offset-length) return NO;
        const uint8_t *group = (const uint8_t *)kernel.bytes + *offset + length;
        length += pitch;
        for (unsigned i=payload; i<pitch; ++i)
            if (group[i]) return NO;
        for (unsigned base=0; base<lanes; base+=maxBankLanes) {
            unsigned width = MIN(maxBankLanes, lanes-base);
            unsigned first = extra ? block*(n/groups) + MIN(block,extra)
                                   : base*groups + block*width;
            const uint8_t *stripe = group + 2*base*(k+hasBias);
            if (hasBias && memcmp(stripe,b+2*first,2*width)) return NO;
            for (unsigned c=0; c<k; ++c) {
                for (unsigned lane=0; lane<width; ++lane) {
                    unsigned from = 2*((first+lane)*k+c), to = 2*((c+hasBias)*width+lane);
                    if ((src[from+1]&0x7c)==0x7c || memcmp(src+from,stripe+to,2)) return NO;
                }
            }
        }
    }
    *offset += length;
    return YES;
}

static NSData *nativeBlob(NSData *blob, NSUInteger pos, unsigned count) {
    uint64_t prefix[8] = {0x1deadbeefULL,2*count,pos+64};
    if (pos < 64 || pos%64 || pos > blob.length || 64+2*count > blob.length-pos ||
        memcmp((const uint8_t *)blob.bytes+pos,prefix,64)) return nil;
    return [blob subdataWithRange:NSMakeRange(pos+64,2*count)];
}

static NSArray *nativeFields(NSString *text, NSString *pattern) {
    NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:pattern options:0 error:NULL];
    NSTextCheckingResult *m = [re firstMatchInString:text options:0 range:NSMakeRange(0,text.length)];
    if (!m || m.range.length != text.length) return nil;
    NSMutableArray *result = [NSMutableArray array];
    for (NSUInteger i=1; i<m.numberOfRanges; ++i)
        [result addObject:[text substringWithRange:[m rangeAtIndex:i]]];
    return result;
}

// Native MIL uses explicit FP32 boundary casts. Reconstruct each operation
// from checked dimensions, operand names and offsets before binding it.
static NSString *convShape(unsigned channels, unsigned height, unsigned width) {
    return [NSString stringWithFormat:@"[1, %u, %u, %u]",channels,height,width];
}

NSArray *MuyuNativeConvData(NSData *header, NSData *mil, NSData *blob, MuyuConvPlan *plan, MuyuAneNames *names) {
    if (!plan || !names || !mil.length || mil.length>16384 || memchr(mil.bytes,0,mil.length) ||
        blob.length<64 || blob.length>8*1024*1024) return nil;
    NSString *text=[[NSString alloc] initWithData:mil encoding:NSASCIIStringEncoding];
    NSArray<NSString *> *lines=[text componentsSeparatedByString:@"\n"];
    if (lines.count<11 || lines.count>10+2*MuyuDenseLimit || ![lines[0] isEqual:@"program(1.3)"] ||
        ![lines[1] hasPrefix:@"[buildInfo = dict<"] || ![lines[1] hasSuffix:@"})]"] ||
        ![lines[2] isEqual:@"{"] || ![lines.lastObject isEqual:@"}"]) return nil;
    NSMutableArray<NSString *> *ids=[NSMutableArray array];
    unsigned dims[4+2*MuyuDenseLimit][3];
    for (NSUInteger i=4; i+2<lines.count; ++i) {
        NSArray *def=nativeFields(lines[i],@"            tensor(?:_buffer)?<fp(?:16|32), (?:shape=)?"
            @"\\[1, ([1-9][0-9]{0,3}), ([1-9][0-9]{0,2}), ([1-9][0-9]?)\\].*?> ([A-Za-z0-9_]{1,100}) = .*");
        if (!def || [ids containsObject:def[3]]) return nil;
        for (unsigned j=0;j<3;++j) dims[i-4][j]=[def[j] intValue];
        [ids addObject:def[3]];
    }
    unsigned c=dims[0][0], h=dims[0][1], w=dims[0][2];
    if (c>4096 || h>256 || w>64 || h*w>8192 ||
        !muyu_ane_typed_plane_bytes(c,(MuyuAneSpatial){h,w},MuyuAneFP32)) return nil;
    NSString *x=[lines[3] componentsSeparatedByString:@"> "].lastObject;
    if (![x hasSuffix:@") {"] || x.length<=3 || x.length>103) return nil;
    x=[x substringToIndex:x.length-3];
    if ([x rangeOfString:@"[^a-zA-Z0-9_]" options:NSRegularExpressionSearch].location!=NSNotFound ||
        [ids containsObject:x]) return nil;
    NSString *in=convShape(c,h,w);
    NSArray *entry=@[
        [NSString stringWithFormat:@"    func main_ane<ios16>(tensor_buffer<fp32, shape=%@, strides=%@, interleave_factors=[1, 1, 1, 1]> %@) {",in,nativeStrides(c,h,w),x],
        [NSString stringWithFormat:@"            tensor<fp32, %@> %@ = tensor_buffer_to_tensor<ios17>(input = %@)[milId = uint64(0)];",in,ids[0],x],
        [NSString stringWithFormat:@"            tensor<fp16, %@> %@ = cast(dtype = string(\"fp16\"), x = %@)[milId = uint64(1), name = string(\"cast_1\")];",in,ids[1],ids[0]]];
    if (![[lines subarrayWithRange:NSMakeRange(3,3)] isEqual:entry]) return nil;
    MuyuConvPlan parsed={.inputs=c,.input={h,w},.fp32Surfaces=YES};
    NSMutableArray *data=[NSMutableArray array];
    NSData *kernel=sectionData(header,YES);
    NSUInteger pos=64, packed=0;
    unsigned records=0, last=(unsigned)ids.count-2;
    for (unsigned i=2; i<last; ++i) {
        NSString *line=lines[4+i];
        NSString *suffix=[NSString stringWithFormat:@")[milId = uint64(%u), name = string(\"%@\")];",i,ids[i]];
        if ([line containsString:@" = relu("]) {
            if (!parsed.depth || parsed.reluMask & (1u<<(parsed.depth-1)) ||
                ![line isEqual:[NSString stringWithFormat:@"            tensor<fp16, %@> %@ = relu(x = %@%@",
                                 convShape(c,h,w),ids[i],ids[i-1],suffix]]) return nil;
            parsed.reluMask |= 1u<<(parsed.depth-1);
            continue;
        }
        if (parsed.depth>=MuyuDenseLimit) return nil;
        unsigned n=dims[i][0], k=[line containsString:@", 1, 1]>(BLOBFILE("] ? 1 : 3;
        BOOL same=[line containsString:@"pad_type = string(\"same\")"];
        BOOL bias=[line containsString:@"conv(bias = "];
        if (n<8 || n>64 || n%4 || c*k*k>4096 || (!same && (h<k || w<k))) return nil;
        if (!same) { h-=k-1; w-=k-1; }
        NSString *biasArg=@"";
        NSData *vector;
        if (bias) {
            biasArg=[NSString stringWithFormat:@"bias = tensor<fp16, [%u]>(BLOBFILE(path = string(\"@model_path/weights1.bin\"), offset = uint64(%lu))), ",n,(unsigned long)pos];
            vector=nativeBlob(blob,pos,n);
            if (!vector) return nil;
            pos+=64+vector.length;
            ++records;
        } else vector=[NSMutableData dataWithLength:2*n];
        NSString *expected=[NSString stringWithFormat:@"            tensor<fp16, %@> %@ = conv(%@dilations = tensor<int32, [2]>([1, 1]), groups = int32(1), "
            @"pad = tensor<int32, [4]>([0, 0, 0, 0]), pad_type = string(\"%@\"), strides = tensor<int32, [2]>([1, 1]), "
            @"weight = tensor<fp16, [%u, %u, %u, %u]>(BLOBFILE(path = string(\"@model_path/weights1.bin\"), offset = uint64(%lu))), x = %@%@",
            convShape(n,h,w),ids[i],biasArg,same ? @"same" : @"valid",n,c,k,k,(unsigned long)pos,ids[i-1],suffix];
        if (![line isEqual:expected]) return nil;
        NSData *matrix=nativeBlob(blob,pos,n*c*k*k);
        if (!matrix) return nil;
        // The compiler uses two lanes for the 32-output 3x3 head.
        unsigned lanes=(n==32 && k==3) ? 2 : 4;
        if (!matchPackedKernel(kernel,&packed,matrix,vector,c*k*k,n,n/lanes,lanes,0) &&
            !(lanes==2 && matchPackedKernel(kernel,&packed,matrix,vector,c*k*k,n,n/4,4,0))) {
            // Older single convolutions have no alignment gaps between groups.
            if (last!=3 || bias || same || k!=3 || kernel.length!=matrix.length) return nil;
            MuyuConvPlan single={.inputs=c,.depth=1,.filters={{3,n,1,NO}}};
            if (!MuyuH17ConvData(kernel,matrix,&single)) return nil;
            packed=kernel.length;
        }
        pos+=64+matrix.length;
        ++records;
        [data addObjectsFromArray:@[matrix,vector]];
        parsed.stages[parsed.depth]=(MuyuSpatialStage){.kernel=k,.patchFlags=same && k==3 ? MUYU_PATCH_MATCH_SIZE : 0};
        parsed.filters[parsed.depth++]=(MuyuConvFilter){.kernel=k,.outputs=n,.groups=1,.bias=bias};
        c=n;
    }
    uint32_t prefix[16]={records,2};
    if (!parsed.depth || packed!=kernel.length || pos!=blob.length || memcmp(blob.bytes,prefix,64)) return nil;
    parsed.output=(MuyuAneSpatial){h,w};
    NSString *out=convShape(c,h,w), *stride=nativeStrides(c,h,w);
    NSArray *exitLines=@[
        [NSString stringWithFormat:@"            tensor<fp32, %@> %@ = cast(dtype = string(\"fp32\"), x = %@)[milId = uint64(%u), name = string(\"cast_0\")];",out,ids[last],ids[last-1],last],
        [NSString stringWithFormat:@"            tensor_buffer<fp32, shape=%@, strides=%@, interleave_factors=[1, 1, 1, 1]> %@ = "
            @"tensor_to_tensor_buffer<ios17>(input = %@, interleave_factors = tensor<uint8, [4]>([1, 1, 1, 1]), "
            @"strides = tensor<int64, [4]>(%@))[milId = uint64(%u)];",out,stride,ids[last+1],ids[last],stride,last+1],
        [NSString stringWithFormat:@"        } -> (%@);",ids[last+1]]];
    if (![[lines subarrayWithRange:NSMakeRange(4+last,3)] isEqual:exitLines]) return nil;
    MuyuAneNames symbols={};
    if (!readTypedLayout(header,parsed.inputs,c,parsed.input,parsed.output,x,ids[last],&symbols,MuyuAneFP32,YES,NO) ||
        strcmp(symbols.procedure,"main_ane") || strcmp(symbols.input,x.UTF8String) ||
        strcmp(symbols.output,[ids[last+1] stringByAppendingString:@"@output"].UTF8String)) return nil;
    *plan=parsed;
    *names=symbols;
    return data;
}

// Rank-two native buffers are one plane of contiguous sample rows.
NSArray *MuyuNativeLinearData(NSData *header, NSData *mil, NSData *blob,
                              MuyuConvPlan *plan, MuyuAneNames *names) {
    if (!plan || !names || !mil.length || mil.length>16384 || memchr(mil.bytes,0,mil.length) ||
        blob.length<64 || blob.length>8*1024*1024) return nil;
    NSString *text = [[NSString alloc] initWithData:mil encoding:NSASCIIStringEncoding];
    NSArray<NSString *> *lines = [text componentsSeparatedByString:@"\n"];
    if (lines.count<9 || lines.count>12+4*MuyuDenseLimit || ![lines[0] isEqual:@"program(1.3)"] ||
        ![lines[1] hasPrefix:@"[buildInfo = dict<"] || ![lines[1] hasSuffix:@"})]"] ||
        ![lines[2] isEqual:@"{"] || ![lines.lastObject isEqual:@"}"]) return nil;
    BOOL fp32 = [lines[3] containsString:@"tensor_buffer<fp32,"];
    if (fp32 && lines.count<11) return nil;
    NSString *type = fp32 ? @"fp32" : @"fp16";
    NSString *pattern = [NSString stringWithFormat:@"    func main_ane<ios16>\\(tensor_buffer<%@, shape=\\[([1-9][0-9]{0,2}), "
        @"([1-9][0-9]{0,3})\\], strides=\\[([1-9][0-9]{0,3}), 1\\], interleave_factors=\\[1, 1\\]> ([a-zA-Z0-9_]{1,100})\\) \\{",type];
    NSArray *entry = nativeFields(lines[3],pattern);
    if (!entry) return nil;
    unsigned rows = [entry[0] intValue], k = [entry[1] intValue];
    unsigned dtype = fp32 ? MuyuAneFP32 : MuyuAneFP16;
    if (rows>256 || k>1024 || k%16 ||
        (unsigned)[entry[2] intValue] != muyu_ane_typed_row_bytes(k,dtype)/muyu_ane_element_bytes(dtype))
        return nil;
    NSString *input = entry[3], *current = [input stringByAppendingString:@"_4D454D5F4F5054"];
    if (![lines[4] isEqual:[NSString stringWithFormat:@"            tensor<%@, [%u, %u]> %@ = "
            @"tensor_buffer_to_tensor<ios17>(input = %@)[milId = uint64(0)];",type,rows,k,current,input]]) return nil;
    MuyuConvPlan parsed = {.input={rows,k}, .inputs=k, .fp32Surfaces=fp32};
    NSMutableSet *seen = [NSMutableSet setWithObjects:input,current,nil];
    if (fp32) {
        NSString *cast = [input stringByAppendingString:@"_to_fp16"];
        if (![lines[5] isEqual:[NSString stringWithFormat:@"            tensor<fp16, [%u, %u]> %@ = "
                @"cast(dtype = string(\"fp16\"), x = %@)[milId = uint64(1), name = string(\"cast_1\")];",
                rows,k,cast,current]]) return nil;
        current=cast;
        [seen addObject:cast];
    }
    // Keep only the final value for each stage. Intermediate values
    // overwritten by a ReLU or sum cannot be read back by the executor.
    BOOL residual=NO;
    NSMutableArray *history = [NSMutableArray arrayWithObject:current];
    NSMutableArray *params = [NSMutableArray array];
    NSMutableDictionary<NSNumber *,NSNumber *> *matrices = [NSMutableDictionary dictionary];
    NSUInteger expanded = 0;
    NSMutableDictionary *biases = [NSMutableDictionary dictionary];
    NSData *kernel = sectionData(header,YES);
    NSUInteger pos=64, packed=0;
    NSString *output=nil;
    for (NSUInteger i=5+fp32; i+3+fp32<lines.count; ++i) {
        NSArray *def = nativeFields(lines[i],@"            tensor<fp16, \\[([1-9][0-9]{0,2}), ([1-9][0-9]{0,3})\\]> "
            @"([a-zA-Z0-9_]{1,120}) = (relu|linear|softmax|add|gelu)\\((.*)\\)\\[milId = uint64\\(([1-9][0-9]?)\\), "
            @"name = string\\(\"([a-zA-Z0-9_]{1,100})\"\\)\\];");
        if (!def || [def[0] intValue]!=(int)rows || [def[5] intValue]!=(int)i-4 || [seen containsObject:def[2]])
            return nil;
        NSString *name=def[2], *args=def[4];
        unsigned n=[def[1] intValue];
        if (i+4==lines.count) {
            output=def[6];
            if ([seen containsObject:output] || ![name isEqual:[output stringByAppendingString:@"_4D454D5F4F5054"]])
                return nil;
        } else if (![name isEqual:def[6]]) return nil;
        [seen addObject:name];
        if ([def[3] isEqual:@"softmax"]) {
            if (!parsed.depth || i+4+fp32!=lines.count || n!=k ||
                ![args isEqual:[@"axis = int32(-1), x = " stringByAppendingString:current]] ||
                ![current getCString:parsed.softmaxInput maxLength:sizeof(parsed.softmaxInput)
                            encoding:NSASCIIStringEncoding]) return nil;
        } else if ([def[3] isEqual:@"gelu"]) {
            if (!parsed.depth || n!=k || (parsed.reluMask & (1u<<(parsed.depth-1)))) return nil;
            MuyuSpatialStage *stage=&parsed.stages[parsed.depth-1];
            if (stage->gelu || stage->skip) return nil;
            NSDictionary *modes=@{@"EXACT":@(MUYU_GELU_EXACT), @"TANH_APPROXIMATION":@(MUYU_GELU_TANH),
                                  @"SIGMOID_APPROXIMATION":@(MUYU_GELU_SIGMOID)};
            for (NSString *mode in modes)
                if ([args isEqual:[NSString stringWithFormat:@"mode = string(\"%@\"), x = %@",mode,current]])
                    stage->gelu=[modes[mode] unsignedIntValue];
            if (!stage->gelu) return nil;
        } else if ([def[3] isEqual:@"add"]) {
            if (!parsed.depth || n!=k) return nil;
            MuyuSpatialStage *stage=&parsed.stages[parsed.depth-1];
            NSArray *edges=nativeFields(args,@"x = ([a-zA-Z0-9_]{1,120}), y = ([a-zA-Z0-9_]{1,120})");
            if (!edges || stage->skip) return nil;
            NSString *other=[edges[0] isEqual:current] ? edges[1] :
                            [edges[1] isEqual:current] ? edges[0] : nil;
            NSUInteger src=other ? [history indexOfObject:other] : NSNotFound;
            if (src>=parsed.depth || (src ? parsed.filters[src-1].outputs : parsed.inputs)!=n) return nil;
            stage->skip=(unsigned)src+1;
            residual=YES;
        } else if ([def[3] isEqual:@"relu"]) {
            if (!parsed.depth || n!=k || ![args isEqual:[@"x = " stringByAppendingString:current]]) return nil;
            MuyuSpatialStage *stage=&parsed.stages[parsed.depth-1];
            if (stage->skip) {
                if (stage->skipRelu) return nil;
                stage->skipRelu=1;
            } else {
                unsigned bit=1u<<(parsed.depth-1);
                if (stage->gelu || (parsed.reluMask & bit)) return nil;
                parsed.reluMask |= bit;
            }
        } else {
            BOOL finalProjection = i+4+fp32==lines.count ||
                (i+5+fp32==lines.count && [lines[i+1] containsString:@" = softmax("]);
            if (parsed.depth>=MuyuDenseLimit || !MuyuLinearOutputWidth(n,finalProjection)) return nil;
            NSArray *offsets = nativeFields(args,@"bias = tensor<fp16, \\[[0-9]+\\]>\\(BLOBFILE\\(path = "
                @"string\\(\"@model_path/weights1.bin\"\\), offset = uint64\\(([0-9]{1,8})\\)\\)\\), "
                @"weight = tensor<fp16, \\[[0-9]+, [0-9]+\\]>\\(BLOBFILE\\(path = "
                @"string\\(\"@model_path/weights1.bin\"\\), offset = uint64\\(([0-9]{1,8})\\)\\)\\), x = .*");
            if (!offsets) return nil;
            NSUInteger bias = [offsets[0] integerValue];
            if (bias==pos) {
                NSData *v=nativeBlob(blob,pos,n);
                if (!v) return nil;
                biases[@(pos)]=v;
                pos+=64+2*n;
                // Each following BLOBFILE header starts at a 64-byte boundary.
                NSUInteger aligned=(pos+63)&~(NSUInteger)63;
                if (aligned>blob.length) return nil;
                while (pos<aligned)
                    if (((const uint8_t *)blob.bytes)[pos++]) return nil;
            }
            NSData *vector = biases[@(bias)];
            if (vector.length != 2*n) return nil;
            NSUInteger weight = [offsets[1] integerValue];
            expanded += 2*n*k;
            if (expanded > 8*1024*1024) return nil;
            NSString *expected = [NSString stringWithFormat:@"bias = tensor<fp16, [%u]>(BLOBFILE(path = "
                @"string(\"@model_path/weights1.bin\"), offset = uint64(%lu))), weight = tensor<fp16, [%u, %u]>"
                @"(BLOBFILE(path = string(\"@model_path/weights1.bin\"), offset = uint64(%lu))), x = %@",
                n,(unsigned long)bias,n,k,(unsigned long)weight,current];
            if (![args isEqual:expected]) return nil;
            NSData *matrix = nil;
            if (weight == pos) {
                matrix = nativeBlob(blob,pos,n*k);
                if (!matrix) return nil;
                matrices[@(pos)] = @(parsed.depth);
                pos += 64+matrix.length;
            } else {
                // A prior matrix can be tied only with the same shape.
                // A graph binding cannot overlap another layer's storage.
                NSNumber *source = matrices[@(weight)];
                if (!source) return nil;
                unsigned index = source.unsignedIntValue;
                unsigned columns = index ? parsed.filters[index-1].outputs : parsed.inputs;
                if (columns != k || parsed.filters[index].outputs != n) return nil;
                matrix = [params[2*index] mutableCopy];
            }
            [params addObjectsFromArray:@[matrix,[vector mutableCopy]]];
            parsed.stages[parsed.depth].kernel=1;
            parsed.filters[parsed.depth++]=(MuyuConvFilter){.kernel=1,.outputs=n,.groups=1,.bias=YES};
        }
        history[parsed.depth]=name;
        current=name;
        k=n;
    }
    if (fp32) {
        NSArray *result=nativeFields(lines[lines.count-2],@"        \\} -> \\(([a-zA-Z0-9_]{1,100})\\);");
        if (!result || [seen containsObject:result[0]]) return nil;
        output=result[0];
        NSString *cast=[output stringByAppendingString:@"_4D454D5F4F5054"];
        if ([seen containsObject:cast] ||
            ![lines[lines.count-4] isEqual:[NSString stringWithFormat:@"            tensor<fp32, [%u, %u]> %@ = "
                @"cast(dtype = string(\"fp32\"), x = %@)[milId = uint64(%lu), name = string(\"cast_0\")];",
                rows,k,cast,current,(unsigned long)lines.count-8]]) return nil;
        current=cast;
    }
    unsigned width=parsed.inputs;
    for (unsigned i=0; i<parsed.depth; ++i) {
        unsigned n=parsed.filters[i].outputs;
        if (!matchPackedKernel(kernel,&packed,params[2*i],params[2*i+1],width,n,
                               MIN(n,16u),n==1024 ? 32 : 16,parsed.stages[i].gelu)) return nil;
        width=n;
    }
    if (parsed.softmaxInput[0]) {
        // H17g appends one 128-byte record with 33 FP16 samples of
        // 2^(i/32). Bind the entire record, including its zero padding.
        static const uint16_t table[64] = {
            0xce40,0x4c00,0,0x7c00,
            0x3c00,0x3c16,0x3c2d,0x3c45,0x3c5d,0x3c75,0x3c8e,0x3ca8,
            0x3cc2,0x3cdc,0x3cf8,0x3d14,0x3d30,0x3d4d,0x3d6b,0x3d89,
            0x3da8,0x3dc8,0x3de8,0x3e09,0x3e2b,0x3e4e,0x3e71,0x3e95,
            0x3eba,0x3ee0,0x3f06,0x3f2e,0x3f56,0x3f7f,0x3fa9,0x3fd4,
            0x4000,0,0,0,0,5,10
        };
        if (kernel.length!=packed+sizeof(table) ||
            memcmp((const uint8_t *)kernel.bytes+packed,table,sizeof(table))) return nil;
        packed+=sizeof(table);
    }
    uint32_t prefix[16] = {(uint32_t)(matrices.count+biases.count),2};
    if (!parsed.depth || !output || pos!=blob.length || packed!=kernel.length || memcmp(blob.bytes,prefix,64))
        return nil;
    unsigned stride = muyu_ane_typed_row_bytes(k,dtype)/muyu_ane_element_bytes(dtype);
    NSString *end = [NSString stringWithFormat:@"            tensor_buffer<%@, shape=[%u, %u], strides=[%u, 1], "
        @"interleave_factors=[1, 1]> %@ = tensor_to_tensor_buffer<ios17>(input = %@, "
        @"interleave_factors = tensor<uint8, [2]>([1, 1]), strides = tensor<int64, [2]>([%u, 1]))[milId = uint64(%lu)];",
        type,rows,k,stride,output,current,stride,(unsigned long)lines.count-7];
    if (![lines[lines.count-3] isEqual:end] ||
        ![lines[lines.count-2] isEqual:[NSString stringWithFormat:@"        } -> (%@);",output]]) return nil;
    parsed.output=(MuyuAneSpatial){rows,k};
    MuyuAneNames symbols={};
    if (!readTypedLayout(header,1,1,parsed.input,parsed.output,input,current,&symbols,fp32 ? MuyuAneFP32 : MuyuAneFP16,YES,residual) ||
        strcmp(symbols.input,input.UTF8String) || strcmp(symbols.procedure,"main_ane") ||
        strcmp(symbols.output,[output stringByAppendingString:@"@output"].UTF8String)) return nil;
    *names=symbols;
    *plan=parsed;
    return params;
}

static MuyuDensePair *convGraph(NSDictionary *net, NSData *header, NSData *weights,
                                MuyuAneNames *names, NSError **error) {
    MuyuConvPlan plan;
    if (!MuyuConvChain(net, &plan)) return nil;
    NSString *x = net[@"Inputs"][0], *y = net[@"Outputs"][0], *last = [net[@"Units"] lastObject];
    unsigned n = plan.filters[plan.depth-1].outputs;
    if (!MuyuReadTensorLayout(header, plan.inputs, n, plan.input, plan.output, x, last, names) ||
        strcmp(names->input, x.UTF8String) || strcmp(names->output, y.UTF8String)) return nil;
    // The layout check above validated the header. A missing or malformed
    // H17 kernel section must not fall back to legacy __TEXT constants.
    uint32_t subtype;
    memcpy(&subtype, (const uint8_t *)header.bytes + 8, sizeof(subtype));
    NSArray *data = subtype == 9 ? MuyuH17ConvData(sectionData(header, YES), weights, &plan) :
        MuyuConvData(MuyuTextConstants(header), weights, plan.inputs, plan.filters, plan.stages, plan.depth);
    if (!data) return nil;
    NSMutableArray *widths = [NSMutableArray arrayWithObject:@(plan.inputs)];
    for (unsigned i = 0; i < plan.depth; ++i) [widths addObject:@(plan.filters[i].outputs)];
    MuyuDensePair *pair = [[MuyuDensePair alloc] initWithHeight:plan.input.height width:plan.input.width
                         stages:plan.stages widths:widths reluMask:plan.reluMask error:error];
    return [pair setWeightData:data error:error] ? pair : nil;
}

// A direct MIL file compiles to a sequence of row projections. The two
// transposes move the feature dimension into channels and back.
static NSDictionary *rowTranspose(BOOL inverse) {
    NSArray *axes = @[@"Width", @"Height", @"Channel"];
    NSMutableArray *dims = [NSMutableArray array];
    for (unsigned i=0; i<3; ++i)
        [dims addObject:@{@"TransposeDestinationDimension":axes[i],
                          @"TransposeSourceDimension":axes[(i+(inverse ? 2 : 1))%3]}];
    return @{@"TransposeDimensions":dims};
}

NSArray *MuyuRowProgram(NSDictionary *net, NSData *header, NSData *weights,
                        MuyuConvPlan *plan, MuyuAneNames *names) {
    if (!plan || !names || !programLists(net,5*MuyuDenseLimit) || weights.length>8*1024*1024) return nil;
    NSString *x=net[@"Inputs"][0], *y=net[@"Outputs"][0], *current=x, *original=x;
    NSArray *units=net[@"Units"];
    NSDictionary *input=net[x];
    unsigned rows=positiveDimension(input[@"InputHeight"]), k=positiveDimension(input[@"InputWidth"]);
    if (!rows || rows>256 || !k || k>1024 || k%16) return nil;
    unsigned pitch=muyu_ane_typed_row_bytes(k,MuyuAneFP16);
    if (![input isEqual:@{@"BatchSize":@1, @"InputChannels":@1, @"InputHeight":@(rows),
          @"InputInterleave":@1, @"InputType":@"Float16", @"InputWidth":@(k),
          @"InputRowStride":@(pitch), @"InputPlaneStride":@(pitch*rows)}]) return nil;
    MuyuConvPlan parsed={.inputs=k,.input={rows,k}};
    NSData *kernel=sectionData(header,YES);
    NSMutableArray *data=[NSMutableArray array];
    NSMutableDictionary *biases=[NSMutableDictionary dictionary];
    NSUInteger packed=0, cursor=0, i=0;
    while (i<units.count) {
        if (parsed.depth>=MuyuDenseLimit || units.count-i<4) return nil;
        unsigned n=positiveDimension(net[units[i+1]][@"OutputChannels"]);
        BOOL relu=[net[units[i+3]][@"Type"] isEqual:@"Neuron"];
        BOOL finalProjection=units.count-i==(relu ? 5u : 4u);
        if (!MuyuLinearOutputWidth(n,finalProjection) || cursor+2*k*n>weights.length) return nil;
        NSData *matrix=[weights subdataWithRange:NSMakeRange(cursor,2*k*n)];
        NSDictionary *conv=@{@"KernelGroupReuse":@NO, @"KernelHeight":@1, @"KernelIndex":@1,
            @"KernelMode":@"Dense", @"KernelOffset":@(cursor), @"KernelType":@"Float16",
            @"KernelWidth":@1, @"Step":@[@1,@1], @"Type":@"Conv"};
        cursor+=matrix.length;
        NSDictionary *params=net[units[i+2]][@"Params"];
        if (![params isKindOfClass:NSDictionary.class] ||
            ![params[@"BiasScaleGroupData"] isKindOfClass:NSDictionary.class]) return nil;
        NSNumber *offset=params[@"BiasScaleGroupData"][@"BiasOffset"];
        if (![offset isKindOfClass:NSNumber.class]) return nil;
        if ([offset isEqual:@(cursor)]) {
            if (cursor+2*n>weights.length) return nil;
            biases[offset]=[weights subdataWithRange:NSMakeRange(cursor,2*n)];
            cursor+=2*n;
        }
        NSData *bias=biases[offset];
        if (bias.length!=2*n || !matchPackedKernel(kernel,&packed,matrix,bias,k,n,
                                                  MIN(n,16u),n==1024 ? 32 : 16,0)) return nil;
        NSDictionary *goc=@{@"BiasScaleGroupData":@{@"BiasOffset":offset, @"BiasIndex":@1,
                              @"BiasCount":@(n), @"BiasType":@"Float16"}};
        if (relu && units.count-i<5) return nil;
        NSArray *kinds=relu ? @[@"Transpose",@"Conv",@"GOC",@"Neuron",@"Transpose"]
                            : @[@"Transpose",@"Conv",@"GOC",@"Transpose"];
        NSArray *specs=@[rowTranspose(NO),conv,goc,@{@"Type":@"ReLU"},rowTranspose(YES)];
        for (NSUInteger j=0;j<kinds.count;++j) {
            NSString *name=units[i++];
            NSMutableDictionary *unit=[net[name] mutableCopy];
            NSString *label=unit[@"UnescapedName"];
            if (![label isKindOfClass:NSString.class] || !label.length ||
                ![unit[@"UnescapedBottom"] isEqual:original]) return nil;
            unit[@"UnescapedBottom"]=current;
            unit[@"UnescapedName"]=name;
            if (j==1) [unit removeObjectForKey:@"OutputChannels"];
            if (!programUnit(unit,name,kinds[j],current,specs[j+1==kinds.count ? 4 : j])) return nil;
            current=name;
            original=label;
        }
        if (relu) parsed.reluMask |= 1u<<parsed.depth;
        parsed.filters[parsed.depth++]=(MuyuConvFilter){.outputs=n,.kernel=1,.groups=1,.bias=YES};
        [data addObjectsFromArray:@[matrix,[bias mutableCopy]]];
        k=n;
    }
    pitch=muyu_ane_typed_row_bytes(k,MuyuAneFP16);
    if (cursor!=weights.length || packed!=kernel.length ||
        ![net[y] isEqual:@{@"Bottom":current,@"OutputInterleave":@1,@"OutputType":@"Float16",
              @"OutputRowStride":@(pitch),@"OutputPlaneStride":@(pitch*rows)}]) return nil;
    parsed.output=(MuyuAneSpatial){rows,k};
    MuyuAneNames symbols={};
    if (!readTypedLayout(header,1,1,parsed.input,parsed.output,x,current,&symbols,MuyuAneFP16,YES,NO) ||
        strcmp(symbols.input,x.UTF8String) || strcmp(symbols.output,y.UTF8String) ||
        strcmp(symbols.procedure,"net")) return nil;
    *plan=parsed;
    *names=symbols;
    return data;
}


static MuyuDensePair *programGraph(int fd, NSData *header, MuyuAneNames *names, NSError **error) {
    NSData *plist = snapshot(fd, "net.plist", 65536, NO);
    NSData *weights = snapshot(fd, "net.additional.weights", header.length>128*1024 ? 8*1024*1024 : 65536, NO);
    if (!plist || !weights) return nil;
    NSDictionary *root = [NSPropertyListSerialization propertyListWithData:plist options:0 format:NULL error:NULL];
    if (![root isKindOfClass:NSDictionary.class] || ![root[@"Networks"] isEqual:@[@"net"]] ||
        ![root[@"Version"] isEqual:@"1.0.9"]) return nil;
    NSDictionary *net = root[@"net"];
    NSMutableArray<NSNumber *> *dims = [NSMutableArray array];
    if ([net isKindOfClass:NSDictionary.class] && !net[@"Constants"]) {
        MuyuConvPlan plan;
        NSArray *params=MuyuRowProgram(net,header,weights,&plan,names);
        if (!params) return convGraph(net, header, weights, names, error);
        [dims addObject:@(plan.inputs)];
        for (unsigned i=0;i<plan.depth;++i) [dims addObject:@(plan.filters[i].outputs)];
        MuyuDensePair *rows=[[MuyuDensePair alloc] initWithRows:plan.input.height widths:dims
                                                    reluMask:plan.reluMask error:error];
        return [rows setWeightData:params error:error] ? rows : nil;
    }
    NSArray *data = MuyuLinearChain(net, MuyuTextConstants(header), weights, dims);
    if (!data) return nil;
    NSString *x = net[@"Inputs"][0], *y = net[@"Outputs"][0], *last = [net[@"Units"] lastObject];
    MuyuAneSpatial in = {1, dims.firstObject.unsignedIntValue}, out = {1, dims.lastObject.unsignedIntValue};
    if (!MuyuReadTensorLayout(header, 1, 1, in, out, x, last, names) ||
        strcmp(names->input, x.UTF8String) || strcmp(names->output, y.UTF8String)) return nil;
    unsigned mask = (1u << (dims.count - 2)) - 1;
    MuyuDensePair *pair = [[MuyuDensePair alloc] initWithWidths:dims reluMask:mask error:error];
    pair.rowVector = YES;
    return [pair setWeightData:data error:error] ? pair : nil;
}

// Two graphs can have identical names, shapes and packed weights while
// differing in a final activation. Compare the compiler's input key with
// the asset client and variant. Never open a pathname taken from the HWX.
BOOL MuyuProgramSourceKey(NSData *header, const char *client, const char *variant, char *key) {
    NSData *marker = [@"\n\t-i /Library/Caches/com.apple.aned/tmp/" dataUsingEncoding:NSUTF8StringEncoding];
    NSRange found = [header rangeOfData:marker options:0 range:NSMakeRange(0, header.length)];
    if (!found.length || !client || !variant || !key) return NO;
    NSUInteger start = NSMaxRange(found), remaining = header.length - start;
    if ([header rangeOfData:marker options:0 range:NSMakeRange(start, remaining)].length) return NO;
    const char *p = (const char *)header.bytes + start;
    size_t n = strlen(client);
    static const char suffix[] = "/net.plist\n\t-o ";
    if (!n || n >= 256 || client[0] == '.' || strchr(client, '/') ||
        strlen(variant) != MuyuAneKeyBytes || !muyu_ane_key_valid(variant) ||
        remaining < n + 2 + 2*MuyuAneKeyBytes + sizeof(suffix)-1 ||
        memcmp(p, client, n) || p[n] != '/') return NO;
    p += n + 1;
    if (!muyu_ane_key_valid(p) || p[MuyuAneKeyBytes] != '/' ||
        memcmp(p+MuyuAneKeyBytes+1, variant, MuyuAneKeyBytes) ||
        memcmp(p+2*MuyuAneKeyBytes+1, suffix, sizeof(suffix)-1)) return NO;
    memcpy(key, p, MuyuAneKeyBytes);
    return YES;
}

// The source key is exactly 64 uppercase hexadecimal bytes. On a
// case-insensitive volume also check the spelling of the opened entry.
int MuyuOpenKeyDirectory(int parent, const char *key, uid_t owner) {
    if (strlen(key) != MuyuAneKeyBytes || !muyu_ane_key_valid(key)) return -1;
    int fd = ownedDirectory(parent, key, owner);
    if (fd < 0) return -1;
    char path[PATH_MAX];
    const char *base = fcntl(fd, F_GETPATH, path) < 0 ? NULL : strrchr(path, '/');
    if (!base || strcmp(base + 1, key)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int compilerDirectory(int root, const char *client, const char *variant, NSData *header) {
    char source[MuyuAneKeyBytes + 1] = {};
    if (!MuyuProgramSourceKey(header, client, variant, source)) return -1;
    int tmp = directory(root, "tmp");
    if (tmp < 0) return -1;
    int fd = directory(tmp, client);
    close(tmp);
    if (fd < 0) return -1;
    int parent = MuyuOpenKeyDirectory(fd, source, 0);
    close(fd);
    if (parent < 0) return -1;
    int candidate = MuyuOpenKeyDirectory(parent, variant, 0);
    close(parent);
    return candidate;
}

static MuyuDensePair *nativeProgram(int root, const char *key, NSData *header, MuyuAneNames *names,
                                   MuyuCacheStage *stage, NSError **error) {
    int clones = directory(root, "clones");
    if (clones < 0) return nil;
    int parent = MuyuOpenKeyDirectory(clones, key, 0);
    close(clones);
    if (parent < 0) return nil;
    struct stat st;
    int fd = -1;
    if (!fstatat(parent, "ane_mil_model", &st, AT_SYMLINK_NOFOLLOW) && S_ISDIR(st.st_mode) &&
        (!st.st_uid || (st.st_uid >= 501 && privateCache(root))))
        fd = ownedDirectory(parent, "ane_mil_model", st.st_uid);
    close(parent);
    if (fd < 0) return nil;
    *stage = MuyuCacheFiles;
    NSData *mil = ownedSnapshot(fd, "model.mil", 16384, NO, st.st_uid);
    NSData *blob = ownedSnapshot(fd, "weights1.bin", header.length>128*1024 ? 8*1024*1024 : 65536+128, NO, st.st_uid);
    close(fd);
    if (!mil || !blob) return nil;
    *stage = MuyuCacheLayout;
    MuyuConvPlan plan;
    NSArray *data = MuyuNativeConvData(header, mil, blob, &plan, names);
    BOOL linear = !data;
    if (linear) data = MuyuNativeLinearData(header, mil, blob, &plan, names);
    if (!data) return nil;
    NSMutableArray *widths = [NSMutableArray arrayWithObject:@(plan.inputs)];
    for (unsigned i=0; i<plan.depth; ++i) [widths addObject:@(plan.filters[i].outputs)];
    MuyuDensePair *pair = linear
        ? [[MuyuDensePair alloc] initWithRows:plan.input.height widths:widths reluMask:plan.reluMask
                                      residuals:plan.stages error:error]
        : [[MuyuDensePair alloc] initWithHeight:plan.input.height width:plan.input.width
                         stages:plan.stages widths:widths
                         reluMask:plan.reluMask error:error];
    if (![pair setWeightData:data error:error]) return nil;
    pair.fp32Surfaces = plan.fp32Surfaces;
    if (linear && plan.softmaxInput[0])
        pair.softmaxInput = [NSString stringWithUTF8String:plan.softmaxInput];
    return pair;
}

static MuyuDensePair *compiledProgram(int root, const char *client, const char *variant, NSData *header,
                                     MuyuAneNames *names, MuyuCacheStage *stage, NSError **error) {
    int candidate = compilerDirectory(root, client, variant, header);
    if (candidate < 0) return nil;
    *stage = MuyuCacheProgram;
    MuyuDensePair *pair = programGraph(candidate, header, names, error);
    close(candidate);
    return pair;
}

// A rank-two Espresso graph has one plane, with feature count in
// the row width. Keep the original channel-major layout for vectors.
BOOL MuyuBindEspressoLayout(MuyuDensePair *pair, NSData *header, NSString *input, NSString *output,
                            MuyuAneLoadedInfo *reply) {
    MuyuAneSpatial in = {pair.inputHeight, pair.inputWidth}, out = {pair.outputHeight, pair.outputWidth};
    if (!pair || !reply) return NO;
    unsigned inputs = pair.inputCount, outputs = pair.outputCount;
    if (pair.rowVector) {
        in.width = inputs;
        out.width = outputs;
        inputs = outputs = 1;
    }
    if (!MuyuReadTensorLayout(header, inputs, outputs, in, out, input, output, &reply->names)) {
        // Core ML may schedule terminal Softmax separately. Only accept the
        // exact pre-Softmax tensor from this validated graph as a split point.
        if (!pair.softmaxInput || !MuyuReadTensorLayout(header, inputs, outputs,
                                                       in, out, input, pair.softmaxInput, &reply->names))
            return NO;
        pair.softmaxInput = nil;
    }
    reply->model.inputChannels = inputs;
    reply->model.outputChannels = outputs;
    return YES;
}

MuyuDensePair *MuyuLoadCachedGraph(const MuyuAneAutoJob *request, MuyuAneLoadedInfo *reply,
                                   MuyuCacheStage *stage, NSError **error) {
    *stage = MuyuCacheAsset;
    if (!muyu_ane_key_valid(request->key))
        return nil;
    int root = directory(AT_FDCWD, "/Library/Caches/com.apple.aned");
    if (root < 0)
        return nil;
    char client[256] = {}, variant[MuyuAneKeyBytes + 1] = {};
    NSData *header = metadata(root, request, client, variant, NULL);
    uid_t owner = 0;
    int fd = header ? cloneDirectory(root, request->key, client, variant, header, &owner) : -1;
    if (header && fd < 0) {
        *stage = MuyuCacheSource;
        char source[MuyuAneKeyBytes+1] = {};
        MuyuDensePair *row = MuyuNativeSourceKey(header, request->asset, source) ?
            nativeProgram(root, source, header, &reply->names, stage, error) :
            compiledProgram(root, client, variant, header, &reply->names, stage, error);
        close(root);
        if (!row) return nil;
        memcpy(reply->model.key, request->key, MuyuAneKeyBytes);
        reply->model.inputChannels = row.rowVector ? 1 : row.inputCount;
        reply->model.outputChannels = row.rowVector ? 1 : row.outputCount;
        do {
            arc4random_buf(&reply->model.program, sizeof(reply->model.program));
        } while (!reply->model.program);
        *stage = MuyuCacheLoaded;
        return row;
    }
    close(root);
    if (fd < 0)
        return nil;
    *stage = MuyuCacheFiles;
    NSData *network = ownedSnapshot(fd, "model.espresso.net", 1024 * 1024, NO, owner);
    NSData *shape = ownedSnapshot(fd, "model.espresso.shape", 1024 * 1024, NO, owner);
    NSData *weights = ownedSnapshot(fd, "model.espresso.weights", 80 * 1024 * 1024, NO, owner);
    close(fd);
    if (!network || !shape || !weights)
        return nil;
    *stage = MuyuCacheEspresso;
    NSString *input = nil, *output = nil;
    MuyuDensePair *pair = MuyuLoadEspressoData(network, shape, weights, &input, &output, error);
    if (!pair) return nil;
    *stage = MuyuCacheLayout;
    if (!MuyuBindEspressoLayout(pair,header,input,output,reply)) return nil;
    memcpy(reply->model.key, request->key, MuyuAneKeyBytes);
    do {
        arc4random_buf(&reply->model.program, sizeof(reply->model.program));
    } while (!reply->model.program);
    *stage = MuyuCacheLoaded;
    return pair;
}
