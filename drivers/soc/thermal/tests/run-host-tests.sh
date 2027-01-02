#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host unit tests (ASan + UBSan by default) for Xiaomi Pad 7 Pro (muyu) thermal and bus helpers.
set -euo pipefail

TESTS_DIR=$(cd "$(dirname "$0")" && pwd)

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

SAN_FLAGS=(-fsanitize=address,undefined -fno-omit-frame-pointer)
if [[ ${1:-} == --no-sanitize ]]; then
  SAN_FLAGS=()
fi

CXX=${CXX:-clang++}
WARN_FLAGS=(-Wall -Wextra -Werror)

for test in muyu_thermal_host governor_host sched_governor_host muyu_rpmh_cmddb_host muyu_thermal_pressure_host muyu_dark_bus_opp_host muyu_storage_boost_host muyu_l3_epss_host muyu_sched_edge_dynamic_host muyu_cpuidle_pred_host; do
  "$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -fno-sanitize-recover=all \
    "$TESTS_DIR/$test.cpp" -o "$TMP/$test"
  "$TMP/$test"
done
