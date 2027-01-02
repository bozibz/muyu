#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Live-hardware full regression probe (~10 s) for Xiaomi Pad 7 Pro (muyu, SM8635,
# 12 GiB, WCN7850, Adreno 735 TurnipMetal/NativeMetal, CSOT O81 120 Hz, Audio,
# Touch, USB, UFS, BT, Power/Thermal): 12 critical hardware/system invariants as a
# structured PASS/FAIL table. Run directly on the tablet or pipe via ssh/usb-shell:
#   bash -s < tools/live-regression-probe.sh
# Exit 0 only when every check passes; any FAIL exits non-zero. Pure bash, no compilation.
set -u

fails=0
results=()

add_result() { results+=("$1|$2|$3"); }

# bounded <seconds> <command...>: run with a wall-clock kill bound (macOS has no coreutils timeout).
bounded() {
  local secs=$1; shift
  "$@" & local pid=$!
  ( sleep "$secs" && kill "$pid" 2>/dev/null ) >/dev/null 2>&1 & local watcher=$!
  wait "$pid" 2>/dev/null
  local rc=$?
  kill "$watcher" 2>/dev/null
  wait "$watcher" 2>/dev/null
  return $rc
}

boot_args_all="$(sysctl -n kern.bootargs 2>/dev/null || true) $(ioreg -r -p IODeviceTree -n chosen -l -d 1 -w 0 2>/dev/null || true)"

# ---- 1. Available RAM (SM8635 muyu 12 GiB floor; supports MUYU_RAM_GB / PIANO_RAM_GB override) ----
mem_mode=$(printf '%s' "$boot_args_all" | grep -oE '(piano|muyu)-mem-mode=[a-z0-9]+' | tail -1 | cut -d= -f2)
mem=$(sysctl -n hw.memsize 2>/dev/null || echo 0)
dram_banks_hex=$(ioreg -r -p IODeviceTree -n chosen -l -d 1 -w 0 2>/dev/null \
  | sed -n 's/.*"darwinboot-dram-banks"[[:space:]]*=[[:space:]]*<\([0-9a-fA-F ]*\)>.*/\1/p' \
  | tr -d '[:space:]' | head -1)
dram_total=0
off=0
hex_len=${#dram_banks_hex}
while [ $((off + 32)) -le "$hex_len" ]; do
  sz_le=${dram_banks_hex:$((off + 16)):16}
  sz_be="${sz_le:14:2}${sz_le:12:2}${sz_le:10:2}${sz_le:8:2}${sz_le:6:2}${sz_le:4:2}${sz_le:2:2}${sz_le:0:2}"
  bank_sz=$((16#$sz_be))
  dram_total=$((dram_total + bank_sz))
  off=$((off + 32))
done
ram_override="${MUYU_RAM_GB:-${PIANO_RAM_GB:-}}"
case "$ram_override" in
  8|12|16|24) ram_tier="$ram_override" ;;
  *)
    if [ "$dram_total" -ge 21474836480 ]; then ram_tier=24
    elif [ "$dram_total" -ge 15032385536 ]; then ram_tier=16
    elif [ "$dram_total" -ge 10737418240 ]; then ram_tier=12
    elif [ "$dram_total" -ge 6442450944 ]; then ram_tier=8
    else ram_tier=12
    fi ;;
esac
case "$ram_tier" in
  24) if [ "$mem_mode" = "adopted" ]; then need=23622320128; else need=21474836480; fi ;; # 22 / 20 GiB
  16) if [ "$mem_mode" = "adopted" ]; then need=15032385536; else need=13421772800; fi ;; # 14 / 12.5 GiB
  12) if [ "$mem_mode" = "adopted" ]; then need=10737418240; else need=8053063680;  fi ;; # 10 / 7.5 GiB
  8)  if [ "$mem_mode" = "adopted" ]; then need=5905580032;  else need=4831838208;  fi ;; # 5.5 / 4.5 GiB
esac
if [ "$mem" -ge "$need" ] 2>/dev/null; then
  add_result PASS "01 RAM (muyu 12G)" "hw.memsize=$mem >= $need (tier=${ram_tier}G mem-mode=${mem_mode:-default})"
else
  add_result FAIL "01 RAM (muyu 12G)" "hw.memsize=$mem < $need (tier=${ram_tier}G mem-mode=${mem_mode:-default})"
fi

# ---- 2. UFS Storage & lifs (NativeUfs registered + diskutil list < 5 s) ----
ufs_reg=$(ioreg -rc NativeUfs 2>/dev/null || true)
if printf '%s' "$ufs_reg" | grep -q "class NativeUfs" && bounded 5 /usr/sbin/diskutil list >/dev/null 2>&1; then
  add_result PASS "02 UFS & lifs" "NativeUfs registered + diskutil list returned within 5 s"
else
  add_result FAIL "02 UFS & lifs" "NativeUfs missing or diskutil list timed out/failed (>5 s)"
fi

# ---- 3. USB Host A2 (PianoXhciHost registered or device-role armed) ----
if ioreg -rc PianoXhciHost 2>/dev/null | grep -q "class PianoXhciHost"; then
  add_result PASS "03 USB Host A2" "PianoXhciHost registered (A2 controller live)"
else
  usb_host=$(ioreg -rc PianoUsbHost 2>/dev/null || true)
  usb_tree=$(ioreg -l -d 1 2>/dev/null || true)
  if { printf '%s' "$usb_host" | grep -q "PianoUsbUcsiSharedA2c" || printf '%s' "$usb_host" | grep -q "piano-usbhost-handoff"; } \
     && printf '%s' "$usb_tree" | grep -q '"PianoXhciHost"='; then
    add_result PASS "03 USB Host A2" "device role armed (PianoUsbHost handoff + PianoXhciHost service)"
  else
    add_result FAIL "03 USB Host A2" "PianoXhciHost not registered and device role not armed"
  fi
fi

# ---- 4. SoftwareAES / NativeAES FairPlay (NativeAESSoftwareKeysOnly=Yes or aes_reg=1) ----
aes_reg=$(ioreg -rc NativeAES -d 1 2>/dev/null || true)
diag=$(sysctl machdep.piano_fairplay_diag 2>/dev/null || true)
if printf '%s' "$aes_reg" | grep -q '"NativeAESSoftwareKeysOnly" = Yes'; then
  add_result PASS "04 SoftwareAES FairPlay" "NativeAES registered (NativeAESSoftwareKeysOnly=Yes)"
elif printf '%s' "$diag" | grep -q "aes_reg=1"; then
  add_result PASS "04 SoftwareAES FairPlay" "$diag"
else
  add_result FAIL "04 SoftwareAES FairPlay" "NativeAES lacks NativeAESSoftwareKeysOnly=Yes and machdep.piano_fairplay_diag missing/aes_reg!=1: ${diag:-<none>}"
fi

# ---- 5. Audio (AW88261 quad speakers + WCD939x mic) ----
audio=$(bounded 8 /usr/sbin/system_profiler SPAudioDataType 2>/dev/null || true)
if printf '%s' "$audio" | grep -q "Internal Microphone" && printf '%s' "$audio" | grep -q "Internal Speakers"; then
  add_result PASS "05 Audio (AW88261/WCD939x)" "Internal Microphone + Internal Speakers published"
else
  add_result FAIL "05 Audio (AW88261/WCD939x)" "SPAudioDataType lacks Internal Microphone or Internal Speakers"
fi

# ---- 6. Wi-Fi WCN7850 primary (en0) + PianoAirLink AWDL ----
wifi_ports=$(networksetup -listallhardwareports 2>/dev/null || true)
wifi_if=$(ioreg -rc PianoWifi80211 -d 1 2>/dev/null || true)
airlink_reg=$(ioreg -rc PianoAirLinkController -d 1 2>/dev/null || true)
if printf '%s' "$wifi_ports" | grep -B2 "Device: en0" | grep -q "Wi-Fi"; then
  awdl_note="awdl=absent"
  if printf '%s' "$airlink_reg" | grep -q "class PianoAirLinkController"; then
    awdl_note="PianoAirLink=live"
  fi
  grant_ok=""
  if printf '%s' "$wifi_if" | grep -q "wifip2pd"; then
    grant_ok=" multi-grant=ok"
  fi
  add_result PASS "06 Wi-Fi WCN7850 (en0)" "en0 is Wi-Fi hardware port (${awdl_note}${grant_ok})"
else
  add_result FAIL "06 Wi-Fi WCN7850 (en0)" "en0 is not a Wi-Fi hardware port"
fi

# ---- 7. Bluetooth WCN7850 (Sm8750Bluetooth host-ready + H4 shim) ----
bt_reg=$(ioreg -rc Sm8750Bluetooth -d 1 2>/dev/null || true)
if printf '%s' "$bt_reg" | grep -q '"sm8750-bt-host-ready" = Yes'; then
  rand_inj=$(printf '%s' "$bt_reg" | sed -n 's/.*"sm8750-bt-h4-rand-injected" = \([0-9]*\).*/\1/p' | head -1)
  add_result PASS "07 Bluetooth WCN7850" "Sm8750Bluetooth host-ready=Yes (rand2005_inj=${rand_inj:-0})"
else
  add_result FAIL "07 Bluetooth WCN7850" "Sm8750Bluetooth lacks sm8750-bt-host-ready=Yes"
fi

# ---- 8. Display 120 Hz zero-copy (CSOT O81 PianoDpu) ----
dpu=$(ioreg -rc PianoDpu -d 1 2>/dev/null || true)
if printf '%s' "$dpu" | grep -q '"piano-dpu-refresh-hz" = 120'; then
  add_result PASS "08 Display 120 Hz (O81)" "piano-dpu-refresh-hz=120 on PianoDpu"
else
  add_result FAIL "08 Display 120 Hz (O81)" "PianoDpu lacks piano-dpu-refresh-hz=120"
fi

# ---- 9. GPU TurnipMetal / NativeMetal (Adreno 735 / MuyuGpu) ----
gpu_reg=$(ioreg -rc NativeAdrenoGpuPublished -d 1 2>/dev/null || true)
[ -n "$gpu_reg" ] || gpu_reg=$(ioreg -rc MuyuGpu -d 1 2>/dev/null || true)
gpu_mhz=$(sysctl -n machdep.muyu_gpu_gx_mhz 2>/dev/null || true)
gpu_llcc=$(sysctl -n machdep.muyu_gpu_llcc_status 2>/dev/null || true)
metal_bundle=""
for cand in \
  /System/Library/Extensions/NativeAdrenoMetalV2.bundle \
  /Library/GPUBundles/NativeAdrenoMetalV2.bundle \
  /System/Library/Extensions/NativeAdrenoMetal.bundle; do
  if [ -d "$cand" ]; then
    metal_bundle="$cand"
    break
  fi
done
if [ -n "$metal_bundle" ] && [ -n "$gpu_reg" ] && [ -n "$gpu_mhz" ]; then
  add_result PASS "09 GPU Turnip/NativeMetal" "bundle=$(basename "$metal_bundle") gx_mhz=${gpu_mhz} llcc=${gpu_llcc:-n/a}"
else
  add_result FAIL "09 GPU Turnip/NativeMetal" "bundle=${metal_bundle:-<none>} gpu_reg=$([ -n "$gpu_reg" ] && echo ok || echo absent) gx_mhz=${gpu_mhz:-<none>}"
fi

# ---- 10. Touch (MuyuTouch Novatek NT36532E) ----
touch_reg=$(ioreg -rc MuyuTouchHID -d 1 2>/dev/null || true)
if printf '%s' "$touch_reg" | grep -q "class MuyuTouchHID" \
   && { printf '%s' "$touch_reg" | grep -q '"MuyuTouchLive"' || printf '%s' "$touch_reg" | grep -q '"MuyuTouchStatus"'; }; then
  add_result PASS "10 Touch (NT36532E)" "MuyuTouchHID registered with live/status telemetry"
else
  add_result FAIL "10 Touch (NT36532E)" "MuyuTouchHID missing or lacks live/status telemetry"
fi

# ---- 11. Power & Thermal (MuyuPower PM7550BA/SMB1393 + MuyuThermal TSENS) ----
pwr_reg=$(ioreg -rc MuyuPower -d 1 2>/dev/null || true)
thm_reg=$(ioreg -rc MuyuThermal -d 1 2>/dev/null || true)
if printf '%s' "$pwr_reg" | grep -q "class MuyuPower" && printf '%s' "$thm_reg" | grep -q "class MuyuThermal"; then
  add_result PASS "11 Power & Thermal" "MuyuPower + MuyuThermal registered"
else
  add_result FAIL "11 Power & Thermal" "MuyuPower ($(printf '%s' "$pwr_reg" | grep -q "class MuyuPower" && echo ok || echo absent)) / MuyuThermal ($(printf '%s' "$thm_reg" | grep -q "class MuyuThermal" && echo ok || echo absent))"
fi

# ---- 12. Persistent Data & APFS Volume Groups ----
ram_block=$(ioreg -rc NativeRamBlock -l 2>/dev/null || true)
vg_out=$(bounded 5 /usr/sbin/diskutil apfs listVolumeGroups 2>/dev/null)
vg_rc=$?
block_err_ok=1
if printf '%s' "$ram_block" | grep -q "class NativeRamBlock"; then
  if ! printf '%s' "$ram_block" | grep -Eq '"Errors \(Read\)"[[:space:]]*=[[:space:]]*0([^0-9]|$)' \
     || ! printf '%s' "$ram_block" | grep -Eq '"Errors \(Write\)"[[:space:]]*=[[:space:]]*0([^0-9]|$)'; then
    block_err_ok=0
  fi
fi
if [ "$block_err_ok" -eq 1 ] \
   && df /System/Volumes/Data >/dev/null 2>&1 \
   && [ "$vg_rc" -eq 0 ] \
   && printf '%s' "$vg_out" | grep -q "Volume Group" \
   && ! printf '%s' "$vg_out" | grep -q "No APFS Volume Groups"; then
  add_result PASS "12 Persistent Data & APFS" "Data mounted + APFS volume groups ok + block errors=0"
else
  add_result FAIL "12 Persistent Data & APFS" "Data mount, APFS listVolumeGroups, or block error count failed"
fi

# ---- structured table ----
echo "== live-regression-probe (muyu / Xiaomi Pad 7 Pro SM8635): 12 hardware/system invariants =="
for row in "${results[@]}"; do
  status=${row%%|*}
  rest=${row#*|}
  name=${rest%%|*}
  detail=${rest#*|}
  printf '%-4s  %-28s  %s\n' "$status" "$name" "$detail"
  [ "$status" = FAIL ] && fails=$((fails + 1))
done
echo "== summary: $(( ${#results[@]} - fails )) PASS / $fails FAIL =="
[ "$fails" -eq 0 ]
