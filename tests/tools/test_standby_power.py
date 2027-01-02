# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the real bench helpers without interacting with the host power manager."""
from pathlib import Path
import subprocess


def test_counters():
    bench = (Path(__file__).resolve().parents[2] / "tools/lab/bench/standby-power-bench.sh").read_text()
    functions = []
    for name in ("parse_piano_sleep", "window_pct", "kv_get", "instant_ma", "gauge_port"):
        start = bench.index(name + "() {")
        functions.append(bench[start:bench.index("\n}", start) + 2])
    checks = r"""
test "$(instant_ma 18446744073709549113)" = -2503
test "$(instant_ma 18446744073709551615)" = -1
test "$(instant_ma -866)" = -866
test "$(instant_ma 876)" = 876
test "$(instant_ma N/A)" = N/A
test "$(gauge_port '"MuyuStandbyGauge" = {"EntryPort"=3,"NowPort"=1}')" = 1
test "$(gauge_port '"MuyuStandbyGauge" = {"NowPort"=3,"EntryPort"=1}')" = 3
test "$(gauge_port '"MuyuStandbyGauge" = {"ResumePort"=1}')" = N/A
row=$(parse_piano_sleep 'suspends 8 (aborted 1), last 59000 ms by power-key, total 180001 ms; wakes: power-key 4 cancelled 2; rpmh aosd 3 entries 100.000 s, cxsd 4 entries 117.001 s, ddr 5 entries 49.000 s; pdc irqs hall:0 pon:4 rtc:20 foreign:0, rtc_feeds:19; pon(a:2 rescue:1)')
echo "$row"
test "$(kv_get "$row" sleep_ms)" = 180001
test "$(kv_get "$row" feeds)" = 19
test "$(kv_get "$row" pon)" = 4
test "$(kv_get "$row" cancelled)" = 2
test "$(kv_get "$row" last_wake)" = power-key
test "$(kv_get "$row" aosd_c)" = 3
row=$(parse_piano_sleep 'rpmh aosd 0 entries 0.000 s, cxsd 0 entries 0.000 s, ddr 0 entries 0.000 s [@0x48/-/0x88]; smem apss 12/14.118s')
test "$(kv_get "$row" aosd_c)" = 0
test "$(kv_get "$row" cxsd_c)" = N/A
test "$(kv_get "$row" cxsd_s)" = N/A
test "$(kv_get "$row" ddr_s)" = 0.000
test "$(kv_get "$row" apss_s)" = 14.118
elapsed_s=120 d_sleep=119000 bt_changed=no
test "$(window_pct 118.8 1)" = 99.00%
test "$(window_pct 119000 1000)" = 99.17%
test "$(window_pct -1 1)" = N/A
bt_changed=yes
test "$(window_pct 119 1)" = N/A
bt_changed=no d_sleep=0
test "$(window_pct 119 1)" = N/A
echo PASS
"""
    subprocess.run(["/bin/sh", "-eu"], input="\n".join(functions) + checks, text=True, check=True)


def test_window_estimates():
    bench = (Path(__file__).resolve().parents[2] / "tools/lab/bench/standby-power-bench.sh").read_text()
    funcs = []
    for name in ("emit", "kv_get", "delta_num", "sleep_delta", "window_pct", "compute_summary"):
        start = bench.index(name + "() {")
        funcs.append(bench[start:bench.index("\n}", start) + 2])
    checks = r"""
OUT_FILE='' PRE_EP=1001 POST_EP=2803 PRE_ISO=start POST_ISO=end WAKE_DETECTED=timer
PRE_BT=same POST_BT=same PRE_WS=123 POST_WS=123
PRE_EXT=No POST_EXT=No PRE_RAW_EXT=No POST_RAW_EXT=No PRE_CHG=No POST_CHG=No
PRE_PORT=1 POST_PORT=1
PRE_VALID=Yes POST_VALID=Yes PRE_UPDATE=1000 POST_UPDATE=2800
PRE_VOLT=4100 POST_VOLT=3900 PRE_RAW_MAH=6000 POST_RAW_MAH=5950
PRE_PCT=75 POST_PCT=74 PRE_FCC=8000
PRE_PS_KV='susp=1 abrt=0 sleep_ms=0'
POST_PS_KV='susp=2 abrt=0 sleep_ms=1799000'
window() { compute_summary | grep -F '[summary] power '; }
expect_no_estimate() {
    line=$(window)
    echo "$line" | grep -q 'avg_mW=N/A pct_per_hr=N/A raw_pct_per_hr=N/A'
}
window | grep -q 'gauge_s=1800 .*avg_mW=400.0 pct_per_hr=2.000 raw_pct_per_hr=1.250'
(POST_RAW_MAH=6000; expect_no_estimate)
(POST_RAW_MAH=6001; expect_no_estimate)
(POST_EXT=Yes; expect_no_estimate)
(POST_RAW_EXT=Yes; expect_no_estimate)
(POST_PORT=3; expect_no_estimate)
(PRE_PORT=2; expect_no_estimate)
(POST_PORT=N/A; expect_no_estimate)
(PRE_VALID=No; expect_no_estimate)
(POST_UPDATE=2740; expect_no_estimate)
(POST_CHG=Yes; expect_no_estimate)
(POST_BT=changed; expect_no_estimate)
(POST_WS=missing; expect_no_estimate)
(POST_VOLT=N/A; expect_no_estimate)
(POST_PS_KV='susp=1 abrt=0 sleep_ms=0'; expect_no_estimate)
(POST_PS_KV='susp=2 abrt=1 sleep_ms=300'; expect_no_estimate)
"""
    subprocess.run(["/bin/sh", "-eu"], input="\n".join(funcs) + checks, text=True, check=True)


if __name__ == "__main__":
    test_counters()
    test_window_estimates()
