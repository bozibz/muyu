#!/system/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run with adb shell sh. Read-only snapshot. Does not change tracing or power state.
echo "device=$(getprop ro.product.device) build=$(getprop ro.build.version.incremental)"
uname -r
echo "boot_id=$(cat /proc/sys/kernel/random/boot_id) bootreason=$(getprop ro.boot.bootreason) reason=$(getprop sys.boot.reason)"
echo '-- PMIC reset history (no timestamps)'
if [ -r /sys/kernel/pmic_pon_log/pon_log_full ]; then
    tr -d '\000' < /sys/kernel/pmic_pon_log/pon_log_full
    echo
else
    echo unavailable
fi
for f in /proc/uptime /proc/apss_sleep_stats /sys/power/pm_wakeup_irq /sys/class/backlight/*/brightness /sys/class/backlight/*/bl_power /sys/power/mem_sleep \
    /sys/power/suspend_stats/success /sys/power/suspend_stats/fail /sys/power/suspend_stats/last_failed_errno \
    /sys/power/suspend_stats/last_failed_dev /sys/power/suspend_stats/last_failed_step \
    /sys/power/system_sleep/stats /sys/power/rpmh_stats/master_stats \
    /sys/kernel/debug/wakeup_sources /sys/kernel/wakeup_reasons/last_resume_reason \
    /sys/kernel/wakeup_reasons/last_suspend_time /sys/module/msm_drm/parameters/dsi_display0 \
    /sys/kernel/debug/qcom_sleep_stats/aosd /sys/kernel/debug/qcom_sleep_stats/cxsd \
    /sys/kernel/debug/qcom_sleep_stats/ddr; do
    echo "-- $f"
    if [ -r "$f" ]; then cat "$f" || echo 'read failed'; else echo 'unavailable'; fi
done
for f in /vendor/lib/modules/msm_drm.ko /vendor_dlkm/lib/modules/msm_drm.ko /lib/modules/msm_drm.ko; do
    if [ -r "$f" ]; then sha256sum "$f"; fi
done
echo '-- CPU idle counters'
for d in /sys/devices/system/cpu/cpu[0-9]*/cpuidle/state*; do
    [ -r "$d/name" ] || continue
    echo "$d $(cat "$d/name") usage=$(cat "$d/usage") us=$(cat "$d/time")"
done
echo '-- Wakeup class counters'
for d in /sys/class/wakeup/wakeup*; do
    [ -r "$d/name" ] || continue
    read -r name < "$d/name"
    read -r events < "$d/event_count"
    read -r wakes < "$d/wakeup_count"
    read -r active < "$d/active_time_ms"
    read -r total < "$d/total_time_ms"
    echo "$d $name events=$events wakes=$wakes active_ms=$active total_ms=$total"
done
echo '-- PCI device from last failed suspend'
if [ -n "$(cat /sys/power/suspend_stats/last_failed_dev 2>/dev/null)" ]; then
    dev=$(cat /sys/power/suspend_stats/last_failed_dev)
    for key in vendor device class power/control power/runtime_status; do
        [ -r "/sys/bus/pci/devices/$dev/$key" ] && echo "$dev $key=$(cat "/sys/bus/pci/devices/$dev/$key")"
    done
fi
echo '-- Android suspend duration and wakeup histogram'
dumpsys suspend_control_internal --suspend_controls --wakeups
echo '-- Power state'
dumpsys power | grep -E 'mWakefulness=|mLastWakeReason=|mLastSleepReason=|mIsPowered=|mHolding.*SuspendBlocker=|Display Power: state='
cat /proc/uptime
