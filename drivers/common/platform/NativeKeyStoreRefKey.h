// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room AppleKeyStore selector 43 (0x2b, aks_ref_key_*) DER codec, ACL policy evaluator,
// and authenticated software ref-key engine for UniXNU.
//
// Kernel-safe freestanding C++ (no STL containers, no exceptions, bounded buffers).
// Ref-key blobs ('UXRK') and ciphertexts ('UXRC') are encrypted and authenticated via the
// caller-provided CryptoOps callbacks (backed by AppleKeyStoreState's deviceKey, Sha256,
// wrapTag, and wrapStream) so payloads are never stored in plaintext.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace unixnu::aks_refkey {

// AppleKeyStore / IOKit status codes matching libaks and securityd expectations.
constexpr int32_t kReturnSuccess = 0;
constexpr int32_t kReturnError = static_cast<int32_t>(0xe00002bc);
constexpr int32_t kReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kReturnUnsupported = static_cast<int32_t>(0xe00002c7);
constexpr int32_t kReturnNoMemory = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kReturnNoSpace = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kReturnPolicyError = static_cast<int32_t>(0xe007c008);
constexpr int32_t kReturnPolicyInvalid = static_cast<int32_t>(0xe007c009);
constexpr int32_t kReturnDecodeError = static_cast<int32_t>(0xe007c013);

// Protection class WhenPasscodeSetThisDeviceOnly (key_class_akpu): rejected when no passcode exists.
constexpr uint32_t kKeyClassAkpu = 12;

// Symmetric ref-key type (key_type_sym = 0); asymmetric/EC/attestation key types are unsupported.
constexpr int64_t kKeyTypeSym = 0;

// Software ref-key ('UXRK') and ciphertext ('UXRC') envelope layout.
constexpr uint32_t kRefKeyMagic = 0x4b525855u;     // 'UXRK'
constexpr uint32_t kRefCipherMagic = 0x43525855u;  // 'UXRC'
constexpr size_t kRefKeyIdSize = 16;
constexpr size_t kRefTagSize = 8;
constexpr size_t kRefKeyIdFieldSize = 4 + kRefKeyIdSize + kRefTagSize;      // magic + key_id + mac
constexpr size_t kCipherHeaderSize = 4 + 4 + kRefKeyIdSize + kRefTagSize;   // magic + class + key_id + tag
constexpr size_t kMaxDictEntries = 64;
constexpr size_t kMaxPlaintextSize = 2048;

constexpr uint8_t kTagBool = 0x01;
constexpr uint8_t kTagInt = 0x02;
constexpr uint8_t kTagOctet = 0x04;
constexpr uint8_t kTagUtf8 = 0x0c;
constexpr uint8_t kTagSeq = 0x30;
constexpr uint8_t kTagSet = 0x31;

struct DerView {
    const uint8_t *data = nullptr;
    size_t len = 0;
};

struct DerBuf {
    uint8_t *data = nullptr;
    size_t cap = 0;
    size_t len = 0;
    bool ok = true;

    void reset() {
        len = 0;
        ok = true;
    }
    void putByte(uint8_t b) {
        if (ok && len < cap) data[len++] = b;
        else ok = false;
    }
    void putBytes(const uint8_t *src, size_t n) {
        if (!n) return;
        if (ok && n <= cap - len) {
            memcpy(data + len, src, n);
            len += n;
        } else {
            ok = false;
        }
    }
    DerView view() const { return {data, len}; }
};

inline void wipeBytes(void *ptr, size_t n) {
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    while (n--) *p++ = 0;
}

inline uint32_t loadLe32(const uint8_t p[4]) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline void storeLe32(uint8_t p[4], uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

inline bool constantTimeEq(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

// ---- Canonical ASN.1 DER reader -------------------------------------------------------------

inline bool readTlv(DerView in, uint8_t &tag, DerView &val, size_t &elemLen) {
    if (!in.data || in.len < 2) return false;
    tag = in.data[0];
    size_t off = 2;
    size_t body = in.data[1];
    if (body & 0x80u) {
        const size_t n = body & 0x7fu;
        if (n == 0 || n > 4 || in.len < 2 + n) return false;
        if (in.data[2] == 0) return false;  // reject non-minimal long length
        body = 0;
        for (size_t i = 0; i < n; ++i) body = (body << 8) | in.data[2 + i];
        if (body < 0x80u) return false;     // must use short form
        off = 2 + n;
    }
    if (body > in.len - off) return false;
    val = {in.data + off, body};
    elemLen = off + body;
    return true;
}

inline bool readExactTlv(DerView in, uint8_t expectedTag, DerView &val) {
    uint8_t tag = 0;
    size_t elemLen = 0;
    return readTlv(in, tag, val, elemLen) && tag == expectedTag && elemLen == in.len;
}

inline bool readBool(DerView in, bool &out) {
    DerView val;
    if (!readExactTlv(in, kTagBool, val) || val.len != 1) return false;
    if (val.data[0] == 0x00) {
        out = false;
        return true;
    }
    if (val.data[0] == 0xff || val.data[0] == 0x01) {
        out = true;
        return true;
    }
    return false;
}

inline bool readInt(DerView in, int64_t &out) {
    DerView val;
    if (!readExactTlv(in, kTagInt, val) || val.len == 0 || val.len > 8) return false;
    if (val.len > 1) {
        const bool redundantZero = val.data[0] == 0x00 && (val.data[1] & 0x80u) == 0;
        const bool redundantOnes = val.data[0] == 0xff && (val.data[1] & 0x80u) != 0;
        if (redundantZero || redundantOnes) return false;
    }
    uint64_t acc = (val.data[0] & 0x80u) ? ~uint64_t{0} : 0;
    for (size_t i = 0; i < val.len; ++i) acc = (acc << 8) | val.data[i];
    out = static_cast<int64_t>(acc);
    return true;
}

inline bool strEq(DerView s, const char *lit) {
    const size_t n = strlen(lit);
    return s.len == n && (n == 0 || memcmp(s.data, lit, n) == 0);
}

inline bool viewEq(DerView a, DerView b) {
    return a.len == b.len && (a.len == 0 || memcmp(a.data, b.data, a.len) == 0);
}

template <typename Fn>
inline bool dictWalk(DerView dict, Fn &&fn) {
    DerView body;
    if (!readExactTlv(dict, kTagSet, body)) return false;
    DerView seenKeys[kMaxDictEntries];
    size_t seenCount = 0;
    size_t at = 0;
    while (at < body.len) {
        uint8_t entryTag = 0;
        DerView entryBody;
        size_t entryLen = 0;
        if (!readTlv({body.data + at, body.len - at}, entryTag, entryBody, entryLen) ||
            entryTag != kTagSeq) {
            return false;
        }
        uint8_t keyTag = 0, valTag = 0;
        DerView keyStr, valBody;
        size_t keyLen = 0, valLen = 0;
        if (!readTlv(entryBody, keyTag, keyStr, keyLen) || keyTag != kTagUtf8) return false;
        if (seenCount >= kMaxDictEntries) return false;
        for (size_t i = 0; i < seenCount; ++i) {
            if (viewEq(seenKeys[i], keyStr)) return false;
        }
        seenKeys[seenCount++] = keyStr;
        DerView valSlice{entryBody.data + keyLen, entryBody.len - keyLen};
        if (!readTlv(valSlice, valTag, valBody, valLen) || keyLen + valLen != entryBody.len) {
            return false;
        }
        if (!fn(keyStr, DerView{valSlice.data, valLen})) return false;
        at += entryLen;
    }
    return true;
}

inline bool dictValidate(DerView dict) {
    return dictWalk(dict, [](DerView, DerView) { return true; });
}

inline bool dictFind(DerView dict, const char *key, DerView &outVal) {
    bool found = false;
    outVal = {};
    const bool valid = dictWalk(dict, [&](DerView k, DerView v) {
        if (!found && strEq(k, key)) {
            found = true;
            outVal = v;
        }
        return true;
    });
    return valid && found;
}

// ---- Canonical ASN.1 DER writer (sorted SET) ------------------------------------------------

inline size_t derLengthBytes(size_t len) {
    if (len < 0x80u) return 1;
    size_t n = 0;
    for (size_t tmp = len; tmp; tmp >>= 8) ++n;
    return 1 + n;
}

inline void writeLen(DerBuf &out, size_t len) {
    if (len < 0x80u) {
        out.putByte(static_cast<uint8_t>(len));
        return;
    }
    uint8_t tmpBuf[sizeof(size_t)];
    size_t n = 0;
    for (size_t tmp = len; tmp; tmp >>= 8) tmpBuf[n++] = static_cast<uint8_t>(tmp & 0xffu);
    out.putByte(static_cast<uint8_t>(0x80u | n));
    while (n--) out.putByte(tmpBuf[n]);
}

inline void writeTlv(DerBuf &out, uint8_t tag, const uint8_t *data, size_t len) {
    out.putByte(tag);
    writeLen(out, len);
    out.putBytes(data, len);
}

inline void writeInt(DerBuf &out, int64_t v) {
    uint8_t buf[8];
    uint64_t uv = static_cast<uint64_t>(v);
    for (int i = 7; i >= 0; --i) {
        buf[i] = static_cast<uint8_t>(uv & 0xffu);
        uv >>= 8;
    }
    size_t start = 0;
    while (start < 7) {
        const bool dropZero = buf[start] == 0x00 && (buf[start + 1] & 0x80u) == 0;
        const bool dropOnes = buf[start] == 0xff && (buf[start + 1] & 0x80u) != 0;
        if (!dropZero && !dropOnes) break;
        ++start;
    }
    writeTlv(out, kTagInt, buf + start, 8 - start);
}

inline void writeUtf8(DerBuf &out, const char *s) {
    writeTlv(out, kTagUtf8, reinterpret_cast<const uint8_t *>(s), strlen(s));
}

inline void writeOctet(DerBuf &out, const uint8_t *data, size_t len) {
    writeTlv(out, kTagOctet, data, len);
}

struct DictEntrySpec {
    const char *key;
    DerView valDer;
};

inline bool encodeDictEntry(DerBuf &arena, const DictEntrySpec &spec, DerView &encoded) {
    const size_t keyLen = strlen(spec.key);
    const size_t pairLen = 1 + derLengthBytes(keyLen) + keyLen + spec.valDer.len;
    const size_t start = arena.len;
    arena.putByte(kTagSeq);
    writeLen(arena, pairLen);
    writeUtf8(arena, spec.key);
    arena.putBytes(spec.valDer.data, spec.valDer.len);
    if (!arena.ok) return false;
    encoded = {arena.data + start, arena.len - start};
    return true;
}

inline int lexCompare(DerView a, DerView b) {
    const size_t minLen = a.len < b.len ? a.len : b.len;
    if (minLen) {
        int c = memcmp(a.data, b.data, minLen);
        if (c != 0) return c;
    }
    if (a.len < b.len) return -1;
    if (a.len > b.len) return 1;
    return 0;
}

// Encodes `entries` into a canonical DER SET (lexicographically sorted SEQUENCE elements).
inline bool writeSortedDict(DerBuf &out, const DictEntrySpec *entries, size_t count,
                            uint8_t *scratch, size_t scratchCap) {
    if (count > 8) return false;
    DerBuf arena{scratch, scratchCap, 0, true};
    DerView encoded[8];
    size_t bodyLen = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!encodeDictEntry(arena, entries[i], encoded[i])) return false;
        bodyLen += encoded[i].len;
    }
    // Insertion sort for canonical DER SET order.
    for (size_t i = 1; i < count; ++i) {
        DerView cur = encoded[i];
        size_t j = i;
        while (j > 0 && lexCompare(cur, encoded[j - 1]) < 0) {
            encoded[j] = encoded[j - 1];
            --j;
        }
        encoded[j] = cur;
    }
    out.putByte(kTagSet);
    writeLen(out, bodyLen);
    for (size_t i = 0; i < count; ++i) out.putBytes(encoded[i].data, encoded[i].len);
    return out.ok;
}

// ---- ACL & protection class policy ----------------------------------------------------------

inline bool isSupportedAclOp(DerView k) {
    return strEq(k, "dacl") || strEq(k, "oe") || strEq(k, "od") || strEq(k, "odel");
}

inline int32_t checkKeyClass(int64_t keyClass, int32_t rangeErr) {
    if (keyClass < 0 || keyClass > 0xffffffffll) return rangeErr;
    if ((static_cast<uint32_t>(keyClass) & 0x1fu) == kKeyClassAkpu) return kReturnNotFound;
    return kReturnSuccess;
}

inline bool findExternalData(DerView dict, DerView &outEd) {
    DerView ed{}, ad{};
    const bool hasEd = dictFind(dict, "ed", ed);
    const bool hasAd = dictFind(dict, "ad", ad);
    if (hasEd && hasAd) return false;
    outEd = hasEd ? ed : ad;
    return true;
}

inline int32_t checkAcl(DerView ed, const char *op) {
    if (!ed.data) return kReturnSuccess;
    DerView dict = ed;
    if (ed.len >= 2 && ed.data[0] == kTagOctet) {
        if (!readExactTlv(ed, kTagOctet, dict)) return kReturnPolicyInvalid;
        if (dict.len == 0) return kReturnSuccess;
    }
    if (!dictValidate(dict)) return kReturnPolicyInvalid;

    DerView acl;
    if (!dictFind(dict, "acl", acl)) return kReturnSuccess;
    if (!dictValidate(acl)) return kReturnPolicyInvalid;

    bool hasPrp = false;
    bool hasPrpTrue = false;
    bool badPrp = false;
    bool hasUnsupportedOrFalse = false;
    size_t opEntries = 0;
    DerView opConstraint{};
    DerView daclConstraint{};

    dictWalk(acl, [&](DerView k, DerView v) {
        if (strEq(k, "prp")) {
            hasPrp = true;
            bool req = false;
            if (!readBool(v, req)) badPrp = true;
            else if (req) hasPrpTrue = true;
            return true;
        }
        ++opEntries;
        if (!isSupportedAclOp(k)) {
            hasUnsupportedOrFalse = true;
            return true;
        }
        bool b = false;
        if (!readBool(v, b) || !b) hasUnsupportedOrFalse = true;
        if (op && strEq(k, op)) opConstraint = v;
        if (strEq(k, "dacl")) daclConstraint = v;
        return true;
    });

    if (badPrp) return kReturnPolicyInvalid;
    if (hasPrpTrue || hasUnsupportedOrFalse) return kReturnPolicyError;
    if (opEntries == 0) return hasPrp ? kReturnPolicyError : kReturnSuccess;
    if (!op) return kReturnSuccess;

    DerView chosen = opConstraint.data ? opConstraint : daclConstraint;
    bool allowed = false;
    if (!chosen.data || !readBool(chosen, allowed) || !allowed) return kReturnPolicyError;
    return kReturnSuccess;
}

// ---- Crypto callbacks supplied by AppleKeyStoreState ----------------------------------------

struct CryptoOps {
    // Returns 32-byte device key derived from native_aks_device_id().
    bool (*getDeviceKey)(uint8_t keyOut[32]);
    // Computes SHA-256 over up to 4 contiguous spans (nullptr/0 entries skipped).
    void (*sha256Parts)(const uint8_t *p0, size_t n0, const uint8_t *p1, size_t n1,
                        const uint8_t *p2, size_t n2, const uint8_t *p3, size_t n3,
                        uint8_t digestOut[32]);
    // AppleKeyStoreState's existing authenticated tag & keystream primitives.
    void (*wrapTag)(const uint8_t key[32], const uint8_t *plain, size_t n, uint8_t tag[kRefTagSize]);
    void (*wrapStream)(const uint8_t key[32], const uint8_t tag[kRefTagSize],
                       const uint8_t *in, uint8_t *out, size_t n);
    // Random bytes for 16-byte ref-key identifiers.
    bool (*randomBytes)(uint8_t *dst, size_t len);
    // Optional heap scratch allocator so ocwe/ocww stays under 2 KiB kernel stack frames.
    void *(*allocScratch)(size_t bytes);
    void (*freeScratch)(void *ptr, size_t bytes);
};

inline bool deriveRefKeySubkey(const CryptoOps &crypto, uint32_t keyClass,
                               const uint8_t keyId[kRefKeyIdSize], const char *label,
                               uint8_t subkeyOut[32]) {
    uint8_t devKey[32];
    if (!crypto.getDeviceKey(devKey)) return false;
    uint8_t clsLe[4];
    storeLe32(clsLe, keyClass);
    crypto.sha256Parts(devKey, sizeof devKey,
                       reinterpret_cast<const uint8_t *>(label), strlen(label),
                       clsLe, sizeof clsLe, keyId, kRefKeyIdSize, subkeyOut);
    wipeBytes(devKey, sizeof devKey);
    return true;
}

// Authenticates the ref-key metadata (magic, class, type, key_id, external_data) with deviceKey.
inline bool computeRefKeyBlobTag(const CryptoOps &crypto, int64_t keyClass, int64_t keyType,
                                 const uint8_t keyId[kRefKeyIdSize], DerView ed,
                                 uint8_t tagOut[kRefTagSize]) {
    uint8_t authKey[32];
    if (!deriveRefKeySubkey(crypto, static_cast<uint32_t>(keyClass), keyId, "UXRK-AUTH", authKey)) {
        return false;
    }
    uint8_t header[12];
    storeLe32(header + 0, kRefKeyMagic);
    storeLe32(header + 4, static_cast<uint32_t>(keyClass));
    storeLe32(header + 8, static_cast<uint32_t>(keyType));
    uint8_t edDigest[32];
    crypto.sha256Parts(ed.data, ed.len, nullptr, 0, nullptr, 0, nullptr, 0, edDigest);
    uint8_t msg[sizeof(header) + sizeof(edDigest)];
    memcpy(msg, header, sizeof header);
    memcpy(msg + sizeof header, edDigest, sizeof edDigest);
    crypto.wrapTag(authKey, msg, sizeof msg, tagOut);
    wipeBytes(authKey, sizeof authKey);
    wipeBytes(edDigest, sizeof edDigest);
    wipeBytes(msg, sizeof msg);
    return true;
}

// ---- Ref-key blob & authenticated encrypted cipher envelope ---------------------------------

struct ParsedRefKey {
    int64_t keyClass = 0;
    int64_t keyType = 0;
    uint8_t keyId[kRefKeyIdSize]{};
    DerView ed{};
};

inline int32_t parseRefKeyBlob(const CryptoOps &crypto, DerView blob, ParsedRefKey &parsed) {
    if (!dictValidate(blob)) return kReturnDecodeError;
    DerView innerRk;
    if (!dictFind(blob, "rk", innerRk) || !dictValidate(innerRk)) return kReturnDecodeError;

    DerView bcDer, ktDer, kvDer, idDer, idBytes;
    int64_t kv = 0;
    if (!dictFind(innerRk, "bc", bcDer) || !readInt(bcDer, parsed.keyClass)) return kReturnDecodeError;
    if (!dictFind(innerRk, "kt", ktDer) || !readInt(ktDer, parsed.keyType)) return kReturnDecodeError;
    if (!dictFind(innerRk, "kv", kvDer) || !readInt(kvDer, kv) || kv != 1) return kReturnDecodeError;
    if (!dictFind(innerRk, "id", idDer) || !readExactTlv(idDer, kTagOctet, idBytes) ||
        idBytes.len != kRefKeyIdFieldSize) {
        return kReturnDecodeError;
    }

    if (loadLe32(idBytes.data) != kRefKeyMagic) return kReturnDecodeError;
    memcpy(parsed.keyId, idBytes.data + 4, kRefKeyIdSize);

    DerView ed;
    if (!findExternalData(blob, ed)) return kReturnDecodeError;
    parsed.ed = ed;
    if (parsed.keyType != kKeyTypeSym) return kReturnUnsupported;
    if (int32_t r = checkKeyClass(parsed.keyClass, kReturnDecodeError)) return r;

    uint8_t expectedTag[kRefTagSize];
    if (!computeRefKeyBlobTag(crypto, parsed.keyClass, parsed.keyType, parsed.keyId, parsed.ed, expectedTag)) {
        return kReturnError;
    }
    const bool macOk = constantTimeEq(expectedTag, idBytes.data + 4 + kRefKeyIdSize, kRefTagSize);
    wipeBytes(expectedTag, sizeof expectedTag);
    return macOk ? kReturnSuccess : kReturnDecodeError;
}

inline int32_t buildRefKeyBlob(const CryptoOps &crypto, int64_t keyClass, int64_t keyType, DerView ed,
                               uint8_t keyIdOut[kRefKeyIdSize], DerBuf &blobOut) {
    if (keyType != kKeyTypeSym) return kReturnUnsupported;
    if (int32_t r = checkKeyClass(keyClass, kReturnBadArgument)) return r;
    if (int32_t r = checkAcl(ed, nullptr)) return r;
    if (!crypto.randomBytes(keyIdOut, kRefKeyIdSize)) return kReturnError;

    uint8_t idBuf[kRefKeyIdFieldSize];
    storeLe32(idBuf, kRefKeyMagic);
    memcpy(idBuf + 4, keyIdOut, kRefKeyIdSize);
    if (!computeRefKeyBlobTag(crypto, keyClass, keyType, keyIdOut, ed, idBuf + 4 + kRefKeyIdSize)) {
        return kReturnError;
    }

    uint8_t bcRaw[16], ktRaw[16], kvRaw[16], idRaw[48];
    DerBuf bcBuf{bcRaw, sizeof bcRaw}, ktBuf{ktRaw, sizeof ktRaw},
           kvBuf{kvRaw, sizeof kvRaw}, idDerBuf{idRaw, sizeof idRaw};
    writeInt(bcBuf, keyClass);
    writeInt(ktBuf, keyType);
    writeInt(kvBuf, 1);
    writeOctet(idDerBuf, idBuf, sizeof idBuf);
    if (!bcBuf.ok || !ktBuf.ok || !kvBuf.ok || !idDerBuf.ok) return kReturnError;

    uint8_t innerRaw[192], innerScratch[192];
    DerBuf innerRk{innerRaw, sizeof innerRaw};
    const DictEntrySpec innerSpecs[4] = {
        {"bc", bcBuf.view()},
        {"kt", ktBuf.view()},
        {"kv", kvBuf.view()},
        {"id", idDerBuf.view()},
    };
    if (!writeSortedDict(innerRk, innerSpecs, 4, innerScratch, sizeof innerScratch)) {
        return kReturnNoSpace;
    }

    // Outer dict contains "rk" and optional "ed".
    uint8_t outerScratch[1024];
    DictEntrySpec outerSpecs[2];
    size_t outerCount = 0;
    outerSpecs[outerCount++] = {"rk", innerRk.view()};
    if (ed.data) outerSpecs[outerCount++] = {"ed", ed};
    blobOut.reset();
    if (!writeSortedDict(blobOut, outerSpecs, outerCount, outerScratch, sizeof outerScratch)) {
        return kReturnNoSpace;
    }
    return kReturnSuccess;
}

// Seals plaintext into a DER OCTET STRING carrying:
//   ['UXRC' (4B) || le32(keyClass) (4B) || keyId (16B) || wrapTag (8B) || wrapStream(plain) (N)]
// keyed by SHA-256(deviceKey || "UXRC-KEY" || le32(keyClass) || keyId).
inline int32_t sealPayload(const CryptoOps &crypto, int64_t keyClass,
                           const uint8_t keyId[kRefKeyIdSize], DerView plain, DerBuf &cipherDer) {
    if (plain.len > kMaxPlaintextSize) return kReturnNoSpace;
    const size_t envLen = kCipherHeaderSize + plain.len;
    const size_t needed = 1 + derLengthBytes(envLen) + envLen;
    if (needed > cipherDer.cap) return kReturnNoSpace;

    uint8_t subkey[32];
    if (!deriveRefKeySubkey(crypto, static_cast<uint32_t>(keyClass), keyId, "UXRC-KEY", subkey)) {
        return kReturnError;
    }

    uint8_t header[kCipherHeaderSize];
    storeLe32(header + 0, kRefCipherMagic);
    storeLe32(header + 4, static_cast<uint32_t>(keyClass));
    memcpy(header + 8, keyId, kRefKeyIdSize);
    crypto.wrapTag(subkey, plain.data, plain.len, header + 24);

    cipherDer.reset();
    cipherDer.putByte(kTagOctet);
    writeLen(cipherDer, envLen);
    cipherDer.putBytes(header, kCipherHeaderSize);
    if (plain.len) {
        if (!cipherDer.ok || plain.len > cipherDer.cap - cipherDer.len) {
            wipeBytes(subkey, sizeof subkey);
            return kReturnNoSpace;
        }
        crypto.wrapStream(subkey, header + 24, plain.data, cipherDer.data + cipherDer.len, plain.len);
        cipherDer.len += plain.len;
    }
    wipeBytes(subkey, sizeof subkey);
    wipeBytes(header, sizeof header);
    return cipherDer.ok ? kReturnSuccess : kReturnNoSpace;
}

inline int32_t unsealPayload(const CryptoOps &crypto, const ParsedRefKey &rk,
                             DerView cipherDer, DerBuf &plainDer) {
    DerView env;
    if (!readExactTlv(cipherDer, kTagOctet, env) || env.len < kCipherHeaderSize) {
        return kReturnDecodeError;
    }
    if (loadLe32(env.data + 0) != kRefCipherMagic ||
        loadLe32(env.data + 4) != static_cast<uint32_t>(rk.keyClass) ||
        !constantTimeEq(env.data + 8, rk.keyId, kRefKeyIdSize)) {
        return kReturnDecodeError;
    }

    const size_t plainLen = env.len - kCipherHeaderSize;
    if (plainLen > kMaxPlaintextSize) return kReturnNoSpace;
    const size_t needed = 1 + derLengthBytes(plainLen) + plainLen;
    if (needed > plainDer.cap) return kReturnNoSpace;

    uint8_t subkey[32];
    if (!deriveRefKeySubkey(crypto, static_cast<uint32_t>(rk.keyClass), rk.keyId, "UXRC-KEY", subkey)) {
        return kReturnError;
    }

    const uint8_t *tag = env.data + 24;
    const uint8_t *cipher = env.data + kCipherHeaderSize;

    plainDer.reset();
    plainDer.putByte(kTagOctet);
    writeLen(plainDer, plainLen);
    if (!plainDer.ok || plainLen > plainDer.cap - plainDer.len) {
        wipeBytes(subkey, sizeof subkey);
        return kReturnNoSpace;
    }
    uint8_t *plainDst = plainDer.data + plainDer.len;
    if (plainLen) crypto.wrapStream(subkey, tag, cipher, plainDst, plainLen);

    uint8_t expectedTag[kRefTagSize];
    crypto.wrapTag(subkey, plainDst, plainLen, expectedTag);
    const bool tagOk = constantTimeEq(expectedTag, tag, kRefTagSize);
    wipeBytes(subkey, sizeof subkey);
    wipeBytes(expectedTag, sizeof expectedTag);
    if (!tagOk) {
        if (plainLen) wipeBytes(plainDst, plainLen);
        plainDer.reset();
        return kReturnDecodeError;
    }
    plainDer.len += plainLen;
    return kReturnSuccess;
}

// ---- Selector 43 multiplexer ----------------------------------------------------------------

inline int32_t handleRefKeyMethod(const CryptoOps &crypto, int32_t /*keybagHandle*/,
                                  const uint8_t *in, size_t inLen, DerBuf &out) {
    out.reset();
    const DerView req{in, inLen};
    if (!dictValidate(req)) return kReturnBadArgument;

    DerView opDer, opStr;
    if (!dictFind(req, "o", opDer) || !readExactTlv(opDer, kTagUtf8, opStr)) {
        return kReturnBadArgument;
    }

    if (strEq(opStr, "oc")) {
        DerView bcDer, ktDer, edDer;
        int64_t keyClass = 0, keyType = 0;
        if (!dictFind(req, "bc", bcDer) || !readInt(bcDer, keyClass)) return kReturnBadArgument;
        if (!dictFind(req, "kt", ktDer) || !readInt(ktDer, keyType)) return kReturnBadArgument;
        if (!findExternalData(req, edDer)) return kReturnBadArgument;
        uint8_t keyId[kRefKeyIdSize];
        int32_t rc = buildRefKeyBlob(crypto, keyClass, keyType, edDer, keyId, out);
        wipeBytes(keyId, sizeof keyId);
        return rc;
    }

    if (strEq(opStr, "oe") || strEq(opStr, "ow")) {
        DerView rkDer, dataDer, plain;
        if (!dictFind(req, "rk", rkDer) || !dictFind(req, "d", dataDer) ||
            !readExactTlv(dataDer, kTagOctet, plain)) {
            return kReturnBadArgument;
        }
        ParsedRefKey rk;
        if (int32_t r = parseRefKeyBlob(crypto, rkDer, rk)) return r;
        if (int32_t r = checkAcl(rk.ed, "oe")) return r;
        return sealPayload(crypto, rk.keyClass, rk.keyId, plain, out);
    }

    if (strEq(opStr, "od") || strEq(opStr, "ouw")) {
        DerView rkDer, dataDer;
        if (!dictFind(req, "rk", rkDer) || !dictFind(req, "d", dataDer)) return kReturnBadArgument;
        ParsedRefKey rk;
        if (int32_t r = parseRefKeyBlob(crypto, rkDer, rk)) return r;
        if (int32_t r = checkAcl(rk.ed, "od")) return r;
        return unsealPayload(crypto, rk, dataDer, out);
    }

    if (strEq(opStr, "ocwe") || strEq(opStr, "ocww")) {
        DerView bcDer, ktDer, dataDer, plain, edDer;
        int64_t keyClass = 0, keyType = 0;
        if (!dictFind(req, "bc", bcDer) || !readInt(bcDer, keyClass)) return kReturnBadArgument;
        if (!dictFind(req, "kt", ktDer) || !readInt(ktDer, keyType)) return kReturnBadArgument;
        if (!dictFind(req, "d", dataDer) || !readExactTlv(dataDer, kTagOctet, plain)) {
            return kReturnBadArgument;
        }
        if (!findExternalData(req, edDer)) return kReturnBadArgument;
        if (keyType != kKeyTypeSym) return kReturnUnsupported;
        if (int32_t r = checkKeyClass(keyClass, kReturnBadArgument)) return r;
        if (int32_t r = checkAcl(edDer, "oe")) return r;

        if (!crypto.allocScratch || !crypto.freeScratch) return kReturnNoMemory;
        constexpr size_t kBlobCap = 1024u;
        constexpr size_t kCipherCap = kMaxPlaintextSize + 64u;
        constexpr size_t kScratchTotal = kBlobCap + kCipherCap;
        uint8_t *scratch = static_cast<uint8_t *>(crypto.allocScratch(kScratchTotal));
        if (!scratch) return kReturnNoMemory;
        uint8_t *blobRaw = scratch;
        uint8_t *cipherRaw = scratch + kBlobCap;

        uint8_t keyId[kRefKeyIdSize];
        DerBuf blobDer{blobRaw, kBlobCap};
        DerBuf cipherDer{cipherRaw, kCipherCap};
        int32_t r = buildRefKeyBlob(crypto, keyClass, keyType, edDer, keyId, blobDer);
        if (!r) r = sealPayload(crypto, keyClass, keyId, plain, cipherDer);
        wipeBytes(keyId, sizeof keyId);
        if (r) {
            wipeBytes(scratch, kScratchTotal);
            crypto.freeScratch(scratch, kScratchTotal);
            return r;
        }

        // aks_ref_key_create_and_{encrypt,wrap} expects SEQUENCE { OCTET(cipher_der), OCTET(blob_der) }.
        const size_t bodyLen = (1 + derLengthBytes(cipherDer.len) + cipherDer.len) +
                               (1 + derLengthBytes(blobDer.len) + blobDer.len);
        out.reset();
        out.putByte(kTagSeq);
        writeLen(out, bodyLen);
        writeOctet(out, cipherDer.data, cipherDer.len);
        writeOctet(out, blobDer.data, blobDer.len);
        wipeBytes(scratch, kScratchTotal);
        crypto.freeScratch(scratch, kScratchTotal);
        return out.ok ? kReturnSuccess : kReturnNoSpace;
    }

    if (strEq(opStr, "odel")) {
        DerView rkDer;
        if (!dictFind(req, "rk", rkDer)) return kReturnBadArgument;
        ParsedRefKey rk;
        if (int32_t r = parseRefKeyBlob(crypto, rkDer, rk)) return r;
        if (int32_t r = checkAcl(rk.ed, "odel")) return r;
        return kReturnSuccess;
    }

    return kReturnUnsupported;
}

}  // namespace unixnu::aks_refkey
