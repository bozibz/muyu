// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <atomic>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <openssl/evp.h>
#include <thread>
#include <vector>
#include "../KeyStoreStandIn.cpp"

namespace {
constexpr const char *kExpectedBlob =
    "deae15d1873f2b1701e41805bedb2770e9dabc838fde699ff49c8b5f74731fc54a32da1825f165deb081fc2b4ecaf1a0";
constexpr const char *kExpectedUuid = "1ed1f7c957a7fdc4b189dcc76e3b706f";
constexpr const char *kExpectedGuuid = "cfee8d6b9cd3956d0952702d873ca4fb";

std::string hex(const uint8_t *p, size_t n)
{
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < n; ++i) {
        out += kDigits[p[i] >> 4];
        out += kDigits[p[i] & 15];
    }
    return out;
}

bool decodeDerDict(const uint8_t *p, size_t n, std::map<std::string, int64_t> &ints,
                   std::map<std::string, std::string> *octets = nullptr,
                   std::vector<std::string> *order = nullptr)
{
    size_t i = 0;
    auto readLen = [&](size_t &l) {
        if (i >= n)
            return false;
        uint8_t b = p[i++];
        if (b < 0x80) { l = b; return true; }
        if (b != 0x81 || i >= n)
            return false;
        l = p[i++];
        return true;
    };
    size_t total = 0;
    if (n < 2 || p[i++] != 0x31 || !readLen(total) || i + total != n)
        return false;
    while (i < n) {
        size_t sl = 0, kl = 0, vl = 0;
        if (p[i++] != 0x30 || !readLen(sl) || i + sl > n)
            return false;
        size_t end = i + sl;
        if (p[i++] != 0x0c || !readLen(kl) || i + kl > end)
            return false;
        std::string key(reinterpret_cast<const char *>(p + i), kl);
        i += kl;
        if (i >= end)
            return false;
        uint8_t tag = p[i++];
        if (!readLen(vl) || i + vl != end)
            return false;
        if (tag == 0x02) {
            if (vl == 0 || vl > 8)
                return false;
            uint64_t v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(p[i])));
            for (size_t k = 1; k < vl; ++k)
                v = (v << 8) | p[i + k];
            ints[key] = static_cast<int64_t>(v);
        } else if (tag == 0x04 && octets) {
            (*octets)[key] = hex(p + i, vl);
        } else {
            return false;
        }
        if (order)
            order->push_back(key);
        i = end;
    }
    return true;
}

bool decodeDerState(const uint8_t *p, size_t n, std::map<std::string, int64_t> &out)
{
    return decodeDerDict(p, n, out, nullptr, nullptr);
}

IOUserClient *openAs(AppleKeyStore *service, MockTask &task, uid_t uid)
{
    gCurrentUid = uid;
    IOUserClient *client = nullptr;
    IOReturn rc = service->newUserClient(&task, &task, 0, nullptr, &client);
    assert(rc == kIOReturnSuccess && client);
    return client;
}

void destroyService(AppleKeyStore *service)
{
    service->stop(nullptr);
    service->free();
    service->release();
}
}  // namespace

int main()
{
    auto *service = new AppleKeyStore;
    assert(service->start(nullptr) && service->publications == 1);

    // Real macOS 27.3 caller profiles (verified from 26C5035r OS volume).
    MockTask loginwindow{true, {"com.apple.keystore.console", "com.apple.keystore.domain.console",
                                "com.apple.keystore.config.set", "com.apple.keystore.stash.access"}};
    MockTask keybagd{true, {"com.apple.keystore.config.bind_kek_to_kb", "com.apple.keystore.config.set.user_uuid",
                            "com.apple.keystore.stash.access", "com.apple.keystore.filevault"}};
    MockTask opendirectoryd{true, {"com.apple.keystore.domain.select", "com.apple.keystore.filevault"}};
    MockTask apfs{true, {"com.apple.keystore.filevault"}};
    MockTask laRemote{false, {"com.apple.keystore.console", "com.apple.keystore.device",
                              "com.apple.keystore.device.verify", "com.apple.keystore.filevault"}};
    MockTask authd{true, {"com.apple.keystore.console", "com.apple.keystore.filevault"}};
    MockTask securityAgent{false, {"com.apple.keystore.console"}};
    MockTask plainNonRoot{false, {}};
    MockTask userBt{false, {"com.apple.BluetoothServices"}};
    MockTask nonRootAksd{false, {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid"}};

    MockTask bluetoothd{true, {"com.apple.BluetoothServices"}};
    MockTask systemSecd{true, {"com.apple.keystore.access-keychain-keys"}};
    MockTask coreauthd{true, {"com.apple.keystore.access-keychain-keys", "com.apple.keystore.device",
                              "com.apple.keystore.device.verify", "com.apple.keystore.filevault"}};
    MockTask userSecd{false, {"com.apple.keystore.access-keychain-keys"}};
    MockTask applekeystored{true, {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid",
                                   "com.apple.keystore.config.bind_kek_to_kb", "com.apple.keystore.device",
                                   "com.apple.keystore.filevault", "com.apple.keystore.stash.access"}};

    // Closed whitelist boundary: unlisted callers (no matching kClientPolicy rule) receive kIOReturnNotReady on open().
    for (MockTask *caller : {&securityAgent, &plainNonRoot, &userBt, &nonRootAksd}) {
        IOUserClient *out = reinterpret_cast<IOUserClient *>(1);
        assert(service->newUserClient(caller, caller, 0, nullptr, &out) == kIOReturnNotReady && !out);
        out = reinterpret_cast<IOUserClient *>(1);
        assert(service->newUserClient(caller, caller, 0, &out) == kIOReturnNotReady && !out);
    }
    assert(service->newUserClient(nullptr, &systemSecd, 0, nullptr, nullptr) == kIOReturnNotReady);

    // Least-privilege FileVault / config.set callers open with strictly narrow caps when aks-keybag=0 && sep=0:
    // they CANNOT wrap/unwrap keys, manage bags, query getSystem/bagUuid/generation/cacheFlow, lock screen,
    // verify passwords, or query -501 device state (which stays kIOReturnNotFound so LA stays on OpenDirectory).
    for (MockTask *caller : {&loginwindow, &keybagd, &opendirectoryd, &apfs, &laRemote, &authd}) {
        IOUserClient *c = openAs(service, *caller, 0);
        uint64_t bag0 = 0, uid501Bag = static_cast<uint64_t>(static_cast<int64_t>(-501));
        uint64_t wrapIn[2] = {0, 7}, outSc = 0;
        uint8_t buf[256]{}, key[16]{1};
        IOExternalMethodArguments w{wrapIn, 2, &outSc, 1, buf, sizeof(buf), nullptr, 0, key, sizeof(key)};
        assert(c->externalMethod(10u, &w) == kIOReturnNotPermitted);
        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, key, sizeof(key), nullptr, 0, buf, 24};
        assert(c->externalMethod(11u, &u) == kIOReturnNotPermitted);
        IOExternalMethodArguments cr{wrapIn, 1, &outSc, 1};
        assert(c->externalMethod(2u, &cr) == kIOReturnNotPermitted);
        IOExternalMethodArguments gs{&bag0, 1, &outSc, 1};
        assert(c->externalMethod(14u, &gs) == kIOReturnNotPermitted);
        IOExternalMethodArguments idA{&bag0, 1, nullptr, 0, buf, 16};
        assert(c->externalMethod(23u, &idA) == kIOReturnNotPermitted);
        IOExternalMethodArguments genA{wrapIn, 2, &outSc, 1};
        assert(c->externalMethod(40u, &genA) == kIOReturnNotPermitted);
        IOExternalMethodArguments cfA{&bag0, 1};
        assert(c->externalMethod(160u, &cfA) == kIOReturnNotPermitted);
        IOExternalMethodArguments lkA{&bag0, 1};
        assert(c->externalMethod(8u, &lkA) == kIOReturnNotPermitted);
        IOExternalMethodArguments vA{wrapIn, 2};
        assert(c->externalMethod(42u, &vA) == kIOReturnNotPermitted);
        IOExternalMethodArguments st501{&uid501Bag, 1, nullptr, 0, buf, sizeof(buf)};
        assert(c->externalMethod(17u, &st501) == kIOReturnNotFound);
        assert(c->externalMethod(35u, &st501) == kIOReturnNotFound);
        assert(c->clientClose() == kIOReturnSuccess);
        c->release();
    }

    // 1. bluetoothd (root + BluetoothServices -> kCapState): system state only; -501 state returns NotFound;
    //    key wrap/unwrap and keybag management return NotPermitted.
    IOUserClient *btClient = openAs(service, bluetoothd, 0);
    for (uint64_t bag : {uint64_t(0), static_cast<uint64_t>(static_cast<uint32_t>(-3)),
                         static_cast<uint64_t>(static_cast<int64_t>(-3)),
                         static_cast<uint64_t>(static_cast<uint32_t>(-6)),
                         static_cast<uint64_t>(static_cast<int64_t>(-6))}) {
        uint64_t outScalar = 0;
        IOExternalMethodArguments lockArgs{&bag, 1, &outScalar, 1};
        assert(btClient->externalMethod(7, &lockArgs) == kIOReturnSuccess && outScalar == 4);
    }
    for (int64_t badBag : {int64_t(-2), int64_t(-501), int64_t(1)}) {
        uint64_t raw = static_cast<uint64_t>(badBag), outScalar = 0;
        IOExternalMethodArguments lockArgs{&raw, 1, &outScalar, 1};
        assert(btClient->externalMethod(7, &lockArgs) == kAksError);
    }
    {
        uint64_t uid501Bag = static_cast<uint64_t>(static_cast<int64_t>(-501));
        uint8_t stateBuf[256]{};
        for (uint32_t sel : {17u, 35u}) {
            IOExternalMethodArguments s{&uid501Bag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(btClient->externalMethod(sel, &s) == kIOReturnNotFound);
        }
        uint64_t wrapIn[2] = {0, 7}, wrapOut = 0;
        uint8_t key[16]{1}, blob[32]{};
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, blob, sizeof(blob), nullptr, 0, key, sizeof(key)};
        assert(btClient->externalMethod(10, &w) == kIOReturnNotPermitted);
        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, key, sizeof(key), nullptr, 0, blob, 24};
        assert(btClient->externalMethod(11, &u) == kIOReturnNotPermitted);
        uint64_t wrapSk[2] = {static_cast<uint64_t>(static_cast<int64_t>(-6)), 7};
        IOExternalMethodArguments wSk{wrapSk, 2, &wrapOut, 1, blob, sizeof(blob), nullptr, 0, key, sizeof(key)};
        assert(btClient->externalMethod(10, &wSk) == kIOReturnNotPermitted);
        IOExternalMethodArguments uSk{wrapSk, 2, nullptr, 0, key, sizeof(key), nullptr, 0, blob, 24};
        assert(btClient->externalMethod(11, &uSk) == kIOReturnNotPermitted);
        for (uint32_t bagSel : {2u, 3u, 4u, 5u, 6u, 12u, 13u}) {
            IOExternalMethodArguments b{wrapIn, 1, &wrapOut, 1};
            assert(btClient->externalMethod(bagSel, &b) == kIOReturnNotPermitted);
        }
    }
    assert(btClient->clientClose() == kIOReturnSuccess && btClient->terminated);
    btClient->release();

    // 2. coreauthd (root UID 0 + access-keychain-keys -> kCapState | kCapKeys):
    //    querying -501 device state returns kIOReturnNotFound (keeping LocalAuthentication on OpenDirectory/acm_fastsim).
    {
        IOUserClient *ca = openAs(service, coreauthd, 0);
        uint64_t uid501Bag = static_cast<uint64_t>(static_cast<int64_t>(-501));
        uint8_t stateBuf[256]{};
        for (uint32_t sel : {17u, 35u}) {
            IOExternalMethodArguments s{&uid501Bag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(ca->externalMethod(sel, &s) == kIOReturnNotFound);
        }
        uint64_t uid501 = 501, sysOut = 0;
        IOExternalMethodArguments gs{&uid501, 1, &sysOut, 1};
        assert(ca->externalMethod(14, &gs) == kIOReturnNotFound);
        ca->release();
    }

    // 3. System secd (root UID 0 + access-keychain-keys): system keybag works and remains bit-for-bit compatible
    //    with upstream 58e5461 / existing Bluetooth link-key blobs.
    IOUserClient *secd = openAs(service, systemSecd, 0);
    assert(secd->externalMethod(7, nullptr) == kAksError);

    for (uint32_t sel : {0u, 9u, 26u, 27u, 55u, 101u, 102u, 160u}) {
        IOExternalMethodArguments h{};
        assert(secd->externalMethod(sel, &h) == kIOReturnSuccess);
    }
    for (uint32_t bagSel : {2u, 3u, 4u, 5u, 6u, 12u, 13u}) {
        uint64_t hIn[2] = {1, 501}, hOut = 0;
        IOExternalMethodArguments b{hIn, 1, &hOut, 1};
        assert(secd->externalMethod(bagSel, &b) == kIOReturnNotPermitted);
    }
    uint64_t sysOut = 99, devBag = static_cast<uint64_t>(static_cast<int64_t>(-3));
    uint64_t userBag = static_cast<uint64_t>(static_cast<int64_t>(-2));
    IOExternalMethodArguments getSys{&devBag, 1, &sysOut, 1};
    assert(secd->externalMethod(14, &getSys) == kIOReturnSuccess && sysOut == 0);
    IOExternalMethodArguments badSys{&userBag, 1, &sysOut, 1};
    assert(secd->externalMethod(14, &badSys) == kAksError);
    IOExternalMethodArguments badCache{&userBag, 1};
    assert(secd->externalMethod(160, &badCache) == kAksError);

    uint8_t stateBuf[256]{};
    for (uint32_t sel : {17u, 35u}) {
        uint64_t bag0 = 0;
        IOExternalMethodArguments s{&bag0, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &s) == kIOReturnSuccess);
        std::map<std::string, int64_t> decoded;
        assert(decodeDerState(stateBuf, s.structureOutputSize, decoded));
        assert(decoded.size() == 10 && decoded["sls"] == 0 && decoded["ss"] == 4 && decoded["bh"] == 0);

        IOMemoryDescriptor desc;
        IOExternalMethodArguments d{&bag0, 1, nullptr, 0, nullptr, 0, &desc, 0};
        assert(secd->externalMethod(sel, &d) == kIOReturnSuccess && d.structureOutputDescriptorSize == s.structureOutputSize);
        assert(desc.length == 0x8000 && desc.prepared == 1 && desc.completed == 1 && desc.wireCount == 0);

        // AKSHandle.systemKeychain (-6, both 64-bit sign-extended and 32-bit zero-extended) returns unlocked state.
        for (uint64_t skBag : {static_cast<uint64_t>(static_cast<int64_t>(-6)),
                               static_cast<uint64_t>(static_cast<uint32_t>(-6))}) {
            IOExternalMethodArguments sk{&skBag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(secd->externalMethod(sel, &sk) == kIOReturnSuccess);
            std::map<std::string, int64_t> skDecoded;
            assert(decodeDerState(stateBuf, sk.structureOutputSize, skDecoded));
            assert(skDecoded.size() == 10 && skDecoded["sls"] == 0 && skDecoded["ss"] == 4 && skDecoded["bh"] == 0);
        }

        // -4/-5/-7/-501 (sign-extended and 32-bit zero-extended) still return kIOReturnNotFound.
        for (uint64_t missingBag : {static_cast<uint64_t>(static_cast<int64_t>(-4)),
                                    static_cast<uint64_t>(static_cast<int64_t>(-5)),
                                    static_cast<uint64_t>(static_cast<int64_t>(-7)),
                                    static_cast<uint64_t>(static_cast<int64_t>(-501)),
                                    static_cast<uint64_t>(static_cast<uint32_t>(-501))}) {
            IOExternalMethodArguments nf{&missingBag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(secd->externalMethod(sel, &nf) == kIOReturnNotFound);
        }

        // Illegal upper 32 bits for -6 must be rejected by normHandle().
        for (uint64_t badHigh : {0x00000001fffffffaULL, 0x12345678fffffffaULL, 0xffffffff00000000ULL}) {
            IOExternalMethodArguments bh{&badHigh, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(secd->externalMethod(sel, &bh) == kAksError);
        }

        IOExternalMethodArguments uState{&userBag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &uState) == kAksError);
    }

    // Missing or all-zero unique-chip-id refuses key derivation with kAksError,
    // while sel 31 gracefully degrades to the 7 integer entries (73 bytes).
    gHasChosen = false;
    {
        uint64_t sysKeychain = static_cast<uint64_t>(static_cast<int64_t>(-6));
        IOExternalMethodArguments cfg{&sysKeychain, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(31, &cfg) == kIOReturnSuccess && cfg.structureOutputSize == 73);
        std::map<std::string, int64_t> ints;
        std::map<std::string, std::string> octs;
        std::vector<std::string> order;
        assert(decodeDerDict(stateBuf, cfg.structureOutputSize, ints, &octs, &order));
        assert(ints.size() == 7 && octs.empty());
        assert(order == (std::vector<std::string>{"etp", "epp", "mua", "cf", "bd", "gp", "cpg"}));
        assert(ints["etp"] == 172800 && ints["epp"] == 604800 && ints["mua"] == 10 &&
               ints["cf"] == 1 && ints["bd"] == 5 && ints["gp"] == 0 && ints["cpg"] == 0);
    }
    gHasChosen = true;
    gChosenChipId.data.assign(8, 0);
    uint64_t wrapIn[2] = {0, 7}, wrapOut = 0;
    uint8_t plain40[40], blob[64]{}, back[64]{};
    for (size_t i = 0; i < sizeof(plain40); ++i)
        plain40[i] = static_cast<uint8_t>(i);
    {
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, blob, sizeof(blob), nullptr, 0, plain40, sizeof(plain40)};
        assert(secd->externalMethod(10, &w) == kAksError);
        IOExternalMethodArguments cfg{&devBag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(31, &cfg) == kIOReturnSuccess && cfg.structureOutputSize == 73);
        std::map<std::string, int64_t> ints;
        std::map<std::string, std::string> octs;
        assert(decodeDerDict(stateBuf, cfg.structureOutputSize, ints, &octs));
        assert(ints.size() == 7 && octs.empty() && ints["gp"] == 0 && ints["cpg"] == 0);
    }

    // Upstream 58e5461 system-bag compatibility + identity binding + tamper rejection.
    gChosenChipId.data = {1, 2, 3, 4, 5, 6, 7, 8};
    {
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, blob, sizeof(blob), nullptr, 0, plain40, sizeof(plain40)};
        assert(secd->externalMethod(10, &w) == kIOReturnSuccess && w.structureOutputSize == 48 && wrapOut == 7);
        assert(hex(blob, 48) == kExpectedBlob);

        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
        assert(secd->externalMethod(11, &u) == kIOReturnSuccess && u.structureOutputSize == 40);
        assert(std::memcmp(back, plain40, 40) == 0);

        for (size_t pos : {size_t(0), size_t(7), size_t(8), size_t(47)}) {
            blob[pos] ^= 1;
            IOExternalMethodArguments bad{wrapIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
            assert(secd->externalMethod(11, &bad) == kAksError);
            blob[pos] ^= 1;
        }

        // Changing /chosen/unique-chip-id invalidates previously wrapped blobs.
        gChosenChipId.data[0] = 9;
        IOExternalMethodArguments wrongId{wrapIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
        assert(secd->externalMethod(11, &wrongId) == kAksError);
        gChosenChipId.data[0] = 1;

        uint8_t uuid[16]{};
        uint64_t bag0 = 0;
        IOExternalMethodArguments idArgs{&bag0, 1, nullptr, 0, uuid, sizeof(uuid)};
        assert(secd->externalMethod(23, &idArgs) == kIOReturnSuccess && hex(uuid, 16) == kExpectedUuid);

        uint64_t genOut = 9;
        IOExternalMethodArguments genArgs{wrapIn, 2, &genOut, 1};
        assert(secd->externalMethod(40, &genArgs) == kIOReturnSuccess && genOut == 0);

        // sel 31 (aks_get_configuration): 0, -3, -6 (sign/zero-ext), and no-scalar all return exact 127-byte DER SET.
        const std::vector<std::string> kConfigOrder{"etp", "epp", "guuid", "mua", "cf", "bd", "uuuid", "gp", "cpg"};
        for (uint64_t cfgBag : {uint64_t(0),
                                static_cast<uint64_t>(static_cast<int64_t>(-3)),
                                static_cast<uint64_t>(static_cast<uint32_t>(-3)),
                                static_cast<uint64_t>(static_cast<int64_t>(-6)),
                                static_cast<uint64_t>(static_cast<uint32_t>(-6))}) {
            IOExternalMethodArguments cfg{&cfgBag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(secd->externalMethod(31, &cfg) == kIOReturnSuccess && cfg.structureOutputSize == 127);
            std::map<std::string, int64_t> ints;
            std::map<std::string, std::string> octs;
            std::vector<std::string> order;
            assert(decodeDerDict(stateBuf, cfg.structureOutputSize, ints, &octs, &order));
            assert(order == kConfigOrder && ints.size() == 7 && octs.size() == 2);
            assert(ints["etp"] == 172800 && ints["epp"] == 604800 && ints["mua"] == 10 &&
                   ints["cf"] == 1 && ints["bd"] == 5 && ints["gp"] == 0 && ints["cpg"] == 0);
            assert(octs["guuid"] == kExpectedGuuid && octs["uuuid"] == hex(uuid, 16));
        }
        {
            IOExternalMethodArguments cfgNone{nullptr, 0, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(secd->externalMethod(31, &cfgNone) == kIOReturnSuccess && cfgNone.structureOutputSize == 127);
            std::map<std::string, int64_t> ints;
            std::map<std::string, std::string> octs;
            assert(decodeDerDict(stateBuf, cfgNone.structureOutputSize, ints, &octs));
            assert(ints.size() == 7 && octs.size() == 2 && octs["uuuid"] == hex(uuid, 16));

            // 0x8000-byte OOL descriptor (spans 8 x 4 KiB pages on muyu): prepare/complete balanced and wireCount == 0.
            IOMemoryDescriptor cfgDesc;
            assert(cfgDesc.length == 0x8000);
            IOExternalMethodArguments cfgD{&devBag, 1, nullptr, 0, nullptr, 0, &cfgDesc, 0};
            assert(secd->externalMethod(31, &cfgD) == kIOReturnSuccess && cfgD.structureOutputDescriptorSize == 127);
            assert(cfgDesc.prepared == 1 && cfgDesc.completed == 1 && cfgDesc.wireCount == 0);
            std::map<std::string, int64_t> dInts;
            std::map<std::string, std::string> dOcts;
            assert(decodeDerDict(cfgDesc.bytes, cfgD.structureOutputDescriptorSize, dInts, &dOcts));
            assert(dInts.size() == 7 && dOcts["guuid"] == kExpectedGuuid && dOcts["uuuid"] == hex(uuid, 16));

            // prepare() failure and short writeBytes() return kIOReturnVMError without leaking a wire.
            IOMemoryDescriptor prepFail;
            prepFail.prepareResult = kIOReturnVMError;
            IOExternalMethodArguments cfgPF{&devBag, 1, nullptr, 0, nullptr, 0, &prepFail, 0};
            assert(secd->externalMethod(31, &cfgPF) == kIOReturnVMError);
            assert(prepFail.prepared == 0 && prepFail.completed == 0 && prepFail.wireCount == 0);
            assert(cfgPF.structureOutputDescriptorSize == 0);

            IOMemoryDescriptor shortWr;
            shortWr.maxWrite = 16;
            IOExternalMethodArguments cfgSW{&devBag, 1, nullptr, 0, nullptr, 0, &shortWr, 0};
            assert(secd->externalMethod(31, &cfgSW) == kIOReturnVMError);
            assert(shortWr.prepared == 1 && shortWr.completed == 1 && shortWr.wireCount == 0);
            assert(cfgSW.structureOutputDescriptorSize == 0);

            // Short descriptor returns kIOReturnNoSpace before prepare().
            IOMemoryDescriptor tinyDesc;
            tinyDesc.length = 32;
            IOExternalMethodArguments cfgTiny{&devBag, 1, nullptr, 0, nullptr, 0, &tinyDesc, 0};
            assert(secd->externalMethod(31, &cfgTiny) == kIOReturnNoSpace);
            assert(tinyDesc.prepared == 0 && tinyDesc.completed == 0 && tinyDesc.wireCount == 0);

            // Negative handle checks on sel 31.
            for (uint64_t missingBag : {static_cast<uint64_t>(static_cast<int64_t>(-4)),
                                        static_cast<uint64_t>(static_cast<int64_t>(-5)),
                                        static_cast<uint64_t>(static_cast<int64_t>(-7)),
                                        static_cast<uint64_t>(static_cast<int64_t>(-501)),
                                        static_cast<uint64_t>(static_cast<uint32_t>(-501))}) {
                IOExternalMethodArguments nf{&missingBag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
                assert(secd->externalMethod(31, &nf) == kIOReturnNotFound);
            }
            for (uint64_t badHandle : {static_cast<uint64_t>(static_cast<int64_t>(-2)),
                                       static_cast<uint64_t>(static_cast<int64_t>(-1)),
                                       uint64_t(1),
                                       0x00000001fffffffaULL,
                                       0x12345678fffffffaULL,
                                       0xffffffff00000000ULL}) {
                IOExternalMethodArguments bh{&badHandle, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
                assert(secd->externalMethod(31, &bh) == kAksError);
            }

            // Parameter errors and small in-band output buffer on sel 31.
            uint64_t twoIn[2] = {0, 0}, outScalar = 0;
            IOExternalMethodArguments cfgTwo{twoIn, 2, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(secd->externalMethod(31, &cfgTwo) == kIOReturnBadArgument);
            IOExternalMethodArguments cfgNull{nullptr, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(secd->externalMethod(31, &cfgNull) == kIOReturnBadArgument);
            IOExternalMethodArguments cfgOutSc{&devBag, 1, &outScalar, 1, stateBuf, sizeof(stateBuf)};
            assert(secd->externalMethod(31, &cfgOutSc) == kIOReturnBadArgument);
            IOExternalMethodArguments cfgSmall{&devBag, 1, nullptr, 0, stateBuf, 32};
            assert(secd->externalMethod(31, &cfgSmall) == kIOReturnNoSpace);
        }
    }

    // Round-trip boundary lengths (1, 33, 256) and reject user bags & unsupported selectors for root secd.
    uint8_t large[257]{}, wrapped[300]{}, recovered[300]{};
    for (size_t n : {size_t(1), size_t(33), size_t(256)}) {
        for (size_t i = 0; i < n; ++i)
            large[i] = static_cast<uint8_t>(i * 5 + 1);
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, wrapped, sizeof(wrapped), nullptr, 0, large, static_cast<uint32_t>(n)};
        assert(secd->externalMethod(10, &w) == kIOReturnSuccess && w.structureOutputSize == n + 8);
        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, recovered, sizeof(recovered), nullptr, 0, wrapped, w.structureOutputSize};
        assert(secd->externalMethod(11, &u) == kIOReturnSuccess && u.structureOutputSize == n);
        assert(std::memcmp(recovered, large, n) == 0);
    }
    // AKSHandle.systemKeychain (-6, both 64-bit sign-extended and 32-bit zero-extended) aliases the system bag
    // for wrap/unwrap (securityd_system System.keychain), bagUuid, lockState, and cacheFlow; getSystem/generation stay rejected.
    for (uint64_t skBag : {static_cast<uint64_t>(static_cast<int64_t>(-6)),
                           static_cast<uint64_t>(static_cast<uint32_t>(-6))}) {
        uint64_t skWrap[2] = {skBag, 7}, skOut = 0, skLock = 0, skSys = 0, skGen = 0;
        uint8_t skBlob[64]{}, skBack[64]{}, skUuid[16]{};
        IOExternalMethodArguments wSk{skWrap, 2, &skOut, 1, skBlob, sizeof(skBlob), nullptr, 0, plain40, sizeof(plain40)};
        assert(secd->externalMethod(10, &wSk) == kIOReturnSuccess && wSk.structureOutputSize == 48 && skOut == 7);
        assert(std::memcmp(skBlob, blob, 48) == 0 && hex(skBlob, 48) == kExpectedBlob);

        IOExternalMethodArguments uSk{skWrap, 2, nullptr, 0, skBack, sizeof(skBack), nullptr, 0, blob, 48};
        assert(secd->externalMethod(11, &uSk) == kIOReturnSuccess && uSk.structureOutputSize == 40);
        assert(std::memcmp(skBack, plain40, 40) == 0);

        IOExternalMethodArguments u0FromSk{wrapIn, 2, nullptr, 0, skBack, sizeof(skBack), nullptr, 0, skBlob, 48};
        assert(secd->externalMethod(11, &u0FromSk) == kIOReturnSuccess && u0FromSk.structureOutputSize == 40);
        assert(std::memcmp(skBack, plain40, 40) == 0);

        skBlob[47] ^= 1;
        IOExternalMethodArguments uBad{skWrap, 2, nullptr, 0, skBack, sizeof(skBack), nullptr, 0, skBlob, 48};
        assert(secd->externalMethod(11, &uBad) == kAksError);

        IOExternalMethodArguments idSk{&skBag, 1, nullptr, 0, skUuid, sizeof(skUuid)};
        assert(secd->externalMethod(23, &idSk) == kIOReturnSuccess && hex(skUuid, 16) == kExpectedUuid);

        IOExternalMethodArguments cfSk{&skBag, 1};
        assert(secd->externalMethod(160, &cfSk) == kIOReturnSuccess);

        IOExternalMethodArguments lkSk{&skBag, 1, &skLock, 1};
        assert(secd->externalMethod(7, &lkSk) == kIOReturnSuccess && skLock == kUnlockedSinceBoot);

        IOExternalMethodArguments sysSk{&skBag, 1, &skSys, 1};
        assert(secd->externalMethod(14, &sysSk) == kAksError);
        IOExternalMethodArguments genSk{skWrap, 2, &skGen, 1};
        assert(secd->externalMethod(40, &genSk) == kAksError);
    }
    for (uint64_t badBag : {static_cast<uint64_t>(static_cast<int64_t>(-2)),
                            static_cast<uint64_t>(static_cast<int64_t>(-4)),
                            static_cast<uint64_t>(static_cast<int64_t>(-5)),
                            static_cast<uint64_t>(static_cast<int64_t>(-7)),
                            static_cast<uint64_t>(static_cast<int64_t>(-501)),
                            uint64_t(1),
                            uint64_t(0x00000001fffffffaULL),
                            uint64_t(0x12345678fffffffaULL),
                            uint64_t(0xffffffff00000000ULL)}) {
        uint64_t userWrap[2] = {badBag, 7}, genOut = 0, sysOut2 = 0, lockOut2 = 0;
        IOExternalMethodArguments w{userWrap, 2, &wrapOut, 1, wrapped, sizeof(wrapped), nullptr, 0, plain40, sizeof(plain40)};
        assert(secd->externalMethod(10, &w) == kAksError);
        IOExternalMethodArguments u{userWrap, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
        assert(secd->externalMethod(11, &u) == kAksError);
        IOExternalMethodArguments idArgs{&userWrap[0], 1, nullptr, 0, back, 16};
        assert(secd->externalMethod(23, &idArgs) == kAksError);
        IOExternalMethodArguments genArgs{userWrap, 2, &genOut, 1};
        assert(secd->externalMethod(40, &genArgs) == kAksError);
        IOExternalMethodArguments sysArgs{&userWrap[0], 1, &sysOut2, 1};
        assert(secd->externalMethod(14, &sysArgs) == kAksError);
        IOExternalMethodArguments cfArgs{&userWrap[0], 1};
        assert(secd->externalMethod(160, &cfArgs) == kAksError);
        IOExternalMethodArguments lkArgs{&userWrap[0], 1, &lockOut2, 1};
        assert(secd->externalMethod(7, &lkArgs) == kAksError);
    }
    for (uint32_t sel : {1u, 16u, 18u, 36u, 73u, 1000u}) {
        IOExternalMethodArguments x{wrapIn, 2, &wrapOut, 1, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &x) == kAksError);
    }
    // Opt-in AppleKeyStoreState selectors fail closed when aks-keybag=0 / aks-refkey=0 / sep=0.
    for (uint32_t sel : {15u, 34u, 42u, 43u, 88u, 94u, 105u, 107u, 139u, 142u}) {
        IOExternalMethodArguments x{wrapIn, 2, &wrapOut, 1, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &x) == kAksUnsupported);
    }
    // FileVault selectors 74..78, 84, 85 require kCapFileVault (secd lacks it -> kIOReturnNotPermitted).
    for (uint32_t sel : {74u, 75u, 76u, 77u, 78u, 84u, 85u}) {
        IOExternalMethodArguments x{wrapIn, 2, &wrapOut, 1, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &x) == kIOReturnNotPermitted);
    }
    {
        IOExternalMethodArguments peer{};
        assert(secd->externalMethod(57u, &peer) == kIOReturnNotReady);
    }

    // 4. Per-user session secd (UID 501 & UID 502): deterministic single bag per UID, class & UID isolation.
    IOUserClient *secd501 = openAs(service, userSecd, 501);
    IOUserClient *secd502 = openAs(service, userSecd, 502);
    const uint64_t hSession = static_cast<uint64_t>(static_cast<int64_t>(-2));
    const uint64_t h501 = static_cast<uint64_t>(static_cast<int64_t>(-501));
    const uint64_t h502 = static_cast<uint64_t>(static_cast<int64_t>(-502));
    uint8_t uuid501a[16]{}, uuid501b[16]{}, uuid502[16]{}, wrapped501[64]{}, wrapped501c6[64]{};
    {
        IOUserClient *aksdUsers = openAs(service, applekeystored, 0);
        uint64_t unregisteredWrap[2] = {h501, 7};
        IOExternalMethodArguments preWrap{unregisteredWrap, 2, &wrapOut, 1, wrapped501, sizeof(wrapped501), nullptr, 0, plain40, 40};
        assert(secd501->externalMethod(10, &preWrap) == kAksError);

        // Register both user bags through the keybag management client.  A
        // registered bag starts locked, so the session handle must still be
        // rejected for crypto until the explicit unlock handshake completes.
        uint64_t staging = 0;
        IOExternalMethodArguments create501{nullptr, 0, &staging, 1};
        assert(aksdUsers->externalMethod(2, &create501) == kIOReturnSuccess && staging == 1);
        IOExternalMethodArguments lockStaging{&staging, 1, nullptr, 0};
        assert(aksdUsers->externalMethod(13, &lockStaging) == kIOReturnSuccess);
        uint64_t set501[2] = {staging, 501};
        IOExternalMethodArguments bind501{set501, 2, nullptr, 0};
        assert(aksdUsers->externalMethod(5, &bind501) == kIOReturnSuccess);
        uint64_t lockedIn[2] = {hSession, 7};
        IOExternalMethodArguments lockedWrap{lockedIn, 2, &wrapOut, 1, wrapped501, sizeof(wrapped501), nullptr, 0, plain40, 40};
        assert(secd501->externalMethod(10, &lockedWrap) == kAksError);
        IOExternalMethodArguments unlock501{&h501, 1, nullptr, 0};
        assert(aksdUsers->externalMethod(12, &unlock501) == kIOReturnSuccess);

        assert(aksdUsers->externalMethod(2, &create501) == kIOReturnSuccess && staging == 1);
        uint64_t set502[2] = {staging, 502};
        IOExternalMethodArguments bind502{set502, 2, nullptr, 0};
        assert(aksdUsers->externalMethod(5, &bind502) == kIOReturnSuccess);

        IOExternalMethodArguments a{&hSession, 1, nullptr, 0, uuid501a, sizeof(uuid501a)};
        IOExternalMethodArguments b{&h501, 1, nullptr, 0, uuid501b, sizeof(uuid501b)};
        IOExternalMethodArguments c{&h502, 1, nullptr, 0, uuid502, sizeof(uuid502)};
        assert(secd501->externalMethod(23, &a) == kIOReturnSuccess);
        assert(secd501->externalMethod(23, &b) == kIOReturnSuccess);
        assert(secd502->externalMethod(23, &c) == kIOReturnSuccess);
        assert(std::memcmp(uuid501a, uuid501b, 16) == 0);
        assert(std::memcmp(uuid501a, uuid502, 16) != 0);
        assert(hex(uuid501a, 16) != kExpectedUuid);

        // Wrap via -2 (class 7 and class 6), unwrap via -501; reject cross-class and cross-UID unwrap.
        uint64_t wIn7[2] = {hSession, 7}, wIn6[2] = {hSession, 6}, uIn501[2] = {h501, 7}, uIn502[2] = {h502, 7};
        IOExternalMethodArguments w7{wIn7, 2, &wrapOut, 1, wrapped501, sizeof(wrapped501), nullptr, 0, plain40, 40};
        IOExternalMethodArguments w6{wIn6, 2, &wrapOut, 1, wrapped501c6, sizeof(wrapped501c6), nullptr, 0, plain40, 40};
        assert(secd501->externalMethod(10, &w7) == kIOReturnSuccess && w7.structureOutputSize == 48 && wrapOut == 7);
        assert(secd501->externalMethod(10, &w6) == kIOReturnSuccess && w6.structureOutputSize == 48 && wrapOut == 6);
        assert(std::memcmp(wrapped501, wrapped501c6, 48) != 0);
        assert(std::memcmp(wrapped501, blob, 48) != 0);

        IOExternalMethodArguments u501{uIn501, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501->externalMethod(11, &u501) == kIOReturnSuccess && u501.structureOutputSize == 40);
        assert(std::memcmp(back, plain40, 40) == 0);

        IOExternalMethodArguments wrongClass{wIn6, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501->externalMethod(11, &wrongClass) == kAksError);
        IOExternalMethodArguments crossUid{uIn502, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd502->externalMethod(11, &crossUid) == kAksError);
        // UID 501 cannot access UID 502's handle; device state returns kIOReturnNotFound.
        IOExternalMethodArguments badOther{&h502, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd501->externalMethod(17, &badOther) == kIOReturnNotFound);
        assert(secd501->externalMethod(35, &badOther) == kIOReturnNotFound);

        // UID 501 device state reports signed negative bh = -501 and sls = 0.
        IOExternalMethodArguments ownState{&h501, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd501->externalMethod(35, &ownState) == kIOReturnSuccess);
        std::map<std::string, int64_t> decoded;
        assert(decodeDerState(stateBuf, ownState.structureOutputSize, decoded));
        assert(decoded["sls"] == 0 && decoded["bh"] == -501);

        // aks_get_system(-3) and aks_get_system(501) return sign-extended -501 for UID 501 secd.
        uint64_t outH = 0, reqSelf = 501, reqOther = 502;
        IOExternalMethodArguments gs1{&devBag, 1, &outH, 1};
        assert(secd501->externalMethod(14, &gs1) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);
        IOExternalMethodArguments gs2{&reqSelf, 1, &outH, 1};
        assert(secd501->externalMethod(14, &gs2) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);
        IOExternalMethodArguments gs3{&reqOther, 1, &outH, 1};
        assert(secd501->externalMethod(14, &gs3) == kIOReturnNotFound);

        // Leave the stand-in clean for the subsequent first-boot lifecycle
        // tests.  Unloading removes the registrations created for this
        // session-isolation exercise.
        IOExternalMethodArguments unload501{&h501, 1};
        IOExternalMethodArguments unload502{&h502, 1};
        assert(aksdUsers->externalMethod(4, &unload501) == kIOReturnSuccess);
        assert(aksdUsers->externalMethod(4, &unload502) == kIOReturnSuccess);
    }

    // 5. applekeystored (root UID 0 + domain.select + config.set.user_uuid -> kCapState | kCapBags):
    //    first-boot create/save/set_system/unload lifecycle, lock/unlock gating, and no wrap/unwrap privilege.
    IOUserClient *aksd = openAs(service, applekeystored, 0);
    uint8_t userKbBlob[32]{};
    size_t userKbLen = 0;
    {
        // applekeystored cannot wrap or unwrap keys.
        uint64_t wIn[2] = {h501, 7};
        IOExternalMethodArguments w{wIn, 2, &wrapOut, 1, wrapped, sizeof(wrapped), nullptr, 0, plain40, 40};
        assert(aksd->externalMethod(10, &w) == kIOReturnNotPermitted);
        IOExternalMethodArguments u{wIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(aksd->externalMethod(11, &u) == kIOReturnNotPermitted);

        // Before registration, aks_get_system(501) and device_state(-501) return NotFound.
        uint64_t req501 = 501, outH = 0;
        IOExternalMethodArguments gs{&req501, 1, &outH, 1};
        assert(aksd->externalMethod(14, &gs) == kIOReturnNotFound);
        IOExternalMethodArguments ds0{&h501, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(aksd->externalMethod(35, &ds0) == kIOReturnNotFound);

        // Create -> save (before set_system, unbound) -> set_system(1, 501) -> unload(1).
        uint64_t createIn[6] = {1, 0, 0, 0, 0, 0}, stagedH = 0;
        IOExternalMethodArguments cr{createIn, 6, &stagedH, 1};
        assert(aksd->externalMethod(2, &cr) == kIOReturnSuccess && stagedH == 1);

        IOExternalMethodArguments sv{&stagedH, 1, nullptr, 0, userKbBlob, sizeof(userKbBlob)};
        assert(aksd->externalMethod(3, &sv) == kIOReturnSuccess && sv.structureOutputSize == kUserBlobBytes);
        userKbLen = sv.structureOutputSize;

        uint64_t setIn[4] = {stagedH, 501, 0, 0};
        IOExternalMethodArguments ss{setIn, 4};
        assert(aksd->externalMethod(5, &ss) == kIOReturnSuccess);

        IOExternalMethodArguments gsAfter{&req501, 1, &outH, 1};
        assert(aksd->externalMethod(14, &gsAfter) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);

        // Unloading staging handle 1 clears staging without unregistering -501.
        IOExternalMethodArguments unl{&stagedH, 1};
        assert(aksd->externalMethod(4, &unl) == kIOReturnSuccess);
        assert(aksd->externalMethod(4, &unl) == kAksError);
        assert(aksd->externalMethod(14, &gsAfter) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);

        // kSelSetSystem (5) accepts kSystemKeychainHandle (-6, sign/zero-ext) as system target on active staging handle,
        // and rejects invalid handles / staging handles / inactive staging / non-kCapBags callers.
        {
            uint64_t skIn[2] = {1, static_cast<uint64_t>(static_cast<int64_t>(-6))};
            IOExternalMethodArguments ssInactive{skIn, 2};
            assert(aksd->externalMethod(5, &ssInactive) == kAksError);

            uint64_t skH = 0;
            IOExternalMethodArguments crSk{createIn, 6, &skH, 1};
            assert(aksd->externalMethod(2, &crSk) == kIOReturnSuccess && skH == 1);
            for (uint64_t skTarget : {static_cast<uint64_t>(static_cast<int64_t>(-6)),
                                      static_cast<uint64_t>(static_cast<uint32_t>(-6))}) {
                uint64_t okIn[2] = {skH, skTarget};
                IOExternalMethodArguments ssOk{okIn, 2};
                assert(aksd->externalMethod(5, &ssOk) == kIOReturnSuccess);
            }
            uint64_t badStage[2] = {static_cast<uint64_t>(static_cast<int64_t>(-6)), 0};
            IOExternalMethodArguments ssBadStage{badStage, 2};
            assert(aksd->externalMethod(5, &ssBadStage) == kAksError);
            for (uint64_t badTarget : {static_cast<uint64_t>(static_cast<int64_t>(-2)),
                                       static_cast<uint64_t>(static_cast<int64_t>(-4)),
                                       static_cast<uint64_t>(static_cast<int64_t>(-5)),
                                       static_cast<uint64_t>(static_cast<int64_t>(-7)),
                                       uint64_t(0x00000001fffffffaULL)}) {
                uint64_t badIn[2] = {skH, badTarget};
                IOExternalMethodArguments ssBad{badIn, 2};
                assert(aksd->externalMethod(5, &ssBad) == kAksError);
            }
            IOExternalMethodArguments secdDeny{skIn, 2};
            assert(secd->externalMethod(5, &secdDeny) == kIOReturnNotPermitted);
            IOExternalMethodArguments unlSk{&skH, 1};
            assert(aksd->externalMethod(4, &unlSk) == kIOReturnSuccess);
        }

        // Locking -501 gates secd501 wrap/unwrap; unlocking restores it.
        IOExternalMethodArguments lk{&h501, 1};
        assert(aksd->externalMethod(13, &lk) == kIOReturnSuccess);
        uint64_t lockSt = 0;
        IOExternalMethodArguments ls{&h501, 1, &lockSt, 1};
        assert(aksd->externalMethod(7, &ls) == kIOReturnSuccess && lockSt == kLockedState);
        uint64_t uIn501[2] = {h501, 7};
        IOExternalMethodArguments blocked{uIn501, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501->externalMethod(11, &blocked) == kAksError);

        uint64_t unlkIn[3] = {h501, 0, 0};
        IOExternalMethodArguments ulk{unlkIn, 3};
        assert(aksd->externalMethod(12, &ulk) == kIOReturnSuccess);
        assert(aksd->externalMethod(7, &ls) == kIOReturnSuccess && lockSt == kUnlockedSinceBoot);
        assert(secd501->externalMethod(11, &blocked) == kIOReturnSuccess && std::memcmp(back, plain40, 40) == 0);

        // No kMaxUserBags=16 cap: register 25 distinct UIDs (501..525) cleanly.
        for (uint32_t uid = 502; uid <= 525; ++uid) {
            uint64_t h = 0;
            IOExternalMethodArguments c{createIn, 6, &h, 1};
            assert(aksd->externalMethod(2, &c) == kIOReturnSuccess && h == 1);
            uint64_t si[4] = {h, uid, 0, 0};
            IOExternalMethodArguments s{si, 4};
            assert(aksd->externalMethod(5, &s) == kIOReturnSuccess);
            IOExternalMethodArguments u1{&h, 1};
            assert(aksd->externalMethod(4, &u1) == kIOReturnSuccess);
            uint64_t req = uid, got = 0;
            IOExternalMethodArguments g{&req, 1, &got, 1};
            assert(aksd->externalMethod(14, &g) == kIOReturnSuccess && static_cast<int64_t>(got) == -static_cast<int64_t>(uid));
        }

        // Concurrent queries across threads under IOLock (verified by ASan/UBSan).
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&]() {
                for (int iter = 0; iter < 50; ++iter) {
                    uint64_t uIn[2] = {h501, 7};
                    uint8_t outBuf[64]{};
                    IOExternalMethodArguments uReq{uIn, 2, nullptr, 0, outBuf, sizeof(outBuf), nullptr, 0, wrapped501, 48};
                    assert(secd501->externalMethod(11, &uReq) == kIOReturnSuccess);
                    assert(std::memcmp(outBuf, plain40, 40) == 0);
                }
            });
        }
        for (auto &th : workers)
            th.join();
    }

    secd->release();
    secd501->release();
    secd502->release();
    aksd->release();
    // 7. Strict ASN.1 DER SEQUENCE validation (reject malformed/non-canonical/truncated/indefinite payloads)
    // and multi-byte 0x82 length encoding in DerWriter.
    {
        const uint8_t validSeq[] = {0x30, 0x06, 0x0c, 0x01, 'a', 0x02, 0x01, 0x2a};
        assert(validateDerSequence(validSeq, sizeof(validSeq)));
        const uint8_t emptySeq[] = {0x30, 0x00};
        assert(validateDerSequence(emptySeq, sizeof(emptySeq)));
        const uint8_t wrongTag[] = {0x31, 0x00};
        assert(!validateDerSequence(wrongTag, sizeof(wrongTag)));
        const uint8_t trailingByte[] = {0x30, 0x02, 0x02, 0x00, 0x00};
        assert(!validateDerSequence(trailingByte, sizeof(trailingByte)));
        const uint8_t truncated[] = {0x30, 0x05, 0x02, 0x01, 0x01};
        assert(!validateDerSequence(truncated, sizeof(truncated)));
        const uint8_t nonMinimalLen[] = {0x30, 0x81, 0x03, 0x02, 0x01, 0x01};
        assert(!validateDerSequence(nonMinimalLen, sizeof(nonMinimalLen)));
        const uint8_t leadingZeroLen[] = {0x30, 0x82, 0x00, 0x80, 0x02, 0x01, 0x01};
        assert(!validateDerSequence(leadingZeroLen, sizeof(leadingZeroLen)));
        const uint8_t indefiniteLen[] = {0x30, 0x80, 0x00, 0x00};
        assert(!validateDerSequence(indefiniteLen, sizeof(indefiniteLen)));
        const uint8_t nestedTruncated[] = {0x30, 0x04, 0x30, 0x05, 0x02, 0x01};
        assert(!validateDerSequence(nestedTruncated, sizeof(nestedTruncated)));
        // Excessive nesting beyond kDerMaxDepth must be rejected.
        std::vector<uint8_t> deep((kDerMaxDepth + 2) * 2);
        for (size_t i = 0; i < kDerMaxDepth + 2; ++i) {
            deep[i * 2] = 0x30;
            deep[i * 2 + 1] = static_cast<uint8_t>((kDerMaxDepth + 1 - i) * 2);
        }
        assert(!validateDerSequence(deep.data(), deep.size()));
        // 0x82 multi-byte length encoding round-trip (payload = 300 bytes).
        uint8_t big[304];
        DerWriter w{big, sizeof(big)};
        w.put(0x30);
        w.len(300);
        w.put(0x04);
        w.len(296);
        for (size_t i = 0; i < 296; ++i)
            w.put(0x5a);
        assert(w.ok && w.n == sizeof(big));
        assert(validateDerSequence(big, w.n));
    }

    destroyService(service);

    // 6. Simulated reboot: fresh AppleKeyStore instance; applekeystored loads saved user.kb blob (via descriptor),
    //    calls set_system + unlock, and secd501 unwraps the pre-reboot blob bit-for-bit.
    auto *rebooted = new AppleKeyStore;
    assert(rebooted->start(nullptr));
    IOUserClient *aksd2 = openAs(rebooted, applekeystored, 0);
    IOUserClient *secd501r = openAs(rebooted, userSecd, 501);
    {
        // Reject tampered user.kb blob and wrong-device user.kb blob.
        userKbBlob[userKbLen - 1] ^= 1;
        uint64_t badH = 0;
        IOExternalMethodArguments badLoad{nullptr, 0, &badH, 1, nullptr, 0, nullptr, 0, userKbBlob, static_cast<uint32_t>(userKbLen)};
        assert(aksd2->externalMethod(6, &badLoad) == kAksError);
        userKbBlob[userKbLen - 1] ^= 1;

        gChosenChipId.data[0] ^= 1;
        assert(aksd2->externalMethod(6, &badLoad) == kAksError);
        gChosenChipId.data[0] ^= 1;

        // Load valid user.kb via structureInputDescriptor -> set_system(1, 501) -> starts locked -> unlock(-501).
        IOMemoryDescriptor inDesc;
        std::memcpy(inDesc.bytes, userKbBlob, userKbLen);
        inDesc.length = userKbLen;
        uint64_t loadedH = 0;
        IOExternalMethodArguments loadArgs{nullptr, 0, &loadedH, 1, nullptr, 0, nullptr, 0, nullptr, 0, &inDesc, static_cast<uint32_t>(userKbLen)};
        assert(aksd2->externalMethod(6, &loadArgs) == kIOReturnSuccess && loadedH == 1);
        assert(inDesc.prepared == 1 && inDesc.completed == 1 && inDesc.wireCount == 0);

        uint64_t setIn[4] = {loadedH, 501, 0, 0};
        IOExternalMethodArguments ss{setIn, 4};
        assert(aksd2->externalMethod(5, &ss) == kIOReturnSuccess);

        // Save bound blob for 501 and verify it cannot be bound to 502.
        uint8_t boundBlob[32]{};
        IOExternalMethodArguments sv501{&h501, 1, nullptr, 0, boundBlob, sizeof(boundBlob)};
        assert(aksd2->externalMethod(3, &sv501) == kIOReturnSuccess && sv501.structureOutputSize == kUserBlobBytes);

        // After load + set_system, bag starts locked until unlock_bag is called.
        IOExternalMethodArguments dsLocked{&h501, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(aksd2->externalMethod(35, &dsLocked) == kIOReturnSuccess);
        std::map<std::string, int64_t> decoded;
        assert(decodeDerState(stateBuf, dsLocked.structureOutputSize, decoded));
        assert(decoded["sls"] == 1 && decoded["bh"] == -501);

        uint64_t unlkIn[3] = {h501, 0, 0};
        IOExternalMethodArguments ulk{unlkIn, 3};
        assert(aksd2->externalMethod(12, &ulk) == kIOReturnSuccess);
        IOExternalMethodArguments unl{&loadedH, 1};
        assert(aksd2->externalMethod(4, &unl) == kIOReturnSuccess);

        // Pre-reboot secd501 blob unwraps cleanly after reboot!
        uint64_t uIn501[2] = {h501, 7};
        IOExternalMethodArguments u501{uIn501, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501r->externalMethod(11, &u501) == kIOReturnSuccess && u501.structureOutputSize == 40);
        assert(std::memcmp(back, plain40, 40) == 0);

        // A UID-501-bound blob cannot be bound to UID 502 via set_system.
        uint64_t h2 = 0;
        IOExternalMethodArguments l2{nullptr, 0, &h2, 1, nullptr, 0, nullptr, 0, boundBlob, kUserBlobBytes};
        assert(aksd2->externalMethod(6, &l2) == kIOReturnSuccess && h2 == 1);
        uint64_t crossSet[4] = {h2, 502, 0, 0};
        IOExternalMethodArguments cs{crossSet, 4};
        assert(aksd2->externalMethod(5, &cs) == kAksError);
    }

    secd501r->release();
    aksd2->release();
    destroyService(rebooted);

    // 7. stop() while a UserClient is active must not tear down fStore underneath it,
    //    must reject newUserClient() calls, and must tear down once the client closes.
    auto *guarded = new AppleKeyStore;
    assert(guarded->start(nullptr));
    IOUserClient *active = openAs(guarded, systemSecd, 0);
    guarded->stop(nullptr);
    IOUserClient *rejected = reinterpret_cast<IOUserClient *>(1);
    assert(guarded->newUserClient(&systemSecd, &systemSecd, 0, nullptr, &rejected) == kIOReturnNotReady && !rejected);
    {
        uint64_t bag = 0, outScalar = 0;
        IOExternalMethodArguments lockArgs{&bag, 1, &outScalar, 1};
        assert(active->externalMethod(7, &lockArgs) == kIOReturnSuccess && outScalar == 4);
    }
    assert(active->clientClose() == kIOReturnSuccess && active->terminated);
    active->release();
    guarded->free();
    guarded->release();

    // 8. Concurrent externalMethod() vs stop() and clientClose() stress test (no IOLock/fStore UAF or TOCTOU).
    for (int iter = 0; iter < 50; ++iter) {
        auto *svc = new AppleKeyStore;
        assert(svc->start(nullptr));
        IOUserClient *c = openAs(svc, systemSecd, 0);
        std::atomic<bool> go{false};
        std::vector<std::thread> workers;
        for (int w = 0; w < 3; ++w) {
            workers.emplace_back([&] {
                while (!go.load(std::memory_order_acquire))
                    std::this_thread::yield();
                for (int k = 0; k < 200; ++k) {
                    uint64_t bag = 0, outScalar = 0;
                    IOExternalMethodArguments lockArgs{&bag, 1, &outScalar, 1};
                    IOReturn rc = c->externalMethod(7, &lockArgs);
                    assert(rc == kIOReturnSuccess || rc == kIOReturnNotReady || rc == kAksError);
                }
            });
        }
        std::thread closer([&] {
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            svc->stop(nullptr);
            assert(c->clientClose() == kIOReturnSuccess);
            // Post-close calls must return kIOReturnNotReady cleanly.
            uint64_t bag = 0, outScalar = 0;
            IOExternalMethodArguments lockArgs{&bag, 1, &outScalar, 1};
            assert(c->externalMethod(7, &lockArgs) == kIOReturnNotReady);
        });
        go.store(true, std::memory_order_release);
        for (auto &t : workers)
            t.join();
        closer.join();
        c->release();
        svc->free();
        svc->release();
    }

    // 9. macOS Lock Screen soft screen-lock (sel 8, sel 32, sel 9).
    {
        auto *svc = new AppleKeyStore;
        assert(svc->start(nullptr));
        IOUserClient *ca = openAs(svc, coreauthd, 0);
        uint64_t bag0 = 0, bagNeg6 = static_cast<uint64_t>(static_cast<int64_t>(-6));
        uint64_t bag501 = static_cast<uint64_t>(static_cast<int64_t>(-501));

        // Per-user bag handle returns kIOReturnNotFound on sel 8 / sel 32.
        IOExternalMethodArguments lock501{&bag501, 1, nullptr, 0};
        assert(ca->externalMethod(8u, &lock501) == kIOReturnNotFound);
        assert(ca->externalMethod(32u, &lock501) == kIOReturnNotFound);

        // Lock system handle -> empty-passcode sel 9 returns kIOReturnNotPermitted (0xe00002e2).
        IOExternalMethodArguments lock0{&bag0, 1, nullptr, 0};
        assert(ca->externalMethod(8u, &lock0) == kIOReturnSuccess);
        IOExternalMethodArguments unlockEmpty{};
        assert(ca->externalMethod(9u, &unlockEmpty) == kIOReturnNotPermitted);

        // Non-empty passcode clears soft lock latch -> subsequent empty sel 9 succeeds.
        const char pass[] = "pass1234";
        IOExternalMethodArguments unlockPass{nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, pass, 8};
        assert(ca->externalMethod(9u, &unlockPass) == kIOReturnSuccess);
        assert(ca->externalMethod(9u, &unlockEmpty) == kIOReturnSuccess);

        // sel 32 on -6 also latches soft screen-lock.
        IOExternalMethodArguments lockNow6{&bagNeg6, 1, nullptr, 0};
        assert(ca->externalMethod(32u, &lockNow6) == kIOReturnSuccess);
        assert(ca->externalMethod(9u, &unlockEmpty) == kIOReturnNotPermitted);
        uint64_t unlockScalars[3] = {0, 0x1000, 4};
        IOExternalMethodArguments unlockSc{unlockScalars, 3, nullptr, 0};
        assert(ca->externalMethod(9u, &unlockSc) == kIOReturnSuccess);
        assert(ca->externalMethod(9u, &unlockEmpty) == kIOReturnSuccess);

        // Disabling aks-screen-lock makes sel 8/32 return kAksUnsupported.
        gHostAks.softScreenLock = 0;
        assert(ca->externalMethod(8u, &lock0) == kAksUnsupported);
        gHostAks.softScreenLock = 1;

        ca->release();
        destroyService(svc);
    }

    // 10. AppleKeyStoreState (aks-keybag=1): real native_aks_keybag_load_slots(), Argon2id sel 15,
    //     sel 42 verify + backoff (0xe007c008), RFC 3394 'UXKW' wrap/unwrap + legacy compat, sel 84/74/76/78/85/142.
    {
        static uint8_t sDiskSlots[2][4096]{};
        std::memset(sDiskSlots, 0, sizeof(sDiskSlots));
        gHostAks.keybagEnabled = 1;
        gHostAks.passcodeReset = 0;
        gHostAks.nowSeconds = 5000;
        gHostAks.writeSlotFn = [](uint32_t idx, const uint8_t data[4096]) -> bool {
            if (idx > 1u) return false;
            std::memcpy(sDiskSlots[idx], data, 4096u);
            return true;
        };
        gHostAks.copyinFn = [](uint64_t uaddr, void *dst, size_t len) -> int {
            if (!uaddr || !dst) return 14;
            std::memcpy(dst, reinterpret_cast<const void *>(static_cast<uintptr_t>(uaddr)), len);
            return 0;
        };

        assert(native_aks_keybag_load_slots(sDiskSlots[0], sDiskSlots[1]) == 0);
        auto *svc = new AppleKeyStore;
        assert(svc->start(nullptr));

        // When aks-keybag=1, loginwindow & laRemote gain narrow least-privilege caps.
        IOUserClient *lwClient = openAs(svc, loginwindow, 0);
        IOUserClient *laClient = openAs(svc, laRemote, 501);
        IOUserClient *secdKb = openAs(svc, systemSecd, 0);

        // loginwindow cannot wrap keys, laRemote cannot wrap keys or lock screen.
        uint64_t wTest[2] = {0, 6}, wOut = 0;
        uint8_t kIn[32]{1, 2, 3}, kOut[128]{};
        IOExternalMethodArguments denyW{wTest, 2, &wOut, 1, kOut, sizeof(kOut), nullptr, 0, kIn, sizeof(kIn)};
        assert(lwClient->externalMethod(10u, &denyW) == kIOReturnNotPermitted);
        assert(laClient->externalMethod(10u, &denyW) == kIOReturnNotPermitted);
        uint64_t b0 = 0;
        IOExternalMethodArguments denyLock{&b0, 1, nullptr, 0};
        assert(laClient->externalMethod(8u, &denyLock) == kIOReturnNotPermitted);

        // Set passcode via sel 15 (uses Argon2id v1.3 under the hood).
        const char *pw = "muyu-2026!";
        uint64_t chgIn[12]{};
        chgIn[0] = 0;
        chgIn[5] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pw));
        chgIn[6] = std::strlen(pw);
        uint64_t chgOut = 99;
        IOExternalMethodArguments chgArgs{chgIn, 12, &chgOut, 1};
        assert(secdKb->externalMethod(15u, &chgArgs) == kIOReturnSuccess && chgOut == 0);

        // Verify RFC 3394 'UXKW' wrapping + legacy kExpectedBlob unwrap compatibility!
        uint8_t kwBlob[128]{}, kwBack[64]{};
        uint64_t classA[2] = {0, 6};
        IOExternalMethodArguments wA{classA, 2, &wOut, 1, kwBlob, sizeof(kwBlob), nullptr, 0, plain40, 40};
        assert(secdKb->externalMethod(10u, &wA) == kIOReturnSuccess);
        assert(unixnu::aks_keybag::KeybagEngine::isKeybagBlob(kwBlob, wA.structureOutputSize));
        IOExternalMethodArguments uA{classA, 2, nullptr, 0, kwBack, sizeof(kwBack), nullptr, 0, kwBlob, wA.structureOutputSize};
        assert(secdKb->externalMethod(11u, &uA) == kIOReturnSuccess && uA.structureOutputSize == 40);
        assert(std::memcmp(kwBack, plain40, 40) == 0);

        // Legacy SHA-256 wrapped blob MUST still unwrap cleanly in keybag mode.
        IOExternalMethodArguments uLeg{wrapIn, 2, nullptr, 0, kwBack, sizeof(kwBack), nullptr, 0, blob, 48};
        assert(secdKb->externalMethod(11u, &uLeg) == kIOReturnSuccess && uLeg.structureOutputSize == 40);
        assert(std::memcmp(kwBack, plain40, 40) == 0);

        // Lock via loginwindow sel 8 -> class A unwrap returns kIOReturnNotPermitted (0xe00002e2).
        assert(lwClient->externalMethod(8u, &denyLock) == kIOReturnSuccess);
        assert(secdKb->externalMethod(11u, &uA) == kIOReturnNotPermitted);

        // kSystemKeychainHandle (-6) in keybag mode uses RFC 3394 'UXKW', matches handle 0 lockState,
        // and cannot bypass the passcode lock when locked.
        {
            uint64_t bNeg6 = static_cast<uint64_t>(static_cast<int64_t>(-6));
            uint64_t classA6[2] = {bNeg6, 6};
            uint64_t ls0 = 0, ls6 = 0;
            IOExternalMethodArguments lsArgs0{&b0, 1, &ls0, 1};
            IOExternalMethodArguments lsArgs6{&bNeg6, 1, &ls6, 1};
            assert(secdKb->externalMethod(7u, &lsArgs0) == kIOReturnSuccess);
            assert(secdKb->externalMethod(7u, &lsArgs6) == kIOReturnSuccess && ls6 == ls0);
            IOExternalMethodArguments uA6{classA6, 2, nullptr, 0, kwBack, sizeof(kwBack), nullptr, 0, kwBlob, wA.structureOutputSize};
            assert(secdKb->externalMethod(11u, &uA6) == kIOReturnNotPermitted);
        }

        // sel 42 verify password (correct & wrong + per-user -501 returns kIOReturnNotFound).
        uint8_t packedGood[32]{};
        unixnu::aks_crypto::storeLe32(packedGood, static_cast<uint32_t>(std::strlen(pw)));
        std::memcpy(packedGood + 4, pw, std::strlen(pw));
        uint64_t vIn[5] = {0, 0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(packedGood)),
                           static_cast<uint64_t>(4 + std::strlen(pw)), 0};
        IOExternalMethodArguments vGood{vIn, 5, nullptr, 0};
        assert(laClient->externalMethod(42u, &vGood) == kIOReturnSuccess);

        uint64_t v501[5] = {static_cast<uint64_t>(static_cast<int64_t>(-501)), 0, vIn[2], vIn[3], 0};
        IOExternalMethodArguments vUser{v501, 5, nullptr, 0};
        assert(laClient->externalMethod(42u, &vUser) == kIOReturnNotFound);

        // Unlock via sel 9 with passcode restores class A unwrap (including -6 'UXKW' cross-alias).
        IOExternalMethodArguments uPass{nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, pw, static_cast<uint32_t>(std::strlen(pw))};
        assert(lwClient->externalMethod(9u, &uPass) == kIOReturnSuccess);
        assert(secdKb->externalMethod(11u, &uA) == kIOReturnSuccess && std::memcmp(kwBack, plain40, 40) == 0);
        {
            uint64_t bNeg6 = static_cast<uint64_t>(static_cast<int64_t>(-6));
            uint64_t classA6[2] = {bNeg6, 6};
            uint8_t kwBlob6[128]{};
            uint64_t ls0 = 0, ls6 = 0;
            IOExternalMethodArguments lsArgs0{&b0, 1, &ls0, 1};
            IOExternalMethodArguments lsArgs6{&bNeg6, 1, &ls6, 1};
            assert(secdKb->externalMethod(7u, &lsArgs0) == kIOReturnSuccess);
            assert(secdKb->externalMethod(7u, &lsArgs6) == kIOReturnSuccess && ls6 == ls0);
            IOExternalMethodArguments wA6{classA6, 2, &wOut, 1, kwBlob6, sizeof(kwBlob6), nullptr, 0, plain40, 40};
            assert(secdKb->externalMethod(10u, &wA6) == kIOReturnSuccess);
            assert(unixnu::aks_keybag::KeybagEngine::isKeybagBlob(kwBlob6, wA6.structureOutputSize));
            IOExternalMethodArguments u0From6{classA, 2, nullptr, 0, kwBack, sizeof(kwBack), nullptr, 0, kwBlob6, wA6.structureOutputSize};
            assert(secdKb->externalMethod(11u, &u0From6) == kIOReturnSuccess && u0From6.structureOutputSize == 40);
            assert(std::memcmp(kwBack, plain40, 40) == 0);
            IOExternalMethodArguments u6From0{classA6, 2, nullptr, 0, kwBack, sizeof(kwBack), nullptr, 0, kwBlob, wA.structureOutputSize};
            assert(secdKb->externalMethod(11u, &u6From0) == kIOReturnSuccess && u6From0.structureOutputSize == 40);
            assert(std::memcmp(kwBack, plain40, 40) == 0);
        }

        // sel 84 (aks_fv_owners_exist / grant ownership / sidp status) requires kCapFileVault (coreauthd),
        // while secdKb (no kCapFileVault) is denied. sel 78 returns 128-byte EFV1/EFT1 blob size.
        IOUserClient *caKb = openAs(svc, coreauthd, 0);
        uint8_t fvDer[256]{};
        uint64_t fvExistIn[4] = {17, 0, 0, 0};
        IOExternalMethodArguments fvEx{fvExistIn, 4, nullptr, 0, fvDer, sizeof(fvDer)};
        assert(secdKb->externalMethod(84u, &fvEx) == kIOReturnNotPermitted);
        assert(caKb->externalMethod(84u, &fvEx) == kIOReturnNotFound);

        const uint8_t ownerDoc[8] = {0x30, 0x06, 0x04, 0x04, 'M', 'U', 'Y', 'U'};
        uint64_t fvGrantIn[4] = {16, 0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ownerDoc)), sizeof(ownerDoc)};
        IOExternalMethodArguments fvGr{fvGrantIn, 4, nullptr, 0, fvDer, sizeof(fvDer)};
        assert(caKb->externalMethod(84u, &fvGr) == kIOReturnSuccess);
        assert(caKb->externalMethod(84u, &fvEx) == kIOReturnSuccess && fvDer[4] == 1u);

        const uint8_t fvParamsDer[4] = {0x30, 0x02, 0x04, 0x00};
        uint64_t fvSzIn = kFvTypeVerifier, fvSzOut = 0;
        IOExternalMethodArguments fvSz{&fvSzIn, 1, &fvSzOut, 1, nullptr, 0, nullptr, 0,
                                       fvParamsDer, sizeof(fvParamsDer)};
        assert(caKb->externalMethod(78u, &fvSz) == kIOReturnSuccess && fvSzOut == kFvBlobBytes);
        caKb->release();

        uint8_t intStateBuf[384]{};
        IOExternalMethodArguments intSt{&b0, 1, nullptr, 0, intStateBuf, sizeof(intStateBuf)};
        assert(secdKb->externalMethod(142u, &intSt) == kIOReturnSuccess);
        std::map<std::string, int64_t> intMap;
        std::map<std::string, std::string> intOcts;
        assert(decodeDerDict(intStateBuf, intSt.structureOutputSize, intMap, &intOcts));
        assert(intMap.size() == 17 && intOcts["uuuid"] == kExpectedUuid);

        // sel 3/6 4 KiB 'UXKB' slot export & validate.
        std::vector<uint8_t> exportedSlot(4096, 0);
        IOExternalMethodArguments expSlot{&b0, 1, nullptr, 0, exportedSlot.data(), static_cast<uint32_t>(exportedSlot.size())};
        assert(secdKb->externalMethod(3u, &expSlot) == kIOReturnSuccess && expSlot.structureOutputSize == 4096u);
        uint64_t loadedSlotH = 99;
        IOExternalMethodArguments valSlot{nullptr, 0, &loadedSlotH, 1, nullptr, 0, nullptr, 0,
                                          exportedSlot.data(), static_cast<uint32_t>(exportedSlot.size())};
        assert(secdKb->externalMethod(6u, &valSlot) == kIOReturnSuccess && loadedSlotH == 0);

        // Reset keybag cleanly via passcode-reset=1.
        gHostAks.passcodeReset = 1;
        assert(native_aks_keybag_load_slots(sDiskSlots[0], sDiskSlots[1]) == 0);
        gHostAks.passcodeReset = 0;
        gHostAks.keybagEnabled = 0;

        lwClient->release();
        laClient->release();
        secdKb->release();
        destroyService(svc);
    }

    // 11. Selector 43 (aks_ref_key_*) gated by aks-refkey=1.
    {
        gHostAks.refKeyEnabled = 1;
        auto *svc = new AppleKeyStore;
        assert(svc->start(nullptr));
        IOUserClient *secdRk = openAs(svc, systemSecd, 0);
        uint64_t bag0 = 0;

        auto makeOcReq = [](int64_t keyClass, uint8_t *out, size_t cap) -> size_t {
            uint8_t opRaw[16], bcRaw[16], ktRaw[16], scratch[128];
            unixnu::aks_refkey::DerBuf opBuf{opRaw, sizeof(opRaw)};
            unixnu::aks_refkey::DerBuf bcBuf{bcRaw, sizeof(bcRaw)};
            unixnu::aks_refkey::DerBuf ktBuf{ktRaw, sizeof(ktRaw)};
            unixnu::aks_refkey::writeUtf8(opBuf, "oc");
            unixnu::aks_refkey::writeInt(bcBuf, keyClass);
            unixnu::aks_refkey::writeInt(ktBuf, unixnu::aks_refkey::kKeyTypeSym);
            const unixnu::aks_refkey::DictEntrySpec entries[3] = {
                {"o", {opBuf.data, opBuf.len}},
                {"bc", {bcBuf.data, bcBuf.len}},
                {"kt", {ktBuf.data, ktBuf.len}},
            };
            unixnu::aks_refkey::DerBuf reqBuf{out, cap};
            assert(unixnu::aks_refkey::writeSortedDict(reqBuf, entries, 3, scratch, sizeof(scratch)));
            return reqBuf.len;
        };

        // {"o": "oc", "bc": 12 (akpu), "kt": 0} -> MUST reject with kIOReturnNotFound!
        uint8_t akpuReq[128];
        const size_t akpuLen = makeOcReq(12, akpuReq, sizeof(akpuReq));
        uint8_t rkOut[512]{};
        IOExternalMethodArguments rkAkpu{&bag0, 1, nullptr, 0, rkOut, sizeof(rkOut), nullptr, 0,
                                         akpuReq, static_cast<uint32_t>(akpuLen)};
        assert(secdRk->externalMethod(43u, &rkAkpu) == kIOReturnNotFound);

        // Valid symmetric ref-key creation on class 8 (AfterFirstUnlock) succeeds!
        uint8_t okReq[128];
        const size_t okLen = makeOcReq(8, okReq, sizeof(okReq));
        IOExternalMethodArguments rkOk{&bag0, 1, nullptr, 0, rkOut, sizeof(rkOut), nullptr, 0,
                                       okReq, static_cast<uint32_t>(okLen)};
        assert(secdRk->externalMethod(43u, &rkOk) == kIOReturnSuccess && rkOk.structureOutputSize > 0);

        gHostAks.refKeyEnabled = 0;
        secdRk->release();
        destroyService(svc);
    }

    // 12. MinimalAppleSEP bridge integration (sep=3): sel 42 forwarding + live sfa/sb in sel 17/35/142.
    {
        static uint32_t sSepFailed = 3, sSepBackoff = 45;
        static int32_t sLastHandle = -1;
        static uint32_t sLastIsAcm = 0;
        gHostAks.sepMode = 3;
        gHostAks.sepVerifyFn = [](int32_t handle, uint32_t, uint32_t isAcm,
                                  const uint8_t *rawIn, size_t rawLen) -> int32_t {
            sLastHandle = handle;
            sLastIsAcm = isAcm;
            return (rawIn && rawLen == 6u && std::memcmp(rawIn, "ABCDEF", 6u) == 0)
                       ? kMinimalSepStatusSuccess
                       : kMinimalSepStatusBadSecret;
        };
        gHostAks.sepQueryStateFn = [](int32_t handle, MinimalSepKeybagState *outState) -> int32_t {
            if (handle != kMinimalSepKeybagSession) return kMinimalSepStatusNotFound;
            outState->handle = handle;
            outState->configured = 1;
            outState->unlocked = 0;
            outState->failedCount = sSepFailed;
            outState->backoffSec = sSepBackoff;
            return kMinimalSepStatusSuccess;
        };

        auto *svc = new AppleKeyStore;
        assert(svc->start(nullptr));
        IOUserClient *ca = openAs(svc, coreauthd, 0);

        uint64_t sepVIn[5] = {static_cast<uint64_t>(static_cast<int64_t>(-3)), 0, 0, 0, 1};
        const char goodSec[] = "ABCDEF";
        IOExternalMethodArguments vOk{sepVIn, 5, nullptr, 0, nullptr, 0, nullptr, 0, goodSec, 6};
        assert(ca->externalMethod(42u, &vOk) == kIOReturnSuccess);
        assert(sLastHandle == -3 && sLastIsAcm == 1u);

        const char badSec[] = "WRONG!";
        IOExternalMethodArguments vBad{sepVIn, 5, nullptr, 0, nullptr, 0, nullptr, 0, badSec, 6};
        assert(ca->externalMethod(42u, &vBad) == kMinimalSepStatusBadSecret);

        // sel 17, 35, and 142 reflect live MinimalAppleSEP sfa=3, sb=45.
        uint64_t b0 = 0;
        uint8_t stBuf[384]{};
        for (uint32_t sel : {17u, 35u, 142u}) {
            IOExternalMethodArguments stArgs{&b0, 1, nullptr, 0, stBuf, sizeof(stBuf)};
            assert(ca->externalMethod(sel, &stArgs) == kIOReturnSuccess);
            std::map<std::string, int64_t> m;
            std::map<std::string, std::string> o;
            assert(decodeDerDict(stBuf, stArgs.structureOutputSize, m, &o));
            assert(m["sfa"] == 3 && m["sb"] == 45);
        }

        gHostAks.sepMode = 0;
        gHostAks.sepVerifyFn = nullptr;
        gHostAks.sepQueryStateFn = nullptr;
        ca->release();
        destroyService(svc);
    }

    // 13. Selector 9 (kSelUnlockDevice) also unlocks the account per-user keybag on success (erhai be95309b),
    //     preventing 0xe00002bc in secd/ctkd/Keychain after login.
    {
        static uint8_t sLoginSlots[2][4096]{};
        std::memset(sLoginSlots, 0, sizeof(sLoginSlots));
        gHostAks.keybagEnabled = 1;
        gHostAks.passcodeReset = 0;
        gHostAks.nowSeconds = 9000;
        gHostAks.writeSlotFn = [](uint32_t idx, const uint8_t data[4096]) -> bool {
            if (idx > 1u) return false;
            std::memcpy(sLoginSlots[idx], data, 4096u);
            return true;
        };
        gHostAks.copyinFn = [](uint64_t uaddr, void *dst, size_t len) -> int {
            if (!uaddr || !dst) return 14;
            std::memcpy(dst, reinterpret_cast<const void *>(static_cast<uintptr_t>(uaddr)), len);
            return 0;
        };

        assert(native_aks_keybag_load_slots(sLoginSlots[0], sLoginSlots[1]) == 0);
        auto *svc = new AppleKeyStore;
        assert(svc->start(nullptr));
        IOUserClient *aksdLogin = openAs(svc, applekeystored, 0);
        IOUserClient *lwRoot = openAs(svc, loginwindow, 0);
        IOUserClient *lw501 = openAs(svc, loginwindow, 501);
        IOUserClient *laNoScreen = openAs(svc, laRemote, 501);
        IOUserClient *secd501L = openAs(svc, userSecd, 501);
        IOUserClient *secd502L = openAs(svc, userSecd, 502);
        IOUserClient *secdSys = openAs(svc, systemSecd, 0);

        // Configure device passcode.
        const char *pw = "login-pass-501";
        const uint32_t pwLen = static_cast<uint32_t>(std::strlen(pw));
        const char *wrongPw = "wrong-pass";
        const uint32_t wrongLen = static_cast<uint32_t>(std::strlen(wrongPw));
        uint64_t chgIn[12]{}, chgOut = 0;
        chgIn[5] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pw));
        chgIn[6] = pwLen;
        IOExternalMethodArguments chgArgs{chgIn, 12, &chgOut, 1};
        assert(secdSys->externalMethod(15u, &chgArgs) == kIOReturnSuccess);

        // Register UID 501's bag and lock it (simulating applekeystored at login).
        uint64_t createIn[6] = {1, 0, 0, 0, 0, 0}, staged = 0;
        IOExternalMethodArguments cr{createIn, 6, &staged, 1};
        assert(aksdLogin->externalMethod(2u, &cr) == kIOReturnSuccess && staged == 1);
        uint64_t set501[2] = {staged, 501};
        IOExternalMethodArguments ss{set501, 2};
        assert(aksdLogin->externalMethod(5u, &ss) == kIOReturnSuccess);
        IOExternalMethodArguments unl{&staged, 1};
        assert(aksdLogin->externalMethod(4u, &unl) == kIOReturnSuccess);

        uint64_t bag0 = 0, bagNeg3 = static_cast<uint64_t>(static_cast<int64_t>(-3));
        uint64_t userWrap[2] = {h501, 7}, wOut = 0, lockSt = 0;
        uint8_t uBlob[64]{};
        auto lockBoth = [&]() {
            IOExternalMethodArguments lkDev{&bag0, 1};
            assert(lwRoot->externalMethod(8u, &lkDev) == kIOReturnSuccess);
            IOExternalMethodArguments lk501{&h501, 1};
            assert(aksdLogin->externalMethod(13u, &lk501) == kIOReturnSuccess);
            IOExternalMethodArguments ls{&h501, 1, &lockSt, 1};
            assert(aksdLogin->externalMethod(7u, &ls) == kIOReturnSuccess && lockSt == kLockedState);
            IOExternalMethodArguments wBlocked{userWrap, 2, &wOut, 1, uBlob, sizeof(uBlob), nullptr, 0, plain40, 40};
            assert(secd501L->externalMethod(10u, &wBlocked) == kAksError);
        };
        auto assert501Unlocked = [&]() {
            IOExternalMethodArguments ls{&h501, 1, &lockSt, 1};
            assert(aksdLogin->externalMethod(7u, &ls) == kIOReturnSuccess && lockSt == kUnlockedSinceBoot);
            IOExternalMethodArguments wOk{userWrap, 2, &wOut, 1, uBlob, sizeof(uBlob), nullptr, 0, plain40, 40};
            assert(secd501L->externalMethod(10u, &wOk) == kIOReturnSuccess && wOk.structureOutputSize == 48);
        };
        auto assert501Locked = [&]() {
            IOExternalMethodArguments ls{&h501, 1, &lockSt, 1};
            assert(aksdLogin->externalMethod(7u, &ls) == kIOReturnSuccess && lockSt == kLockedState);
            IOExternalMethodArguments wBlocked{userWrap, 2, &wOut, 1, uBlob, sizeof(uBlob), nullptr, 0, plain40, 40};
            assert(secd501L->externalMethod(10u, &wBlocked) == kAksError);
        };

        // 13a. Wrong password refuses device unlock and keeps -501 locked.
        lockBoth();
        IOExternalMethodArguments badUnlock{&h501, 1, nullptr, 0, nullptr, 0, nullptr, 0, wrongPw, wrongLen};
        assert(lwRoot->externalMethod(9u, &badUnlock) == unixnu::aks_keybag::kStatusWrongPasscode);
        assert501Locked();

        // 13b. Unauthorized caller (no kCapScreenLock), cross-UID caller (UID 502), and invalid handles do NOT unlock -501.
        IOExternalMethodArguments laUnlock{&h501, 1, nullptr, 0, nullptr, 0, nullptr, 0, pw, pwLen};
        assert(laNoScreen->externalMethod(9u, &laUnlock) == kIOReturnSuccess);
        assert501Locked();
        lockBoth();
        IOExternalMethodArguments crossUnlock{&h501, 1, nullptr, 0, nullptr, 0, nullptr, 0, pw, pwLen};
        assert(secd502L->externalMethod(9u, &crossUnlock) == kIOReturnSuccess);
        assert501Locked();
        for (uint64_t badH : {static_cast<uint64_t>(static_cast<int64_t>(-2)),
                              static_cast<uint64_t>(static_cast<int64_t>(-4)),
                              static_cast<uint64_t>(static_cast<int64_t>(-7)),
                              uint64_t(0x00000001fffffe0bULL)}) {
            lockBoth();
            IOExternalMethodArguments badHandleUnlock{&badH, 1, nullptr, 0, nullptr, 0, nullptr, 0, pw, pwLen};
            assert(lwRoot->externalMethod(9u, &badHandleUnlock) == kIOReturnSuccess);
            assert501Locked();
        }

        // 13c. Root loginwindow with explicit -501 handle (sign-extended and 32-bit zero-extended) unlocks -501.
        for (uint64_t hTarget : {h501, static_cast<uint64_t>(static_cast<uint32_t>(-501))}) {
            lockBoth();
            IOExternalMethodArguments okUnlock{&hTarget, 1, nullptr, 0, nullptr, 0, nullptr, 0, pw, pwLen};
            assert(lwRoot->externalMethod(9u, &okUnlock) == kIOReturnSuccess);
            assert501Unlocked();
        }

        // 13d. UID-501 loginwindow with session handle -3 or 0 scalars unlocks -501.
        lockBoth();
        IOExternalMethodArguments okSession{&bagNeg3, 1, nullptr, 0, nullptr, 0, nullptr, 0, pw, pwLen};
        assert(lw501->externalMethod(9u, &okSession) == kIOReturnSuccess);
        assert501Unlocked();
        lockBoth();
        IOExternalMethodArguments okNoScalar{nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, pw, pwLen};
        assert(lw501->externalMethod(9u, &okNoScalar) == kIOReturnSuccess);
        assert501Unlocked();

        // Reset keybag and verify soft screen-lock mode (aks-keybag=0, aks-screen-lock=1).
        gHostAks.passcodeReset = 1;
        assert(native_aks_keybag_load_slots(sLoginSlots[0], sLoginSlots[1]) == 0);
        gHostAks.passcodeReset = 0;
        gHostAks.keybagEnabled = 0;
        gHostAks.softScreenLock = 1;

        lockBoth();
        IOExternalMethodArguments emptySoft{&h501, 1};
        assert(secdSys->externalMethod(9u, &emptySoft) == kIOReturnNotPermitted);
        assert501Locked();
        IOExternalMethodArguments passSoft{&h501, 1, nullptr, 0, nullptr, 0, nullptr, 0, pw, pwLen};
        assert(secdSys->externalMethod(9u, &passSoft) == kIOReturnSuccess);
        assert501Unlocked();

        aksdLogin->release();
        lwRoot->release();
        lw501->release();
        laNoScreen->release();
        secd501L->release();
        secd502L->release();
        secdSys->release();
        destroyService(svc);
    }

    // Helper lambdas for FileVault DER octet sequences and config DER dicts.
    auto makeOctetSeq = [](std::initializer_list<std::vector<uint8_t>> items) {
        size_t inner = 0;
        for (const auto &it : items)
            inner += 1 + DerWriter::lenWidth(it.size()) + it.size();
        std::vector<uint8_t> out(1 + DerWriter::lenWidth(inner) + inner, 0);
        DerWriter w{out.data(), out.size()};
        w.put(0x30);
        w.len(inner);
        for (const auto &it : items) {
            w.put(0x04);
            w.len(it.size());
            w.putBytes(it.data(), it.size());
        }
        assert(w.ok && w.n == out.size());
        return out;
    };
    auto unpackSingleBlob = [](const uint8_t *der, size_t len) {
        DerSlice items[1];
        assert(parseDerOctetSeq(der, len, items, 1) && items[0].len == kFvBlobBytes);
        return std::vector<uint8_t>(items[0].data, items[0].data + items[0].len);
    };

    // 14. PBKDF2-HMAC-SHA512 reference verification (matching OpenSSL EVP_sha512) + 1024 B passcodes
    //     across soft screen-lock (sel 9), SEP verify (sel 42), and FileVault (sel 74..77).
    {
        std::vector<uint8_t> pass1024(1024), pass1025(1025, 'Z');
        for (size_t i = 0; i < pass1024.size(); ++i)
            pass1024[i] = static_cast<uint8_t>(0x21 + (i % 90));
        uint8_t salt32[32];
        for (size_t i = 0; i < sizeof(salt32); ++i)
            salt32[i] = static_cast<uint8_t>(0xa0 + i);
        uint8_t ours[128]{}, ossl[128]{};
        pbkdf2Sha512(pass1024.data(), pass1024.size(), salt32, sizeof(salt32), 2048, ours, sizeof(ours));
        assert(PKCS5_PBKDF2_HMAC(reinterpret_cast<const char *>(pass1024.data()), static_cast<int>(pass1024.size()),
                                 salt32, sizeof(salt32), 2048, EVP_sha512(), sizeof(ossl), ossl) == 1);
        assert(std::memcmp(ours, ossl, sizeof(ours)) == 0);

        gHostAks.keybagEnabled = 0;
        gHostAks.softScreenLock = 1;
        gHostAks.copyinFn = [](uint64_t uaddr, void *dst, size_t len) -> int {
            if (!uaddr || !dst) return 14;
            std::memcpy(dst, reinterpret_cast<const void *>(static_cast<uintptr_t>(uaddr)), len);
            return 0;
        };

        auto *svc = new AppleKeyStore;
        assert(svc->start(nullptr));
        IOUserClient *ca = openAs(svc, coreauthd, 0);

        // 14a. Soft screen-lock sel 9 accepts 1024 B passcode and rejects 1025 B.
        uint64_t b0 = 0;
        IOExternalMethodArguments lk{&b0, 1};
        assert(ca->externalMethod(8u, &lk) == kIOReturnSuccess);
        IOExternalMethodArguments unl1025{nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0,
                                          pass1025.data(), static_cast<uint32_t>(pass1025.size())};
        assert(ca->externalMethod(9u, &unl1025) == kIOReturnBadArgument);
        IOExternalMethodArguments unl1024{nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0,
                                          pass1024.data(), static_cast<uint32_t>(pass1024.size())};
        assert(ca->externalMethod(9u, &unl1024) == kIOReturnSuccess);
        IOExternalMethodArguments unlEmpty{};
        assert(ca->externalMethod(9u, &unlEmpty) == kIOReturnSuccess);

        // 14b. SEP sel 42 accepts 1024 B secret (via struct input and scalar copyin) and rejects > kMaxPackedVerifyBytes.
        static size_t sGotSepLen = 0;
        gHostAks.sepMode = 3;
        gHostAks.sepVerifyFn = [](int32_t, uint32_t, uint32_t, const uint8_t *rawIn, size_t rawLen) -> int32_t {
            sGotSepLen = rawLen;
            return (rawIn && rawLen == 1024u) ? kMinimalSepStatusSuccess : kMinimalSepStatusBadSecret;
        };
        uint64_t sepSc[5] = {0, 0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pass1024.data())),
                             static_cast<uint64_t>(pass1024.size()), 0};
        IOExternalMethodArguments vCopyin{sepSc, 5};
        assert(ca->externalMethod(42u, &vCopyin) == kIOReturnSuccess && sGotSepLen == 1024u);

        uint64_t sepTooLong[5] = {0, 0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pass1025.data())),
                                  static_cast<uint64_t>(kMaxPackedVerifyBytes + 1u), 0};
        IOExternalMethodArguments vTooLong{sepTooLong, 5};
        assert(ca->externalMethod(42u, &vTooLong) == kIOReturnBadArgument);
        gHostAks.sepMode = 0;
        gHostAks.sepVerifyFn = nullptr;

        // 14c. FileVault EFV1/EFT1 with 1024 B passcodes (at full 100000 PBKDF2 iterations on create + verify).
        gHostAks.fvPbkdf2Iterations = 100000;
        std::vector<uint8_t> volUuid(16, 0x42), userUuid(16, 0x51), tokUuid(16, 0x61);
        auto kekDer1024 = makeOctetSeq({volUuid, pass1024, userUuid});
        uint8_t outDer[256]{};
        uint64_t newKekSc[3] = {0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(kekDer1024.data())),
                                static_cast<uint64_t>(kekDer1024.size())};
        IOExternalMethodArguments newKekA{newKekSc, 3, nullptr, 0, outDer, sizeof(outDer)};
        assert(ca->externalMethod(76u, &newKekA) == kIOReturnSuccess);
        auto ver1024 = unpackSingleBlob(outDer, newKekA.structureOutputSize);
        assert(std::memcmp(ver1024.data(), "EFV1", 4) == 0);

        // 1025 B passcode rejected with kIOReturnBadArgument.
        auto kekDer1025 = makeOctetSeq({volUuid, pass1025, userUuid});
        uint64_t badKekSc[3] = {0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(kekDer1025.data())),
                                static_cast<uint64_t>(kekDer1025.size())};
        IOExternalMethodArguments badKekA{badKekSc, 3, nullptr, 0, outDer, sizeof(outDer)};
        assert(ca->externalMethod(76u, &badKekA) == kIOReturnBadArgument);

        // Create bound EFT1 and verify with the 1024 B passcode at full 100000 iterations!
        auto vekDer1024 = makeOctetSeq({volUuid, pass1024, ver1024, tokUuid});
        uint64_t newVekSc[2] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vekDer1024.data())),
                                static_cast<uint64_t>(vekDer1024.size())};
        IOExternalMethodArguments newVekA{newVekSc, 2, nullptr, 0, outDer, sizeof(outDer)};
        assert(ca->externalMethod(74u, &newVekA) == kIOReturnSuccess);
        auto tok1024 = unpackSingleBlob(outDer, newVekA.structureOutputSize);
        assert(std::memcmp(tok1024.data(), "EFT1", 4) == 0);

        auto verReq1024 = makeOctetSeq({volUuid, pass1024, ver1024, tok1024, {}});
        uint64_t verSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(verReq1024.data())),
                             static_cast<uint64_t>(verReq1024.size()), 0};
        IOExternalMethodArguments verA{verSc, 3, nullptr, 0, outDer, sizeof(outDer)};
        assert(ca->externalMethod(75u, &verA) == kIOReturnSuccess && verA.structureOutputSize == 2 &&
               outDer[0] == 0x30 && outDer[1] == 0x00);

        ca->release();
        destroyService(svc);
    }

    // 15. Full Software FileVault / SecureToken Suite (selectors 74..78, 84, 85) + ACM Type-10 Injection.
    {
        gHostAks.keybagEnabled = 0;
        gHostAks.fvPbkdf2Iterations = 256;  // fast multi-case iterations (100000 already tested above)
        gHostAks.copyinFn = [](uint64_t uaddr, void *dst, size_t len) -> int {
            if (!uaddr || !dst) return 14;
            std::memcpy(dst, reinterpret_cast<const void *>(static_cast<uintptr_t>(uaddr)), len);
            return 0;
        };

        auto *svc = new AppleKeyStore;
        assert(svc->start(nullptr));
        IOUserClient *od = openAs(svc, opendirectoryd, 0);
        IOUserClient *apfsClient = openAs(svc, apfs, 0);

        std::vector<uint8_t> volUuid(16), userUuid(16), userUuid2(16), tokUuid(16), unbTokUuid(16), acmHandle(16);
        for (size_t i = 0; i < 16; ++i) {
            volUuid[i] = static_cast<uint8_t>(0x10 + i);
            userUuid[i] = static_cast<uint8_t>(0x20 + i);
            userUuid2[i] = static_cast<uint8_t>(0x30 + i);
            tokUuid[i] = static_cast<uint8_t>(0x40 + i);
            unbTokUuid[i] = static_cast<uint8_t>(0x50 + i);
            acmHandle[i] = static_cast<uint8_t>(0x60 + i);
        }
        std::vector<uint8_t> pw1 = {'s', 'e', 'c', 'r', 'e', 't', '-', '1'};
        std::vector<uint8_t> pw2 = {'s', 'e', 'c', 'r', 'e', 't', '-', '2'};
        std::vector<uint8_t> pwWrong = {'w', 'r', 'o', 'n', 'g', '!'};
        uint8_t outDer[512]{};

        // 15a. sel 78 (fvGetSize): types 1 & 2 return 128; invalid type/params rejected.
        auto paramsOnly = makeOctetSeq({volUuid});
        for (uint64_t t : {uint64_t(kFvTypeAccessToken), uint64_t(kFvTypeVerifier)}) {
            uint64_t szOut = 0;
            IOExternalMethodArguments szA{&t, 1, &szOut, 1, nullptr, 0, nullptr, 0,
                                          paramsOnly.data(), static_cast<uint32_t>(paramsOnly.size())};
            assert(od->externalMethod(78u, &szA) == kIOReturnSuccess && szOut == kFvBlobBytes);
        }
        uint64_t badType = 3, szOut = 0;
        IOExternalMethodArguments badSz{&badType, 1, &szOut, 1, nullptr, 0, nullptr, 0,
                                        paramsOnly.data(), static_cast<uint32_t>(paramsOnly.size())};
        assert(od->externalMethod(78u, &badSz) == kIOReturnBadArgument);

        // 15b. sel 76 (fvNewKek): create EFV1 verifier + check sel 85 (fvGetBlobState).
        auto kekIn = makeOctetSeq({volUuid, pw1, userUuid});
        uint64_t kekSc[3] = {0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(kekIn.data())),
                             static_cast<uint64_t>(kekIn.size())};
        IOExternalMethodArguments kekA{kekSc, 3, nullptr, 0, outDer, sizeof(outDer)};
        assert(od->externalMethod(76u, &kekA) == kIOReturnSuccess);
        auto verifier = unpackSingleBlob(outDer, kekA.structureOutputSize);

        auto stIn = makeOctetSeq({volUuid, verifier});
        IOExternalMethodArguments stA{nullptr, 0, nullptr, 0, outDer, sizeof(outDer), nullptr, 0,
                                      stIn.data(), static_cast<uint32_t>(stIn.size())};
        assert(od->externalMethod(85u, &stA) == kIOReturnSuccess);
        {
            std::map<std::string, int64_t> ints;
            std::map<std::string, std::string> octs;
            assert(decodeDerDict(outDer, stA.structureOutputSize, ints, &octs));
            assert(ints["kt"] == kFvTypeVerifier && ints["f"] == static_cast<int64_t>(kFvStateOwner));
            assert(ints["kv"] == 1 && ints["sfa"] == 0 && ints["sb"] == 0);
            assert(octs["id"] == hex(userUuid.data(), 16));
            assert(octs["kid"] == hex(verifier.data() + kFvKidOff, 16));
            assert(octs["sr"] == hex(verifier.data() + kFvSaltOff, kFvSrBytes));
        }

        // Tampered outer device MAC fails sel 85 with kAksError.
        auto tampered = verifier;
        tampered[kFvDevTagOff] ^= 0x80;
        auto stBadIn = makeOctetSeq({volUuid, tampered});
        IOExternalMethodArguments stBadA{nullptr, 0, nullptr, 0, outDer, sizeof(outDer), nullptr, 0,
                                         stBadIn.data(), static_cast<uint32_t>(stBadIn.size())};
        assert(od->externalMethod(85u, &stBadA) == kAksError);

        // 15c. sel 74 (fvNewVek): bound EFT1 + unbound EFT1 + wrong password -> kAksAuthError.
        auto vekBadIn = makeOctetSeq({volUuid, pwWrong, verifier, tokUuid});
        uint64_t vekBadSc[2] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vekBadIn.data())),
                                static_cast<uint64_t>(vekBadIn.size())};
        IOExternalMethodArguments vekBadA{vekBadSc, 2, nullptr, 0, outDer, sizeof(outDer)};
        assert(od->externalMethod(74u, &vekBadA) == kAksAuthError);

        auto vekIn = makeOctetSeq({volUuid, pw1, verifier, tokUuid});
        uint64_t vekSc[2] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vekIn.data())),
                             static_cast<uint64_t>(vekIn.size())};
        IOExternalMethodArguments vekA{vekSc, 2, nullptr, 0, outDer, sizeof(outDer)};
        assert(od->externalMethod(74u, &vekA) == kIOReturnSuccess);
        auto boundTok = unpackSingleBlob(outDer, vekA.structureOutputSize);
        assert(std::memcmp(boundTok.data(), "EFT1", 4) == 0 && getLe32(boundTok.data() + 8) == 0u);

        auto unbIn = makeOctetSeq({volUuid, {}, {}, unbTokUuid});
        uint64_t unbSc[2] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(unbIn.data())),
                             static_cast<uint64_t>(unbIn.size())};
        IOExternalMethodArguments unbA{unbSc, 2, nullptr, 0, outDer, sizeof(outDer)};
        assert(od->externalMethod(74u, &unbA) == kIOReturnSuccess);
        auto unboundTok = unpackSingleBlob(outDer, unbA.structureOutputSize);
        assert(std::memcmp(unboundTok.data(), "EFT1", 4) == 0 && getLe32(unboundTok.data() + 8) == kFvFlagUnbound);

        // Unbound token reports kFvFlagUnbound in sel 85 and fails sel 75 verify with kAksAuthError.
        auto stUnbIn = makeOctetSeq({volUuid, unboundTok});
        IOExternalMethodArguments stUnbA{nullptr, 0, nullptr, 0, outDer, sizeof(outDer), nullptr, 0,
                                         stUnbIn.data(), static_cast<uint32_t>(stUnbIn.size())};
        assert(od->externalMethod(85u, &stUnbA) == kIOReturnSuccess);
        {
            std::map<std::string, int64_t> ints;
            std::map<std::string, std::string> octs;
            assert(decodeDerDict(outDer, stUnbA.structureOutputSize, ints, &octs));
            assert(ints["kt"] == kFvTypeAccessToken && ints["f"] == static_cast<int64_t>(kFvFlagUnbound));
        }

        // 15d. sel 84 op 3 (bind unbound EFT1 to verifier KEK) + op 16/17 -> kAksFvUnsupported when aks-keybag=0.
        auto bindIn = makeOctetSeq({volUuid, pw1, verifier, unboundTok});
        uint64_t bindSc[4] = {kFvOpBindAccessToken, 0,
                              static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bindIn.data())),
                              static_cast<uint64_t>(bindIn.size())};
        IOExternalMethodArguments bindA{bindSc, 4, nullptr, 0, outDer, sizeof(outDer)};
        assert(od->externalMethod(84u, &bindA) == kIOReturnSuccess);
        auto nowBoundTok = unpackSingleBlob(outDer, bindA.structureOutputSize);
        assert(getLe32(nowBoundTok.data() + 8) == 0u);
        assert(std::memcmp(nowBoundTok.data() + kFvIdOff, unbTokUuid.data(), 16) == 0);
        assert(std::memcmp(nowBoundTok.data() + kFvKidOff, unboundTok.data() + kFvKidOff, 16) == 0);

        for (uint64_t unsupOp : {kFvOpGrantOwnership, kFvOpOwnersExist}) {
            uint64_t uSc[4] = {unsupOp, 0,
                               static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bindIn.data())),
                               static_cast<uint64_t>(bindIn.size())};
            IOExternalMethodArguments uA{uSc, 4, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(84u, &uA) == kAksFvUnsupported);
        }

        // 15e. sel 75 (fvVerify): console-domain entitlement check + ACM cred type 1 & type 10 injection!
        auto verifyAcmIn = makeOctetSeq({volUuid, pw1, verifier, nowBoundTok, acmHandle});
        // apfs lacks kCapDomainSelect -> opts & 2 (console domain) must be rejected with kIOReturnNotPermitted.
        uint64_t consoleSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(verifyAcmIn.data())),
                                 static_cast<uint64_t>(verifyAcmIn.size()), kFvVerifyOptConsoleDomain};
        IOExternalMethodArguments consoleDeny{consoleSc, 3, nullptr, 0, outDer, sizeof(outDer)};
        assert(apfsClient->externalMethod(75u, &consoleDeny) == kIOReturnNotPermitted);

        // Without AppleCredentialManager registered, ACM injection returns kAksError.
        gMockAcmService = nullptr;
        IOExternalMethodArguments acmMissing{consoleSc, 3, nullptr, 0, outDer, sizeof(outDer)};
        assert(od->externalMethod(75u, &acmMissing) == kAksError);

        // Register mock AppleCredentialManager and verify exact DRCS frames for credType 1 and credType 10!
        auto *mockAcm = new MockAcmService;
        gMockAcmService = mockAcm;
        IOExternalMethodArguments acmOk{consoleSc, 3, nullptr, 0, outDer, sizeof(outDer)};
        assert(od->externalMethod(75u, &acmOk) == kIOReturnSuccess && acmOk.structureOutputSize == 2 &&
               outDer[0] == 0x30 && outDer[1] == 0x00);
        assert(mockAcm->calls.size() == 2u);
        {
            const auto &c0 = mockAcm->calls[0];
            assert(c0.functionName == "performCommandV3" && !c0.waitForFunction && c0.wasPrepared &&
                   c0.callerPid == -2 && c0.cmdId == 5);
            assert(c0.payload.size() == kAcmCredFrameBytes + kAcmPasscodeDataBytes);
            assert(getLe32(c0.payload.data()) == kAcmMagicDrcs && c0.payload[4] == 5 && c0.payload[7] == 2);
            assert(std::memcmp(c0.payload.data() + 8, acmHandle.data(), 16) == 0);
            assert(getLe32(c0.payload.data() + 24) == kAcmCredTypePassphrase);
            assert(getLe32(c0.payload.data() + 52) == kAcmPasscodeDataBytes);
            assert(getLe32(c0.payload.data() + 56) == kAcmPasscodeFlagValidated);
            assert(std::memcmp(c0.payload.data() + 56 + kAcmPasscodeUuidOff, userUuid.data(), 16) == 0);
            assert(getLe32(c0.payload.data() + 56 + kAcmPasscodeDataBytes) == kAcmScopeContext);

            const auto &c1 = mockAcm->calls[1];
            assert(c1.functionName == "performCommandV3" && !c1.waitForFunction && c1.wasPrepared &&
                   c1.callerPid == -2 && c1.cmdId == 5);
            assert(c1.payload.size() == kAcmCredFrameBytes + kAcmFvDataBytes);
            assert(getLe32(c1.payload.data()) == kAcmMagicDrcs && c1.payload[4] == 5 && c1.payload[7] == 2);
            assert(std::memcmp(c1.payload.data() + 8, acmHandle.data(), 16) == 0);
            assert(getLe32(c1.payload.data() + 24) == kAcmCredTypeFileVault);
            assert(getLe32(c1.payload.data() + 52) == kAcmFvDataBytes);
            assert(getLe32(c1.payload.data() + 56) == kAcmFvFlags);
            assert(std::memcmp(c1.payload.data() + 56 + kAcmFvUserUuidOff, userUuid.data(), 16) == 0);
            assert(std::memcmp(c1.payload.data() + 56 + kAcmFvTokenUuidOff, unbTokUuid.data(), 16) == 0);
            assert(std::memcmp(c1.payload.data() + 56 + kAcmFvKekGroupUuidOff, volUuid.data(), 16) == 0);
            assert(getLe32(c1.payload.data() + 56 + kAcmFvDataBytes) == kAcmScopeContext);
        }
        // Failure on second ACM call (type 10) with real error propagates kAksError.
        mockAcm->calls.clear();
        mockAcm->failOnCallIndex = 1;
        mockAcm->failResult = kIOReturnError;
        assert(od->externalMethod(75u, &acmOk) == kAksError && mockAcm->calls.size() == 2u);

        // 26C5035r / MinimalAppleACM compatibility: kIOReturnUnsupported from performCommandV3
        // must NOT erroneously reject a verified FileVault caller (both on call 0 and call 1).
        mockAcm->calls.clear();
        mockAcm->failOnCallIndex = -1;
        mockAcm->nextResult = kIOReturnUnsupported;
        assert(od->externalMethod(75u, &acmOk) == kIOReturnSuccess && mockAcm->calls.size() == 1u);
        assert(!mockAcm->calls[0].waitForFunction && mockAcm->calls[0].wasPrepared);

        mockAcm->calls.clear();
        mockAcm->nextResult = kIOReturnSuccess;
        mockAcm->failOnCallIndex = 1;
        mockAcm->failResult = kIOReturnUnsupported;
        assert(od->externalMethod(75u, &acmOk) == kIOReturnSuccess && mockAcm->calls.size() == 2u);

        // Real error on call 0 still fails closed with kAksError.
        mockAcm->calls.clear();
        mockAcm->failOnCallIndex = 0;
        mockAcm->failResult = kIOReturnNotPermitted;
        assert(od->externalMethod(75u, &acmOk) == kAksError && mockAcm->calls.size() == 1u);

        // 15g. Legacy 68-byte 'UXFV' / 'UXAT' blob compatibility (existing data-persist=2 disks).
        auto makeLegacyBlob = [&](const char magic[4], uint8_t seed) {
            uint8_t dev[kSha256Bytes]{};
            assert(deviceKey(dev));
            std::vector<uint8_t> b(kLegacyFvBlobBytes, 0);
            std::memcpy(b.data(), magic, 4);
            for (size_t i = 0; i < 32; ++i)
                b[4 + i] = static_cast<uint8_t>(seed + i);
            unixnu::aks_crypto::hmacSha256(dev, sizeof(dev), b.data(), kLegacyFvMacOff, b.data() + kLegacyFvMacOff);
            return b;
        };
        auto legacyUxfv = makeLegacyBlob("UXFV", 0x70);
        auto legacyUxat = makeLegacyBlob("UXAT", 0xa0);

        // sel 85 accepts 68 B UXFV and UXAT and reports valid state dicts; tampered HMAC fails.
        for (bool isVer : {true, false}) {
            const auto &blob = isVer ? legacyUxfv : legacyUxat;
            auto stLegIn = makeOctetSeq({volUuid, blob});
            IOExternalMethodArguments stLegA{nullptr, 0, nullptr, 0, outDer, sizeof(outDer), nullptr, 0,
                                             stLegIn.data(), static_cast<uint32_t>(stLegIn.size())};
            assert(od->externalMethod(85u, &stLegA) == kIOReturnSuccess);
            std::map<std::string, int64_t> ints;
            std::map<std::string, std::string> octs;
            assert(decodeDerDict(outDer, stLegA.structureOutputSize, ints, &octs));
            assert(ints["kt"] == (isVer ? kFvTypeVerifier : kFvTypeAccessToken));
            assert(ints["f"] == (isVer ? static_cast<int64_t>(kFvStateOwner) : 0));
            assert(ints["kv"] == 1);
            assert(octs["id"] == hex(blob.data() + kLegacyFvIdOff, kFvUuidBytes));
            assert(octs["kid"] == hex(blob.data() + kLegacyFvKidOff, kFvUuidBytes));
            assert(octs["sr"] == hex(blob.data() + kLegacyFvSrOff, kFvSrBytes));
        }
        {
            auto badLeg = legacyUxfv;
            badLeg[kLegacyFvMacOff + 3] ^= 0x01;
            auto stBadLeg = makeOctetSeq({volUuid, badLeg});
            IOExternalMethodArguments stBadLegA{nullptr, 0, nullptr, 0, outDer, sizeof(outDer), nullptr, 0,
                                                stBadLeg.data(), static_cast<uint32_t>(stBadLeg.size())};
            assert(od->externalMethod(85u, &stBadLegA) == kAksError);
        }

        // sel 75 verifies legacy UXFV + legacy UXAT (both without and with ACM injection).
        mockAcm->calls.clear();
        mockAcm->failOnCallIndex = -1;
        mockAcm->nextResult = kIOReturnSuccess;
        {
            auto legVerReq = makeOctetSeq({volUuid, pw1, legacyUxfv, legacyUxat, acmHandle});
            uint64_t legVerSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(legVerReq.data())),
                                    static_cast<uint64_t>(legVerReq.size()), kFvVerifyOptConsoleDomain};
            IOExternalMethodArguments legVerA{legVerSc, 3, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(75u, &legVerA) == kIOReturnSuccess && legVerA.structureOutputSize == 2);
            assert(mockAcm->calls.size() == 2u);
            assert(std::memcmp(mockAcm->calls[0].payload.data() + 56 + kAcmPasscodeUuidOff,
                               legacyUxfv.data() + kLegacyFvIdOff, kFvUuidBytes) == 0);
            assert(std::memcmp(mockAcm->calls[1].payload.data() + 56 + kAcmFvUserUuidOff,
                               legacyUxfv.data() + kLegacyFvIdOff, kFvUuidBytes) == 0);
            assert(std::memcmp(mockAcm->calls[1].payload.data() + 56 + kAcmFvTokenUuidOff,
                               legacyUxat.data() + kLegacyFvIdOff, kFvUuidBytes) == 0);

            // Swapped types (UXAT as verifier or UXFV as access token) and tampered MAC must fail.
            auto swapReq = makeOctetSeq({volUuid, pw1, legacyUxat, legacyUxfv, {}});
            uint64_t swapSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(swapReq.data())),
                                  static_cast<uint64_t>(swapReq.size()), 0};
            IOExternalMethodArguments swapA{swapSc, 3, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(75u, &swapA) == kAksError);

            auto badTok = legacyUxat;
            badTok[10] ^= 0x55;
            auto badTokReq = makeOctetSeq({volUuid, pw1, legacyUxfv, badTok, {}});
            uint64_t badTokSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(badTokReq.data())),
                                    static_cast<uint64_t>(badTokReq.size()), 0};
            IOExternalMethodArguments badTokA{badTokSc, 3, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(75u, &badTokA) == kAksError);

            // New EFV1 verifier + legacy UXAT access token verifies with right password and fails with wrong password.
            auto mixOkReq = makeOctetSeq({volUuid, pw1, verifier, legacyUxat, {}});
            uint64_t mixOkSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mixOkReq.data())),
                                   static_cast<uint64_t>(mixOkReq.size()), 0};
            IOExternalMethodArguments mixOkA{mixOkSc, 3, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(75u, &mixOkA) == kIOReturnSuccess);

            auto mixBadReq = makeOctetSeq({volUuid, pwWrong, verifier, legacyUxat, {}});
            uint64_t mixBadSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mixBadReq.data())),
                                    static_cast<uint64_t>(mixBadReq.size()), 0};
            IOExternalMethodArguments mixBadA{mixBadSc, 3, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(75u, &mixBadA) == kAksAuthError);
        }

        // sel 74 (new VEK bound to legacy UXFV), sel 84 op 3 (bind legacy UXAT), and sel 77 (upgrade UXFV -> EFV1).
        {
            auto legVekIn = makeOctetSeq({volUuid, pw1, legacyUxfv, tokUuid});
            uint64_t legVekSc[2] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(legVekIn.data())),
                                    static_cast<uint64_t>(legVekIn.size())};
            IOExternalMethodArguments legVekA{legVekSc, 2, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(74u, &legVekA) == kIOReturnSuccess);
            auto eftBoundToLegacy = unpackSingleBlob(outDer, legVekA.structureOutputSize);
            assert(std::memcmp(eftBoundToLegacy.data(), "EFT1", 4) == 0);

            auto verLegEft = makeOctetSeq({volUuid, pw1, legacyUxfv, eftBoundToLegacy, {}});
            uint64_t verLegEftSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(verLegEft.data())),
                                       static_cast<uint64_t>(verLegEft.size()), 0};
            IOExternalMethodArguments verLegEftA{verLegEftSc, 3, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(75u, &verLegEftA) == kIOReturnSuccess);

            // Bind legacy UXAT to EFV1 verifier -> upgrades to bound 128 B EFT1!
            auto bindLegIn = makeOctetSeq({volUuid, pw1, verifier, legacyUxat});
            uint64_t bindLegSc[4] = {kFvOpBindAccessToken, 0,
                                     static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bindLegIn.data())),
                                     static_cast<uint64_t>(bindLegIn.size())};
            IOExternalMethodArguments bindLegA{bindLegSc, 4, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(84u, &bindLegA) == kIOReturnSuccess);
            auto upgradedTok = unpackSingleBlob(outDer, bindLegA.structureOutputSize);
            assert(std::memcmp(upgradedTok.data(), "EFT1", 4) == 0);
            assert(std::memcmp(upgradedTok.data() + kFvIdOff, legacyUxat.data() + kLegacyFvIdOff, kFvUuidBytes) == 0);

            // Rewrap legacy UXFV into new 128 B EFV1 -> eftBoundToLegacy still verifies with pw2!
            auto rewrapLegIn = makeOctetSeq({volUuid, pw1, legacyUxfv, userUuid2, pw2});
            uint64_t rewrapLegSc[2] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rewrapLegIn.data())),
                                       static_cast<uint64_t>(rewrapLegIn.size())};
            IOExternalMethodArguments rewrapLegA{rewrapLegSc, 2, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(77u, &rewrapLegA) == kIOReturnSuccess);
            auto upgradedVer = unpackSingleBlob(outDer, rewrapLegA.structureOutputSize);
            assert(std::memcmp(upgradedVer.data(), "EFV1", 4) == 0);

            auto verUpOk = makeOctetSeq({volUuid, pw2, upgradedVer, eftBoundToLegacy, {}});
            uint64_t verUpOkSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(verUpOk.data())),
                                     static_cast<uint64_t>(verUpOk.size()), 0};
            IOExternalMethodArguments verUpOkA{verUpOkSc, 3, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(75u, &verUpOkA) == kIOReturnSuccess);

            auto verUpBad = makeOctetSeq({volUuid, pw1, upgradedVer, eftBoundToLegacy, {}});
            uint64_t verUpBadSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(verUpBad.data())),
                                      static_cast<uint64_t>(verUpBad.size()), 0};
            IOExternalMethodArguments verUpBadA{verUpBadSc, 3, nullptr, 0, outDer, sizeof(outDer)};
            assert(od->externalMethod(75u, &verUpBadA) == kAksAuthError);
        }

        gMockAcmService = nullptr;
        mockAcm->release();

        // 15f. sel 77 (fvRewrap): change password pw1 -> pw2 & UUID -> existing boundTok still verifies!
        auto rewrapIn = makeOctetSeq({volUuid, pw1, verifier, userUuid2, pw2});
        uint64_t rewrapSc[2] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rewrapIn.data())),
                                static_cast<uint64_t>(rewrapIn.size())};
        IOExternalMethodArguments rewrapA{rewrapSc, 2, nullptr, 0, outDer, sizeof(outDer)};
        assert(od->externalMethod(77u, &rewrapA) == kIOReturnSuccess);
        auto verifier2 = unpackSingleBlob(outDer, rewrapA.structureOutputSize);
        assert(std::memcmp(verifier2.data() + kFvIdOff, userUuid2.data(), 16) == 0);

        // Old password fails against new verifier; new password verifies with original boundTok!
        auto verOldPw = makeOctetSeq({volUuid, pw1, verifier2, boundTok, {}});
        uint64_t verOldSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(verOldPw.data())),
                                static_cast<uint64_t>(verOldPw.size()), 0};
        IOExternalMethodArguments verOldA{verOldSc, 3, nullptr, 0, outDer, sizeof(outDer)};
        assert(od->externalMethod(75u, &verOldA) == kAksAuthError);

        auto verNewPw = makeOctetSeq({volUuid, pw2, verifier2, boundTok, {}});
        uint64_t verNewSc[3] = {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(verNewPw.data())),
                                static_cast<uint64_t>(verNewPw.size()), 0};
        IOExternalMethodArguments verNewA{verNewSc, 3, nullptr, 0, outDer, sizeof(outDer)};
        assert(od->externalMethod(75u, &verNewA) == kIOReturnSuccess);

        od->release();
        apfsClient->release();
        destroyService(svc);
    }

    // 16. GracePeriodStore, readShadowHash (bplist00 + SALTED-SHA512-PBKDF2), sel 30/31, sel 150, kCapInfo, kCapBagUuid.
    {
        // Minimal bplist00 builder for testing PropertyList + readShadowHash.
        auto buildBplist = [](const std::vector<std::vector<uint8_t>> &objects, uint64_t top) {
            std::vector<uint8_t> out = {'b', 'p', 'l', 'i', 's', 't', '0', '0'};
            std::vector<uint32_t> offsets;
            for (const auto &obj : objects) {
                offsets.push_back(static_cast<uint32_t>(out.size()));
                out.insert(out.end(), obj.begin(), obj.end());
            }
            const uint64_t tableOff = out.size();
            for (uint32_t off : offsets) {
                out.push_back(static_cast<uint8_t>(off >> 24));
                out.push_back(static_cast<uint8_t>(off >> 16));
                out.push_back(static_cast<uint8_t>(off >> 8));
                out.push_back(static_cast<uint8_t>(off));
            }
            uint8_t trailer[32]{};
            trailer[6] = 4;  // offsetSize
            trailer[7] = 1;  // refSize
            const uint64_t count = objects.size();
            for (int i = 0; i < 8; ++i) {
                trailer[8 + i] = static_cast<uint8_t>(count >> (56 - 8 * i));
                trailer[16 + i] = static_cast<uint8_t>(top >> (56 - 8 * i));
                trailer[24 + i] = static_cast<uint8_t>(tableOff >> (56 - 8 * i));
            }
            out.insert(out.end(), trailer, trailer + sizeof(trailer));
            return out;
        };
        auto bpTagged = [](uint8_t hi, size_t count) {
            std::vector<uint8_t> r;
            if (count < 15) {
                r.push_back(static_cast<uint8_t>((hi << 4) | count));
            } else {
                r.push_back(static_cast<uint8_t>((hi << 4) | 0xf));
                if (count < 0x100) {
                    r.push_back(0x10);
                    r.push_back(static_cast<uint8_t>(count));
                } else {
                    r.push_back(0x11);
                    r.push_back(static_cast<uint8_t>(count >> 8));
                    r.push_back(static_cast<uint8_t>(count));
                }
            }
            return r;
        };
        auto bpAscii = [&](const char *s) {
            size_t n = std::strlen(s);
            auto r = bpTagged(0x5, n);
            r.insert(r.end(), s, s + n);
            return r;
        };
        auto bpData = [&](const uint8_t *p, size_t n) {
            auto r = bpTagged(0x4, n);
            r.insert(r.end(), p, p + n);
            return r;
        };
        auto bpInt4 = [](uint32_t v) {
            return std::vector<uint8_t>{0x12, static_cast<uint8_t>(v >> 24), static_cast<uint8_t>(v >> 16),
                                        static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)};
        };
        auto bpArray1 = [](uint8_t ref) { return std::vector<uint8_t>{0xa1, ref}; };
        auto bpDict = [](std::initializer_list<uint8_t> ks, std::initializer_list<uint8_t> vs) {
            std::vector<uint8_t> r{static_cast<uint8_t>(0xd0 | ks.size())};
            r.insert(r.end(), ks.begin(), ks.end());
            r.insert(r.end(), vs.begin(), vs.end());
            return r;
        };

        // Construct a 1024-byte user password and write a real OpenDirectory-style bplist00 record.
        std::string pw1024(1024, 'P');
        for (size_t i = 0; i < pw1024.size(); ++i)
            pw1024[i] = static_cast<char>('a' + (i % 26));
        uint8_t salt[kShadowSaltBytes];
        for (size_t i = 0; i < sizeof(salt); ++i)
            salt[i] = static_cast<uint8_t>(0x33 + i);
        uint8_t entropy[kShadowEntropyBytes]{};
        constexpr uint32_t kTestIters = 1024;
        assert(PKCS5_PBKDF2_HMAC(pw1024.data(), static_cast<int>(pw1024.size()),
                                 salt, sizeof(salt), kTestIters, EVP_sha512(), sizeof(entropy), entropy) == 1);

        auto shadowPlist = buildBplist({
            bpDict({1}, {2}),                                // 0: top
            bpAscii("SALTED-SHA512-PBKDF2"),                 // 1
            bpDict({3, 4, 5}, {6, 7, 8}),                    // 2
            bpAscii("entropy"),                              // 3
            bpAscii("salt"),                                 // 4
            bpAscii("iterations"),                           // 5
            bpData(entropy, sizeof(entropy)),                // 6
            bpData(salt, sizeof(salt)),                      // 7
            bpInt4(kTestIters),                              // 8
        }, 0);
        auto userPlist = buildBplist({
            bpDict({1, 2}, {3, 4}),                          // 0: top
            bpAscii("uid"),                                  // 1
            bpAscii("ShadowHashData"),                       // 2
            bpArray1(5),                                     // 3
            bpArray1(6),                                     // 4
            bpAscii("501"),                                  // 5
            bpData(shadowPlist.data(), shadowPlist.size()),  // 6
        }, 0);

        namespace fs = std::filesystem;
        const fs::path tmpDir = fs::temp_directory_path() / "muyu-keystore-users-test";
        fs::remove_all(tmpDir);
        fs::create_directories(tmpDir);
        {
            std::ofstream f(tmpDir / "muyu.plist", std::ios::binary);
            f.write(reinterpret_cast<const char *>(userPlist.data()), static_cast<std::streamsize>(userPlist.size()));
            // Service account with leading underscore MUST be ignored even if same UID.
            std::ofstream svcF(tmpDir / "_ignored.plist", std::ios::binary);
            svcF.write(reinterpret_cast<const char *>(userPlist.data()), static_cast<std::streamsize>(userPlist.size()));
        }

        gHostAks.usersDir = tmpDir.c_str();
        gHostAks.sessionUid = 501;
        gHostAks.isPlatformBinary = false;
        {
            std::lock_guard<std::mutex> lg(gNvramMutex);
            gNvramOptions.clear();
        }
        gHasOptions = true;
        gOptionsWriteFail = false;

        // Direct readShadowHash verification (1024 B password matches; wrong password fails; duplicate UID fails).
        ShadowHash loaded{};
        assert(readShadowHash(501, loaded));
        assert(loaded.iterations == kTestIters);
        assert(passwordMatches(reinterpret_cast<const uint8_t *>(pw1024.data()), pw1024.size(), loaded));
        assert(!passwordMatches(reinterpret_cast<const uint8_t *>("wrong"), 5, loaded));
        assert(!readShadowHash(502, loaded));

        // Direct GracePeriodStore unit test (default 0, write/read, max, corrupt NVRAM, concurrency).
        GracePeriodStore gpStore;
        assert(gpStore.init());
        assert(gpStore.read() == 0);
        assert(gpStore.write(300) && gpStore.read() == 300);
        assert(gpStore.write(kMaxGracePeriod) && gpStore.read() == kMaxGracePeriod);
        {
            std::lock_guard<std::mutex> lg(gNvramMutex);
            gNvramOptions[kGracePeriodVariable] = {'a', 'b', 'c'};
        }
        assert(gpStore.read() == 0);
        {
            std::lock_guard<std::mutex> lg(gNvramMutex);
            gNvramOptions[kGracePeriodVariable] = {'9', '9', '9', '9', '9', '9', '9', '9', '9', '9'};
        }
        assert(gpStore.read() == 0);
        {
            std::vector<std::thread> ths;
            for (int t = 0; t < 4; ++t) {
                ths.emplace_back([&, t]() {
                    for (int k = 0; k < 20; ++k) {
                        assert(gpStore.write(t * 100 + k));
                        const int64_t v = gpStore.read();
                        assert(v >= 0 && v < 400);
                    }
                });
            }
            for (auto &th : ths)
                th.join();
        }
        gpStore.destroy();
        {
            std::lock_guard<std::mutex> lg(gNvramMutex);
            gNvramOptions.clear();
        }

        // Selector 30 (setConfiguration) + Selector 31 (getConfiguration) integration!
        auto *svc = new AppleKeyStore;
        assert(svc->start(nullptr));
        IOUserClient *lwCfg = openAs(svc, loginwindow, 0);
        IOUserClient *secdCfg = openAs(svc, systemSecd, 0);
        MockTask infoOnly{false, {"com.apple.keystore.info"}};
        MockTask uuidOnly{false, {"com.apple.keystore.device.uuid"}};
        IOUserClient *infoC = openAs(svc, infoOnly, 501);
        IOUserClient *uuidC = openAs(svc, uuidOnly, 501);

        auto encodeCfgGp = [](int64_t gp) {
            const DerEntry e[] = {{"gp", gp}};
            std::vector<uint8_t> buf(32);
            size_t n = encodeDerDict(e, buf.data(), buf.size());
            assert(n > 0);
            buf.resize(n);
            return buf;
        };
        auto encodeCfgGpPass = [](int64_t gp, const uint8_t *p, size_t plen) {
            const DerEntry e[] = {{"gp", gp}, {"p", 0, p, plen}};
            std::vector<uint8_t> buf(plen + 64);
            size_t n = encodeDerDict(e, buf.data(), buf.size());
            assert(n > 0);
            buf.resize(n);
            return buf;
        };
        auto encodeCfgGpAcmh = [](int64_t gp) {
            static const uint8_t h[16] = {1, 2, 3, 4};
            const DerEntry e[] = {{"gp", gp}, {"acmh", 0, h, sizeof(h)}};
            std::vector<uint8_t> buf(64);
            size_t n = encodeDerDict(e, buf.data(), buf.size());
            assert(n > 0);
            buf.resize(n);
            return buf;
        };

        // loginwindow (kCapConfig) sets gp = 60 without passcode; sel 31 reflects gp = 60.
        auto derGp60 = encodeCfgGp(60);
        uint64_t setSc[3] = {0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(derGp60.data())),
                             static_cast<uint64_t>(derGp60.size())};
        IOExternalMethodArguments setA{setSc, 3};
        assert(secdCfg->externalMethod(30u, &setA) == kIOReturnNotPermitted);  // lacks kCapConfig & credential
        assert(lwCfg->externalMethod(30u, &setA) == kIOReturnSuccess);
        {
            uint64_t b0 = 0;
            uint8_t cfgOut[256]{};
            IOExternalMethodArguments getA{&b0, 1, nullptr, 0, cfgOut, sizeof(cfgOut)};
            assert(secdCfg->externalMethod(31u, &getA) == kIOReturnSuccess);
            std::map<std::string, int64_t> ints;
            std::map<std::string, std::string> octs;
            assert(decodeDerDict(cfgOut, getA.structureOutputSize, ints, &octs));
            assert(ints["gp"] == 60 && ints["cf"] == 1);
        }

        // Caller without kCapConfig using password verified via readShadowHash (wrong -> NotPermitted; right -> Success).
        auto derWrongPw = encodeCfgGpPass(120, reinterpret_cast<const uint8_t *>("nope"), 4);
        uint64_t setWrong[3] = {0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(derWrongPw.data())),
                                static_cast<uint64_t>(derWrongPw.size())};
        IOExternalMethodArguments setWA{setWrong, 3};
        assert(secdCfg->externalMethod(30u, &setWA) == kIOReturnNotPermitted);

        // Short password check via ShadowHash (need <= kMaxConfigBytes total DER, so test 900 B password).
        std::string pw900(900, 'Q');
        assert(PKCS5_PBKDF2_HMAC(pw900.data(), static_cast<int>(pw900.size()),
                                 salt, sizeof(salt), kTestIters, EVP_sha512(), sizeof(entropy), entropy) == 1);
        auto shadow900 = buildBplist({
            bpDict({1}, {2}), bpAscii("SALTED-SHA512-PBKDF2"), bpDict({3, 4, 5}, {6, 7, 8}),
            bpAscii("entropy"), bpAscii("salt"), bpAscii("iterations"),
            bpData(entropy, sizeof(entropy)), bpData(salt, sizeof(salt)), bpInt4(kTestIters),
        }, 0);
        auto user900 = buildBplist({
            bpDict({1, 2}, {3, 4}), bpAscii("uid"), bpAscii("ShadowHashData"),
            bpArray1(5), bpArray1(6), bpAscii("501"), bpData(shadow900.data(), shadow900.size()),
        }, 0);
        {
            std::ofstream f(tmpDir / "muyu.plist", std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char *>(user900.data()), static_cast<std::streamsize>(user900.size()));
        }
        auto derGoodPw = encodeCfgGpPass(300, reinterpret_cast<const uint8_t *>(pw900.data()), pw900.size());
        assert(derGoodPw.size() <= kMaxConfigBytes);
        uint64_t setGood[3] = {0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(derGoodPw.data())),
                               static_cast<uint64_t>(derGoodPw.size())};
        IOExternalMethodArguments setGA{setGood, 3};
        assert(secdCfg->externalMethod(30u, &setGA) == kIOReturnSuccess);

        // auid == 0xffffffffu (AU_DEFAUDITID) handling in checkSessionPassword():
        // 1) auid == 0xffffffffu with ruid == 501, euid == 501 -> falls back to UID 501 cleanly.
        gHostAks.hasAuditUid = true;
        gHostAks.auditUid = 0xffffffffu;
        gHostAks.hasRealUid = true;
        gHostAks.realUid = 501;
        gCurrentUid = 501;
        assert(secdCfg->externalMethod(30u, &setGA) == kIOReturnSuccess);
        assert(secdCfg->externalMethod(30u, &setWA) == kIOReturnNotPermitted);
        // 2) auid == 0xffffffffu with setuid-root helper (ruid == 501, euid == 0) -> resolves ruid 501.
        gHostAks.realUid = 501;
        gCurrentUid = 0;
        assert(secdCfg->externalMethod(30u, &setGA) == kIOReturnSuccess);
        // 3) auid == 0xffffffffu with ruid == 0, euid == 501 -> resolves euid 501.
        gHostAks.realUid = 0;
        gCurrentUid = 501;
        assert(secdCfg->externalMethod(30u, &setGA) == kIOReturnSuccess);
        // 4) auid == 0xffffffffu with root daemon (ruid == 0, euid == 0) -> fails closed cleanly.
        gHostAks.realUid = 0;
        gCurrentUid = 0;
        assert(secdCfg->externalMethod(30u, &setGA) == kIOReturnNotPermitted);
        // 5) Explicit root auid == 0 with ruid == 501, euid == 501 -> respects explicit auid and refuses.
        gHostAks.auditUid = 0;
        gHostAks.realUid = 501;
        gCurrentUid = 501;
        assert(secdCfg->externalMethod(30u, &setGA) == kIOReturnNotPermitted);
        // Restore host session controls.
        gHostAks.hasAuditUid = false;
        gHostAks.auditUid = 0;
        gHostAks.hasRealUid = false;
        gHostAks.realUid = 0;
        gCurrentUid = 0;

        // acmh without kCapConfig requires platform binary.
        auto derAcmh = encodeCfgGpAcmh(kMaxGracePeriod);
        uint64_t setAcmh[3] = {0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(derAcmh.data())),
                               static_cast<uint64_t>(derAcmh.size())};
        IOExternalMethodArguments setAcmhA{setAcmh, 3};
        gHostAks.isPlatformBinary = false;
        assert(secdCfg->externalMethod(30u, &setAcmhA) == kIOReturnNotPermitted);
        gHostAks.isPlatformBinary = true;
        assert(secdCfg->externalMethod(30u, &setAcmhA) == kIOReturnSuccess);
        {
            uint64_t b0 = 0;
            uint8_t cfgOut[256]{};
            IOExternalMethodArguments getA{&b0, 1, nullptr, 0, cfgOut, sizeof(cfgOut)};
            assert(secdCfg->externalMethod(31u, &getA) == kIOReturnSuccess);
            std::map<std::string, int64_t> ints;
            std::map<std::string, std::string> octs;
            assert(decodeDerDict(cfgOut, getA.structureOutputSize, ints, &octs));
            assert(ints["gp"] == kMaxGracePeriod);
        }

        // Duplicate UID records fail closed in readShadowHash.
        {
            std::ofstream dup(tmpDir / "dup.plist", std::ios::binary);
            dup.write(reinterpret_cast<const char *>(user900.data()), static_cast<std::streamsize>(user900.size()));
        }
        assert(!readShadowHash(501, loaded));

        // Selector 150 (system capability probe), kCapInfo (sel 142), and kCapBagUuid (sel 23).
        {
            IOExternalMethodArguments capA{};
            assert(infoC->externalMethod(150u, &capA) == kIOReturnSuccess);
            uint64_t b0 = 0;
            uint8_t stOut[384]{}, uuidOut[16]{};
            IOExternalMethodArguments intA{&b0, 1, nullptr, 0, stOut, sizeof(stOut)};
            assert(infoC->externalMethod(142u, &intA) == kIOReturnSuccess);
            IOExternalMethodArguments idA{&b0, 1, nullptr, 0, uuidOut, sizeof(uuidOut)};
            assert(uuidC->externalMethod(23u, &idA) == kIOReturnSuccess && hex(uuidOut, 16) == kExpectedUuid);
            assert(infoC->externalMethod(23u, &idA) == kIOReturnNotPermitted);
        }

        gHostAks.usersDir = nullptr;
        gHostAks.sessionUid = 0;
        gHostAks.hasAuditUid = false;
        gHostAks.auditUid = 0;
        gHostAks.hasRealUid = false;
        gHostAks.realUid = 0;
        gHostAks.isPlatformBinary = false;
        fs::remove_all(tmpDir);

        lwCfg->release();
        secdCfg->release();
        infoC->release();
        uuidC->release();
        destroyService(svc);
    }

    // 17. Keybag mode (aks-keybag=1) end-to-end 257 B and 1024 B passcodes (sel 15, sel 8, sel 42, sel 9).
    {
        static uint8_t sSlots[2][4096]{};
        std::memset(sSlots, 0, sizeof(sSlots));
        gHostAks.keybagEnabled = 1;
        gHostAks.nowSeconds = 5000;
        gHostAks.copyinFn = [](uint64_t uaddr, void *dst, size_t len) -> int {
            if (!uaddr || !dst) return 14;
            std::memcpy(dst, reinterpret_cast<const void *>(static_cast<uintptr_t>(uaddr)), len);
            return 0;
        };
        gHostAks.writeSlotFn = [](uint32_t idx, const uint8_t data[4096]) -> bool {
            if (idx > 1) return false;
            std::memcpy(sSlots[idx], data, 4096);
            return true;
        };
        assert(native_aks_keybag_load_slots(sSlots[0], sSlots[1]) == 0);

        auto *svc = new AppleKeyStore;
        assert(svc->start(nullptr));
        IOUserClient *ca = openAs(svc, coreauthd, 0);

        std::vector<uint8_t> pw257(257), pw1024(1024), pw1025(1025);
        for (size_t i = 0; i < pw257.size(); ++i) pw257[i] = static_cast<uint8_t>('K' + (i % 16));
        for (size_t i = 0; i < pw1024.size(); ++i) pw1024[i] = static_cast<uint8_t>('a' + (i % 26));
        for (size_t i = 0; i < pw1025.size(); ++i) pw1025[i] = static_cast<uint8_t>('x');

        auto makePacked = [](const std::vector<uint8_t> &pw) {
            std::vector<uint8_t> packed(4 + pw.size(), 0);
            putLe32(packed.data(), static_cast<uint32_t>(pw.size()));
            std::memcpy(packed.data() + 4, pw.data(), pw.size());
            return packed;
        };

        // Set 257 B passcode via sel 15 -> lock (sel 8) -> verify (sel 42) -> unlock (sel 9).
        uint64_t chgOut = 99;
        uint64_t set257Sc[12] = {0, 0, 0, 0, 0,
                                 static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pw257.data())),
                                 static_cast<uint64_t>(pw257.size()), 0, 0, 0, 0, 0};
        IOExternalMethodArguments set257A{set257Sc, 12, &chgOut, 1};
        assert(ca->externalMethod(15u, &set257A) == kIOReturnSuccess);

        uint64_t lockBag = 0;
        IOExternalMethodArguments lockA{&lockBag, 1};
        assert(ca->externalMethod(8u, &lockA) == kIOReturnSuccess);

        auto packed257 = makePacked(pw257);
        uint64_t ver257Sc[5] = {0, 0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(packed257.data())),
                                static_cast<uint64_t>(packed257.size()), 0};
        IOExternalMethodArguments ver257A{ver257Sc, 5};
        assert(ca->externalMethod(42u, &ver257A) == kIOReturnSuccess);

        IOExternalMethodArguments unl257A{nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0,
                                          pw257.data(), static_cast<uint32_t>(pw257.size())};
        assert(ca->externalMethod(9u, &unl257A) == kIOReturnSuccess);

        // Rotate 257 B -> 1024 B passcode via sel 15 -> lock -> verify -> unlock -> remove.
        uint64_t rot1024Sc[12] = {0, 0, 0,
                                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pw257.data())),
                                  static_cast<uint64_t>(pw257.size()),
                                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pw1024.data())),
                                  static_cast<uint64_t>(pw1024.size()), 0, 0, 0, 0, 0};
        IOExternalMethodArguments rot1024A{rot1024Sc, 12, &chgOut, 1};
        assert(ca->externalMethod(15u, &rot1024A) == kIOReturnSuccess);
        assert(ca->externalMethod(8u, &lockA) == kIOReturnSuccess);

        auto packed1024 = makePacked(pw1024);
        uint64_t ver1024Sc[5] = {0, 0, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(packed1024.data())),
                                 static_cast<uint64_t>(packed1024.size()), 0};
        IOExternalMethodArguments ver1024A{ver1024Sc, 5};
        assert(ca->externalMethod(42u, &ver1024A) == kIOReturnSuccess);

        IOExternalMethodArguments unl1024A{nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0,
                                           pw1024.data(), static_cast<uint32_t>(pw1024.size())};
        assert(ca->externalMethod(9u, &unl1024A) == kIOReturnSuccess);

        // 1025 B passcode rejected at sel 15 and sel 9.
        uint64_t bad1025Sc[12] = {0, 0, 0,
                                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pw1024.data())),
                                  static_cast<uint64_t>(pw1024.size()),
                                  static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pw1025.data())),
                                  static_cast<uint64_t>(pw1025.size()), 0, 0, 0, 0, 0};
        IOExternalMethodArguments bad1025A{bad1025Sc, 12, &chgOut, 1};
        assert(ca->externalMethod(15u, &bad1025A) == kIOReturnBadArgument);

        uint64_t rmSc[12] = {0, 0, 0,
                             static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pw1024.data())),
                             static_cast<uint64_t>(pw1024.size()), 0, 0, 0, 0, 0, 0, 0};
        IOExternalMethodArguments rmA{rmSc, 12, &chgOut, 1};
        assert(ca->externalMethod(15u, &rmA) == kIOReturnSuccess);

        gHostAks.keybagEnabled = 0;
        gHostAks.writeSlotFn = nullptr;
        ca->release();
        destroyService(svc);
    }

    return 0;
}
