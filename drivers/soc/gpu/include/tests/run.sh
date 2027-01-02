#!/bin/bash
# Host tests of package/include's shared protocols: Sm8750ScmLock.h (the kernel-wide secure-call lock),
# PianoWcnRails.h (the WCN7850 PMU's rails shared by Wi-Fi and Bluetooth) and Sm8750MmVotes.h (the
# MXC/MMCX/MM1 votes shared by video and camera) and Sm8750Spmi.h (the SPMI transaction lock every
# kext that drives the PMIC arbiter shares: its test runs PianoWifi's, PianoPower's, PianoInput's, PianoThermal's
# and PianoTorch's own accessors at once on a model of the arbiter). The build scripts of PianoA830, PianoPower, PianoVideo,
# PianoCamera, PianoBluetooth and PianoWifi run it before their own tests (one full image build runs it several times already).
set -euo pipefail
P=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
flags=(-I "$P/../../../common/include" -I "$P/tests" -Wall -Wextra -Werror)
if [[ ${1:-} == --sanitize ]]; then
  flags+=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
fi
ROOT=$(cd "$P/../../../.." && pwd)
python3 "$ROOT/drivers/soc/wifi/board-header.py" "$ROOT/boards/muyu/board.toml" "$T/MuyuWifiBoard.h"
flags+=(-I "$ROOT/drivers/soc/wifi/include" -I "$T")
"${CC:-cc}" -std=c11 "${flags[@]}" -c "$P/../kits/AdrenoPM4/AdrenoPM4.c" -o "$T/pm4.o"
adreno="$P/../drivers/Adreno740"
display="$ROOT/drivers/soc/display"
"${CXX:-c++}" -std=c++20 -pthread -O1 "${flags[@]}" -I "$P" -I "$P/../kits/AdrenoPM4" -I "$P/tests/stubs" -I "$adreno" -I "$display" -I "$display/NativeGopDisplay" \
  "$P/tests/gpu_display_adversarial_host.cpp" "$adreno/NativeAdrenoRing.cpp" "$adreno/NativeAdrenoPreempt.cpp" "$T/pm4.o" -o "$T/gpu_display"
"$T/gpu_display"
if [[ -n ${SPMI_REFERENCE:-} ]]; then
  for h in PianoThermal/PmicAdc.h PianoTorch/TorchCore.h; do
    [[ -f "$SPMI_REFERENCE/package/$h" ]] || { echo "Missing $SPMI_REFERENCE/package/$h" >&2; exit 1; }
  done
  flags+=(-I "$SPMI_REFERENCE/package")
fi
"${CXX:-c++}" -std=c++20 -pthread "${flags[@]}" -I "$adreno" "$P/tests/suspend_gate_host.cpp" -o "$T/suspend_gate_host"
"$T/suspend_gate_host"
for t in scm_lock_host wcn_rails_host mm_votes_host spmi_lock_host extra_ram_host gpu_suspend_host gpu_rscc_host; do
  "${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$P" -I "$P/../package" "$P/tests/$t.cpp" -o "$T/$t"
  "$T/$t"
done
# PianoExtraRam.h's allow/never tables against firmware/patches/darwinboot/region0-allow.json.
if [[ -f "$ROOT/firmware/patches/darwinboot/region0-allow.json" ]]; then
  python3 "$P/tests/region0_allow_check.py"
else
  python3 "$P/tests/region0_allow_check.py" --header-only
fi
python3 "$P/tests/muyu_extraram_overlap_check.py"
# The protocol halves are plain C too.
printf '#include "Sm8750ScmLock.h"\n#include "PianoWcnRails.h"\n#include "Sm8750MmVotes.h"\n#include "Sm8750Spmi.h"\nint main(void) { return sm8750_scm_lock_owner(0) == 0 && piano_wcn_rails_owners(0) == 0 && sm8750_mm_need(0, 0, 0) == 0 && sm8750_spmi_owner(0) == 0 ? 0 : 1; }\n' > "$T/c.c"
"${CC:-cc}" -std=c11 "${flags[@]}" -I "$P" "$T/c.c" -o "$T/c" && "$T/c"
