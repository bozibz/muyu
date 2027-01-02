#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
exec python3 "$(dirname "$0")/host-tests.py" "$@"
