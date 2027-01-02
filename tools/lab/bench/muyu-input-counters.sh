#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Snapshot the two existing read-only counter nodes. No IORegistry dump,
# HID open, raw input, switch writes or firmware staging.
set -eu
export LC_ALL=C
sysctl -n kern.muyu_keyboard_diag 2>/dev/null | awk '{
    for(i=1;i<=NF;i++) {
        if($i~/^(st|att|fw|rails|irq|frames|probe_err|read_err|write_err|bad_frame|queries|mt_sent|mouse_sent|hid_err|epoch|last_i2c|probe_read_err|probe_bad_frame|probe_i2c|rom_id|fw_source|keyboard_sent|consumer_sent)=-?[0-9]+$/)
            print "kb_"$i
    }
}'
sysctl -n machdep.muyu_touch_stats 2>/dev/null | awk '{
    for(i=1;i<=NF;i++) {
        if($i~/^(frames|native_sent|native_err|bad_hdr|spi_irqs|spi_timeouts|spi_fallbacks|pacer_drop|wdog_reloads|pen_en|pen_wire|pen_session|pen_in_use|pen_frames|pen_events|pen_event_err|pen_rel|pen_cap)=[0-9]+$/)
            print "touch_"$i
    }
}'
