// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for drivers/common/log/LogLine.h.
#include <assert.h>
#include <stdarg.h>
#include <string>
#include <vector>
#include "LogLine.h"

namespace {

// Models XNU osfmk/console/serial_general.c:163 (console_printbuf_putc) with
// SERIAL_CONS_BUF_SIZE = 256: every emitted line plus its trailing '\n' must
// fit in SERIAL_CONS_BUF_SIZE - 1 (255) bytes and contain no embedded '\n'.
std::vector<std::string> capture(const char *prefix, const char *text)
{
  std::vector<std::string> lines;
  erhai_log::emitLines(prefix, text, [&](const char *line) {
    std::string s(line);
    assert(s.size() + 1 <= erhai_log::kSerialConsBufSize - 1);
    assert(s.find('\n') == std::string::npos);
    lines.push_back(std::move(s));
  });
  return lines;
}

std::string makePayload(size_t n)
{
  std::string s(n, '\0');
  for (size_t i = 0; i < n; ++i) s[i] = char('a' + (i % 26));
  return s;
}

std::string reassemble(const std::vector<std::string> &lines, const std::string &prefix)
{
  std::string out;
  for (size_t i = 0; i < lines.size(); ++i) {
    assert(lines[i].compare(0, prefix.size(), prefix) == 0);
    std::string body = lines[i].substr(prefix.size());
    if (i > 0) {
      assert(body.compare(0, 2, "+ ") == 0);
      body.erase(0, 2);
    }
    out += body;
  }
  return out;
}

std::vector<std::string> captureFmt(const char *prefix, const char *fmt, ...)
{
  std::vector<std::string> lines;
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vemitf(prefix, [&](const char *line) {
    std::string s(line);
    assert(s.size() <= erhai_log::kMaxLine);
    assert(s.find('\n') == std::string::npos);
    lines.push_back(std::move(s));
  }, fmt, ap);
  va_end(ap);
  return lines;
}

}  // namespace

int main()
{
  static_assert(erhai_log::kMaxLine == 254, "256 - 1 for NUL - 1 for newline");

  // 1. Bare lengths (empty prefix): 0, 254, 255, 256, 1000 bytes.
  {
    auto lines = capture("", "");
    assert(lines.size() == 1 && lines[0].empty());
  }
  {
    const std::string p254 = makePayload(254);
    auto lines = capture("", p254.c_str());
    assert(lines.size() == 1 && lines[0] == p254);
  }
  {
    const std::string p255 = makePayload(255);
    auto lines = capture("", p255.c_str());
    assert(lines.size() == 2);
    assert(lines[0] == p255.substr(0, 254));
    assert(lines[1] == std::string("+ ") + p255.substr(254));
    assert(reassemble(lines, "") == p255);
  }
  {
    const std::string p256 = makePayload(256);
    auto lines = capture("", p256.c_str());
    assert(lines.size() == 2);
    assert(lines[0] == p256.substr(0, 254));
    assert(lines[1] == std::string("+ ") + p256.substr(254));
    assert(reassemble(lines, "") == p256);
  }
  {
    const std::string p1000 = makePayload(1000);
    auto lines = capture("", p1000.c_str());
    // 254 + 252 + 252 + 242 = 1000
    assert(lines.size() == 4);
    assert(lines[0].size() == 254);
    assert(lines[1].size() == 254);
    assert(lines[2].size() == 254);
    assert(lines[3].size() == 244);
    assert(reassemble(lines, "") == p1000);
  }

  // 2. With a driver prefix: boundary at kMaxLine - prefixLen and 0/254/255/256/1000 payloads.
  {
    const std::string prefix = "Sm8750Video: ";
    const size_t firstCap = erhai_log::kMaxLine - prefix.size();
    for (size_t n : {size_t(0), firstCap, firstCap + 1, size_t(254), size_t(255), size_t(256), size_t(1000)}) {
      const std::string payload = makePayload(n);
      auto lines = capture(prefix.c_str(), payload.c_str());
      if (n <= firstCap) {
        assert(lines.size() == 1);
      } else {
        assert(lines.size() >= 2);
      }
      assert(reassemble(lines, prefix) == payload);
    }
  }

  // 3. Messages containing newlines (trailing, embedded, consecutive, and wrapped logical lines).
  {
    const std::string prefix = "Drv: ";
    auto lines = capture(prefix.c_str(), "hello\n");
    assert(lines.size() == 1 && lines[0] == "Drv: hello");

    lines = capture(prefix.c_str(), "first\nsecond");
    assert(lines.size() == 2 && lines[0] == "Drv: first" && lines[1] == "Drv: second");

    lines = capture(prefix.c_str(), "first\nsecond\n");
    assert(lines.size() == 2 && lines[0] == "Drv: first" && lines[1] == "Drv: second");

    lines = capture(prefix.c_str(), "a\n\nb");
    assert(lines.size() == 3 && lines[0] == "Drv: a" && lines[1] == "Drv: " && lines[2] == "Drv: b");

    lines = capture(prefix.c_str(), "\n");
    assert(lines.size() == 1 && lines[0] == "Drv: ");

    // First logical line exceeds kMaxLine and wraps with "+ "; second logical line starts fresh.
    const std::string longLine = makePayload(300);
    const std::string multi = longLine + "\ntail";
    lines = capture(prefix.c_str(), multi.c_str());
    assert(lines.size() == 3);
    std::vector<std::string> firstPart(lines.begin(), lines.begin() + 2);
    assert(reassemble(firstPart, prefix) == longLine);
    assert(lines[2] == "Drv: tail");
  }

  // 4. Null inputs and overlong prefix do not crash or loop.
  {
    auto lines = capture(nullptr, nullptr);
    assert(lines.size() == 1 && lines[0].empty());

    const std::string hugePrefix(300, 'P');
    auto wrapped = capture(hugePrefix.c_str(), "abcd");
    assert(wrapped.size() == 2);
    assert(reassemble(wrapped, std::string(erhai_log::kMaxLine - 3, 'P')) == "abcd");
    for (const auto &l : wrapped) assert(l.size() <= erhai_log::kMaxLine);
  }

  // 5. Formatted variadic helper preserves full output past 254 bytes.
  {
    const std::string payload = makePayload(400);
    auto lines = captureFmt("Mod: ", "msg=%s len=%u", payload.c_str(), 400u);
    assert(lines.size() == 2);
    assert(reassemble(lines, "Mod: ") == "msg=" + payload + " len=400");
  }

  return 0;
}
