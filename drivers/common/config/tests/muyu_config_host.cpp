// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan host unit tests for drivers/common/include/MuyuConfig.h.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "MuyuConfig.h"

namespace {

struct Entry {
  std::string path;  // only used for ADT
  std::string key;
  MuyuConfig::RawValue val;
  std::vector<uint8_t> storage;
};

struct MockStore {
  std::vector<Entry> sysctls;
  std::vector<Entry> adts;
  std::vector<Entry> bootArgs;

  static MuyuConfig::RawValue makeStr(const char *s)
  {
    MuyuConfig::RawValue rv;
    rv.kind = MuyuConfig::ValueKind::String;
    strncpy(rv.text, s, sizeof(rv.text) - 1);
    return rv;
  }

  static MuyuConfig::RawValue makeU64(uint64_t u)
  {
    MuyuConfig::RawValue rv;
    rv.kind = MuyuConfig::ValueKind::Uint;
    rv.u = u;
    return rv;
  }

  static MuyuConfig::RawValue makeI64(int64_t i)
  {
    MuyuConfig::RawValue rv;
    rv.kind = MuyuConfig::ValueKind::Int;
    rv.i = i;
    return rv;
  }

  static MuyuConfig::RawValue makeBool(bool b)
  {
    MuyuConfig::RawValue rv;
    rv.kind = MuyuConfig::ValueKind::Bool;
    rv.b = b;
    return rv;
  }

  void addBytes(std::vector<Entry> &vec, const char *path, const char *key, std::vector<uint8_t> data)
  {
    Entry e;
    e.path = path ? path : "";
    e.key = key;
    e.storage = std::move(data);
    e.val.kind = MuyuConfig::ValueKind::Bytes;
    e.val.bytes = e.storage.data();
    e.val.len = e.storage.size();
    vec.push_back(std::move(e));
  }

  static bool lookup(const std::vector<Entry> &vec, const char *path, const char *key, MuyuConfig::RawValue *out)
  {
    for (const auto &e : vec) {
      if (path && e.path != path) continue;
      if (e.key == key) {
        *out = e.val;
        if (out->kind == MuyuConfig::ValueKind::Bytes) {
          out->bytes = e.storage.data();
          out->len = e.storage.size();
        }
        return true;
      }
    }
    return false;
  }

  static bool readSysctl(void *ctx, const char *key, MuyuConfig::RawValue *out)
  {
    return lookup(static_cast<MockStore *>(ctx)->sysctls, nullptr, key, out);
  }

  static bool readAdt(void *ctx, const char *path, const char *key, MuyuConfig::RawValue *out)
  {
    return lookup(static_cast<MockStore *>(ctx)->adts, path, key, out);
  }

  static bool readBootArg(void *ctx, const char *key, MuyuConfig::RawValue *out)
  {
    return lookup(static_cast<MockStore *>(ctx)->bootArgs, nullptr, key, out);
  }

  MuyuConfig::Backend backend()
  {
    MuyuConfig::Backend be;
    be.ctx = this;
    be.readSysctl = readSysctl;
    be.readAdt = readAdt;
    be.readBootArg = readBootArg;
    return be;
  }
};

void testPriorityOrder()
{
  MockStore st;
  const auto be = st.backend();
  MuyuConfig::Source src = MuyuConfig::Source::Default;
  MuyuConfig::Options opts;
  opts.adtPath = "/arm-io/dpu";
  opts.backend = &be;
  opts.outSource = &src;

  // Tier 4: default only.
  assert(MuyuConfig::get("piano-dpu-flip", uint32_t(1), opts) == 1u);
  assert(src == MuyuConfig::Source::Default);

  // Tier 3: boot-arg beats default.
  st.bootArgs.push_back({"", "piano-dpu-flip", MockStore::makeStr("2"), {}});
  assert(MuyuConfig::get("piano-dpu-flip", uint32_t(1), opts) == 2u);
  assert(src == MuyuConfig::Source::BootArg);

  // Tier 2: /chosen ADT beats boot-arg.
  st.addBytes(st.adts, "/chosen", "piano-dpu-flip", {3, 0, 0, 0});
  assert(MuyuConfig::get("piano-dpu-flip", uint32_t(1), opts) == 3u);
  assert(src == MuyuConfig::Source::Adt);

  // Tier 2: specific adtPath beats /chosen ADT.
  st.addBytes(st.adts, "/arm-io/dpu", "piano-dpu-flip", {4, 0, 0, 0});
  assert(MuyuConfig::get("piano-dpu-flip", uint32_t(1), opts) == 4u);
  assert(src == MuyuConfig::Source::Adt);

  // Tier 1: sysctl override beats everything.
  st.sysctls.push_back({"", "piano-dpu-flip", MockStore::makeU64(5), {}});
  assert(MuyuConfig::get("piano-dpu-flip", uint32_t(1), opts) == 5u);
  assert(src == MuyuConfig::Source::Sysctl);
}

void testCheckChosenDisabled()
{
  MockStore st;
  const auto be = st.backend();
  MuyuConfig::Source src = MuyuConfig::Source::Default;
  MuyuConfig::Options opts;
  opts.adtPath = "/arm-io/dpu";
  opts.checkChosen = false;
  opts.backend = &be;
  opts.outSource = &src;

  st.addBytes(st.adts, "/chosen", "piano-dpu-ubwc", {9, 0, 0, 0});
  st.bootArgs.push_back({"", "piano-dpu-ubwc", MockStore::makeStr("2"), {}});
  assert(MuyuConfig::get("piano-dpu-ubwc", uint32_t(0), opts) == 2u);
  assert(src == MuyuConfig::Source::BootArg);
}

void testAliasesAndTierPrecedence()
{
  MockStore st;
  const auto be = st.backend();
  MuyuConfig::Source src = MuyuConfig::Source::Default;
  MuyuConfig::Options opts;
  opts.adtPath = "/chosen";
  opts.backend = &be;
  opts.outSource = &src;

  // sm8750-* finds piano-* and muyu-* aliases.
  st.bootArgs.push_back({"", "muyu-policy", MockStore::makeStr("1"), {}});
  assert(MuyuConfig::get("sm8750-policy", uint32_t(2), opts) == 1u);
  assert(src == MuyuConfig::Source::BootArg);

  // Exact key beats alias within the same tier.
  st.bootArgs.push_back({"", "sm8750-policy", MockStore::makeStr("0"), {}});
  assert(MuyuConfig::get("sm8750-policy", uint32_t(2), opts) == 0u);
  assert(src == MuyuConfig::Source::BootArg);

  // Alias in ADT (higher tier) beats exact key in boot-args (lower tier).
  st.addBytes(st.adts, "/chosen", "piano-policy", {2, 0, 0, 0});
  assert(MuyuConfig::get("sm8750-policy", uint32_t(1), opts) == 2u);
  assert(src == MuyuConfig::Source::Adt);

  // Explicit alias (e.g. erhai-backlight).
  MuyuConfig::Options blOpts;
  blOpts.alias = "erhai-backlight";
  blOpts.backend = &be;
  blOpts.outSource = &src;
  st.bootArgs.push_back({"", "erhai-backlight", MockStore::makeStr("2"), {}});
  assert(MuyuConfig::get("muyu-backlight", uint32_t(0), blOpts) == 2u);
  assert(src == MuyuConfig::Source::BootArg);

  // Reverse alias lookup: piano-* finds sm8750-* and muyu-*.
  st.bootArgs.push_back({"", "sm8750-foo", MockStore::makeStr("77"), {}});
  assert(MuyuConfig::get("piano-foo", uint32_t(0), opts) == 77u);
  assert(MuyuConfig::get("muyu-foo", uint32_t(0), opts) == 77u);
}

void testTypedGettersAndInvalidFallback()
{
  MockStore st;
  const auto be = st.backend();
  MuyuConfig::Source src = MuyuConfig::Source::Default;
  MuyuConfig::Options opts;
  opts.adtPath = "/chosen";
  opts.backend = &be;
  opts.outSource = &src;

  // bool: invalid sysctl/ADT falls through to valid boot-arg.
  st.sysctls.push_back({"", "muyu-flag", MockStore::makeStr("maybe"), {}});
  st.addBytes(st.adts, "/chosen", "muyu-flag", {'n', 'o', 'p', 'e', 0});
  st.bootArgs.push_back({"", "muyu-flag", MockStore::makeStr("YES"), {}});
  assert(MuyuConfig::get("muyu-flag", false, opts) == true);
  assert(src == MuyuConfig::Source::BootArg);

  // bool false forms.
  st.sysctls.clear();
  st.adts.clear();
  st.bootArgs.clear();
  st.bootArgs.push_back({"", "b0", MockStore::makeStr("0"), {}});
  st.bootArgs.push_back({"", "bf", MockStore::makeStr("False"), {}});
  st.bootArgs.push_back({"", "bn", MockStore::makeStr("no"), {}});
  st.bootArgs.push_back({"", "bo", MockStore::makeStr("off"), {}});
  st.bootArgs.push_back({"", "bon", MockStore::makeStr("on"), {}});
  st.addBytes(st.adts, "/chosen", "braw1", {1});
  st.addBytes(st.adts, "/chosen", "braw0", {0});
  st.addBytes(st.adts, "/chosen", "byes", {'y', 'e', 's', 0});
  st.addBytes(st.adts, "/chosen", "bno", {'n', 'o', 0});
  assert(MuyuConfig::getBool("b0", true, opts) == false);
  assert(MuyuConfig::getBool("bf", true, opts) == false);
  assert(MuyuConfig::getBool("bn", true, opts) == false);
  assert(MuyuConfig::getBool("bo", true, opts) == false);
  assert(MuyuConfig::getBool("bon", false, opts) == true);
  assert(MuyuConfig::getBool("braw1", false, opts) == true);
  assert(MuyuConfig::getBool("braw0", true, opts) == false);
  assert(MuyuConfig::getBool("byes", false, opts) == true);
  assert(MuyuConfig::getBool("bno", true, opts) == false);

  // u32: hex, overflow, negative, trailing junk.
  st.bootArgs.push_back({"", "u_hex", MockStore::makeStr("0x1a"), {}});
  st.bootArgs.push_back({"", "u_neg", MockStore::makeStr("-5"), {}});
  st.bootArgs.push_back({"", "u_big", MockStore::makeStr("4294967296"), {}});
  st.bootArgs.push_back({"", "u_junk", MockStore::makeStr("12abc"), {}});
  assert(MuyuConfig::getU32("u_hex", 0u, opts) == 0x1au);
  assert(MuyuConfig::getU32("u_neg", 99u, opts) == 99u && src == MuyuConfig::Source::Default);
  assert(MuyuConfig::getU32("u_big", 99u, opts) == 99u && src == MuyuConfig::Source::Default);
  assert(MuyuConfig::getU32("u_junk", 99u, opts) == 99u && src == MuyuConfig::Source::Default);

  // u64: 8-byte LE ADT + hex boot-arg.
  st.addBytes(st.adts, "/chosen", "pstore", {0x00, 0x00, 0x00, 0xa7, 0x00, 0x00, 0x00, 0x00});
  assert(MuyuConfig::getU64("pstore", 0ULL, opts) == 0xa7000000ULL);
  st.bootArgs.push_back({"", "pstore_ba", MockStore::makeStr("0x100000000"), {}});
  assert(MuyuConfig::get("pstore_ba", uint64_t(0), opts) == 0x100000000ULL);

  // i32: negative, positive, overflow, 4-byte LE ADT.
  st.bootArgs.push_back({"", "i_neg", MockStore::makeStr("-42"), {}});
  st.bootArgs.push_back({"", "i_over", MockStore::makeStr("2147483648"), {}});
  st.bootArgs.push_back({"", "i_under", MockStore::makeStr("-2147483649"), {}});
  st.addBytes(st.adts, "/chosen", "i_adt", {0xfe, 0xff, 0xff, 0xff});  // -2
  assert(MuyuConfig::get("i_neg", int32_t(0), opts) == -42);
  assert(MuyuConfig::get("i_over", int32_t(7), opts) == 7 && src == MuyuConfig::Source::Default);
  assert(MuyuConfig::get("i_under", int32_t(7), opts) == 7 && src == MuyuConfig::Source::Default);
  assert(MuyuConfig::get("i_adt", int32_t(0), opts) == -2 && src == MuyuConfig::Source::Adt);

  // string: ADT NUL-terminated bytes, truncation rejection falls through, default fallback.
  char buf[8] = {};
  st.addBytes(st.adts, "/chosen", "s_long", {'t', 'o', 'o', '_', 'l', 'o', 'n', 'g', '!', 0});
  st.bootArgs.push_back({"", "s_long", MockStore::makeStr("ok"), {}});
  assert(MuyuConfig::get("s_long", "def", buf, sizeof(buf), opts) == true);
  assert(strcmp(buf, "ok") == 0 && src == MuyuConfig::Source::BootArg);

  assert(MuyuConfig::get("s_missing", "def", buf, sizeof(buf), opts) == false);
  assert(strcmp(buf, "def") == 0 && src == MuyuConfig::Source::Default);

  // present() check.
  assert(MuyuConfig::present("i_neg", opts) == true);
  assert(MuyuConfig::present("no-such-key", opts) == false);

  // Null/empty key safety.
  assert(MuyuConfig::get(nullptr, uint32_t(123), opts) == 123u && src == MuyuConfig::Source::Default);
  assert(MuyuConfig::get("", true, opts) == true && src == MuyuConfig::Source::Default);
  assert(MuyuConfig::get("x", "def", nullptr, 0, opts) == false);
}

void testSysctlInvalidFallsThroughToAdt()
{
  MockStore st;
  const auto be = st.backend();
  MuyuConfig::Source src = MuyuConfig::Source::Default;
  MuyuConfig::Options opts;
  opts.adtPath = "/chosen";
  opts.backend = &be;
  opts.outSource = &src;

  st.sysctls.push_back({"", "muyu-mode", MockStore::makeStr("not-a-number"), {}});
  st.addBytes(st.adts, "/chosen", "muyu-mode", {2, 0, 0, 0});
  assert(MuyuConfig::getU32("muyu-mode", 0u, opts) == 2u);
  assert(src == MuyuConfig::Source::Adt);
}

}  // namespace

int main()
{
  testPriorityOrder();
  testCheckChosenDisabled();
  testAliasesAndTierPrecedence();
  testTypedGettersAndInvalidFallback();
  testSysctlInvalidFallsThroughToAdt();
  printf("muyu_config_host: ok\n");
  return 0;
}
