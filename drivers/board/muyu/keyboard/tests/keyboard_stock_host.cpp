// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only O81 bridge image checks. No hardware operations or firmware execution.
// Run with no arguments for synthetic coverage, or pass a local MCU image
// followed by up to four optional keyboard and touchpad reference files.
#include "KeyboardRuntime.h"
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
using namespace muyukb;
using Bytes = std::vector<uint8_t>;
constexpr size_t headerAt = 0x7fc0;
constexpr size_t codeAt = 0x8000;
static_assert(kRomHeaderWireBytes == 66);

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "O81 image check failed at line %d\n", __LINE__); \
        std::exit(1); \
    } \
} while (0)

uint8_t sum(const uint8_t *p, unsigned n) {
    unsigned v = 0;
    for (unsigned i = 0; i < n; ++i) v += p[i];
    return uint8_t(v);
}

void le32(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (i*8));
}

void seal(Bytes &data) {
    auto *h = data.data() + headerAt;
    h[63] = sum(h,63);
}

Bytes fixture(size_t size) {
    Bytes data(codeAt + size,0);
    auto *h = data.data() + headerAt;
    std::memcpy(h,"NANO IC",7);
    h[7] = 0x30;
    h[8] = 0x80;
    le32(h + 21,0x1fff0044u);
    le32(h + 25,0x32061260u);
    h[29] = 8;
    h[30] = 2;
    std::memcpy(h + 31,"XM_O81_FIXTURE",14);
    uint32_t byteSum = 0;
    for (size_t i = 0; i < size; ++i) {
        const uint8_t v = uint8_t(i*29u + 17u);
        data[codeAt+i] = v;
        byteSum += v;
    }
    le32(h + 48,uint32_t(size));
    le32(h + 52,byteSum);
    seal(data);
    return data;
}

void verifyBridge(const Bytes &data, bool stock) {
    const auto header = parseFirmwareImage(data.data(),data.size());
    CHECK(header.valid && header.codeSize + codeAt == data.size());
    const auto inactive = selectBridgeImage(nullptr,0,data.data(),data.size(),false);
    CHECK(inactive.source == BridgeSource::embeddedInactive && !inactive.bytes && !inactive.size);
    const auto embedded = selectBridgeImage(nullptr,0,data.data(),data.size(),true);
    CHECK(embedded.source == BridgeSource::embedded && embedded.bytes == data.data() && embedded.size == data.size());
    const auto staged = selectBridgeImage(data.data(),data.size(),data.data(),data.size(),true);
    CHECK(staged.source == BridgeSource::staged && staged.bytes == data.data());
    const auto bad = selectBridgeImage(data.data(),1,data.data(),data.size(),true);
    CHECK(bad.source == BridgeSource::invalid && !bad.bytes && !bad.size);
    const uint8_t *h = data.data() + headerAt;
    uint32_t wordSum = 0, byteSum = 0;
    for (size_t i = codeAt; i < data.size(); ++i) {
        byteSum += data[i];
        wordSum += uint32_t(data[i]) << ((i % 4)*8);
    }
    CHECK(header.codeSum == byteSum);
    std::array<uint8_t,66> expected{};
    expected[0] = 0x5c;
    expected[1] = 0x06;
    std::memcpy(expected.data() + 2,"NANO IC",7);
    expected[9] = 0x40;
    expected[10] = 0x81;
    le32(expected.data() + 11,0x2345);
    le32(expected.data() + 15,0x40);
    le32(expected.data() + 19,header.codeSize);
    std::memcpy(expected.data() + 23,h + 21,10);
    le32(expected.data() + 54,wordSum);
    expected[65] = sum(expected.data() + 2,63);
    std::array<uint8_t,68> result{};
    result.fill(0xa5);
    CHECK(buildRomHeaderPacket(data.data(),data.size(),result.data()+1));
    CHECK(result.front() == 0xa5 && result.back() == 0xa5);
    CHECK(!std::memcmp(result.data()+1,expected.data(),expected.size()));
    if (!stock) return;
    CHECK(header.codeSize == 49948 && header.codeSum == 0x489335);
    CHECK(wordSum == 0xfb665bea && expected[65] == 0xdc);
    CHECK(!std::memcmp(h+31,"XM_O81_V209-0729",16) && h[47] == 0);
    CHECK(h[29] == 8 && h[30] == 2 && h[63] == 0xe0);
    // The application indexes this table by report ID minus two.
    for (unsigned id : {2u,5u,6u,0x19u,0x22u,0x23u,0x24u,0x26u})
        CHECK(reportSize(uint8_t(id),64) == data[0x13e08+id-2]);
}

void reject(const uint8_t *p, size_t n) {
    CHECK(!parseFirmwareImage(p,n).valid);
    std::array<uint8_t,kRomHeaderWireBytes> result;
    result.fill(0xa5);
    CHECK(!buildRomHeaderPacket(p,n,result.data()));
    for (uint8_t byte : result) CHECK(byte == 0xa5);
}

void synthetic() {
    // A first unsuccessful ROM/runtime probe may precede a valid ROM ID.
    // No bus implements writes, firmware upload, or HID delivery in this test.
    struct Probe { unsigned attempts = 0; ProbeHealth health; } probe{};
    PollPlan poll{};
    KeyboardPowerRails rails{};
    KeyboardBringupOps ops{};
    ops.ctx = &probe;
    ops.probeBootRom = [](void *ctx, uint8_t *id) {
        if (++static_cast<Probe *>(ctx)->attempts == 1) return false;
        *id = kBootIdExpected;
        return true;
    };
    ops.probeRuntime = [](void *ctx) {
        return static_cast<Probe *>(ctx)->health.accept(I2cStatus::nackAddress,nullptr);
    };
    const auto none = selectBridgeImage(nullptr,0,nullptr,0,true);
    CHECK(none.source == BridgeSource::none);
    const auto parked = runKeyboardBringup(1u,false,none.bytes,none.size,rails,{},poll,ops);
    CHECK(parked.outcome == BringupOutcome::romAwaitingFirmware && parked.bootId == 0xc8u);
    CHECK(parked.probeErrors == 1 && poll.state == LinkState::waitingFirmware);
    CHECK(probe.health.readErrors == 1 && probe.health.lastStatus == unsigned(I2cStatus::nackAddress));
    CHECK(!probe.health.accept(I2cStatus::ok,nullptr) && probe.health.badFrames == 1);
    CHECK(!ops.uploadFirmware);
    ops.probeBootRom = [](void *, uint8_t *id) { *id = 0x12; return true; };
    ops.probeRuntime = nullptr;
    const auto wrongId = runKeyboardBringup(1u,false,nullptr,0,rails,{},poll,ops);
    CHECK(wrongId.outcome == BringupOutcome::absentParked && !wrongId.bootId);
    reject(nullptr,0);
    reject(nullptr,codeAt+4);
    for (size_t size : {4u, 1008u, 49948u, 65536u}) verifyBridge(fixture(size),false);
    for (size_t size : {0u, 1u, 2u, 3u, 5u, 65540u}) {
        const auto bad = fixture(size);
        reject(bad.data(),bad.size());
    }
    auto data = fixture(504);
    CHECK(!buildRomHeaderPacket(data.data(),data.size(),nullptr));
    reject(data.data(),headerAt);
    reject(data.data(),codeAt-1);
    reject(data.data(),data.size()-1);
    data.push_back(0);
    reject(data.data(),data.size());
    data.pop_back();
    for (unsigned i = 0; i < 64; ++i) {
        auto bad = data;
        bad[headerAt+i] ^= 1;
        reject(bad.data(),bad.size());
        // A corrected header sum alone cannot select another board or
        // cover a stale length / payload sum.
        if (i <= 8 || (i >= 25 && i <= 28) || (i >= 31 && i <= 37) || (i >= 48 && i <= 55)) {
            seal(bad);
            reject(bad.data(),bad.size());
        }
    }
    for (unsigned i : {0u,1u,502u,503u}) {
        auto bad = data;
        bad[codeAt+i] ^= 1;
        reject(bad.data(),bad.size());
    }
}

bool readFile(const char *path, Bytes &data) {
    struct stat before{}, opened{};
    if (lstat(path,&before) || !S_ISREG(before.st_mode) ||
        (before.st_size != 82716 && before.st_size != 63152 && before.st_size != 55280)) return false;
    int fd = open(path,O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = !fstat(fd,&opened) && S_ISREG(opened.st_mode) && opened.st_dev == before.st_dev &&
              opened.st_ino == before.st_ino && opened.st_size == before.st_size;
    data.resize(size_t(before.st_size)+1);
    size_t n = 0;
    while (ok && n < data.size()) {
        const ssize_t amount = read(fd,data.data()+n,data.size()-n);
        if (amount < 0 && errno == EINTR) continue;
        if (amount <= 0) { ok = amount == 0; break; }
        n += size_t(amount);
    }
    close(fd);
    data.resize(n);
    return ok && n == size_t(before.st_size);
}
} // namespace

int main(int argc, char **argv) {
    if (argc > 6) return 2;
    synthetic();
    for (int i = 1; i < argc; ++i) {
        Bytes data;
        CHECK(readFile(argv[i],data));
        if (i == 1) {
            CHECK(data.size() == 82716);
            verifyBridge(data,true);
        } else {
            CHECK((data.size() == 63152 && !std::memcmp(data.data()+0x2fc0,"*WN8012*",8)) ||
                  (data.size() == 55280 && !std::memcmp(data.data(),"*TOUCH *",8)));
            reject(data.data(),data.size());
        }
    }
    std::printf("keyboard_stock_host: synthetic cases passed, bridge images checked=%d, accessories excluded=%d\n",
                int(argc > 1), argc > 1 ? argc - 2 : 0);
    return 0;
}
