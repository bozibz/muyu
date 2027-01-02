// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline O81 single-frame estimates. No discovery, service or HID output.
#include "../../../drivers/board/muyu/touch/PenSignal.h"
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/acl.h>
#endif

namespace {
using namespace muyutouch::stylus;
constexpr size_t kLimit = MUYU_PEN_CAPTURE_MAX_FRAMES * (kRecordHeader + NVT_THP_PEEK_LEN + o81::kWire);
constexpr size_t kAndroidPrefix = 24;
constexpr Firmware kProfile{MUYU_PEN_NVT_PID_LIVE, MUYU_PEN_NVT_FW_VER_LIVE, MUYU_PEN_NVT_FW_TYPE_LIVE};

enum class Format { none, archive, spi, diagnostic, thp, android };
struct Options {
    Format format{};
    const char *path = nullptr;
    MuyuPenModel model{};
    bool details = false;
};

bool parse(int argc, char **argv, Options &out)
{
    bool model = false;
    for (int i = 1; i < argc; ++i) {
        const char *flag = argv[i];
        if (!strcmp(flag, "--details") && !out.details) {
            out.details = true;
            continue;
        }
        if (++i >= argc) return false;
        const char *arg = argv[i];
        if (!strcmp(flag, "--format") && out.format == Format::none) {
            if (!strcmp(arg, "mpn2")) out.format = Format::archive;
            else if (!strcmp(arg, "spi")) out.format = Format::spi;
            else if (!strcmp(arg, "spi-short")) out.format = Format::diagnostic;
            else if (!strcmp(arg, "thp")) out.format = Format::thp;
            else if (!strcmp(arg, "android")) out.format = Format::android;
            else return false;
        } else if (!strcmp(flag, "--model") && !model) {
            if (!strcmp(arg, "M80p")) out.model = MUYU_PEN_MODEL_M80P;
            else if (!strcmp(arg, "P81c")) out.model = MUYU_PEN_MODEL_P81C;
            else return false;
            model = true;
        } else if (!strcmp(flag, "--file") && !out.path && *arg && *arg != '-') {
            out.path = arg;
        } else return false;
    }
    return out.path && model && out.format != Format::none;
}

bool privateFile(const struct stat &s)
{
    const mode_t access = s.st_mode & 07777;
    return S_ISREG(s.st_mode) && s.st_uid == getuid() && s.st_nlink == 1 &&
           (access == 0400 || access == 0600);
}

bool unchanged(const struct stat &a, const struct stat &b)
{
    if (!privateFile(b) || a.st_dev != b.st_dev || a.st_ino != b.st_ino ||
        a.st_size != b.st_size || a.st_mode != b.st_mode) return false;
    const auto sameTime = [](timespec x, timespec y) {
        return x.tv_sec == y.tv_sec && x.tv_nsec == y.tv_nsec;
    };
#ifdef __APPLE__
    return sameTime(a.st_mtimespec, b.st_mtimespec) && sameTime(a.st_ctimespec, b.st_ctimespec);
#else
    return sameTime(a.st_mtim, b.st_mtim) && sameTime(a.st_ctim, b.st_ctim);
#endif
}

struct Input {
    std::array<uint8_t, kLimit> bytes{};
    size_t size = 0;
    int readFile(const char *path) {
        struct stat before{}, after{};
        if (geteuid() != getuid() || lstat(path, &before) || !privateFile(before)) return 2;
        if (before.st_size <= 0 || uint64_t(before.st_size) > bytes.size()) return 1;
        // Check before opening so pipes, sockets and device nodes aren't opened.
        const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return 2;
        struct Close { int fd; ~Close() { close(fd); } } guard{fd};
        if (fstat(fd, &after) || !unchanged(before, after)) return 2;
#ifdef __APPLE__
        // Extended ACL entries can add readers even to mode 0600 files.
        acl_t acl = acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
        if (acl) {
            acl_entry_t entry;
            const bool present = acl_get_entry(acl, ACL_FIRST_ENTRY, &entry) == 0;
            acl_free(acl);
            if (present) return 2;
        } else if (errno != ENOENT) return 2;
#endif
        while (size < size_t(before.st_size)) {
            const ssize_t n = read(fd, bytes.data() + size, size_t(before.st_size) - size);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return 2;
            size += size_t(n);
        }
        if (fstat(fd, &after) || !unchanged(before, after) ||
            lstat(path, &after) || !unchanged(before, after)) return 2;
        return 0;
    }
};

// Explain a rejected archive without returning any partial results. Only
// production replay() can authorize a walk through its records for decoding.
const char *rejection(const uint8_t *data, size_t n)
{
    const uint8_t *p = data;
    unsigned count = 0;
    uint32_t previous = 0;
    while (n) {
        if (n < kRecordHeader) return "incomplete-window";
        if (memcmp(p, "MPN2", 4)) return "bad-archive-header";
        if (!p[25] || p[25] > MUYU_PEN_CAPTURE_MAX_FRAMES || p[24] != ++count || count > p[25])
            return "archive-order";
        const size_t size = loadWord(p+16, 4);
        const size_t peek = p[26];
        if ((size != o81::kWire && size != NVT_THP_FRAME_LEN) ||
            (peek && peek != NVT_THP_PEEK_LEN)) return "bad-length";
        const size_t length = kRecordHeader + peek + size;
        if (length > n) return "incomplete-window";
        if (recordSum(p+8, length-8) != loadWord(p+4, 4)) return "archive-checksum";
        if (memcmp(data+16, p+16, 8) || memcmp(data+32, p+32, 12) ||
            p[25] != data[25] || p[27] != data[27] || loadWord(p+44, 4) != previous)
            return "mixed-window";
        const Firmware fw{uint16_t(loadWord(p+20, 2)), p[22], p[23]};
        if (!o81::knownFirmware(fw)) return "unsupported-firmware";
        previous = uint32_t(loadWord(p+4, 4));
        const auto kind = classify(p+kRecordHeader+peek, size, peek ? p+kRecordHeader : nullptr, peek, size);
        if (kind == Observation::changed) return "header-changed";
        if (kind == Observation::invalid) return "bad-header";
        if (kind == Observation::control && !p[27]) return "unexpected-control";
        p += length;
        n -= length;
    }
    return count && count != data[25] ? "incomplete-window" : "archive-inconsistent";
}

struct Sample {
    bool shortFrame = false, pen = false;
    o81::Pose pose{};
    uint64_t elapsedUs = 0;
};

const char *decodeOne(const uint8_t *frame, size_t size, bool headerOnly, Firmware fw,
                      const uint8_t *peek, size_t peekBytes, MuyuPenModel model, Sample &sample)
{
    if (!o81::knownFirmware(fw)) return "unsupported-firmware";
    if (!headerOnly && size == NVT_THP_FRAME_LEN) {
        const auto kind = classify(frame, size, peek, peekBytes);
        if (kind == Observation::changed) return "header-changed";
        if (kind == Observation::invalid || frame[NVT_THP_HEADER_LEN] == 0xff) return "bad-header";
        sample.shortFrame = true; // the final 16 protected bytes are missing
        return nullptr;
    }
    o81::Packet packet{};
    const auto result = headerOnly ? o81::decodeHeader(fw, frame, size, packet) :
                                    o81::decode(fw, frame, size, packet, peek, peekBytes);
    using o81::Result;
    switch (result) {
    case Result::pen:
        sample.pen = true;
        sample.pose = o81::pose(o81::estimate(packet, model), model, packet.hover);
        return nullptr;
    case Result::other: return nullptr;
    case Result::unsupportedFirmware: return "unsupported-firmware";
    case Result::badLength: return "bad-length";
    case Result::badHeader: return "bad-header";
    case Result::changed: return "header-changed";
    case Result::badChecksum: return "bad-checksum";
    case Result::badShape: return "bad-shape";
    case Result::badQuarter: return "bad-quarter";
    }
    return "invalid-frame";
}

struct Window {
    Sample samples[MUYU_PEN_CAPTURE_MAX_FRAMES]{};
    unsigned count = 0;

    const char *decode(const Input &src, const Options &opt) {
        const uint8_t *p = src.bytes.data();
        if (opt.format != Format::archive) {
            const bool header = opt.format == Format::thp || opt.format == Format::android;
            const size_t skip = opt.format == Format::android ? kAndroidPrefix : 0;
            const size_t expected = header ? o81::kPayload :
                                    opt.format == Format::diagnostic ? NVT_THP_FRAME_LEN : o81::kWire;
            if (src.size != skip + expected) return "bad-length";
            count = 1;
            return decodeOne(p + skip, expected, header, kProfile, nullptr, 0, opt.model, samples[0]);
        }
        MuyuPenSpiCapture archive{};
        if (!replay(p, src.size, archive)) return rejection(p, src.size);
        count = archive.count;
        for (unsigned i = 0; i < count; ++i) {
            const auto &slot = archive.frames[i];
            const Firmware fw{slot.fw_pid, slot.fw_ver, slot.fw_type};
            samples[i].elapsedUs = (slot.timestamp_ns - archive.frames[0].timestamp_ns) / 1000;
            const size_t size = loadWord(p+16, 4), peekBytes = p[26];
            p += kRecordHeader;
            const auto *peek = peekBytes ? p : nullptr;
            p += peekBytes;
            if (const char *error = decodeOne(p, size, false, fw, peek, peekBytes, opt.model, samples[i]))
                return error;
            p += size;
        }
        return nullptr;
    }

    void print(const Options &opt) const {
        unsigned diagnostic = 0, pen = 0, positions = 0, tilts = 0;
        for (unsigned i = 0; i < count; ++i) {
            diagnostic += samples[i].shortFrame;
            pen += samples[i].pen;
            positions += samples[i].pose.valid;
            tilts += samples[i].pose.valid && samples[i].pose.tiltValid;
        }
        std::printf("status=complete firmware=%s frames=%u diagnostic_only=%u non_pen=%u pen=%u "
                    "positions=%u tilts=%u\n", opt.format == Format::archive ? "matched" : "assumed",
                    count, diagnostic, count-pen-diagnostic, pen, positions, tilts);
        if (!opt.details || !pen) return;
        std::puts("Single-frame estimates without postprocessing. Android portrait axes, 0.1 px and degrees.");
        for (unsigned i = 0; i < count; ++i) {
            const auto &s = samples[i];
            if (!s.pen) continue;
            std::printf("sample=%u", i+1);
            if (count > 1) std::printf(" elapsed_us=%llu", (unsigned long long)s.elapsedUs);
            std::printf(" valid=%u", unsigned(s.pose.valid));
            if (s.pose.valid) {
                std::printf(" x=%d y=%d tilt_valid=%u", s.pose.x, s.pose.y, unsigned(s.pose.tiltValid));
                if (s.pose.tiltValid) std::printf(" tilt_x=%d tilt_y=%d", s.pose.tiltX, s.pose.tiltY);
            }
            std::putchar('\n');
        }
    }
};
} // namespace

int main(int argc, char **argv)
{
    constexpr const char *usage = "Usage: replay.sh --format mpn2|spi|spi-short|thp|android "
                                  "--model M80p|P81c [--details] --file PATH";
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        std::puts(usage);
        return 0;
    }
    Options options{};
    if (!parse(argc, argv, options)) {
        std::fprintf(stderr, "%s\n", usage);
        return 2;
    }
    Input src{};
    const int status = src.readFile(options.path);
    if (status) {
        std::fprintf(stderr, "rejected=%s\n", status == 2 ? "private-regular-file-required" : "bad-length");
        return status;
    }
    Window window{};
    if (const char *error = window.decode(src, options)) {
        std::fprintf(stderr, "rejected=%s\n", error);
        return 1;
    }
    window.print(options);
    return 0;
}
