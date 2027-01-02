#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
D="$(cd "$(dirname "$0")" && pwd)"
T="$(mktemp -d "${TMPDIR:-/tmp}/pianodwc3-tests.XXXXXX")"
trap 'rm -rf "$T"' EXIT
CXX="${CXX:-clang++}"
for source in usb_gadget_host.cpp usb_handoff_host.cpp ncm_host.cpp usb_idle_host.cpp usb_sleep_clocks_host.cpp; do
  "$CXX" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -g -I"$D/.." "$D/$source" -o "$T/${source%.cpp}"
  "$T/${source%.cpp}"
done
