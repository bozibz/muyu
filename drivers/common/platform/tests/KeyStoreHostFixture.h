// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <openssl/evp.h>
#include <set>
#include <string>
#include <thread>
#include <vector>

using UInt32 = uint32_t;
using IOByteCount = size_t;
using IOReturn = int32_t;
using uid_t = uint32_t;
using wait_interrupt_t = int;

constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnError = static_cast<IOReturn>(0xe00002bc);
constexpr IOReturn kIOReturnNoMemory = static_cast<IOReturn>(0xe00002bd);
constexpr IOReturn kIOReturnVMError = static_cast<IOReturn>(0xe00002c0);
constexpr IOReturn kIOReturnNotPrivileged = static_cast<IOReturn>(0xe00002c1);
constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2);
constexpr IOReturn kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7);
constexpr IOReturn kIOReturnNotReadable = static_cast<IOReturn>(0xe00002ce);
constexpr IOReturn kIOReturnNoSpace = static_cast<IOReturn>(0xe00002d6);
constexpr IOReturn kIOReturnNotReady = static_cast<IOReturn>(0xe00002d8);
constexpr IOReturn kIOReturnNotPermitted = static_cast<IOReturn>(0xe00002e2);
constexpr IOReturn kIOReturnUnsupportedMode = static_cast<IOReturn>(0xe00002e6);
constexpr IOReturn kIOReturnNotFound = static_cast<IOReturn>(0xe00002f0);
constexpr const char *kIOClientPrivilegeAdministrator = "root";
constexpr uint32_t kIODirectionOut = 2;
constexpr wait_interrupt_t THREAD_UNINT = 0;

struct MockTask {
    bool admin = false;
    std::set<std::string> entitlements;
};
using task_t = MockTask *;

inline uid_t gCurrentUid = 0;
inline uid_t kauth_getuid() { return gCurrentUid; }

struct IOLock {
    std::mutex mu;
    std::condition_variable cv;
};
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { l->mu.lock(); }
inline void IOLockUnlock(IOLock *l) { l->mu.unlock(); }
inline int IOLockSleep(IOLock *l, void *, wait_interrupt_t)
{
    std::unique_lock<std::mutex> ul(l->mu, std::adopt_lock);
    l->cv.wait(ul);
    ul.release();
    return 0;
}
inline void IOLockWakeup(IOLock *l, void *, bool oneThread)
{
    if (oneThread)
        l->cv.notify_one();
    else
        l->cv.notify_all();
}

using thread_call_param_t = void *;
using thread_call_func_t = void (*)(thread_call_param_t, thread_call_param_t);
struct MockThreadCall {
    thread_call_func_t func = nullptr;
    thread_call_param_t param0 = nullptr;
    std::mutex mu;
    std::vector<std::thread> workers;
};
using thread_call_t = MockThreadCall *;
inline thread_call_t thread_call_allocate(thread_call_func_t func, thread_call_param_t param0)
{
    auto *tc = new MockThreadCall;
    tc->func = func;
    tc->param0 = param0;
    return tc;
}
inline bool thread_call_enter(thread_call_t tc)
{
    std::lock_guard<std::mutex> lg(tc->mu);
    tc->workers.emplace_back([tc]() { tc->func(tc->param0, nullptr); });
    return false;
}
inline bool thread_call_cancel_wait(thread_call_t tc)
{
    if (!tc)
        return false;
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> lg(tc->mu);
        toJoin.swap(tc->workers);
    }
    for (auto &t : toJoin) {
        if (t.joinable())
            t.join();
    }
    return !toJoin.empty();
}
inline bool thread_call_free(thread_call_t tc)
{
    if (!tc)
        return true;
    thread_call_cancel_wait(tc);
    delete tc;
    return true;
}

inline void *IOMallocZero(size_t n) { return std::calloc(1, n); }
inline void IOFree(void *p, size_t) { std::free(p); }
inline void *IOMallocData(size_t n) { return std::calloc(1, n); }
inline void IOFreeData(void *p, size_t) { std::free(p); }

class OSObject {
public:
    int refs = 1;
    virtual ~OSObject() = default;
    virtual void free() {}
    void retain() { ++refs; }
    virtual void release() { if (--refs == 0) { free(); delete this; } }
};

class OSBoolean final : public OSObject {
public:
    void release() override {}
};
inline OSBoolean gTrueBoolean;
constexpr OSObject *kOSBooleanTrue = &gTrueBoolean;

class OSData final : public OSObject {
public:
    std::vector<uint8_t> data;
    size_t getLength() const { return data.size(); }
    const void *getBytesNoCopy() const { return data.empty() ? nullptr : data.data(); }
    static OSData *withBytes(const void *bytes, unsigned int numBytes)
    {
        auto *d = new OSData;
        if (bytes && numBytes) {
            const auto *p = static_cast<const uint8_t *>(bytes);
            d->data.assign(p, p + numBytes);
        }
        return d;
    }
};

#define OSDynamicCast(type, obj) dynamic_cast<type *>(obj)

struct IORegistryPlane {};
inline const IORegistryPlane gDTPlane{};
inline const IORegistryPlane *gIODTPlane = &gDTPlane;

inline OSData gChosenChipId;
inline bool gHasChosen = true;
inline bool gHasOptions = true;
inline bool gOptionsWriteFail = false;
inline std::mutex gNvramMutex;
inline std::map<std::string, std::vector<uint8_t>> gNvramOptions;

class IORegistryEntry : public OSObject {
public:
    std::string nodePath;
    explicit IORegistryEntry(std::string p = "/chosen") : nodePath(std::move(p)) {}
    static IORegistryEntry *fromPath(const char *path, const IORegistryPlane *)
    {
        if (std::strcmp(path, "/chosen") == 0)
            return gHasChosen ? new IORegistryEntry("/chosen") : nullptr;
        if (std::strcmp(path, "/options") == 0)
            return gHasOptions ? new IORegistryEntry("/options") : nullptr;
        return nullptr;
    }
    OSObject *getProperty(const char *key)
    {
        if (nodePath == "/chosen" && std::strcmp(key, "unique-chip-id") == 0 && !gChosenChipId.data.empty())
            return &gChosenChipId;
        return nullptr;
    }
    OSObject *copyProperty(const char *key)
    {
        if (nodePath != "/options" || !key)
            return nullptr;
        std::lock_guard<std::mutex> lg(gNvramMutex);
        auto it = gNvramOptions.find(key);
        if (it == gNvramOptions.end())
            return nullptr;
        return OSData::withBytes(it->second.data(), static_cast<unsigned int>(it->second.size()));
    }
    bool setProperty(const char *key, OSObject *val)
    {
        if (nodePath != "/options" || !key || gOptionsWriteFail)
            return false;
        auto *d = OSDynamicCast(OSData, val);
        if (!d)
            return false;
        std::lock_guard<std::mutex> lg(gNvramMutex);
        gNvramOptions[key] = d->data;
        return true;
    }
};

class OSDictionary : public OSObject {
public:
    std::string matchName;
};

class OSIterator : public OSObject {
public:
    std::vector<OSObject *> items;
    size_t idx = 0;
    OSObject *getNextObject()
    {
        if (idx >= items.size())
            return nullptr;
        return items[idx++];
    }
};

class IOMemoryDescriptor : public OSObject {
public:
    uint8_t bytes[0x8000]{};
    size_t length = sizeof(bytes);
    int wireCount = 0;
    unsigned prepared = 0, completed = 0;
    IOReturn prepareResult = kIOReturnSuccess;
    size_t maxWrite = sizeof(bytes);
    size_t getLength() const { return length; }
    static IOMemoryDescriptor *withAddress(void *address, size_t withLength, uint32_t)
    {
        if (!address || withLength > sizeof(bytes))
            return nullptr;
        auto *d = new IOMemoryDescriptor;
        std::memcpy(d->bytes, address, withLength);
        d->length = withLength;
        return d;
    }
    IOReturn prepare()
    {
        if (prepareResult != kIOReturnSuccess)
            return prepareResult;
        ++wireCount;
        ++prepared;
        return kIOReturnSuccess;
    }
    IOReturn complete()
    {
        assert(wireCount > 0);
        --wireCount;
        ++completed;
        return kIOReturnSuccess;
    }
    IOByteCount readBytes(size_t offset, void *dst, size_t n) const
    {
        assert(wireCount > 0);
        assert(offset <= length && n <= length - offset && offset + n <= sizeof(bytes));
        std::memcpy(dst, bytes + offset, n);
        return n;
    }
    IOByteCount writeBytes(size_t offset, const void *src, size_t n)
    {
        assert(wireCount > 0);
        assert(offset <= length && n <= length - offset && offset + n <= sizeof(bytes));
        size_t take = n < maxWrite ? n : maxWrite;
        std::memcpy(bytes + offset, src, take);
        return take;
    }
};

struct IOExternalMethodArguments {
    const uint64_t *scalarInput = nullptr;
    uint32_t scalarInputCount = 0;
    uint64_t *scalarOutput = nullptr;
    uint32_t scalarOutputCount = 0;
    void *structureOutput = nullptr;
    uint32_t structureOutputSize = 0;
    IOMemoryDescriptor *structureOutputDescriptor = nullptr;
    uint32_t structureOutputDescriptorSize = 0;
    const void *structureInput = nullptr;
    uint32_t structureInputSize = 0;
    IOMemoryDescriptor *structureInputDescriptor = nullptr;
    uint32_t structureInputDescriptorSize = 0;
};

struct IOExternalMethodDispatch {};
class IOService;

class IOUserClient : public OSObject {
public:
    bool started = false, terminated = false;
    static IOReturn clientHasPrivilege(void *security, const char *privilege)
    {
        auto *task = static_cast<MockTask *>(security);
        if (task && task->admin && std::strcmp(privilege, kIOClientPrivilegeAdministrator) == 0)
            return kIOReturnSuccess;
        return kIOReturnNotPrivileged;
    }
    static OSObject *copyClientEntitlement(task_t task, const char *name)
    {
        if (task && task->entitlements.count(name))
            return kOSBooleanTrue;
        return nullptr;
    }
    virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
    bool attach(IOService *) { return true; }
    void detach(IOService *) {}
    virtual bool start(IOService *) { started = true; return true; }
    void terminate() { terminated = true; }
    virtual IOReturn clientClose() { return kIOReturnSuccess; }
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch * = nullptr,
                                    OSObject * = nullptr, void * = nullptr) = 0;
};

#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)

struct MockAcmCall {
    std::string functionName;
    bool waitForFunction = true;
    bool wasPrepared = false;
    std::vector<uint8_t> payload;
    int32_t callerPid = 0;
    uint64_t task = 0;
    uint8_t cmdId = 0;
};

class IOService : public OSObject {
public:
    unsigned publications = 0, stops = 0;
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) { ++stops; }
    virtual void free() {}
    void setName(const char *) {}
    bool setProperty(const char *, bool) { return true; }
    void registerService() { ++publications; }
    virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) { return kIOReturnError; }
    virtual IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) { return kIOReturnError; }
    virtual IOReturn callPlatformFunction(const char *, bool, void *, void *, void *, void *) { return kIOReturnError; }
    static OSDictionary *serviceMatching(const char *name)
    {
        auto *d = new OSDictionary;
        if (name)
            d->matchName = name;
        return d;
    }
    static OSIterator *getMatchingServices(OSDictionary *matching);
};

class MockAcmService final : public IOService {
public:
    std::vector<MockAcmCall> calls;
    IOReturn nextResult = kIOReturnSuccess;
    int failOnCallIndex = -1;
    IOReturn failResult = kIOReturnError;
    IOReturn callPlatformFunction(const char *fn, bool waitForFunction, void *p1, void *, void *, void *p4) override
    {
        const int idx = static_cast<int>(calls.size());
        MockAcmCall rec;
        rec.functionName = fn ? fn : "";
        rec.waitForFunction = waitForFunction;
        if (auto *desc = static_cast<IOMemoryDescriptor *>(p1)) {
            rec.wasPrepared = desc->wireCount > 0;
            rec.payload.assign(desc->bytes, desc->bytes + desc->length);
        }
        if (p4) {
            const auto *raw = static_cast<const uint8_t *>(p4);
            std::memcpy(&rec.callerPid, raw, 4);
            std::memcpy(&rec.task, raw + 4, 8);
            rec.cmdId = raw[12];
        }
        calls.push_back(std::move(rec));
        if (failOnCallIndex == idx)
            return failResult;
        return nextResult;
    }
};

inline MockAcmService *gMockAcmService = nullptr;

inline OSIterator *IOService::getMatchingServices(OSDictionary *matching)
{
    auto *it = new OSIterator;
    if (matching && matching->matchName == "AppleCredentialManager" && gMockAcmService)
        it->items.push_back(gMockAcmService);
    return it;
}

constexpr size_t SHA256_DIGEST_LENGTH = 32;
struct SHA256_CTX {
    EVP_MD_CTX *md = nullptr;
};
inline void SHA256_Init(SHA256_CTX *ctx)
{
    ctx->md = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx->md, EVP_sha256(), nullptr);
}
inline void SHA256_Update(SHA256_CTX *ctx, const void *data, size_t len)
{
    EVP_DigestUpdate(ctx->md, data, len);
}
inline void SHA256_Final(void *digest, SHA256_CTX *ctx)
{
    unsigned int outLen = 0;
    EVP_DigestFinal_ex(ctx->md, static_cast<unsigned char *>(digest), &outLen);
    EVP_MD_CTX_free(ctx->md);
    ctx->md = nullptr;
}

// Pure POD FIPS 180-4 SHA-512 matching XNU <libkern/crypto/sha2.h> value-copy & wipe semantics.
constexpr size_t SHA512_DIGEST_LENGTH = 64;
constexpr size_t SHA512_BLOCK_LENGTH = 128;
struct SHA512_CTX {
    uint64_t state[8];
    uint64_t totalLo;
    uint64_t totalHi;
    uint8_t buffer[128];
    size_t fill;
};

namespace host_sha512 {
inline uint64_t rotr64(uint64_t x, unsigned n) { return (x >> n) | (x << (64u - n)); }
inline uint64_t loadBe64(const uint8_t *p)
{
    return (static_cast<uint64_t>(p[0]) << 56) | (static_cast<uint64_t>(p[1]) << 48) |
           (static_cast<uint64_t>(p[2]) << 40) | (static_cast<uint64_t>(p[3]) << 32) |
           (static_cast<uint64_t>(p[4]) << 24) | (static_cast<uint64_t>(p[5]) << 16) |
           (static_cast<uint64_t>(p[6]) << 8) | static_cast<uint64_t>(p[7]);
}
inline void storeBe64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        p[i] = static_cast<uint8_t>(v >> (56 - 8 * i));
}
inline void compress(SHA512_CTX *ctx, const uint8_t block[128])
{
    static constexpr uint64_t k[80] = {
        0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
        0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
        0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
        0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
        0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
        0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
        0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
        0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
        0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
        0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
        0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
        0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
        0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
        0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
        0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
        0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
        0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
        0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
        0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
        0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
    };
    uint64_t w[80];
    for (int i = 0; i < 16; ++i)
        w[i] = loadBe64(block + i * 8);
    for (int i = 16; i < 80; ++i) {
        const uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        const uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint64_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 80; ++i) {
        const uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
        const uint64_t ch = (e & f) ^ (~e & g);
        const uint64_t temp1 = h + S1 + ch + k[i] + w[i];
        const uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
        const uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint64_t temp2 = S0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}
}  // namespace host_sha512

inline void SHA512_Init(SHA512_CTX *ctx)
{
    ctx->state[0] = 0x6a09e667f3bcc908ULL; ctx->state[1] = 0xbb67ae8584caa73bULL;
    ctx->state[2] = 0x3c6ef372fe94f82bULL; ctx->state[3] = 0xa54ff53a5f1d36f1ULL;
    ctx->state[4] = 0x510e527fade682d1ULL; ctx->state[5] = 0x9b05688c2b3e6c1fULL;
    ctx->state[6] = 0x1f83d9abfb41bd6bULL; ctx->state[7] = 0x5be0cd19137e2179ULL;
    ctx->totalLo = 0;
    ctx->totalHi = 0;
    ctx->fill = 0;
    std::memset(ctx->buffer, 0, sizeof(ctx->buffer));
}

inline void SHA512_Update(SHA512_CTX *ctx, const void *data, size_t len)
{
    if (!data || !len)
        return;
    const auto *p = static_cast<const uint8_t *>(data);
    const uint64_t prevLo = ctx->totalLo;
    ctx->totalLo += len;
    if (ctx->totalLo < prevLo)
        ++ctx->totalHi;
    while (len) {
        if (ctx->fill == 0 && len >= 128) {
            host_sha512::compress(ctx, p);
            p += 128;
            len -= 128;
            continue;
        }
        const size_t take = (128 - ctx->fill < len) ? (128 - ctx->fill) : len;
        std::memcpy(ctx->buffer + ctx->fill, p, take);
        ctx->fill += take;
        p += take;
        len -= take;
        if (ctx->fill == 128) {
            host_sha512::compress(ctx, ctx->buffer);
            ctx->fill = 0;
        }
    }
}

inline void SHA512_Final(uint8_t digest[SHA512_DIGEST_LENGTH], SHA512_CTX *ctx)
{
    const uint64_t bitsHi = (ctx->totalHi << 3) | (ctx->totalLo >> 61);
    const uint64_t bitsLo = ctx->totalLo << 3;
    const uint8_t one = 0x80u, zero = 0u;
    SHA512_Update(ctx, &one, 1);
    while (ctx->fill != 112)
        SHA512_Update(ctx, &zero, 1);
    uint8_t lenBytes[16];
    host_sha512::storeBe64(lenBytes, bitsHi);
    host_sha512::storeBe64(lenBytes + 8, bitsLo);
    SHA512_Update(ctx, lenBytes, 16);
    for (int i = 0; i < 8; ++i)
        host_sha512::storeBe64(digest + i * 8, ctx->state[i]);
}
