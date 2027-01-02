// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared driver log line splitter for XNU's serial console buffer limit.
//
// XNU osfmk/console/serial_protos.h:113 defines SERIAL_CONS_BUF_SIZE = 256 and
// osfmk/console/serial_general.c:163 (console_printbuf_putc) drops every byte
// once pos == SERIAL_CONS_BUF_SIZE - 1 (255), including the trailing '\n' at
// byte 255. Dropping the newline glues the next log line onto the truncated
// tail. Emitting each line with at most 254 bytes leaves room for '\n' and NUL.
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#ifdef KERNEL
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#define ERHAI_LOG_HAVE_IOLOG 1
#else
#include <stdio.h>
#if defined(__has_include)
#if __has_include(<IOKit/IOLib.h>)
#include <IOKit/IOLib.h>
#define ERHAI_LOG_HAVE_IOLOG 1
#endif
#endif
#endif

namespace erhai_log {

// XNU osfmk/console/serial_protos.h:113: SERIAL_CONS_BUF_SIZE = 256.
constexpr size_t kSerialConsBufSize = 256;
// XNU osfmk/console/serial_general.c:163: pos < SERIAL_CONS_BUF_SIZE - 1,
// reserving 1 byte for '\n' and 1 byte for NUL.
constexpr size_t kMaxLine = kSerialConsBufSize - 2;
constexpr const char kContinuation[] = "+ ";
constexpr size_t kContinuationLen = sizeof(kContinuation) - 1;
// Scratch buffer for variadic formatting; covers the widest driver lines
// (up to 960 bytes in GPU qualification notes) on XNU's 16 KiB kernel stack.
constexpr size_t kFormatBufSize = 1024;

// Splits `text` on '\n' into logical lines and wraps any logical line that
// would exceed kMaxLine (including `prefix`) into continuation pieces starting
// with `prefix` followed by "+ ". Calls `emit(const char *)` once per output
// line (without a trailing '\n').
template <typename Emit>
inline void emitLines(const char *prefix, const char *text, Emit &&emit)
{
  if (!prefix) prefix = "";
  if (!text) text = "";

  size_t prefixLen = strlen(prefix);
  constexpr size_t kMaxPrefix = kMaxLine - kContinuationLen - 1;
  if (prefixLen > kMaxPrefix) prefixLen = kMaxPrefix;

  const size_t firstCap = kMaxLine - prefixLen;
  const size_t contCap = kMaxLine - prefixLen - kContinuationLen;

  char out[kMaxLine + 1];
  memcpy(out, prefix, prefixLen);

  auto emitLogical = [&](const char *seg, size_t len) {
    if (len == 0) {
      out[prefixLen] = '\0';
      emit(out);
      return;
    }
    size_t at = 0;
    while (at < len) {
      const bool cont = at > 0;
      const size_t cap = cont ? contCap : firstCap;
      const size_t take = (len - at) < cap ? (len - at) : cap;
      size_t pos = prefixLen;
      if (cont) {
        memcpy(out + pos, kContinuation, kContinuationLen);
        pos += kContinuationLen;
      }
      memcpy(out + pos, seg + at, take);
      pos += take;
      out[pos] = '\0';
      emit(out);
      at += take;
    }
  };

  const char *p = text;
  if (*p == '\0') {
    emitLogical(p, 0);
    return;
  }
  while (*p != '\0') {
    const char *end = p;
    while (*end != '\0' && *end != '\n') ++end;
    emitLogical(p, size_t(end - p));
    p = (*end == '\n') ? (end + 1) : end;
  }
}

template <typename Emit>
inline void vemitf(const char *prefix, Emit &&emit, const char *fmt, va_list ap)
{
  char buf[kFormatBufSize];
  const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  if (n < 0) buf[0] = '\0';
  emitLines(prefix, buf, emit);
}

#ifdef ERHAI_LOG_HAVE_IOLOG
inline void logLine(const char *prefix, const char *text)
{
  emitLines(prefix, text, [](const char *line) { IOLog("%s\n", line); });
}

inline void vlogf(const char *prefix, const char *fmt, va_list ap)
{
  vemitf(prefix, [](const char *line) { IOLog("%s\n", line); }, fmt, ap);
}

__attribute__((format(printf, 2, 3))) inline void logf(const char *prefix, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vlogf(prefix, fmt, ap);
  va_end(ap);
}
#endif

}  // namespace erhai_log
