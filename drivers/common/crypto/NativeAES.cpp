// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "OriginalAESABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wextern-c-compat"
#include <libkern/crypto/crypto_internal.h>
#pragma clang diagnostic pop
#include <corecrypto/cc.h>
#include <corecrypto/ccmode.h>
#include <kern/task.h>
#include <libkern/crypto/sha2.h>
#include <IOKit/IODeviceTreeSupport.h>

extern "C" {
volatile uint32_t native_aes_kat_status = 0;
volatile uint32_t native_aes_registered = 0;
volatile uint32_t native_aes_interface_status = 0;
volatile uint32_t native_aes_completed = 0;
volatile uint32_t native_aes_unsupported_key = 0;
volatile uint32_t native_aes_last_unsupported_selector = 0;
volatile uint32_t native_aes_nonce_key_uses = 0;
volatile uint32_t native_aes_fairplay_key_uses = 0;
// The bytes of the completed requests and the time spent in them (mach_absolute_time ticks), for a board's log: together with
// native_aes_completed they show whether anything sends bulk data through this provider and at what rate it is served.
volatile uint64_t native_aes_bytes = 0, native_aes_ticks = 0;
}

// Per-device UID-parented selectors (0x8a4: AppleImage4 boot nonce entangling in _darwin_el2_entangle_nonce; 0x899, 0x89c, 0x89d:
// FairPlayIOKit local UID1-derived state wrapping). On Apple hardware all four descend from per-device UID1 (parent 2000), unknown
// to Apple servers; this board has no hardware UID key, so domain-separated SHA-256 keys are derived from /chosen/unique-chip-id
// (NativeAESSoftwareKeysOnly = true). Shared GID selectors (0x8a1, parent 1001), DKEY (0xbb8), wrapped-key bit 0x80000000,
// extended selectors (0xc1c/0xc1e) and non-CBC modes on device selectors stay unsupported and record native_aes_last_unsupported_selector.
struct DerivedSelector {
  uint32_t selector;
  const char *label;
  size_t labelBytes;
  volatile uint32_t *counter;
};
static const DerivedSelector kDerivedSelectors[] = {
  {0x899, "UniXNU software AES key 0x899", sizeof("UniXNU software AES key 0x899"), &native_aes_fairplay_key_uses},
  {0x89c, "UniXNU software AES key 0x89c", sizeof("UniXNU software AES key 0x89c"), &native_aes_fairplay_key_uses},
  {0x89d, "UniXNU software AES key 0x89d", sizeof("UniXNU software AES key 0x89d"), &native_aes_fairplay_key_uses},
  {0x8a4, "UniXNU software AES key 0x8a4", sizeof("UniXNU software AES key 0x8a4"), &native_aes_nonce_key_uses},
};
static const DerivedSelector *findDerivedSelector(uint32_t selector)
{
  for (const DerivedSelector &entry : kDerivedSelectors)
    if (entry.selector == selector) return &entry;
  return nullptr;
}
static bool readUniqueChipId(uint64_t *chipOut)
{
  uint64_t chip = 0;
  if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
    OSObject *prop = chosen->copyProperty("unique-chip-id");
    if (OSData *id = OSDynamicCast(OSData, prop)) {
      const void *bytes = id->getBytesNoCopy();
      if (bytes && id->getLength() >= sizeof(chip)) {
        memcpy(&chip, bytes, sizeof(chip));
      }
    }
    OSSafeReleaseNULL(prop);
    chosen->release();
  }
  if (!chip) return false;
  if (chipOut) *chipOut = chip;
  return true;
}
static bool derivedDeviceKey(const char *label, size_t labelBytes, IOAESKeyData *out)
{
  uint64_t chip = 0;
  if (!readUniqueChipId(&chip)) return false;
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256_CTX context;
  SHA256_Init(&context);
  SHA256_Update(&context, label, labelBytes);
  SHA256_Update(&context, &chip, sizeof(chip));
  SHA256_Final(digest, &context);
  memset(out, 0, sizeof(*out));
  out->bits = 128;
  memcpy(out->bytes, digest, 16);
  cc_clear(sizeof(digest), digest);
  cc_clear(sizeof(context), &context);
  cc_clear(sizeof(chip), &chip);
  return true;
}

class NativeAES : public IOAESAccelerator {
  OSDeclareDefaultStructors(NativeAES)
  bool blockModesReady_ = false;
public:
  bool start(IOService *) override;
  IOWorkLoop *getWorkLoop() const override { return IOService::getWorkLoop(); }
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d) override {
    return IOService::callPlatformFunction(name, wait, a, b, c, d);
  }
  const char *getAlgorithmName() override { return "AES-CBC"; }
  bool isKeySupported(unsigned selector) override {
    if (selector == 0) return true;
    if (findDerivedSelector(selector))
      return readUniqueChipId(nullptr);
    return false;
  }
  unsigned getSupportedOptions() override { return blockModesReady_ ? 5U : 1U; }
  IOReturn performAES(void *, void *, task_t, unsigned long long, IOAESIV *,
                     IOAESOperation, IOAESKeyData *, IOAESCompletion, void *) override;
  IOReturn performAES(IOMemoryDescriptor *, IOMemoryDescriptor *, unsigned long long,
                     IOAESIV *, IOAESOperation, IOAESKeyData *, unsigned long long,
                     unsigned long long, IOAESCompletion, void *) override;
};
OSDefineMetaClassAndStructors(NativeAES, IOAESAccelerator)

// Corecrypto AES session using g_crypto_funcs->ccaes_cbc_encrypt / ccaes_cbc_decrypt
// (ARMv8 AES-CE when provided by corecrypto.kext). Expands the key schedule once
// per request for CBC (0/1), ECB (2/3), and CTR (4/5).
class AesSession {
  const struct ccmode_cbc *mode_ = nullptr;
  alignas(16) unsigned char stackBuf_[512] = {};
  unsigned char *heapBuf_ = nullptr;
  size_t size_ = 0;
  unsigned op_ = IOAESEncrypt;
  bool ready_ = false;

public:
  AesSession() = default;
  ~AesSession() { reset(); }
  AesSession(const AesSession &) = delete;
  AesSession &operator=(const AesSession &) = delete;

  void reset() {
    if (heapBuf_) {
      cc_clear(size_, heapBuf_);
      IOFree(heapBuf_, size_);
      heapBuf_ = nullptr;
    }
    cc_clear(sizeof(stackBuf_), stackBuf_);
    mode_ = nullptr;
    size_ = 0;
    op_ = IOAESEncrypt;
    ready_ = false;
  }

  int init(const IOAESKeyData &key, unsigned mode) {
    reset();
    if (!g_crypto_funcs || mode > IOAESCTRDecrypt) return -1;
    const bool useDecrypt = (mode == IOAESDecrypt || mode == IOAESECBDecrypt);
    mode_ = useDecrypt
                ? g_crypto_funcs->ccaes_cbc_decrypt
                : g_crypto_funcs->ccaes_cbc_encrypt;
    if (!mode_ || !mode_->size || mode_->block_size != 16 || !mode_->init || !mode_->cbc) {
      mode_ = nullptr;
      return -1;
    }
    size_ = mode_->size;
    unsigned char *storage = stackBuf_;
    if (size_ > sizeof(stackBuf_)) {
      heapBuf_ = static_cast<unsigned char *>(IOMalloc(size_));
      if (!heapBuf_) {
        mode_ = nullptr;
        size_ = 0;
        return -1;
      }
      storage = heapBuf_;
    }
    cccbc_ctx *ctx = reinterpret_cast<cccbc_ctx *>(storage);
    int result = cccbc_init(mode_, ctx, key.bits / 8, key.bytes);
    if (result) {
      reset();
      return result;
    }
    op_ = mode;
    ready_ = true;
    return 0;
  }

  int update(const unsigned char *input, unsigned char *output, size_t bytes,
             unsigned char iv[16]) {
    if (!ready_ || !bytes || (bytes & 15)) return -1;
    cccbc_ctx *ctx = reinterpret_cast<cccbc_ctx *>(heapBuf_ ? heapBuf_ : stackBuf_);
    alignas(16) unsigned char ivBuf[16];
    int result = 0;

    if (op_ == IOAESEncrypt || op_ == IOAESDecrypt) {
      unsigned char nextIV[16];
      cccbc_set_iv(mode_, reinterpret_cast<cccbc_iv *>(ivBuf), iv);
      if (op_ == IOAESDecrypt) memcpy(nextIV, input + bytes - 16, 16);
      result = cccbc_update(mode_, ctx, reinterpret_cast<cccbc_iv *>(ivBuf),
                            bytes / 16, input, output);
      if (!result) {
        if (op_ == IOAESEncrypt) memcpy(nextIV, output + bytes - 16, 16);
        memcpy(iv, nextIV, 16);
      }
      cc_clear(sizeof(nextIV), nextIV);
    } else if (op_ == IOAESECBEncrypt || op_ == IOAESECBDecrypt) {
      static const unsigned char zeroIV[16] = {};
      for (size_t off = 0; !result && off < bytes; off += 16) {
        cccbc_set_iv(mode_, reinterpret_cast<cccbc_iv *>(ivBuf), zeroIV);
        result = cccbc_update(mode_, ctx, reinterpret_cast<cccbc_iv *>(ivBuf),
                              1, input + off, output + off);
      }
    } else if (op_ == IOAESCTREncrypt || op_ == IOAESCTRDecrypt) {
      static const unsigned char zeroIV[16] = {};
      unsigned char ks[16];
      for (size_t off = 0; !result && off < bytes; off += 16) {
        cccbc_set_iv(mode_, reinterpret_cast<cccbc_iv *>(ivBuf), zeroIV);
        result = cccbc_update(mode_, ctx, reinterpret_cast<cccbc_iv *>(ivBuf),
                              1, iv, ks);
        if (result) break;
        for (size_t i = 0; i < 16; ++i) {
          output[off + i] = static_cast<unsigned char>(input[off + i] ^ ks[i]);
        }
        for (int i = 15; i >= 0; --i) {
          if (++iv[i] != 0) break;
        }
      }
      cc_clear(sizeof(ks), ks);
    } else {
      result = -1;
    }

    cc_clear(sizeof(ivBuf), ivBuf);
    return result;
  }
};

// No padding, hidden device keys, or change to the registered corecrypto modes.
static int runBlockMode(const unsigned char *input, unsigned char *output, size_t bytes,
                        unsigned char iv[16], const IOAESKeyData &key, unsigned mode)
{
  AesSession session;
  int result = session.init(key, mode);
  if (!result) result = session.update(input, output, bytes, iv);
  return result;
}

// NIST SP800-38A F.2.1/F.2.2 (CBC), F.1.1/F.1.5 (ECB), F.5.1/F.5.5 (CTR).
static bool blockModesKnownAnswerTest()
{
  static const unsigned char input[64] = {
    0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
    0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
    0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11,0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,
    0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10};
  static const unsigned char expectedCbc128[64] = {
    0x76,0x49,0xab,0xac,0x81,0x19,0xb2,0x46,0xce,0xe9,0x8e,0x9b,0x12,0xe9,0x19,0x7d,
    0x50,0x86,0xcb,0x9b,0x50,0x72,0x19,0xee,0x95,0xdb,0x11,0x3a,0x91,0x76,0x78,0xb2,
    0x73,0xbe,0xd6,0xb8,0xe3,0xc1,0x74,0x3b,0x71,0x16,0xe6,0x9e,0x22,0x22,0x95,0x16,
    0x3f,0xf1,0xca,0xa1,0x68,0x1f,0xac,0x09,0x12,0x0e,0xca,0x30,0x75,0x86,0xe1,0xa7};
  static const unsigned char expectedEcb128[64] = {
    0x3a,0xd7,0x7b,0xb4,0x0d,0x7a,0x36,0x60,0xa8,0x9e,0xca,0xf3,0x24,0x66,0xef,0x97,
    0xf5,0xd3,0xd5,0x85,0x03,0xb9,0x69,0x9d,0xe7,0x85,0x89,0x5a,0x96,0xfd,0xba,0xaf,
    0x43,0xb1,0xcd,0x7f,0x59,0x8e,0xce,0x23,0x88,0x1b,0x00,0xe3,0xed,0x03,0x06,0x88,
    0x7b,0x0c,0x78,0x5e,0x27,0xe8,0xad,0x3f,0x82,0x23,0x20,0x71,0x04,0x72,0x5d,0xd4};
  static const unsigned char expectedCtr128[64] = {
    0x87,0x4d,0x61,0x91,0xb6,0x20,0xe3,0x26,0x1b,0xef,0x68,0x64,0x99,0x0d,0xb6,0xce,
    0x98,0x06,0xf6,0x6b,0x79,0x70,0xfd,0xff,0x86,0x17,0x18,0x7b,0xb9,0xff,0xfd,0xff,
    0x5a,0xe4,0xdf,0x3e,0xdb,0xd5,0xd3,0x5e,0x5b,0x4f,0x09,0x02,0x0d,0xb0,0x3e,0xab,
    0x1e,0x03,0x1d,0xda,0x2f,0xbe,0x03,0xd1,0x79,0x21,0x70,0xa0,0xf3,0x00,0x9c,0xee};
  static const unsigned char expectedEcb256[64] = {
    0xf3,0xee,0xd1,0xbd,0xb5,0xd2,0xa0,0x3c,0x06,0x4b,0x5a,0x7e,0x3d,0xb1,0x81,0xf8,
    0x59,0x1c,0xcb,0x10,0xd4,0x10,0xed,0x26,0xdc,0x5b,0xa7,0x4a,0x31,0x36,0x28,0x70,
    0xb6,0xed,0x21,0xb9,0x9c,0xa6,0xf4,0xf9,0xf1,0x53,0xe7,0xb1,0xbe,0xaf,0xed,0x1d,
    0x23,0x30,0x4b,0x7a,0x39,0xf9,0xf3,0xff,0x06,0x7d,0x8d,0x8f,0x9e,0x24,0xec,0xc7};
  static const unsigned char expectedCtr256[64] = {
    0x60,0x1e,0xc3,0x13,0x77,0x57,0x89,0xa5,0xb7,0xa7,0xf5,0x04,0xbb,0xf3,0xd2,0x28,
    0xf4,0x43,0xe3,0xca,0x4d,0x62,0xb5,0x9a,0xca,0x84,0xe9,0x90,0xca,0xca,0xf5,0xc5,
    0x2b,0x09,0x30,0xda,0xa2,0x3d,0xe9,0x4c,0xe8,0x70,0x17,0xba,0x2d,0x84,0x98,0x8d,
    0xdf,0xc9,0xc5,0x8d,0xb6,0x7a,0xad,0xa6,0x13,0xc2,0xdd,0x08,0x45,0x79,0x41,0xa6};
  static const unsigned char ctrInit[16] = {
    0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff};
  static const unsigned char ctrFinal[16] = {
    0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xff,0x03};
  static const IOAESKeyData key128 = {
    128, {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
          0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c}, 0};
  static const IOAESKeyData wideKeys[2] = {
    {192, {0x8e,0x73,0xb0,0xf7,0xda,0x0e,0x64,0x52,0xc8,0x10,0xf3,0x2b,0x80,0x90,0x79,0xe5,
           0x62,0xf8,0xea,0xd2,0x52,0x2c,0x6b,0x7b}, 0},
    {256, {0x60,0x3d,0xeb,0x10,0x15,0xca,0x71,0xbe,0x2b,0x73,0xae,0xf0,0x85,0x7d,0x77,0x81,
           0x1f,0x35,0x2c,0x07,0x3b,0x61,0x08,0xd7,0x2d,0x98,0x10,0xa3,0x09,0x14,0xdf,0xf4}, 0}};
  static const unsigned char wideCbcExpected[2][16] = {
    {0x4f,0x02,0x1d,0xb2,0x43,0xbc,0x63,0x3d,0x71,0x78,0x18,0x3a,0x9f,0xa0,0x71,0xe8},
    {0xf5,0x8c,0x4c,0x04,0xd6,0xe5,0xf1,0xba,0x77,0x9e,0xab,0xfb,0x5f,0x7b,0xfb,0xd6}};

  unsigned char iv[16], output[64];
  for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
  bool result = !runBlockMode(input, output, 64, iv, key128, IOAESEncrypt) &&
                !memcmp(output, expectedCbc128, 64) && !memcmp(iv, expectedCbc128 + 48, 16);
  for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
  result = result && !runBlockMode(output, output, 16, iv, key128, IOAESDecrypt) &&
           !runBlockMode(output + 16, output + 16, 48, iv, key128, IOAESDecrypt) &&
           !memcmp(output, input, 64) && !memcmp(iv, expectedCbc128 + 48, 16);

  // AES-128 ECB (F.1.1) and CTR (F.5.1)
  memset(iv, 0, sizeof(iv));
  result = result && !runBlockMode(input, output, 64, iv, key128, IOAESECBEncrypt) &&
           !memcmp(output, expectedEcb128, 64) &&
           !runBlockMode(output, output, 64, iv, key128, IOAESECBDecrypt) &&
           !memcmp(output, input, 64);
  memcpy(iv, ctrInit, 16);
  result = result && !runBlockMode(input, output, 64, iv, key128, IOAESCTREncrypt) &&
           !memcmp(output, expectedCtr128, 64) && !memcmp(iv, ctrFinal, 16);
  memcpy(iv, ctrInit, 16);
  result = result && !runBlockMode(output, output, 64, iv, key128, IOAESCTRDecrypt) &&
           !memcmp(output, input, 64) && !memcmp(iv, ctrFinal, 16);

  // AES-192/256 CBC + AES-256 ECB (F.1.5) and CTR (F.5.5)
  for (unsigned n = 0; n < 2; ++n) {
    for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
    result = result && !runBlockMode(input, output, 16, iv, wideKeys[n], IOAESEncrypt) &&
             !memcmp(output, wideCbcExpected[n], 16);
    for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
    result = result && !runBlockMode(output, output, 16, iv, wideKeys[n], IOAESDecrypt) &&
             !memcmp(output, input, 16);
  }
  memset(iv, 0, sizeof(iv));
  result = result && !runBlockMode(input, output, 64, iv, wideKeys[1], IOAESECBEncrypt) &&
           !memcmp(output, expectedEcb256, 64) &&
           !runBlockMode(output, output, 64, iv, wideKeys[1], IOAESECBDecrypt) &&
           !memcmp(output, input, 64);
  memcpy(iv, ctrInit, 16);
  result = result && !runBlockMode(input, output, 64, iv, wideKeys[1], IOAESCTREncrypt) &&
           !memcmp(output, expectedCtr256, 64) && !memcmp(iv, ctrFinal, 16);
  memcpy(iv, ctrInit, 16);
  result = result && !runBlockMode(output, output, 64, iv, wideKeys[1], IOAESCTRDecrypt) &&
           !memcmp(output, input, 64) && !memcmp(iv, ctrFinal, 16);

  cc_clear(sizeof(iv), iv);
  cc_clear(sizeof(output), output);
  return result;
}

static bool interfaceKnownAnswerTest(NativeAES *provider)
{
  static const unsigned char input[64] = {
    0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
    0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
    0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11,0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,
    0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10};
  static const unsigned char expected[64] = {
    0x76,0x49,0xab,0xac,0x81,0x19,0xb2,0x46,0xce,0xe9,0x8e,0x9b,0x12,0xe9,0x19,0x7d,
    0x50,0x86,0xcb,0x9b,0x50,0x72,0x19,0xee,0x95,0xdb,0x11,0x3a,0x91,0x76,0x78,0xb2,
    0x73,0xbe,0xd6,0xb8,0xe3,0xc1,0x74,0x3b,0x71,0x16,0xe6,0x9e,0x22,0x22,0x95,0x16,
    0x3f,0xf1,0xca,0xa1,0x68,0x1f,0xac,0x09,0x12,0x0e,0xca,0x30,0x75,0x86,0xe1,0xa7};
  static const unsigned char expectedEcb[16] = {
    0x3a,0xd7,0x7b,0xb4,0x0d,0x7a,0x36,0x60,0xa8,0x9e,0xca,0xf3,0x24,0x66,0xef,0x97};
  static const unsigned char expectedCtr[32] = {
    0x87,0x4d,0x61,0x91,0xb6,0x20,0xe3,0x26,0x1b,0xef,0x68,0x64,0x99,0x0d,0xb6,0xce,
    0x98,0x06,0xf6,0x6b,0x79,0x70,0xfd,0xff,0x86,0x17,0x18,0x7b,0xb9,0xff,0xfd,0xff};
  static const unsigned char ctrInit[16] = {
    0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff};
  IOAESKeyData key = {128, {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
                           0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c}, 0};
  unsigned char output[64];
  IOBufferMemoryDescriptor *source = IOBufferMemoryDescriptor::withCapacity(128, kIODirectionInOut);
  IOBufferMemoryDescriptor *destination = IOBufferMemoryDescriptor::withCapacity(128, kIODirectionInOut);
  IOAESIV publicIV;
  for (unsigned i = 0; i < 16; ++i) publicIV.bytes[i] = static_cast<unsigned char>(i);
  struct Completion { unsigned count; int status; } completion = {};
  auto callback = [](void *argument, int status) {
    Completion *state = static_cast<Completion *>(argument);
    state->count++;
    state->status = status;
  };
  bool interface = source && destination && source->writeBytes(16, input, 64) == 64 &&
    !provider->performAES(source, destination, 64, &publicIV, IOAESEncrypt, &key, 16, 32, callback, &completion) &&
    destination->readBytes(32, output, 64) == 64 && !memcmp(output, expected, 64) &&
    !memcmp(publicIV.bytes, expected + 48, 16) && completion.count == 1 && completion.status == 0;
  key.selector = 2001; // Original hardware-key selector, deliberately unsupported.
  interface = interface && provider->performAES(source, destination, 64, &publicIV,
    IOAESEncrypt, &key, 16, 32, callback, &completion) == kIOReturnUnsupported && completion.count == 1 &&
    destination->readBytes(32, output, 64) == 64 && !memcmp(output, expected, 64) &&
    !memcmp(publicIV.bytes, expected + 48, 16) && !provider->isKeySupported(key.selector);
  key.selector = 0;
  interface = interface && provider->performAES(source, destination, 64, &publicIV,
    IOAESEncrypt, &key, 16, 80, callback, &completion) == kIOReturnBadArgument && completion.count == 1;
  for (unsigned i = 0; i < 16; ++i) publicIV.bytes[i] = static_cast<unsigned char>(i);
  interface = interface && !provider->performAES(const_cast<unsigned char *>(input), output, kernel_task,
    64, &publicIV, IOAESEncrypt, &key, nullptr, nullptr) && !memcmp(output, expected, 64);
  for (unsigned i = 0; i < 16; ++i) publicIV.bytes[i] = static_cast<unsigned char>(i);
  interface = interface && !provider->performAES(output, output, kernel_task, 64, &publicIV,
    IOAESDecrypt, &key, nullptr, nullptr) && !memcmp(output, input, 64) && !memcmp(publicIV.bytes, expected + 48, 16);
  // ECB (NULL IV) and CTR interface checks via performAES.
  interface = interface && !provider->performAES(const_cast<unsigned char *>(input), output, kernel_task,
    16, nullptr, IOAESECBEncrypt, &key, nullptr, nullptr) && !memcmp(output, expectedEcb, 16) &&
    !provider->performAES(output, output, kernel_task, 16, nullptr, IOAESECBDecrypt, &key, nullptr, nullptr) &&
    !memcmp(output, input, 16);
  memcpy(publicIV.bytes, ctrInit, 16);
  interface = interface && !provider->performAES(const_cast<unsigned char *>(input), output, kernel_task,
    32, &publicIV, IOAESCTREncrypt, &key, nullptr, nullptr) && !memcmp(output, expectedCtr, 32);
  memcpy(publicIV.bytes, ctrInit, 16);
  interface = interface && !provider->performAES(output, output, kernel_task, 32, &publicIV,
    IOAESCTRDecrypt, &key, nullptr, nullptr) && !memcmp(output, input, 32);

  native_aes_interface_status = interface ? 1 : 2;
  if (source) source->release();
  if (destination) destination->release();
  cc_clear(sizeof(key), &key);
  cc_clear(sizeof(output), output);
  return interface;
}

bool NativeAES::start(IOService *provider)
{
  if (!g_crypto_funcs || !g_crypto_funcs->ccaes_cbc_encrypt || !g_crypto_funcs->ccaes_cbc_decrypt ||
      !IOService::start(provider)) return false;
  blockModesReady_ = blockModesKnownAnswerTest();
  const bool ok = blockModesReady_ && interfaceKnownAnswerTest(this);
  native_aes_kat_status = ok ? 1 : 2;
  if (native_aes_kat_status != 1) return false;
  __atomic_store_n(&native_aes_last_unsupported_selector, 0, __ATOMIC_RELAXED);
  setProperty("NativeAESBlockModes", blockModesReady_);
  setProperty("NativeAESSoftwareKeysOnly", true);
  native_aes_registered = 1;
  registerService();
  return true;
}

IOReturn NativeAES::performAES(IOMemoryDescriptor *input, IOMemoryDescriptor *output,
                              unsigned long long bytes, IOAESIV *iv, IOAESOperation operation,
                              IOAESKeyData *key, unsigned long long inputOffset,
                              unsigned long long outputOffset, IOAESCompletion callback, void *refcon)
{
  if (!input || !output || !key || !bytes || (bytes & 15) ||
      (key->bits != 128 && key->bits != 192 && key->bits != 256)) return kIOReturnBadArgument;
  const unsigned mode = static_cast<unsigned>(operation);
  if (mode > IOAESCTRDecrypt || ((!blockModesReady_ || key->selector != 0) && mode > IOAESDecrypt)) {
    if (key->selector) __atomic_store_n(&native_aes_last_unsupported_selector, key->selector, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_aes_unsupported_key, 1, __ATOMIC_RELAXED);
    return kIOReturnUnsupported;
  }
  const bool isEcb = (mode == IOAESECBEncrypt || mode == IOAESECBDecrypt);
  // Only ECB with explicit software keys (selector == 0) may omit IV;
  // CBC and CTR always require a non-NULL IV (never silently substitute an all-zero IV).
  if (!iv && (!isEcb || !blockModesReady_ || key->selector != 0)) return kIOReturnBadArgument;
  IOAESKeyData derived = {};
  struct DerivedKeyScrubber {
    IOAESKeyData *data;
    ~DerivedKeyScrubber() { cc_clear(sizeof(*data), data); }
  } derivedScrubber{&derived};
  if ((mode == IOAESEncrypt || mode == IOAESDecrypt) && key->bits == 128) {
    if (const DerivedSelector *entry = findDerivedSelector(key->selector)) {
      if (derivedDeviceKey(entry->label, entry->labelBytes, &derived)) {
        __atomic_fetch_add(entry->counter, 1, __ATOMIC_RELAXED);
        key = &derived;
      }
    }
  }
  if (key->selector) {
    __atomic_store_n(&native_aes_last_unsupported_selector, key->selector, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_aes_unsupported_key, 1, __ATOMIC_RELAXED);
    return kIOReturnUnsupported;
  }
  if (inputOffset > input->getLength() || bytes > input->getLength() - inputOffset ||
      outputOffset > output->getLength() || bytes > output->getLength() - outputOffset) return kIOReturnBadArgument;
  if (input == output && outputOffset > inputOffset && outputOffset - inputOffset < bytes) {
    return kIOReturnBadArgument;
  }
  const uint64_t entered = mach_absolute_time();
  unsigned char *buffer = static_cast<unsigned char *>(IOMalloc(4096));
  if (!buffer) return kIOReturnNoMemory;
  IOReturn result = input->prepare();
  if (result) {
    IOFree(buffer, 4096);
    return result;
  }
  result = output->prepare();
  if (result) {
    input->complete();
    IOFree(buffer, 4096);
    return result;
  }
  unsigned char chaining[16] = {};
  if (iv) memcpy(chaining, iv->bytes, 16);
  AesSession session;
  if (session.init(*key, mode)) {
    result = kIOReturnIOError;
  } else {
    for (unsigned long long done = 0; done < bytes; ) {
      size_t count = static_cast<size_t>(bytes - done > 4096 ? 4096 : bytes - done);
      if (input->readBytes(inputOffset + done, buffer, count) != count ||
          session.update(buffer, buffer, count, chaining) ||
          output->writeBytes(outputOffset + done, buffer, count) != count) {
        result = kIOReturnIOError;
        break;
      }
      done += count;
    }
  }
  if (!result) {
    if (iv && (mode < IOAESECBEncrypt || mode >= IOAESCTREncrypt)) {
      memcpy(iv->bytes, chaining, 16);
    }
    __atomic_fetch_add(&native_aes_completed, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_aes_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_aes_ticks, mach_absolute_time() - entered, __ATOMIC_RELAXED);
  }
  cc_clear(4096, buffer);
  IOFree(buffer, 4096);
  cc_clear(sizeof(chaining), chaining);
  output->complete();
  input->complete();
  if (callback) {
    callback(refcon, result);
    return kIOReturnSuccess;
  }
  return result;
}

IOReturn NativeAES::performAES(void *input, void *output, task_t task, unsigned long long bytes,
                              IOAESIV *iv, IOAESOperation operation, IOAESKeyData *key,
                              IOAESCompletion callback, void *refcon)
{
  if (!task || !input || !output || !bytes) return kIOReturnBadArgument;
  const uintptr_t inAddr = reinterpret_cast<uintptr_t>(input);
  const uintptr_t outAddr = reinterpret_cast<uintptr_t>(output);
  if (outAddr > inAddr && static_cast<unsigned long long>(outAddr - inAddr) < bytes) {
    return kIOReturnBadArgument;
  }
  IOMemoryDescriptor *source = IOMemoryDescriptor::withAddressRange(
      reinterpret_cast<mach_vm_address_t>(input), bytes, kIODirectionOut, task);
  IOMemoryDescriptor *destination = IOMemoryDescriptor::withAddressRange(
      reinterpret_cast<mach_vm_address_t>(output), bytes, kIODirectionIn, task);
  if (!source || !destination) {
    if (source) source->release();
    if (destination) destination->release();
    return kIOReturnNoMemory;
  }
  IOReturn result = performAES(source, destination, bytes, iv, operation, key, 0, 0, callback, refcon);
  source->release();
  destination->release();
  return result;
}
