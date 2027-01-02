# SPDX-License-Identifier: BSD-2-Clause-Patent
CXX ?= clang++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Werror
INCLUDES := -I../../drivers/common/MuyuDevProxy
UNAME_S := $(shell uname -s)

TARGET := muyu-devproxy-helper
HOST_TEST_BIN := muyu-devproxy-helper-host-test
SRC := muyu-devproxy-helper.cpp

ifeq ($(UNAME_S),Darwin)
LDFLAGS += -framework IOKit -framework CoreFoundation
else
CXXFLAGS += -DMUYU_DEVPROXY_HELPER_HOST_TEST
endif

.PHONY: all host-test clean

all: $(TARGET)

$(TARGET): $(SRC) ../../drivers/common/MuyuDevProxy/DevProxyPolicy.h
	$(CXX) $(CXXFLAGS) $(INCLUDES) $(SRC) $(LDFLAGS) -o $@

$(HOST_TEST_BIN): $(SRC) ../../drivers/common/MuyuDevProxy/DevProxyPolicy.h
	$(CXX) -std=c++20 -O1 -g -Wall -Wextra -Werror \
	  -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all \
	  -DMUYU_DEVPROXY_HELPER_HOST_TEST $(INCLUDES) $(SRC) -o $@

host-test: $(HOST_TEST_BIN)
	@set -euo pipefail; \
	out="$$(printf '%s\n' \
	  '{"op":"info"}' \
	  '{"op":"ranges","kind":0}' \
	  '{"op":"mmio_read","addr":620969984,"width":4}' \
	  '{"op":"mmio_read","addr":620969996,"width":4}' \
	  '{"op":"mmio_read","addr":629194756,"width":4}' \
	  '{"op":"mmio_read","addr":629280864,"width":4}' \
	  '{"op":"mmio_read","addr":629280868,"width":4}' \
	  '{"op":"mmio_read","addr":629281072,"width":4}' \
	  '{"op":"mmio_read","addr":204472320,"width":4}' \
	  '{"op":"mmio_read","addr":182452224,"width":4}' \
	  '{"op":"mmio_read","addr":182472760,"width":4}' \
	  '{"op":"mmio_read","addr":182542336,"width":4}' \
	  '{"op":"mmio_read","addr":182734884,"width":4}' \
	  '{"op":"mmio_read","addr":253034496,"width":4}' \
	  '{"op":"mmio_read","addr":205455360,"width":4}' \
	  '{"op":"mmio_read","addr":1610616612,"width":4}' \
	  '{"op":"mmio_read","addr":29360560,"width":4}' \
	  '{"op":"mmio_read","addr":183639040,"width":4}' \
	  '{"op":"rpmh_read","addr":396492800,"width":4}' \
	  '{"op":"mmio_write","addr":620969984,"width":4,"value":1}' \
	  '{"op":"mmio_write","addr":629280864,"width":4,"value":1}' \
	  '{"op":"mmio_write","addr":182472760,"width":4,"value":1}' \
	  '{"op":"mmio_write","addr":204472320,"width":4,"value":1}' \
	  '{"op":"mmio_write","addr":396492800,"width":4,"value":1}' \
	  '{"op":"mmio_write","addr":205455360,"width":4,"value":1}' \
	  '{"op":"mmio_write","addr":1610616612,"width":4,"value":1}' \
	  '{"op":"mmio_write","addr":29360560,"width":4,"value":1}' \
	  '{"op":"mmio_write","addr":183639040,"width":4,"value":1}' \
	  '{"op":"mmio_read","addr":2177892352,"width":4}' \
	  '{"op":"mmio_read","addr":4286578688,"width":4}' \
	  '{"op":"mmio_read","addr":2147483648,"width":4}' \
	  '{"op":"audit_stats"}' \
	  'not-json' \
	  | ./$(HOST_TEST_BIN) --dry-run)"; \
	printf '%s\n' "$$out" | python3 -c 'import json,sys; lines=[json.loads(l) for l in sys.stdin if l.strip()]; assert len(lines)==33, len(lines); assert lines[0]["status"]==0 and lines[0]["abi_version"]==1; assert lines[1]["status"]==0 and len(lines[1]["ranges"])==23 and all(r["flags"]&1 for r in lines[1]["ranges"]); assert all(lines[i]["status"]==0 for i in range(2,19)); assert all(lines[i]["status"]==9 for i in range(19,28)); assert all(lines[i]["status"]==7 for i in range(28,31)); assert lines[31]["status"]==0 and lines[31]["mmio_reads"]==16 and lines[31]["rpmh_reads"]==1 and lines[31]["denied_count"]==12; assert lines[32]["status"]==3; print("muyu-devproxy-helper host-test PASSED")'

clean:
	rm -rf $(TARGET) $(HOST_TEST_BIN) $(HOST_TEST_BIN).dSYM $(TARGET).dSYM
