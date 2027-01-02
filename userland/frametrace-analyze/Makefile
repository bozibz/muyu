# SPDX-License-Identifier: BSD-2-Clause-Patent
CC ?= cc
CXX ?= c++
SAN_FLAGS ?= -fsanitize=address,undefined -fno-omit-frame-pointer
WARN_FLAGS := -Wall -Wextra -Werror
BUILD_DIR := build

.PHONY: all test clean

all: $(BUILD_DIR)/muyu-trace

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/muyu-trace: muyu-trace.c FrameTraceAnalyze.h ../../drivers/soc/frametrace/FrameTrace.h | $(BUILD_DIR)
	$(CC) -std=c11 $(WARN_FLAGS) -O2 muyu-trace.c -o $@

test: $(BUILD_DIR)/muyu-trace $(BUILD_DIR)/test_frametrace_host $(BUILD_DIR)/test_frametrace_ring_host
	$(BUILD_DIR)/test_frametrace_host
	$(BUILD_DIR)/test_frametrace_ring_host

$(BUILD_DIR)/test_frametrace_host: test_frametrace_host.c FrameTraceAnalyze.h ../../drivers/soc/frametrace/FrameTrace.h | $(BUILD_DIR)
	$(CC) -std=c11 $(WARN_FLAGS) $(SAN_FLAGS) test_frametrace_host.c -lm -o $@

$(BUILD_DIR)/test_frametrace_ring_host: test_frametrace_ring_host.cpp ../../drivers/soc/frametrace/FrameTrace.h | $(BUILD_DIR)
	$(CXX) -std=c++20 $(WARN_FLAGS) $(SAN_FLAGS) -I stubs test_frametrace_ring_host.cpp -o $@

clean:
	rm -rf $(BUILD_DIR)
