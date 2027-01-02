/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Offline host unit tests for MuyuControlCore (pure C11 telemetry parsing,
 * formatting, Stage 0 mailbox encoding, and action plan generation).
 */
#include "../MuyuControlCore.h"
#include "../../../boot/stage0/handoff.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_profiles(void)
{
    assert(muyu_normalize_profile("Performance") == MUYU_PROFILE_PERFORMANCE);
    assert(muyu_normalize_profile("performance") == MUYU_PROFILE_PERFORMANCE);
    assert(muyu_normalize_profile("\xe6\x80\xa7\xe8\x83\xbd") == MUYU_PROFILE_PERFORMANCE);
    assert(muyu_normalize_profile("Balanced") == MUYU_PROFILE_BALANCED);
    assert(muyu_normalize_profile("\xe5\xb9\xb3\xe8\xa1\xa1") == MUYU_PROFILE_BALANCED);
    assert(muyu_normalize_profile("Battery") == MUYU_PROFILE_BATTERY);
    assert(muyu_normalize_profile("\xe7\xbb\xad\xe8\x88\xaa") == MUYU_PROFILE_BATTERY);
    assert(muyu_normalize_profile("turbo") == MUYU_PROFILE_UNKNOWN);
    assert(muyu_normalize_profile("") == MUYU_PROFILE_UNKNOWN);
    assert(muyu_normalize_profile(NULL) == MUYU_PROFILE_UNKNOWN);

    assert(strcmp(muyu_profile_name(MUYU_PROFILE_PERFORMANCE), "Performance") == 0);
    assert(strcmp(muyu_profile_name(MUYU_PROFILE_BALANCED), "Balanced") == 0);
    assert(strcmp(muyu_profile_name(MUYU_PROFILE_BATTERY), "Battery") == 0);
    assert(strcmp(muyu_profile_name(MUYU_PROFILE_UNKNOWN), "Unknown") == 0);
}

static void test_thermal_parser(void)
{
    const char *sample =
        "ms=98120 sample_ms=1000 valid=8 soc=523 cpu=510 gpu=440 video=410 ddr=405 "
        "camera=390 modem=380 aoss=400 battery=320 pmic=370 unit=deciC stage=0 band=0 "
        "gpuCap=0 critical=0 shutdown=0 fallback=0 profile=performance ac=1 percent=88 "
        "load_mW=3158 battery_mW=-2400 busy_valid=1 busy_pct=5/2/0 live_MHz=1017/998/768 "
        "request_MHz=1017/998/768 clamp_episodes=0/0/0 low_live=0/0/0 gov=1";
    MuyuThermalInfo info;

    assert(muyu_parse_thermal(sample, &info));
    assert(info.valid);
    assert(info.valid_count == 8u);
    assert(info.soc_deci_c == 523);
    assert(info.cpu_deci_c == 510);
    assert(info.gpu_deci_c == 440);
    assert(info.ddr_deci_c == 405);
    assert(info.pmic_deci_c == 370);
    assert(info.has_gpu_cap && info.gpu_cap_level == 0u);
    assert(info.has_stage && info.thermal_stage == 0u);
    assert(info.has_cpu_mhz && info.cpu_live_mhz[0] == 1017u &&
           info.cpu_live_mhz[1] == 998u && info.cpu_live_mhz[2] == 768u);
    assert(info.has_cpu_req_mhz && info.cpu_req_mhz[0] == 1017u &&
           info.cpu_req_mhz[1] == 998u && info.cpu_req_mhz[2] == 768u);
    assert(info.has_cpu_busy && info.cpu_busy_pct[0] == 5u &&
           info.cpu_busy_pct[1] == 2u && info.cpu_busy_pct[2] == 0u);
    assert(info.load_mw == 3158);
    assert(info.battery_pct == 88);
    assert(info.ac == 1);
    assert(info.profile == MUYU_PROFILE_PERFORMANCE);

    /* busy_valid=0 suppresses busy_pct; pmic=N/A is cleanly ignored */
    assert(muyu_parse_thermal("valid=4 soc=490 pmic=N/A busy_valid=0 busy_pct=99/88/77 live_MHz=1804/2400/3014", &info));
    assert(info.pmic_deci_c < -400);
    assert(info.has_cpu_mhz && info.cpu_live_mhz[2] == 3014u);
    assert(!info.has_cpu_busy);

    /* Reject out-of-range busy% */
    assert(muyu_parse_thermal("valid=1 soc=450 busy_valid=1 busy_pct=10/101/0", &info));
    assert(!info.has_cpu_busy);

    /* Reject sentinel/invalid temperature and ac=-1 */
    assert(muyu_parse_thermal("valid=0 soc=-2049 ac=-1 percent=50 load_mW=2000 profile=battery", &info));
    assert(info.soc_deci_c < -400);
    assert(info.ac == -1);
    assert(info.battery_pct == 50);
    assert(info.load_mw == 2000);
    assert(info.profile == MUYU_PROFILE_BATTERY);

    assert(!muyu_parse_thermal("", &info));
    assert(!muyu_parse_thermal("garbage=only foo=bar", &info));
}

static void test_cpuidle_parser(void)
{
    const char *raw0 =
        "cpu=0 ready=1 state=wfi entries=100 ticks=1920000 ns=100000000 rejected=0 denied=0 "
        "state=pc entries=50 ticks=19200000 ns=1000000000 rejected=1 denied=0 "
        "state=rail-pc entries=20 ticks=38400000 ns=2000000000 rejected=0 denied=1 "
        "state=l3-off entries=10 ticks=19200000 ns=1000000000\n"
        "cpu=3 ready=1 state=wfi entries=50 ns=50000000 state=pc entries=30 ns=1000000000 "
        "state=rail-pc entries=40 ns=4000000000 state=l3-off entries=10 ns=1000000000\n";
    const char *raw1 =
        "cpu=0 ready=1 state=wfi entries=120 ns=1500000000 "
        "state=pc entries=60 ns=3000000000 "
        "state=rail-pc entries=25 ns=4000000000 "
        "state=l3-off entries=12 ns=1500000000\n"
        "cpu=3 ready=1 state=wfi entries=55 ns=550000000 "
        "state=pc entries=35 ns=2000000000 "
        "state=rail-pc entries=50 ns=8000000000 "
        "state=l3-off entries=15 ns=2500000000\n";
    const char *legacy =
        "cpu0 state wfi entries 120 residency 12.5%, state pc entries 60 residency 20.0%, "
        "state rail-pc entries 25 residency 40.0%, state l3-off entries 12 residency 15.0% (denied 3)\n"
        "cpu1 state wfi entries 100 residency 10.0%, state l3-off entries 20 residency 25.0% (denied 0)\n";

    MuyuCpuidleSample s0, s1, s_reset, s_leg;

    assert(muyu_parse_cpuidle(raw0, NULL, &s0));
    assert(s0.has_pct);
    /* Cumulative: (1e9 + 1e9) / (4.1e9 + 6.05e9) = 2e9 / 10.15e9 = 19.704% */
    assert(fabs(s0.l3_off_pct - 19.7044) < 0.05);

    assert(muyu_parse_cpuidle(raw1, &s0, &s1));
    assert(s1.has_pct);
    /* Delta: cpu0 d_l3=0.5e9 d_tot=5.9e9; cpu3 d_l3=1.5e9 d_tot=7.0e9 => 2.0e9 / 12.9e9 = 15.504% */
    assert(fabs(s1.l3_off_pct - 15.5039) < 0.05);

    /* Counter reset fallback must not underflow */
    assert(muyu_parse_cpuidle(raw0, &s1, &s_reset));
    assert(s_reset.has_pct);
    assert(s_reset.l3_off_pct >= 0.0 && s_reset.l3_off_pct <= 100.0);

    /* Legacy summary string */
    assert(muyu_parse_cpuidle(legacy, NULL, &s_leg));
    assert(s_leg.has_pct);
    assert(fabs(s_leg.l3_off_pct - 20.0) < 0.01);
}

static void test_wifi_parser(void)
{
    const char *sample =
        "enabled=1 attached=1 spi=204 intid=236 irqs=19876 empty=34 storm_fallback=0 "
        "vectors=0x000000ff htt56_msi=1 dp_msi=1 msi_rings=4 htt_srng_sent=1 "
        "htt56_msi_rings=2 msi_mode=2 wdt_ms=100";
    MuyuWifiIrqInfo w;

    assert(muyu_parse_wifi_irq_stats(sample, &w));
    assert(w.valid);
    assert(w.enabled == 1u);
    assert(w.attached == 1u);
    assert(w.irqs == 19876ull);
    assert(w.empty == 34ull);
    assert(w.msi_mode == 2u);
    assert(w.storm_fallback == 0u);

    /* Fallback mode= key */
    assert(muyu_parse_wifi_irq_stats("irqs=10 empty=2 mode=1", &w));
    assert(w.irqs == 10ull && w.empty == 2ull && w.msi_mode == 1u);
}

static void test_formatting_and_merge(void)
{
    MuyuThermalInfo th;
    MuyuCpuidleSample ci;
    MuyuWifiIrqInfo wi;
    MuyuBatteryInfo bt = {true, 76, 4215, 0, 0, 4120};
    MuyuTelemetry tel;
    char title[64];
    char report[1024];

    assert(muyu_parse_thermal("valid=8 soc=412 profile=balanced ac=1 percent=75 load_mW=9999", &th));
    assert(muyu_parse_cpuidle("cpu0 state l3-off entries 1 residency 32.5%\n", NULL, &ci));
    assert(muyu_parse_wifi_irq_stats("irqs=555 empty=7 msi_mode=2", &wi));

    /* AppleSmartBattery values override thermal fallbacks when present. */
    muyu_telemetry_build(&th, &bt, &ci, &wi, &tel);
    assert(tel.battery_pct == 76);
    assert(tel.voltage_mv == 4215);
    assert(tel.ac == 0);
    assert(tel.load_mw == 4120);

    assert(muyu_format_menubar_title(&tel, title, sizeof(title)) > 0);
    assert(strcmp(title, "41\xc2\xb0 4.1W 76%") == 0);

    assert(muyu_format_telemetry_report(&tel, report, sizeof(report)) > 0);
    assert(strstr(report, "SoC: 41.2 C\n") != NULL);
    assert(strstr(report, "SystemLoad: 4120 mW\n") != NULL);
    assert(strstr(report, "Battery: 76% / 4215 mV / Battery\n") != NULL);
    assert(strstr(report, "l3-off: 32.5%\n") != NULL);
    assert(strstr(report, "Wi-Fi MBI: irqs=555 empty=7 mode=2\n") != NULL);
    assert(strstr(report, "Profile: Balanced\n") != NULL);

    /* Empty snapshot renders "--" cleanly */
    muyu_telemetry_build(NULL, NULL, NULL, NULL, &tel);
    assert(muyu_format_menubar_title(&tel, title, sizeof(title)) > 0);
    assert(strcmp(title, "-- -- --") == 0);
}

static void test_display_persist_and_extras(void)
{
    MuyuThermalInfo th;
    MuyuTelemetry tel;
    MuyuDisplayInfo disp;
    MuyuPersistInfo persist;
    char title[80];
    char report[1024];
    char pbuf[192];

    assert(muyu_brightness_pct(17, 17, 2047) == 0);
    assert(muyu_brightness_pct(2047, 17, 2047) == 100);
    assert(muyu_brightness_pct(0, 17, 2047) == 0);
    assert(muyu_brightness_pct(3000, 17, 2047) == 100);
    assert(muyu_brightness_pct(1032, 17, 2047) == 50);
    assert(muyu_brightness_pct(100, 100, 100) == -1);

    assert(muyu_parse_thermal(
        "valid=8 soc=465 cpu=450 gpu=420 ddr=395 pmic=360 gpuCap=1 stage=0 "
        "busy_valid=1 busy_pct=12/45/88 live_MHz=1804/2400/3014 profile=balanced",
        &th));
    muyu_telemetry_build(&th, NULL, NULL, NULL, &tel);

    memset(&disp, 0, sizeof(disp));
    disp.valid = true;
    disp.refresh_hz = 120u;
    disp.has_brightness = true;
    disp.brightness_code = 1400;
    disp.brightness_min = 17;
    disp.brightness_max = 2047;
    disp.brightness_pct = muyu_brightness_pct(1400, 17, 2047);

    /* Volatile RAM fallback must be flagged loudly */
    memset(&persist, 0, sizeof(persist));
    persist.valid = true;
    persist.has_direct = true;
    persist.direct = false;
    persist.has_state = true;
    persist.state = 4u;
    strncpy(persist.unavailable, "no suitable Data partition", sizeof(persist.unavailable) - 1u);
    assert(muyu_persist_is_volatile(&persist));
    assert(muyu_format_persist_status(&persist, pbuf, sizeof(pbuf)) > 0);
    assert(strstr(pbuf, "VOLATILE") != NULL && strstr(pbuf, "no suitable Data partition") != NULL);

    muyu_telemetry_set_extras(&tel, true, 684u, &disp, &persist, true, true);
    assert(muyu_format_menubar_title(&tel, title, sizeof(title)) > 0);
    assert(strstr(title, "[RAM]") != NULL);
    assert(muyu_format_telemetry_report(&tel, report, sizeof(report)) > 0);
    assert(strstr(report, "CPU 3E/4P/1S: 1804/2400/3014 MHz (busy 12/45/88%)\n") != NULL);
    assert(strstr(report, "GPU Adreno 735: 42.0 C (cap 684 MHz / L1)\n") != NULL);
    assert(strstr(report, "Display: 120 Hz / Brightness 68% (1400/2047)\n") != NULL);
    assert(strstr(report, "Persistence: VOLATILE") != NULL);
    assert(strstr(report, "Rotation: Locked\n") != NULL);

    /* Persistent direct resumed state clears [RAM] warning */
    memset(&persist, 0, sizeof(persist));
    persist.valid = true;
    persist.has_direct = true;
    persist.direct = true;
    persist.has_state = true;
    persist.state = 2u;
    assert(!muyu_persist_is_volatile(&persist));
    muyu_telemetry_set_extras(&tel, true, 0u, &disp, &persist, true, false);
    assert(muyu_format_menubar_title(&tel, title, sizeof(title)) > 0);
    assert(strstr(title, "[RAM]") == NULL);
    assert(muyu_format_telemetry_report(&tel, report, sizeof(report)) > 0);
    assert(strstr(report, "cap uncapped (1100 MHz)") != NULL);
    assert(strstr(report, "Persistence: OK (direct, resumed)\n") != NULL);
    assert(strstr(report, "Rotation: Auto\n") != NULL);
}

static void test_actions_and_mailbox(void)
{
    uint8_t pair[2];
    unsigned decoded = STAGE0_ID_NONE;
    MuyuAction act;
    MuyuActionPlan plan;
    char buf[512];

    /* Stage 0 pair encoding matches boot/stage0/handoff.h decoder. */
    assert(!muyu_mailbox_encode_request(STAGE0_ID_NONE, pair));
    assert(muyu_mailbox_encode_request(STAGE0_ID_ANDROID, pair));
    assert(stage0_sdam_decode_request(pair, &decoded) && decoded == STAGE0_ID_ANDROID);
    assert(muyu_mailbox_encode_request(STAGE0_ID_FASTBOOT, pair));
    assert(stage0_sdam_decode_request(pair, &decoded) && decoded == STAGE0_ID_FASTBOOT);
    assert(muyu_mailbox_encode_request(STAGE0_ID_MENU, pair));
    assert(stage0_sdam_decode_request(pair, &decoded) && decoded == STAGE0_ID_MENU);

    /* Android */
    assert(muyu_parse_action_arg("android", &act) && act == MUYU_ACTION_REBOOT_ANDROID);
    assert(muyu_build_action(act, NULL, NULL, &plan));
    assert(plan.uses_mailbox && plan.requires_reboot && plan.requires_confirm);
    assert(strcmp(plan.mailbox_service, "ErhaiBootMailbox") == 0);
    assert(strcmp(plan.mailbox_key, "request-next") == 0);
    assert(strcmp(plan.mailbox_value, "android") == 0);
    assert(plan.sdam_pair[0] == 1u && plan.sdam_pair[1] == 0xFEu);
    assert(muyu_format_action_plan(&plan, buf, sizeof(buf)) > 0);
    assert(strstr(buf, "stage0_id=1 pair=0x01,0xfe") != NULL);

    /* Fastboot */
    assert(muyu_parse_action_arg("fastboot", &act) && act == MUYU_ACTION_REBOOT_FASTBOOT);
    assert(muyu_build_action(act, NULL, NULL, &plan));
    assert(plan.uses_mailbox && plan.requires_reboot && plan.requires_confirm);
    assert(strcmp(plan.mailbox_value, "fastboot") == 0);
    assert(plan.sdam_pair[0] == 5u && plan.sdam_pair[1] == 0xFAu);
    assert(muyu_format_action_plan(&plan, buf, sizeof(buf)) > 0);
    assert(strstr(buf, "stage0_id=5 pair=0x05,0xfa") != NULL);

    /* Boot Menu (STAGE0_ID_MENU = 4) */
    assert(muyu_parse_action_arg("menu", &act) && act == MUYU_ACTION_REBOOT_MENU);
    assert(muyu_build_action(act, NULL, NULL, &plan));
    assert(plan.uses_mailbox && plan.requires_reboot && plan.requires_confirm);
    assert(strcmp(plan.mailbox_value, "menu") == 0);
    assert(plan.stage0_target_id == 4u && plan.sdam_pair[0] == 4u && plan.sdam_pair[1] == 0xFBu);
    assert(plan.confirm_detail != NULL && strstr(plan.confirm_detail, "boot menu") != NULL);
    assert(muyu_format_action_plan(&plan, buf, sizeof(buf)) > 0);
    assert(strstr(buf, "stage0_id=4 pair=0x04,0xfb") != NULL);

    /* Touch Keyboard toggle notification */
    assert(muyu_parse_action_arg("osk", &act) && act == MUYU_ACTION_TOGGLE_OSK);
    assert(muyu_build_action(act, NULL, NULL, &plan));
    assert(plan.uses_notification && strcmp(plan.notification_name, "org.muyu.touchkeyboard.toggle") == 0);
    assert(muyu_format_action_plan(&plan, buf, sizeof(buf)) > 0);
    assert(strstr(buf, "notification: org.muyu.touchkeyboard.toggle") != NULL);

    /* GPU frequency cap action */
    uint32_t gpu_mhz = 999u;
    char arg_buf[64];
    assert(muyu_parse_gpu_cap_arg("gpu-cap:0", &gpu_mhz) && gpu_mhz == 0u);
    assert(muyu_parse_gpu_cap_arg("gpu-cap:684", &gpu_mhz) && gpu_mhz == 684u);
    assert(!muyu_parse_gpu_cap_arg("gpu-cap:777", &gpu_mhz));
    assert(!muyu_parse_gpu_cap_arg("gpu-cap:-1", &gpu_mhz));
    assert(muyu_build_gpu_cap_action(684u, arg_buf, sizeof(arg_buf), &plan));
    assert(plan.requires_admin && plan.argc == 3u);
    assert(strcmp(plan.argv[0], "/usr/sbin/sysctl") == 0);
    assert(strcmp(plan.argv[2], "machdep.muyu_gpu_max_mhz=684") == 0);
    assert(muyu_format_action_plan(&plan, buf, sizeof(buf)) > 0);
    assert(strstr(buf, "machdep.muyu_gpu_max_mhz=684") != NULL);

    /* Sleep */
    assert(muyu_parse_action_arg("s2idle", &act) && act == MUYU_ACTION_SLEEP_NOW);
    assert(muyu_build_action(act, NULL, NULL, &plan));
    assert(!plan.uses_mailbox && !plan.requires_reboot);
    assert(plan.argc == 2u && strcmp(plan.argv[0], "/usr/bin/pmset") == 0 &&
           strcmp(plan.argv[1], "sleepnow") == 0);

    /* Profiles (with optional --file override) */
    assert(muyu_parse_action_arg("profile:Performance", &act) && act == MUYU_ACTION_PROFILE_PERFORMANCE);
    assert(muyu_parse_action_arg("profile:balanced", &act) && act == MUYU_ACTION_PROFILE_BALANCED);
    assert(muyu_parse_action_arg("profile:\xe7\xbb\xad\xe8\x88\xaa", &act) && act == MUYU_ACTION_PROFILE_BATTERY);
    assert(!muyu_parse_action_arg("profile:invalid", &act));

    assert(muyu_build_action(MUYU_ACTION_PROFILE_BALANCED, "tools/muyu-config", "/tmp/cfg.plist", &plan));
    assert(plan.argc == 7u);
    assert(strcmp(plan.argv[2], "tools/muyu-config") == 0);
    assert(strcmp(plan.argv[3], "--file") == 0);
    assert(strcmp(plan.argv[4], "/tmp/cfg.plist") == 0);
    assert(strcmp(plan.argv[5], "profile") == 0);
    assert(strcmp(plan.argv[6], "Balanced") == 0);
}

static void test_storage_and_refresh_modes(void)
{
    MuyuStorageInfo st;
    MuyuTelemetry tel;
    char sbuf[96];
    char report[1024];

    /* Reject zero capacity and NULL out */
    assert(!muyu_storage_compute(0u, 0u, true, &st));
    assert(!muyu_storage_compute(256000000000ull, 100000000000ull, true, NULL));

    /* System Settings-accurate APFS decimal GB calculation (ImportantUsageKey) */
    assert(muyu_storage_compute(256000000000ull, 213700000000ull, true, &st));
    assert(st.valid && st.important_usage);
    assert(st.used_bytes == 42300000000ull);
    assert(fabs(st.used_pct - 16.5234) < 0.05);
    assert(muyu_format_storage_status(&st, sbuf, sizeof(sbuf)) > 0);
    assert(strstr(sbuf, "42.3 GB / 256.0 GB (16.5% used, 213.7 GB avail)") != NULL);

    /* Clamp available > total safely to 0% used */
    assert(muyu_storage_compute(100000000000ull, 120000000000ull, false, &st));
    assert(st.used_bytes == 0u && fabs(st.used_pct) < 1e-6);

    /* Multi-TB formatting */
    assert(muyu_storage_compute(2000000000000ull, 500000000000ull, true, &st));
    assert(muyu_format_storage_status(&st, sbuf, sizeof(sbuf)) > 0);
    assert(strstr(sbuf, "1.50 TB / 2.00 TB (75.0% used, 500.0 GB avail)") != NULL);

    /* Telemetry report includes Storage line */
    muyu_telemetry_build(NULL, NULL, NULL, NULL, &tel);
    muyu_telemetry_set_storage(&tel, &st);
    assert(muyu_format_telemetry_report(&tel, report, sizeof(report)) > 0);
    assert(strstr(report, "Storage: 1.50 TB / 2.00 TB") != NULL);

    /* Refresh rate presets, arg parsing, and CGDisplayMode matching */
    size_t rcount = 0u;
    const uint32_t *rpresets = muyu_refresh_presets(&rcount);
    assert(rcount == 2u && rpresets[0] == 60u && rpresets[1] == 120u);
    assert(muyu_is_valid_refresh_hz(60u) && muyu_is_valid_refresh_hz(120u));
    assert(!muyu_is_valid_refresh_hz(90u) && !muyu_is_valid_refresh_hz(0u));

    uint32_t rhz = 0u;
    assert(muyu_parse_refresh_arg("refresh:60", &rhz) && rhz == 60u);
    assert(muyu_parse_refresh_arg("refresh:120", &rhz) && rhz == 120u);
    assert(!muyu_parse_refresh_arg("refresh:144", &rhz));
    assert(!muyu_parse_refresh_arg("refresh:abc", &rhz));

    const MuyuDisplayModeDesc current = {
        1600u, 1068u, 3200u, 2136u, 120.0, 0x07u, "--------RRRRRRRRGGGGGGGGBBBBBBBB"
    };
    const MuyuDisplayModeDesc modes[] = {
        /* 0: wrong logical width/height */
        {1280u, 854u, 2560u, 1708u, 60.0, 0x07u, "--------RRRRRRRRGGGGGGGGBBBBBBBB"},
        /* 1: non-HiDPI (pixel dimensions mismatch) */
        {1600u, 1068u, 1600u, 1068u, 60.0, 0x07u, "--------RRRRRRRRGGGGGGGGBBBBBBBB"},
        /* 2: wrong pixel encoding (10-bit vs 8-bit) */
        {1600u, 1068u, 3200u, 2136u, 60.0, 0x07u, "--RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB"},
        /* 3: 59.94 Hz matching mode (different io_flags) */
        {1600u, 1068u, 3200u, 2136u, 59.94, 0x01u, "--------RRRRRRRRGGGGGGGGBBBBBBBB"},
        /* 4: exact 60.0 Hz matching mode (same io_flags) */
        {1600u, 1068u, 3200u, 2136u, 60.0, 0x07u, "--------RRRRRRRRGGGGGGGGBBBBBBBB"},
        /* 5: exact 119.88 Hz matching mode */
        {1600u, 1068u, 3200u, 2136u, 119.88, 0x07u, "--------RRRRRRRRGGGGGGGGBBBBBBBB"},
    };
    assert(muyu_select_display_mode(modes, 6u, &current, 60u) == 4);
    assert(muyu_select_display_mode(modes, 6u, &current, 120u) == 5);
    /* Only 59.94 Hz present -> still selected within 1.5 Hz tolerance */
    assert(muyu_select_display_mode(modes, 4u, &current, 60u) == 3);
    /* No 90 Hz mode available -> -1 */
    assert(muyu_select_display_mode(modes, 6u, &current, 90u) == -1);
}

static void test_gpu_gx_power_battery_limit_and_i18n(void)
{
    MuyuGpuGxInfo gx;
    char buf[256];
    char report[1536];

    /* Live GPU GX MHz active sample */
    assert(muyu_parse_gpu_gx_mhz(
        "gx_mhz=1090 vote_level=11 vote_mhz=1100 acd_mode=2 acd_word=0xa8285ffd busy_pct=99 gx_on=1",
        &gx));
    assert(gx.valid && gx.has_gx_mhz && gx.gx_mhz == 1090u);
    assert(gx.has_vote_level && gx.vote_level == 11u);
    assert(gx.has_vote_mhz && gx.vote_mhz == 1100u);
    assert(gx.has_acd_mode && gx.acd_mode == 2u);
    assert(gx.has_busy_pct && gx.busy_pct == 99u);
    assert(gx.has_gx_on && gx.gx_on == 1u);
    assert(muyu_format_gpu_gx_status(&gx, buf, sizeof(buf)) > 0);
    assert(strcmp(buf, "1090 MHz (99% busy)") == 0);

    /* Idle/parked GPU sample */
    assert(muyu_parse_gpu_gx_mhz(
        "gx_mhz=0 vote_level=11 vote_mhz=1100 acd_mode=0 acd_word=0x0 busy_pct=0 gx_on=0",
        &gx));
    assert(gx.valid && gx.gx_mhz == 0u && gx.gx_on == 0u);
    assert(muyu_format_gpu_gx_status(&gx, buf, sizeof(buf)) > 0);
    assert(strcmp(buf, "0 MHz (idle, vote 1100 MHz)") == 0);

    /* Plain integer fallback and invalid input rejection */
    assert(muyu_parse_gpu_gx_mhz("684\n", &gx));
    assert(gx.valid && gx.gx_mhz == 684u && gx.gx_on == 1u);
    assert(!muyu_parse_gpu_gx_mhz("", &gx));
    assert(!muyu_parse_gpu_gx_mhz("gx_mhz=99999", &gx));
    assert(!muyu_parse_gpu_gx_mhz("not_a_number", &gx));

    /* Live System Power (W) formatting */
    assert(muyu_format_power_watts(3158, buf, sizeof(buf)) > 0);
    assert(strcmp(buf, "3.16 W") == 0);
    assert(muyu_format_power_watts(0, buf, sizeof(buf)) > 0);
    assert(strcmp(buf, "0.00 W") == 0);
    assert(muyu_format_power_watts(-1, buf, sizeof(buf)) > 0);
    assert(strcmp(buf, "--") == 0);

    /* Persistent 80% battery charge limit config parsing, formatting, file roundtrip, and plist */
    MuyuBatteryLimitConfig bl;
    assert(muyu_battery_limit_is_valid_pct(0u));
    assert(muyu_battery_limit_is_valid_pct(50u));
    assert(muyu_battery_limit_is_valid_pct(80u));
    assert(muyu_battery_limit_is_valid_pct(100u));
    assert(!muyu_battery_limit_is_valid_pct(49u));
    assert(!muyu_battery_limit_is_valid_pct(101u));

    assert(muyu_format_battery_limit_config(true, 80u, buf, sizeof(buf)) > 0);
    assert(strstr(buf, "limit=80\n") != NULL);
    assert(muyu_parse_battery_limit_config(buf, &bl));
    assert(bl.valid && bl.enabled && bl.limit_pct == 80u);

    assert(muyu_format_battery_limit_config(false, 0u, buf, sizeof(buf)) > 0);
    assert(strstr(buf, "limit=0\n") != NULL);
    assert(muyu_parse_battery_limit_config(buf, &bl));
    assert(bl.valid && !bl.enabled && bl.limit_pct == 0u);

    assert(muyu_parse_battery_limit_config("# comment\n  100  \n", &bl));
    assert(bl.valid && !bl.enabled && bl.limit_pct == 0u);
    assert(!muyu_parse_battery_limit_config("limit=49\n", &bl));
    assert(!muyu_parse_battery_limit_config("# only comments\n", &bl));

    /* Atomic file write + read roundtrip in temp file */
    char tmpl[] = "/tmp/muyu-bl-test-XXXXXX";
    int fd = mkstemp(tmpl);
    assert(fd >= 0);
    close(fd);
    assert(muyu_write_battery_limit_file(tmpl, true, 80u));
    assert(muyu_read_battery_limit_file(tmpl, &bl));
    assert(bl.valid && bl.enabled && bl.limit_pct == 80u);
    assert(muyu_write_battery_limit_file(tmpl, false, 0u));
    assert(muyu_read_battery_limit_file(tmpl, &bl));
    assert(bl.valid && !bl.enabled && bl.limit_pct == 0u);
    (void)unlink(tmpl);

    /* Action parsing & plan for battery-limit, default-os, night-shift, true-tone */
    bool bl_en = false;
    uint32_t bl_pct = 0u;
    MuyuActionPlan plan;
    char arg_buf[32];
    assert(muyu_parse_battery_limit_arg("battery-limit:on", &bl_en, &bl_pct) && bl_en && bl_pct == 80u);
    assert(muyu_parse_battery_limit_arg("battery-limit:80", &bl_en, &bl_pct) && bl_en && bl_pct == 80u);
    assert(muyu_parse_battery_limit_arg("battery-limit:off", &bl_en, &bl_pct) && !bl_en && bl_pct == 0u);
    assert(muyu_parse_battery_limit_arg("battery-limit:100", &bl_en, &bl_pct) && !bl_en && bl_pct == 0u);
    assert(!muyu_parse_battery_limit_arg("battery-limit:49", &bl_en, &bl_pct));
    assert(muyu_build_battery_limit_action(true, 80u, arg_buf, sizeof(arg_buf), &plan));
    assert(plan.requires_admin && plan.argc == 2u &&
           strcmp(plan.argv[0], MUYU_BATTERY_LIMIT_BIN) == 0 &&
           strcmp(plan.argv[1], "80") == 0);

    char plist_buf[1024];
    assert(muyu_format_battery_limit_plist(NULL, NULL, plist_buf, sizeof(plist_buf)) > 0);
    assert(strstr(plist_buf, "<string>org.muyu.battery-limit</string>") != NULL);
    assert(strstr(plist_buf, "<key>RunAtLoad</key>") != NULL);
    assert(strstr(plist_buf, MUYU_BATTERY_LIMIT_BIN) != NULL);

    MuyuAction act;
    assert(muyu_parse_action_arg("default-os:macos", &act) && act == MUYU_ACTION_DEFAULT_OS_MACOS);
    assert(muyu_build_action(act, NULL, NULL, &plan) && plan.argc == 3u &&
           strcmp(plan.argv[0], MUYU_CONTROL_BOOT_SWITCH) == 0 &&
           strcmp(plan.argv[1], "default") == 0 && strcmp(plan.argv[2], "macos") == 0);
    assert(muyu_parse_action_arg("default-os:ubuntu", &act) && act == MUYU_ACTION_DEFAULT_OS_LINUX);
    assert(muyu_parse_action_arg("default-os:android", &act) && act == MUYU_ACTION_DEFAULT_OS_ANDROID);
    assert(!muyu_parse_action_arg("default-os:windows", &act));
    assert(muyu_parse_action_arg("night-shift", &act) && act == MUYU_ACTION_TOGGLE_NIGHT_SHIFT);
    assert(muyu_parse_action_arg("true-tone", &act) && act == MUYU_ACTION_TOGGLE_TRUE_TONE);

    /* Report formatting includes live GPU GX MHz, System Power (W), and Charge Limit */
    MuyuThermalInfo th;
    MuyuTelemetry tel;
    assert(muyu_parse_thermal("valid=8 soc=450 gpu=415 load_mW=3420 profile=balanced", &th));
    assert(muyu_parse_gpu_gx_mhz("gx_mhz=835 vote_level=8 vote_mhz=835 busy_pct=62 gx_on=1", &gx));
    muyu_telemetry_build(&th, NULL, NULL, NULL, &tel);
    muyu_telemetry_set_gpu_gx(&tel, &gx);
    bl.valid = true;
    bl.enabled = true;
    bl.limit_pct = 80u;
    muyu_telemetry_set_battery_limit(&tel, &bl);
    assert(muyu_format_telemetry_report(&tel, report, sizeof(report)) > 0);
    assert(strstr(report, "GPU GX: 835 MHz (62% busy)\n") != NULL);
    assert(strstr(report, "System Power: 3.42 W\n") != NULL);
    assert(strstr(report, "Charge Limit: 80%\n") != NULL);

    /* Chinese & English localization */
    assert(muyu_detect_lang("zh") == MUYU_LANG_ZH);
    assert(muyu_detect_lang("zh-Hans-CN") == MUYU_LANG_ZH);
    assert(muyu_detect_lang("zh_TW") == MUYU_LANG_ZH);
    assert(muyu_detect_lang("en-US") == MUYU_LANG_EN);
    assert(muyu_detect_lang("ja-JP") == MUYU_LANG_EN);
    assert(muyu_detect_lang(NULL) == MUYU_LANG_EN);
    for (int id = 0; id < (int)MUYU_STR_COUNT; ++id) {
        const char *en = muyu_str(MUYU_LANG_EN, (MuyuStringId)id);
        const char *zh = muyu_str(MUYU_LANG_ZH, (MuyuStringId)id);
        assert(en && en[0] != '\0');
        assert(zh && zh[0] != '\0');
    }
    assert(strcmp(muyu_str(MUYU_LANG_EN, MUYU_STR_POWER_LABEL), "System Power") == 0);
    assert(strcmp(muyu_str(MUYU_LANG_ZH, MUYU_STR_POWER_LABEL), "\xe6\x95\xb4\xe6\x9c\xba\xe5\x8a\x9f\xe8\x80\x97") == 0);
    assert(strcmp(muyu_profile_name_localized(MUYU_PROFILE_BALANCED, MUYU_LANG_ZH), "\xe5\xb9\xb3\xe8\xa1\xa1") == 0);
    assert(strcmp(muyu_profile_name_localized(MUYU_PROFILE_PERFORMANCE, MUYU_LANG_ZH), "\xe6\x80\xa7\xe8\x83\xbd") == 0);
    assert(strcmp(muyu_profile_name_localized(MUYU_PROFILE_BATTERY, MUYU_LANG_ZH), "\xe7\xbb\xad\xe8\x88\xaa") == 0);
}

static void test_usb_source_and_system_load(void)
{
    MuyuTelemetry tel;
    char detail[256], report[2048];
    muyu_telemetry_build(NULL, NULL, NULL, NULL, &tel);
    tel.has_load_mw = true;
    tel.load_mw = 1432;
    muyu_telemetry_set_power_flow(&tel, -1, 0, -1, 0, -1, 0, 0);
    assert(tel.flow.quality == MUYU_POWER_ABSENT && tel.has_load_mw && tel.load_mw == 1432);

    // 5.555 W USB input, of which 2.421 W goes into the battery.
    tel.ac = 1;
    muyu_telemetry_set_power_flow(&tel, 1, 2, 5555, 2421, 3134, 100, 105);
    assert(tel.has_load_mw && tel.load_mw == 3134 && tel.flow.quality == MUYU_POWER_FRESH);
    assert(tel.flow.age_sec == 5 && tel.flow.battery_mw == 2421);
    assert(muyu_format_power_flow(&tel.flow, MUYU_LANG_ZH, detail, sizeof detail) > 0);
    assert(strstr(detail, "USB 输入 5.55 W") || strstr(detail, "USB 输入 5.56 W"));
    assert(strstr(detail, "电池充入 2.42 W") && strstr(detail, "5 秒前"));
    assert(muyu_format_telemetry_report(&tel, report, sizeof report) > 0);
    assert(strstr(report, "Power flow: USB input") && strstr(report, "SystemLoad: 3134 mW"));

    // The USB source role is not equivalent to battery-only. Negative
    // battery power is outgoing even with a charger attached.
    tel.ac = 0;
    muyu_telemetry_set_power_flow(&tel, 1, 3, 0, -2451, 2451, 100, 101);
    assert(tel.has_load_mw && tel.flow.port == 3 && tel.load_mw == 2451);
    assert(muyu_format_power_flow(&tel.flow, MUYU_LANG_EN, detail, sizeof detail) > 0);
    assert(strstr(detail, "USB supplying power") && strstr(detail, "Battery discharging 2.45 W"));
    tel.ac = 1;
    muyu_telemetry_set_power_flow(&tel, 1, 2, 5102, -1146, 6248, 102, 101);
    assert(tel.has_load_mw && !tel.flow.age_sec && tel.load_mw == 6248);

    muyu_telemetry_set_power_flow(&tel, 1, 3, 0, -2451, 2451, 100, 101);
    assert(!tel.has_load_mw && tel.flow.quality == MUYU_POWER_INCONSISTENT);
    muyu_telemetry_set_power_flow(&tel, 1, 2, 5555, 2421, 3135, 100, 101);
    assert(!tel.has_load_mw && tel.flow.quality == MUYU_POWER_INCONSISTENT);
    muyu_telemetry_set_power_flow(&tel, 1, 2, 5555, 2421, 3134, 100, 116);
    assert(!tel.has_load_mw && tel.flow.quality == MUYU_POWER_STALE);
    muyu_telemetry_set_power_flow(&tel, 1, 2, 5555, 2421, 3134, 102, 100);
    assert(!tel.has_load_mw && tel.flow.quality == MUYU_POWER_STALE);
    muyu_telemetry_set_power_flow(&tel, 1, 2, INT64_MAX, INT64_MIN, 0, 100, 101);
    assert(!tel.has_load_mw && tel.flow.quality == MUYU_POWER_INVALID);
    muyu_telemetry_set_power_flow(&tel, 0, 2, 5555, 2421, 3134, 100, 101);
    assert(!tel.has_load_mw && tel.flow.quality == MUYU_POWER_INVALID);
    muyu_telemetry_set_power_flow(&tel, 1, 0, 5555, 2421, 3134, 100, 101);
    assert(tel.has_load_mw && tel.flow.quality == MUYU_POWER_FRESH);
    assert(muyu_format_power_flow(&tel.flow, MUYU_LANG_ZH, detail, sizeof detail) > 0);
    assert(strstr(detail, "USB 方向未知"));
    assert(muyu_format_power_flow(NULL, MUYU_LANG_EN, detail, sizeof detail) == -1);
}

int main(void)
{
    test_usb_source_and_system_load();
    char err[128] = {0};
    test_profiles();
    test_thermal_parser();
    test_cpuidle_parser();
    test_wifi_parser();
    test_formatting_and_merge();
    test_display_persist_and_extras();
    test_actions_and_mailbox();
    test_storage_and_refresh_modes();
    test_gpu_gx_power_battery_limit_and_i18n();
    assert(muyu_selftest(err, sizeof(err)) == 0);
    puts("test_muyu_control_core: ALL PASSED");
    return 0;
}
