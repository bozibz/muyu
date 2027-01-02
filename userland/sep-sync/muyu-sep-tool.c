/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * muyu-sep-tool.c — macOS userland CLI & OpenDirectory PBKDF2-SHA512 sync tool
 * for MinimalAppleSEPUserClient on SM8635 (muyu).
 * Adapted from TongHuaQWQ/macOS-ForUke tools/sep/uke_sep_tool.c (BSD-2-Clause-Patent).
 *
 * Commands (root required for mutators):
 *   muyu-sep-tool status [handle=3]
 *   muyu-sep-tool set-secret <handle> <passphrase> [old_passphrase]
 *   muyu-sep-tool verify <handle> <passphrase>
 *   muyu-sep-tool lock <handle>
 *   muyu-sep-tool seal <handle> <in_file> <out_file>
 *   muyu-sep-tool unseal <handle> <in_file> <out_file>
 *   muyu-sep-tool sync-od
 *   muyu-sep-tool set-pbkdf2-stdin
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <pwd.h>
#include <time.h>
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>

#include "muyu_sep_sync_core.h"

static io_connect_t open_sep(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("MinimalAppleSEP"));
    if (!svc) {
        fprintf(stderr, "ERROR: MinimalAppleSEP IOService not found\n");
        return IO_OBJECT_NULL;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: IOServiceOpen failed: 0x%x (%d)\n", kr, kr);
        return IO_OBJECT_NULL;
    }
    return conn;
}

static void zero_buf(void *p, size_t n) {
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--) *v++ = 0;
}

static int read_entire_file(const char *path, uint8_t *buf, size_t cap, size_t *outLen) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return -1;
    }
    size_t n = fread(buf, 1, cap, f);
    int extra = fgetc(f);
    fclose(f);
    if (extra != EOF) {
        fprintf(stderr, "ERROR: %s exceeds max size (%zu bytes)\n", path, cap);
        return -1;
    }
    *outLen = n;
    return 0;
}

static int write_entire_file(const char *path, const uint8_t *buf, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror(path);
        return -1;
    }
    size_t n = fwrite(buf, 1, len, f);
    fclose(f);
    if (n != len) {
        fprintf(stderr, "ERROR: short write to %s\n", path);
        return -1;
    }
    return 0;
}

static int extract_od_pbkdf2(const char *plistPath,
                             uint32_t *outUid,
                             char *outUser, size_t outUserCap,
                             MinimalSepPbkdf2VerifierReq *outReq) {
    FILE *f = fopen(plistPath, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long fsz = ftell(f);
    if (fsz <= 0 || fsz > 1024 * 1024) { fclose(f); return -1; }
    rewind(f);
    uint8_t *raw = (uint8_t *)malloc((size_t)fsz);
    if (!raw) { fclose(f); return -1; }
    size_t nread = fread(raw, 1, (size_t)fsz, f);
    fclose(f);
    if (nread != (size_t)fsz) { zero_buf(raw, (size_t)fsz); free(raw); return -1; }

    int ok = -1;
    CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, raw, (CFIndex)fsz, kCFAllocatorNull);
    CFPropertyListRef pl = data ? CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, NULL, NULL) : NULL;
    if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) {
        CFDictionaryRef dict = (CFDictionaryRef)pl;
        CFArrayRef uidArr = (CFArrayRef)CFDictionaryGetValue(dict, CFSTR("uid"));
        CFArrayRef shArr = (CFArrayRef)CFDictionaryGetValue(dict, CFSTR("ShadowHashData"));
        CFArrayRef nameArr = (CFArrayRef)CFDictionaryGetValue(dict, CFSTR("name"));
        uint32_t uid = 0;
        if (uidArr && CFGetTypeID(uidArr) == CFArrayGetTypeID() && CFArrayGetCount(uidArr) > 0) {
            CFStringRef uidStr = (CFStringRef)CFArrayGetValueAtIndex(uidArr, 0);
            if (uidStr && CFGetTypeID(uidStr) == CFStringGetTypeID()) {
                char ubuf[32];
                if (CFStringGetCString(uidStr, ubuf, sizeof(ubuf), kCFStringEncodingUTF8)) {
                    uid = (uint32_t)strtoul(ubuf, NULL, 10);
                }
            }
        }
        if (uid >= 500u && shArr && CFGetTypeID(shArr) == CFArrayGetTypeID() && CFArrayGetCount(shArr) > 0) {
            CFDataRef shData = (CFDataRef)CFArrayGetValueAtIndex(shArr, 0);
            if (shData && CFGetTypeID(shData) == CFDataGetTypeID()) {
                CFPropertyListRef shPl = CFPropertyListCreateWithData(kCFAllocatorDefault, shData, kCFPropertyListImmutable, NULL, NULL);
                if (shPl && CFGetTypeID(shPl) == CFDictionaryGetTypeID()) {
                    CFDictionaryRef pbkdf2 = (CFDictionaryRef)CFDictionaryGetValue((CFDictionaryRef)shPl, CFSTR("SALTED-SHA512-PBKDF2"));
                    if (pbkdf2 && CFGetTypeID(pbkdf2) == CFDictionaryGetTypeID()) {
                        CFNumberRef iterNum = (CFNumberRef)CFDictionaryGetValue(pbkdf2, CFSTR("iterations"));
                        CFDataRef saltData = (CFDataRef)CFDictionaryGetValue(pbkdf2, CFSTR("salt"));
                        CFDataRef entData = (CFDataRef)CFDictionaryGetValue(pbkdf2, CFSTR("entropy"));
                        int64_t iters = 0;
                        if (iterNum && CFGetTypeID(iterNum) == CFNumberGetTypeID() &&
                            CFNumberGetValue(iterNum, kCFNumberSInt64Type, &iters) && iters > 0 &&
                            saltData && CFGetTypeID(saltData) == CFDataGetTypeID() &&
                            entData && CFGetTypeID(entData) == CFDataGetTypeID()) {
                            CFIndex saltLen = CFDataGetLength(saltData);
                            CFIndex entLen = CFDataGetLength(entData);
                            if (saltLen > 0 && entLen > 0 &&
                                muyu_sep_build_pbkdf2_req(kMinimalSepKeybagSession, uid, (uint64_t)iters,
                                                          CFDataGetBytePtr(saltData), (size_t)saltLen,
                                                          CFDataGetBytePtr(entData), (size_t)entLen,
                                                          outReq) == 0) {
                                *outUid = uid;
                                outUser[0] = '\0';
                                if (nameArr && CFGetTypeID(nameArr) == CFArrayGetTypeID() && CFArrayGetCount(nameArr) > 0) {
                                    CFStringRef nStr = (CFStringRef)CFArrayGetValueAtIndex(nameArr, 0);
                                    if (nStr && CFGetTypeID(nStr) == CFStringGetTypeID()) {
                                        CFStringGetCString(nStr, outUser, (CFIndex)outUserCap, kCFStringEncodingUTF8);
                                    }
                                }
                                if (outUser[0] == '\0') snprintf(outUser, outUserCap, "uid%u", uid);
                                ok = 0;
                            }
                        }
                    }
                }
                if (shPl) CFRelease(shPl);
            }
        }
    }
    if (pl) CFRelease(pl);
    if (data) CFRelease(data);
    zero_buf(raw, (size_t)fsz);
    free(raw);
    return ok;
}

static int sync_from_opendirectory(io_connect_t conn) {
    static const char *kUsersDir = "/var/db/dslocal/nodes/Default/users";
    MinimalSepPbkdf2VerifierReq bestReq;
    uint32_t bestUid = 0xffffffffu;
    char bestUser[64];
    int found = 0;
    memset(&bestReq, 0, sizeof(bestReq));
    bestUser[0] = '\0';

    struct stat st;
    if (stat("/dev/console", &st) == 0 && st.st_uid >= 500u) {
        struct passwd *pw = getpwuid(st.st_uid);
        if (pw && pw->pw_name && pw->pw_name[0] != '_') {
            char path[256];
            snprintf(path, sizeof(path), "%s/%s.plist", kUsersDir, pw->pw_name);
            if (extract_od_pbkdf2(path, &bestUid, bestUser, sizeof(bestUser), &bestReq) == 0) {
                found = 1;
            }
        }
    }

    if (!found) {
        DIR *dir = opendir(kUsersDir);
        if (dir) {
            struct dirent *de;
            while ((de = readdir(dir)) != NULL) {
                if (!muyu_sep_is_local_user_plist_name(de->d_name)) continue;
                char path[512];
                snprintf(path, sizeof(path), "%s/%s", kUsersDir, de->d_name);
                MinimalSepPbkdf2VerifierReq candReq;
                uint32_t candUid = 0;
                char candUser[64];
                if (extract_od_pbkdf2(path, &candUid, candUser, sizeof(candUser), &candReq) == 0) {
                    if (!found || candUid < bestUid) {
                        bestReq = candReq;
                        bestUid = candUid;
                        snprintf(bestUser, sizeof(bestUser), "%s", candUser);
                        found = 1;
                    }
                    zero_buf(&candReq, sizeof(candReq));
                }
            }
            closedir(dir);
        }
    }

    time_t now = time(NULL);
    struct tm tmNow;
    char ts[32];
    localtime_r(&now, &tmNow);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmNow);

    if (!found) {
        printf("[%s] muyu-sep-sync: no user (>=500) with SALTED-SHA512-PBKDF2 found yet\n", ts);
        return 0;
    }

    size_t outSz = 0;
    kern_return_t kr = IOConnectCallStructMethod(conn, kMinimalSepSelSetPbkdf2Verifier,
                                                 &bestReq, sizeof(bestReq), NULL, &outSz);
    uint32_t iters = bestReq.iterations;
    zero_buf(&bestReq, sizeof(bestReq));
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "[%s] muyu-sep-sync: FAILED user=%s uid=%u iter=%u kr=0x%x (%d)\n",
                ts, bestUser, bestUid, iters, kr, kr);
        return 1;
    }
    printf("[%s] muyu-sep-sync: OK user=%s uid=%u iter=%u -> keybag %d\n",
           ts, bestUser, bestUid, iters, kMinimalSepKeybagSession);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "Usage:\n"
                "  %s status [handle=3]\n"
                "  %s set-secret <handle> <passphrase> [old_passphrase]\n"
                "  %s verify <handle> <passphrase>\n"
                "  %s lock <handle>\n"
                "  %s seal <handle> <in_file> <out_file>\n"
                "  %s unseal <handle> <in_file> <out_file>\n"
                "  %s sync-od\n"
                "  %s set-pbkdf2-stdin\n",
                argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0]);
        return 2;
    }

    io_connect_t conn = open_sep();
    if (!conn) return 1;

    int rc = 0;
    if (strcmp(argv[1], "status") == 0) {
        MinimalSepCapabilities caps;
        size_t outSz = sizeof(caps);
        memset(&caps, 0, sizeof(caps));
        kern_return_t kr = IOConnectCallStructMethod(conn, kMinimalSepSelGetCapabilities,
                                                     NULL, 0, &caps, &outSz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "GetCapabilities failed: 0x%x (%d)\n", kr, kr);
            rc = 1;
        } else {
            printf("MinimalAppleSEP: abi=%u mode=%u backend=%u caps=0x%x\n",
                   caps.abiVersion, caps.mode, caps.backendKind, caps.capabilities);
        }
        int32_t handle = (argc >= 3) ? (int32_t)strtol(argv[2], NULL, 0) : kMinimalSepKeybagSession;
        MinimalSepKeybagState st;
        outSz = sizeof(st);
        memset(&st, 0, sizeof(st));
        kr = IOConnectCallStructMethod(conn, kMinimalSepSelGetKeybagState,
                                       &handle, sizeof(handle), &st, &outSz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "GetKeybagState(%d) failed: 0x%x (%d)\n", handle, kr, kr);
            rc = 1;
        } else {
            printf("Keybag %d: configured=%u unlocked=%u failedCount=%u backoffSec=%u\n",
                   st.handle, st.configured, st.unlocked, st.failedCount, st.backoffSec);
        }
    } else if (strcmp(argv[1], "set-secret") == 0) {
        if (argc < 4) {
            rc = 2;
        } else {
            MinimalSepSecretReq req;
            memset(&req, 0, sizeof(req));
            req.handle = (int32_t)strtol(argv[2], NULL, 0);
            const char *pw = argv[3];
            size_t pwLen = strlen(pw);
            if (pwLen == 0 || pwLen > MINIMAL_SEP_MAX_SECRET_LEN) {
                rc = 2;
            } else {
                if (argc >= 5) {
                    size_t oldLen = strlen(argv[4]);
                    if (oldLen == 0 || oldLen > MINIMAL_SEP_MAX_SECRET_LEN) {
                        rc = 2;
                    } else {
                        req.secretLen = (uint32_t)oldLen;
                        memcpy(req.secret, argv[4], oldLen);
                        req.newSecretLen = (uint32_t)pwLen;
                        memcpy(req.newSecret, pw, pwLen);
                    }
                } else {
                    req.secretLen = (uint32_t)pwLen;
                    memcpy(req.secret, pw, pwLen);
                }
                if (rc == 0) {
                    size_t outSz = 0;
                    kern_return_t kr = IOConnectCallStructMethod(conn, kMinimalSepSelSetSecret,
                                                                 &req, sizeof(req), NULL, &outSz);
                    zero_buf(&req, sizeof(req));
                    rc = (kr == KERN_SUCCESS) ? 0 : 1;
                }
            }
        }
    } else if (strcmp(argv[1], "verify") == 0) {
        if (argc < 4) {
            rc = 2;
        } else {
            MinimalSepSecretReq req;
            MinimalSepVerifyResp resp;
            memset(&req, 0, sizeof(req));
            memset(&resp, 0, sizeof(resp));
            req.handle = (int32_t)strtol(argv[2], NULL, 0);
            size_t pwLen = strlen(argv[3]);
            if (pwLen == 0 || pwLen > MINIMAL_SEP_MAX_SECRET_LEN) {
                rc = 2;
            } else {
                req.secretLen = (uint32_t)pwLen;
                memcpy(req.secret, argv[3], pwLen);
                size_t outSz = sizeof(resp);
                kern_return_t kr = IOConnectCallStructMethod(conn, kMinimalSepSelVerifySecret,
                                                             &req, sizeof(req), &resp, &outSz);
                zero_buf(&req, sizeof(req));
                printf("VerifySecret(handle=%d): kr=0x%x (%d) verified=%u failedCount=%u backoffSec=%u\n",
                       (int32_t)strtol(argv[2], NULL, 0), kr, kr,
                       resp.verified, resp.failedCount, resp.backoffSec);
                rc = (kr == KERN_SUCCESS && resp.verified) ? 0 : 1;
            }
        }
    } else if (strcmp(argv[1], "lock") == 0) {
        if (argc < 3) {
            rc = 2;
        } else {
            int32_t handle = (int32_t)strtol(argv[2], NULL, 0);
            size_t outSz = 0;
            kern_return_t kr = IOConnectCallStructMethod(conn, kMinimalSepSelLockKeybag,
                                                         &handle, sizeof(handle), NULL, &outSz);
            rc = (kr == KERN_SUCCESS) ? 0 : 1;
        }
    } else if (strcmp(argv[1], "seal") == 0 || strcmp(argv[1], "unseal") == 0) {
        if (argc < 5) {
            rc = 2;
        } else {
            int isSeal = (strcmp(argv[1], "seal") == 0);
            MinimalSepBlobReq req;
            uint8_t outBuf[MINIMAL_SEP_MAX_BLOB_LEN + MINIMAL_SEP_BLOB_HDR_V2_SIZE];
            memset(&req, 0, sizeof(req));
            memset(outBuf, 0, sizeof(outBuf));
            req.handle = (int32_t)strtol(argv[2], NULL, 0);
            size_t inLen = 0;
            size_t maxIn = isSeal ? MINIMAL_SEP_MAX_BLOB_LEN : sizeof(req.data);
            if (read_entire_file(argv[3], req.data, maxIn, &inLen) != 0) {
                rc = 1;
            } else {
                req.dataLen = (uint32_t)inLen;
                size_t outSz = sizeof(outBuf);
                uint32_t sel = isSeal ? kMinimalSepSelSealBlob : kMinimalSepSelUnsealBlob;
                kern_return_t kr = IOConnectCallStructMethod(conn, sel,
                                                             &req, sizeof(req), outBuf, &outSz);
                zero_buf(&req, sizeof(req));
                if (kr != KERN_SUCCESS || write_entire_file(argv[4], outBuf, outSz) != 0) {
                    rc = 1;
                }
                zero_buf(outBuf, sizeof(outBuf));
            }
        }
    } else if (strcmp(argv[1], "sync-od") == 0) {
        rc = sync_from_opendirectory(conn);
    } else if (strcmp(argv[1], "set-pbkdf2-stdin") == 0) {
        char line[512];
        if (!fgets(line, sizeof(line), stdin)) {
            rc = 2;
        } else {
            int32_t handle = 0;
            uint32_t iters = 0;
            char saltHex[128], hashHex[256];
            if (sscanf(line, "%d %u %127s %255s", &handle, &iters, saltHex, hashHex) != 4) {
                rc = 2;
            } else {
                MinimalSepPbkdf2VerifierReq vreq;
                memset(&vreq, 0, sizeof(vreq));
                vreq.handle = handle;
                vreq.iterations = iters;
                size_t saltLen = 0, hashLen = 0;
                if (muyu_sep_parse_hex(saltHex, vreq.salt, sizeof(vreq.salt), &saltLen) != 0 ||
                    muyu_sep_parse_hex(hashHex, vreq.expectedHash, sizeof(vreq.expectedHash), &hashLen) != 0) {
                    rc = 2;
                } else {
                    vreq.saltLen = (uint32_t)saltLen;
                    vreq.hashLen = (uint32_t)hashLen;
                    size_t outSz = 0;
                    kern_return_t kr = IOConnectCallStructMethod(conn, kMinimalSepSelSetPbkdf2Verifier,
                                                                 &vreq, sizeof(vreq), NULL, &outSz);
                    zero_buf(&vreq, sizeof(vreq));
                    rc = (kr == KERN_SUCCESS) ? 0 : 1;
                }
            }
            zero_buf(saltHex, sizeof(saltHex));
            zero_buf(hashHex, sizeof(hashHex));
        }
        zero_buf(line, sizeof(line));
    } else {
        rc = 2;
    }

    IOServiceClose(conn);
    return rc;
}
