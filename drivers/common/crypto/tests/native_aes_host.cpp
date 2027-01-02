// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for drivers/common/crypto/NativeAES.cpp:
//   1. NIST SP800-38A F.2.1/F.2.2 KATs run through g_crypto_funcs->ccaes_cbc_*
//   2. Key schedule expands ONCE per multi-chunk performAES() (12 KiB -> 1 init, 3 updates)
//   3. Forward-chunk overlap rejected with kIOReturnBadArgument (both overloads)
//   4. In-place and backward overlap succeed and round-trip identically
//   5. readUniqueChipId() uses copyProperty(), null-checks getBytesNoCopy(), releases cleanly
//   6. Callback semantics: validation failure does not call cb; runtime failure calls cb once
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../NativeAES.cpp"

namespace {

// Minimal standalone FIPS-197 AES-128/192/256 CBC reference for host testing.
static const uint8_t kSbox[256] = {
  0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
  0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
  0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
  0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
  0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
  0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
  0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
  0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
  0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
  0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
  0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
  0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
  0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
  0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
  0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
  0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};
static const uint8_t kInvSbox[256] = {
  0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
  0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
  0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
  0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
  0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
  0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
  0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
  0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
  0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
  0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
  0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
  0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
  0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
  0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
  0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
  0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};
static const uint8_t kRcon[11] = {0x00,0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};

uint8_t xtime(uint8_t x) { return static_cast<uint8_t>((x << 1) ^ ((x & 0x80) ? 0x1b : 0x00)); }
uint8_t gmul(uint8_t a, uint8_t b) {
  uint8_t r = 0;
  for (int i = 0; i < 8; ++i) {
    if (b & 1) r ^= a;
    a = xtime(a);
    b >>= 1;
  }
  return r;
}

struct AesCtx {
  int nr;
  uint8_t rk[240];
};

int gInitCalls = 0;
int gUpdateCalls = 0;
int gFailUpdateAtCall = -1;

int refInit(const struct ccmode_cbc *, cccbc_ctx *raw, size_t keyLen, const void *key) {
  ++gInitCalls;
  int nk = static_cast<int>(keyLen / 4);
  if (nk != 4 && nk != 6 && nk != 8) return -1;
  auto *ctx = reinterpret_cast<AesCtx *>(raw);
  ctx->nr = nk + 6;
  std::memcpy(ctx->rk, key, keyLen);
  int total = 4 * (ctx->nr + 1);
  for (int i = nk; i < total; ++i) {
    uint8_t temp[4];
    std::memcpy(temp, ctx->rk + 4 * (i - 1), 4);
    if (i % nk == 0) {
      uint8_t t = temp[0];
      temp[0] = kSbox[temp[1]] ^ kRcon[i / nk];
      temp[1] = kSbox[temp[2]];
      temp[2] = kSbox[temp[3]];
      temp[3] = kSbox[t];
    } else if (nk > 6 && i % nk == 4) {
      for (int j = 0; j < 4; ++j) temp[j] = kSbox[temp[j]];
    }
    for (int j = 0; j < 4; ++j) ctx->rk[4 * i + j] = ctx->rk[4 * (i - nk) + j] ^ temp[j];
  }
  return 0;
}

void addRoundKey(uint8_t s[16], const uint8_t *rk) {
  for (int i = 0; i < 16; ++i) s[i] ^= rk[i];
}

void aesEncryptBlock(const AesCtx *ctx, const uint8_t in[16], uint8_t out[16]) {
  uint8_t s[16];
  std::memcpy(s, in, 16);
  addRoundKey(s, ctx->rk);
  for (int r = 1; r <= ctx->nr; ++r) {
    for (int i = 0; i < 16; ++i) s[i] = kSbox[s[i]];
    uint8_t t[16];
    for (int c = 0; c < 4; ++c) {
      t[4*c+0] = s[4*((c+0)&3)+0];
      t[4*c+1] = s[4*((c+1)&3)+1];
      t[4*c+2] = s[4*((c+2)&3)+2];
      t[4*c+3] = s[4*((c+3)&3)+3];
    }
    if (r < ctx->nr) {
      for (int c = 0; c < 4; ++c) {
        uint8_t a0 = t[4*c+0], a1 = t[4*c+1], a2 = t[4*c+2], a3 = t[4*c+3];
        s[4*c+0] = static_cast<uint8_t>(gmul(a0,2)^gmul(a1,3)^a2^a3);
        s[4*c+1] = static_cast<uint8_t>(a0^gmul(a1,2)^gmul(a2,3)^a3);
        s[4*c+2] = static_cast<uint8_t>(a0^a1^gmul(a2,2)^gmul(a3,3));
        s[4*c+3] = static_cast<uint8_t>(gmul(a0,3)^a1^a2^gmul(a3,2));
      }
    } else {
      std::memcpy(s, t, 16);
    }
    addRoundKey(s, ctx->rk + 16 * r);
  }
  std::memcpy(out, s, 16);
}

void aesDecryptBlock(const AesCtx *ctx, const uint8_t in[16], uint8_t out[16]) {
  uint8_t s[16];
  std::memcpy(s, in, 16);
  addRoundKey(s, ctx->rk + 16 * ctx->nr);
  for (int r = ctx->nr - 1; r >= 0; --r) {
    uint8_t t[16];
    for (int c = 0; c < 4; ++c) {
      t[4*c+0] = kInvSbox[s[4*((c+0)&3)+0]];
      t[4*c+1] = kInvSbox[s[4*((c+3)&3)+1]];
      t[4*c+2] = kInvSbox[s[4*((c+2)&3)+2]];
      t[4*c+3] = kInvSbox[s[4*((c+1)&3)+3]];
    }
    std::memcpy(s, t, 16);
    addRoundKey(s, ctx->rk + 16 * r);
    if (r > 0) {
      for (int c = 0; c < 4; ++c) {
        uint8_t a0 = s[4*c+0], a1 = s[4*c+1], a2 = s[4*c+2], a3 = s[4*c+3];
        t[4*c+0] = static_cast<uint8_t>(gmul(a0,14)^gmul(a1,11)^gmul(a2,13)^gmul(a3,9));
        t[4*c+1] = static_cast<uint8_t>(gmul(a0,9)^gmul(a1,14)^gmul(a2,11)^gmul(a3,13));
        t[4*c+2] = static_cast<uint8_t>(gmul(a0,13)^gmul(a1,9)^gmul(a2,14)^gmul(a3,11));
        t[4*c+3] = static_cast<uint8_t>(gmul(a0,11)^gmul(a1,13)^gmul(a2,9)^gmul(a3,14));
      }
      std::memcpy(s, t, 16);
    }
  }
  std::memcpy(out, s, 16);
}

int refCbcEncrypt(const cccbc_ctx *raw, cccbc_iv *iv, size_t nblocks, const void *in, void *out) {
  ++gUpdateCalls;
  if (gFailUpdateAtCall == gUpdateCalls) return -1;
  auto *ctx = reinterpret_cast<const AesCtx *>(raw);
  auto *ip = static_cast<const uint8_t *>(in);
  auto *op = static_cast<uint8_t *>(out);
  uint8_t chain[16];
  std::memcpy(chain, iv->b, 16);
  for (size_t b = 0; b < nblocks; ++b) {
    uint8_t blk[16];
    for (int i = 0; i < 16; ++i) blk[i] = static_cast<uint8_t>(ip[b*16+i] ^ chain[i]);
    aesEncryptBlock(ctx, blk, op + b*16);
    std::memcpy(chain, op + b*16, 16);
  }
  return 0;
}

int refCbcDecrypt(const cccbc_ctx *raw, cccbc_iv *iv, size_t nblocks, const void *in, void *out) {
  ++gUpdateCalls;
  if (gFailUpdateAtCall == gUpdateCalls) return -1;
  auto *ctx = reinterpret_cast<const AesCtx *>(raw);
  auto *ip = static_cast<const uint8_t *>(in);
  auto *op = static_cast<uint8_t *>(out);
  uint8_t chain[16];
  std::memcpy(chain, iv->b, 16);
  for (size_t b = 0; b < nblocks; ++b) {
    uint8_t ct[16], pt[16];
    std::memcpy(ct, ip + b*16, 16);
    aesDecryptBlock(ctx, ct, pt);
    for (int i = 0; i < 16; ++i) op[b*16+i] = static_cast<uint8_t>(pt[i] ^ chain[i]);
    std::memcpy(chain, ct, 16);
  }
  return 0;
}

const ccmode_cbc kEncMode = { sizeof(AesCtx), 16, refInit, refCbcEncrypt, nullptr };
const ccmode_cbc kDecMode = { sizeof(AesCtx), 16, refInit, refCbcDecrypt, nullptr };
const crypto_functions kCryptoTable = { &kEncMode, &kDecMode };

} // namespace

crypto_functions_t g_crypto_funcs = &kCryptoTable;

// Stub definitions for IOAESAccelerator base vtable (provided by IOCryptoAcceleratorFamily on XNU).
bool IOAESAccelerator::start(IOService *) { return false; }
IOWorkLoop *IOAESAccelerator::getWorkLoop() const { return nullptr; }
IOReturn IOAESAccelerator::callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
const char *IOAESAccelerator::getAlgorithmName() { return nullptr; }
IOReturn IOAESAccelerator::performAES(void *, void *, task_t, unsigned long long, IOAESIV *,
                                      IOAESOperation, IOAESKeyData *, IOAESCompletion, void *) { return kIOReturnUnsupported; }
IOReturn IOAESAccelerator::performAES(IOMemoryDescriptor *, IOMemoryDescriptor *, unsigned long long,
                                      IOAESIV *, IOAESOperation, IOAESKeyData *, unsigned long long,
                                      unsigned long long, IOAESCompletion, void *) { return kIOReturnUnsupported; }
bool IOAESAccelerator::isKeySupported(unsigned) { return false; }
unsigned IOAESAccelerator::getSupportedOptions() { return 0; }
IOReturn IOAESAccelerator::performAESQuantum(IOAESAcceleratorCommand *) { return kIOReturnUnsupported; }
void IOAESAccelerator::completeAESQuantum(IOAESAcceleratorCommand *) {}
IOReturn IOAESAccelerator::performImmediateAES(IOAESAcceleratorCommand *) { return kIOReturnUnsupported; }
void IOAESAccelerator::disableHardwareKey(unsigned) {}
void IOAESAccelerator::createSpecialKeys() {}
IOReturn IOAESAccelerator::_queueLocked(IOAESAcceleratorCommand *) { return kIOReturnUnsupported; }
void IOAESAccelerator::_startCommand() {}
void IOAESAccelerator::_completeAES(IOAESAcceleratorCommand *) {}

int main() {
  NativeAES aes;
  assert(aes.start(nullptr));
  assert(native_aes_kat_status == 1);
  assert(native_aes_interface_status == 1);
  assert(native_aes_registered == 1);
  assert(aes.getSupportedOptions() == 5U);

  IOAESKeyData key = {128, {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
                           0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c}, 0};
  IOAESKeyData key256 = {256, {
    0x60,0x3d,0xeb,0x10,0x15,0xca,0x71,0xbe,0x2b,0x73,0xae,0xf0,0x85,0x7d,0x77,0x81,
    0x1f,0x35,0x2c,0x07,0x3b,0x61,0x08,0xd7,0x2d,0x98,0x10,0xa3,0x09,0x14,0xdf,0xf4}, 0};

  // 0. NIST SP 800-38A AES-128 & AES-256 ECB (F.1.1/F.1.5) and CTR (F.5.1/F.5.5) vectors
  //    through performAES(), plus NULL IV, ECB IV preservation, and 128-bit counter wrap.
  {
    static const uint8_t pt[64] = {
      0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
      0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
      0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11,0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,
      0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10};
    static const uint8_t ecb128Ct[64] = {
      0x3a,0xd7,0x7b,0xb4,0x0d,0x7a,0x36,0x60,0xa8,0x9e,0xca,0xf3,0x24,0x66,0xef,0x97,
      0xf5,0xd3,0xd5,0x85,0x03,0xb9,0x69,0x9d,0xe7,0x85,0x89,0x5a,0x96,0xfd,0xba,0xaf,
      0x43,0xb1,0xcd,0x7f,0x59,0x8e,0xce,0x23,0x88,0x1b,0x00,0xe3,0xed,0x03,0x06,0x88,
      0x7b,0x0c,0x78,0x5e,0x27,0xe8,0xad,0x3f,0x82,0x23,0x20,0x71,0x04,0x72,0x5d,0xd4};
    static const uint8_t ecb256Ct[64] = {
      0xf3,0xee,0xd1,0xbd,0xb5,0xd2,0xa0,0x3c,0x06,0x4b,0x5a,0x7e,0x3d,0xb1,0x81,0xf8,
      0x59,0x1c,0xcb,0x10,0xd4,0x10,0xed,0x26,0xdc,0x5b,0xa7,0x4a,0x31,0x36,0x28,0x70,
      0xb6,0xed,0x21,0xb9,0x9c,0xa6,0xf4,0xf9,0xf1,0x53,0xe7,0xb1,0xbe,0xaf,0xed,0x1d,
      0x23,0x30,0x4b,0x7a,0x39,0xf9,0xf3,0xff,0x06,0x7d,0x8d,0x8f,0x9e,0x24,0xec,0xc7};
    static const uint8_t ctr128Ct[64] = {
      0x87,0x4d,0x61,0x91,0xb6,0x20,0xe3,0x26,0x1b,0xef,0x68,0x64,0x99,0x0d,0xb6,0xce,
      0x98,0x06,0xf6,0x6b,0x79,0x70,0xfd,0xff,0x86,0x17,0x18,0x7b,0xb9,0xff,0xfd,0xff,
      0x5a,0xe4,0xdf,0x3e,0xdb,0xd5,0xd3,0x5e,0x5b,0x4f,0x09,0x02,0x0d,0xb0,0x3e,0xab,
      0x1e,0x03,0x1d,0xda,0x2f,0xbe,0x03,0xd1,0x79,0x21,0x70,0xa0,0xf3,0x00,0x9c,0xee};
    static const uint8_t ctr256Ct[64] = {
      0x60,0x1e,0xc3,0x13,0x77,0x57,0x89,0xa5,0xb7,0xa7,0xf5,0x04,0xbb,0xf3,0xd2,0x28,
      0xf4,0x43,0xe3,0xca,0x4d,0x62,0xb5,0x9a,0xca,0x84,0xe9,0x90,0xca,0xca,0xf5,0xc5,
      0x2b,0x09,0x30,0xda,0xa2,0x3d,0xe9,0x4c,0xe8,0x70,0x17,0xba,0x2d,0x84,0x98,0x8d,
      0xdf,0xc9,0xc5,0x8d,0xb6,0x7a,0xad,0xa6,0x13,0xc2,0xdd,0x08,0x45,0x79,0x41,0xa6};
    static const uint8_t ctrInit[16] = {
      0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff};
    static const uint8_t ctrAfter4[16] = {
      0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xff,0x03};

    uint8_t out[64]{};
    // AES-128 ECB with sentinel IV (must stay unchanged) and with NULL IV.
    IOAESIV sentinelIv{};
    std::memset(sentinelIv.bytes, 0x5a, 16);
    assert(aes.performAES(const_cast<uint8_t *>(pt), out, kernel_task, 64, &sentinelIv,
                          IOAESECBEncrypt, &key, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(out, ecb128Ct, 64) == 0);
    for (uint8_t b : sentinelIv.bytes) assert(b == 0x5a);
    assert(aes.performAES(out, out, kernel_task, 64, nullptr,
                          IOAESECBDecrypt, &key, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(out, pt, 64) == 0);

    // AES-256 ECB encrypt & decrypt with NULL IV.
    assert(aes.performAES(const_cast<uint8_t *>(pt), out, kernel_task, 64, nullptr,
                          IOAESECBEncrypt, &key256, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(out, ecb256Ct, 64) == 0);
    assert(aes.performAES(out, out, kernel_task, 64, nullptr,
                          IOAESECBDecrypt, &key256, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(out, pt, 64) == 0);

    // AES-128 CTR encrypt & split-chunk decrypt with counter advance verification.
    IOAESIV ctrIv{};
    std::memcpy(ctrIv.bytes, ctrInit, 16);
    assert(aes.performAES(const_cast<uint8_t *>(pt), out, kernel_task, 64, &ctrIv,
                          IOAESCTREncrypt, &key, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(out, ctr128Ct, 64) == 0);
    assert(std::memcmp(ctrIv.bytes, ctrAfter4, 16) == 0);
    std::memcpy(ctrIv.bytes, ctrInit, 16);
    assert(aes.performAES(out, out, kernel_task, 16, &ctrIv,
                          IOAESCTRDecrypt, &key, nullptr, nullptr) == kIOReturnSuccess);
    assert(aes.performAES(out + 16, out + 16, kernel_task, 48, &ctrIv,
                          IOAESCTRDecrypt, &key, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(out, pt, 64) == 0);
    assert(std::memcmp(ctrIv.bytes, ctrAfter4, 16) == 0);

    // AES-256 CTR encrypt & decrypt.
    std::memcpy(ctrIv.bytes, ctrInit, 16);
    assert(aes.performAES(const_cast<uint8_t *>(pt), out, kernel_task, 64, &ctrIv,
                          IOAESCTREncrypt, &key256, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(out, ctr256Ct, 64) == 0);
    assert(std::memcmp(ctrIv.bytes, ctrAfter4, 16) == 0);
    std::memcpy(ctrIv.bytes, ctrInit, 16);
    assert(aes.performAES(out, out, kernel_task, 64, &ctrIv,
                          IOAESCTRDecrypt, &key256, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(out, pt, 64) == 0);

    // CTR 128-bit counter full wrap: all-0xFF -> all-0x00 after 1 block, 0x00..01 after 2 blocks.
    IOAESIV wrapIv{};
    std::memset(wrapIv.bytes, 0xff, 16);
    uint8_t wrapOut[32]{};
    assert(aes.performAES(const_cast<uint8_t *>(pt), wrapOut, kernel_task, 32, &wrapIv,
                          IOAESCTREncrypt, &key, nullptr, nullptr) == kIOReturnSuccess);
    uint8_t expectedWrapped[16]{};
    expectedWrapped[15] = 0x01;
    assert(std::memcmp(wrapIv.bytes, expectedWrapped, 16) == 0);
    std::memset(wrapIv.bytes, 0xff, 16);
    assert(aes.performAES(wrapOut, wrapOut, kernel_task, 32, &wrapIv,
                          IOAESCTRDecrypt, &key, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(wrapOut, pt, 32) == 0);

    // NULL IV MUST be rejected with kIOReturnBadArgument for CBC and CTR even when selector == 0
    // (only ECB may omit IV; never silently substitute an all-zero IV).
    uint8_t nullIvOut[32]{};
    IOAESIV zeroIv{};
    assert(aes.performAES(const_cast<uint8_t *>(pt), nullIvOut, kernel_task, 32, nullptr,
                          IOAESEncrypt, &key, nullptr, nullptr) == kIOReturnBadArgument);
    assert(aes.performAES(const_cast<uint8_t *>(pt), nullIvOut, kernel_task, 32, nullptr,
                          IOAESDecrypt, &key, nullptr, nullptr) == kIOReturnBadArgument);
    assert(aes.performAES(const_cast<uint8_t *>(pt), nullIvOut, kernel_task, 32, nullptr,
                          IOAESCTREncrypt, &key, nullptr, nullptr) == kIOReturnBadArgument);
    assert(aes.performAES(const_cast<uint8_t *>(pt), nullIvOut, kernel_task, 32, nullptr,
                          IOAESCTRDecrypt, &key, nullptr, nullptr) == kIOReturnBadArgument);
    // Descriptor overload also rejects NULL IV for CBC & CTR without invoking callback, while ECB succeeds.
    {
      auto *dSrc = IOBufferMemoryDescriptor::withCapacity(32, kIODirectionInOut);
      auto *dDst = IOBufferMemoryDescriptor::withCapacity(32, kIODirectionInOut);
      std::memcpy(dSrc->ptr, pt, 32);
      int cbCalls = 0;
      auto neverCalled = [](void *arg, int) { ++(*static_cast<int *>(arg)); };
      assert(aes.performAES(dSrc, dDst, 32, nullptr, IOAESEncrypt, &key, 0, 0, neverCalled, &cbCalls) == kIOReturnBadArgument);
      assert(aes.performAES(dSrc, dDst, 32, nullptr, IOAESDecrypt, &key, 0, 0, neverCalled, &cbCalls) == kIOReturnBadArgument);
      assert(aes.performAES(dSrc, dDst, 32, nullptr, IOAESCTREncrypt, &key, 0, 0, neverCalled, &cbCalls) == kIOReturnBadArgument);
      assert(aes.performAES(dSrc, dDst, 32, nullptr, IOAESCTRDecrypt, &key, 0, 0, neverCalled, &cbCalls) == kIOReturnBadArgument);
      assert(cbCalls == 0);
      assert(aes.performAES(dSrc, dDst, 32, nullptr, IOAESECBEncrypt, &key, 0, 0, nullptr, nullptr) == kIOReturnSuccess);
      assert(std::memcmp(dDst->ptr, ecb128Ct, 32) == 0);
      assert(aes.performAES(dDst, dDst, 32, nullptr, IOAESECBDecrypt, &key, 0, 0, nullptr, nullptr) == kIOReturnSuccess);
      assert(std::memcmp(dDst->ptr, pt, 32) == 0);
      dSrc->release();
      dDst->release();
    }

    // Invalid operation code (> 5) rejected with kIOReturnUnsupported.
    assert(aes.performAES(const_cast<uint8_t *>(pt), out, kernel_task, 16, &zeroIv,
                          static_cast<IOAESOperation>(6U), &key, nullptr, nullptr) == kIOReturnUnsupported);
  }

  // 1. Multi-chunk 12 KiB request expands key schedule ONCE (1 init, 3 updates).
  const size_t kSize = 12 * 1024;
  auto *src = IOBufferMemoryDescriptor::withCapacity(kSize + 256, kIODirectionInOut);
  auto *dst = IOBufferMemoryDescriptor::withCapacity(kSize + 256, kIODirectionInOut);
  for (size_t i = 0; i < kSize; ++i) src->ptr[i] = static_cast<unsigned char>(i * 31u + 7u);
  IOAESIV iv{};
  for (unsigned i = 0; i < 16; ++i) iv.bytes[i] = static_cast<unsigned char>(i);
  gInitCalls = 0;
  gUpdateCalls = 0;
  assert(aes.performAES(src, dst, kSize, &iv, IOAESEncrypt, &key, 0, 0, nullptr, nullptr) == kIOReturnSuccess);
  assert(gInitCalls == 1);
  assert(gUpdateCalls == 3);

  // Decrypt back and confirm exact match with single key expansion.
  IOAESIV decIv{};
  for (unsigned i = 0; i < 16; ++i) decIv.bytes[i] = static_cast<unsigned char>(i);
  auto *roundTrip = IOBufferMemoryDescriptor::withCapacity(kSize, kIODirectionInOut);
  gInitCalls = 0;
  gUpdateCalls = 0;
  assert(aes.performAES(dst, roundTrip, kSize, &decIv, IOAESDecrypt, &key, 0, 0, nullptr, nullptr) == kIOReturnSuccess);
  assert(gInitCalls == 1);
  assert(gUpdateCalls == 3);
  assert(std::memcmp(roundTrip->ptr, src->ptr, kSize) == 0);
  assert(std::memcmp(decIv.bytes, iv.bytes, 16) == 0);

  // 2. Forward-chunk overlap rejected with kIOReturnBadArgument (descriptor & raw pointer overloads).
  struct CbState { int calls = 0; int status = 0; } cb{};
  auto onDone = [](void *arg, int st) {
    auto *s = static_cast<CbState *>(arg);
    ++s->calls;
    s->status = st;
  };
  assert(aes.performAES(src, src, kSize, &iv, IOAESEncrypt, &key, 0, 64, onDone, &cb) == kIOReturnBadArgument);
  assert(cb.calls == 0);
  assert(aes.performAES(src->ptr, src->ptr + 64, kernel_task, kSize, &iv, IOAESEncrypt, &key, onDone, &cb) == kIOReturnBadArgument);
  assert(cb.calls == 0);

  // 3. In-place and backward overlap succeed cleanly.
  auto *alias = IOBufferMemoryDescriptor::withCapacity(kSize + 128, kIODirectionInOut);
  std::memcpy(alias->ptr + 64, src->ptr, kSize);
  IOAESIV backIv{};
  for (unsigned i = 0; i < 16; ++i) backIv.bytes[i] = static_cast<unsigned char>(i);
  assert(aes.performAES(alias, alias, kSize, &backIv, IOAESEncrypt, &key, 64, 0, nullptr, nullptr) == kIOReturnSuccess);
  assert(std::memcmp(alias->ptr, dst->ptr, kSize) == 0);

  // 4. Runtime failure in corecrypto update invokes callback once with kIOReturnIOError.
  gUpdateCalls = 0;
  gFailUpdateAtCall = 2;
  cb = {};
  assert(aes.performAES(src, dst, kSize, &iv, IOAESEncrypt, &key, 0, 0, onDone, &cb) == kIOReturnSuccess);
  assert(cb.calls == 1 && cb.status == kIOReturnIOError);
  gFailUpdateAtCall = -1;

  // 5. readUniqueChipId() uses copyProperty(), null-checks getBytesNoCopy(), and releases properly.
  const uint64_t chip = 0x0102030405060708ULL;
  OSData *nullData = OSData::withBytes(&chip, sizeof(chip));
  nullData->forceNullBytes = true;
  gNextChipIdProp = nullData;
  gChosenCopyCalls = 0;
  assert(!readUniqueChipId(nullptr));
  assert(gChosenCopyCalls == 1 && nullData->refs == 1);
  nullData->release();

  OSData *validData = OSData::withBytes(&chip, sizeof(chip));
  gNextChipIdProp = validData;
  uint64_t outChip = 0;
  assert(readUniqueChipId(&outChip) && outChip == chip && validData->refs == 1);
  assert(aes.isKeySupported(0x8a4));
  assert(aes.isKeySupported(0x899));
  assert(aes.isKeySupported(0x89c));
  assert(aes.isKeySupported(0x89d));

  // 6. UID1 derived selectors preserve CBC + non-NULL IV ABI and reject ECB/CTR & NULL IV.
  {
    IOAESKeyData fpKey = {128, {}, 0x899};
    IOAESKeyData nonceKey = {128, {}, 0x8a4};
    uint8_t pt16[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    uint8_t ct16[16]{}, rt16[16]{};
    IOAESIV fpIv{};
    const uint32_t fpBefore = native_aes_fairplay_key_uses;
    const uint32_t nonceBefore = native_aes_nonce_key_uses;
    assert(aes.performAES(pt16, ct16, kernel_task, 16, &fpIv, IOAESEncrypt, &fpKey, nullptr, nullptr) == kIOReturnSuccess);
    std::memset(fpIv.bytes, 0, 16);
    assert(aes.performAES(ct16, rt16, kernel_task, 16, &fpIv, IOAESDecrypt, &fpKey, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(rt16, pt16, 16) == 0);
    assert(native_aes_fairplay_key_uses == fpBefore + 2);

    std::memset(fpIv.bytes, 0, 16);
    assert(aes.performAES(pt16, ct16, kernel_task, 16, &fpIv, IOAESEncrypt, &nonceKey, nullptr, nullptr) == kIOReturnSuccess);
    assert(native_aes_nonce_key_uses == nonceBefore + 1);

    // NULL IV and ECB/CTR must stay rejected for device selectors.
    assert(aes.performAES(pt16, ct16, kernel_task, 16, nullptr, IOAESEncrypt, &fpKey, nullptr, nullptr) == kIOReturnBadArgument);
    assert(aes.performAES(pt16, ct16, kernel_task, 16, &fpIv, IOAESECBEncrypt, &fpKey, nullptr, nullptr) == kIOReturnUnsupported);
    assert(native_aes_last_unsupported_selector == 0x899);
    assert(aes.performAES(pt16, ct16, kernel_task, 16, &fpIv, IOAESCTREncrypt, &nonceKey, nullptr, nullptr) == kIOReturnUnsupported);
    assert(native_aes_last_unsupported_selector == 0x8a4);
  }

  // 7. Multi-chunk 12 KiB ECB and CTR expand key schedule ONCE (gInitCalls == 1) and round-trip.
  {
    gInitCalls = 0;
    assert(aes.performAES(src, dst, kSize, nullptr, IOAESECBEncrypt, &key256, 0, 0, nullptr, nullptr) == kIOReturnSuccess);
    assert(gInitCalls == 1);
    gInitCalls = 0;
    assert(aes.performAES(dst, roundTrip, kSize, nullptr, IOAESECBDecrypt, &key256, 0, 0, nullptr, nullptr) == kIOReturnSuccess);
    assert(gInitCalls == 1);
    assert(std::memcmp(roundTrip->ptr, src->ptr, kSize) == 0);

    IOAESIV ctrIv1{}, ctrIv2{};
    for (unsigned i = 0; i < 16; ++i) ctrIv1.bytes[i] = static_cast<unsigned char>(0xe0 + i);
    ctrIv2 = ctrIv1;
    gInitCalls = 0;
    assert(aes.performAES(src, dst, kSize, &ctrIv1, IOAESCTREncrypt, &key256, 0, 0, nullptr, nullptr) == kIOReturnSuccess);
    assert(gInitCalls == 1);
    gInitCalls = 0;
    assert(aes.performAES(dst, roundTrip, kSize, &ctrIv2, IOAESCTRDecrypt, &key256, 0, 0, nullptr, nullptr) == kIOReturnSuccess);
    assert(gInitCalls == 1);
    assert(std::memcmp(roundTrip->ptr, src->ptr, kSize) == 0);
    assert(std::memcmp(ctrIv1.bytes, ctrIv2.bytes, 16) == 0);
  }

  validData->release();
  gNextChipIdProp = nullptr;

  alias->release();
  roundTrip->release();
  dst->release();
  src->release();
  std::printf("native-aes: all tests passed\n");
  return 0;
}
