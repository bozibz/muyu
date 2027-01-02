#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for tools/probe/muyu-hw-truth-dump.py (pure offline)."""
from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile
import unittest
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOL_PATH = REPO_ROOT / "tools" / "probe" / "muyu-hw-truth-dump.py"


def _load_module():
    spec = importlib.util.spec_from_file_location("muyu_hw_truth_dump", TOOL_PATH)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


MOD = _load_module()


def _build_fdt_blob(
    tree: dict,
    memreserve: list[tuple[int, int]] | None = None,
) -> bytes:
    """Build a valid binary FDT v17 blob from a nested dict for unit tests."""
    strings = bytearray()
    string_offsets: dict[str, int] = {}

    def intern(name: str) -> int:
        if name not in string_offsets:
            string_offsets[name] = len(strings)
            strings.extend(name.encode("utf-8") + b"\x00")
        return string_offsets[name]

    struct_buf = bytearray()

    def pad4(buf: bytearray) -> None:
        while len(buf) % 4:
            buf.append(0)

    def emit_node(name: str, body: dict) -> None:
        struct_buf.extend(struct.pack(">I", MOD.FDT_BEGIN_NODE))
        struct_buf.extend(name.encode("utf-8") + b"\x00")
        pad4(struct_buf)
        for k, v in body.items():
            if isinstance(v, dict):
                continue
            off = intern(k)
            struct_buf.extend(struct.pack(">III", MOD.FDT_PROP, len(v), off))
            struct_buf.extend(v)
            pad4(struct_buf)
        for k, v in body.items():
            if isinstance(v, dict):
                emit_node(k, v)
        struct_buf.extend(struct.pack(">I", MOD.FDT_END_NODE))

    emit_node("", tree)
    struct_buf.extend(struct.pack(">I", MOD.FDT_END))

    rsv_buf = bytearray()
    for addr, size in (memreserve or []):
        rsv_buf.extend(struct.pack(">QQ", addr, size))
    rsv_buf.extend(struct.pack(">QQ", 0, 0))

    header_size = 40
    off_mem_rsvmap = header_size
    off_struct = off_mem_rsvmap + len(rsv_buf)
    off_strings = off_struct + len(struct_buf)
    totalsize = off_strings + len(strings)

    header = struct.pack(
        ">10I",
        MOD.FDT_MAGIC,
        totalsize,
        off_struct,
        off_strings,
        off_mem_rsvmap,
        17,
        16,
        0,
        len(strings),
        len(struct_buf),
    )
    return bytes(header + rsv_buf + struct_buf + strings)


def _u32(*vals: int) -> bytes:
    return struct.pack(f">{len(vals)}I", *vals)


def _u64_pair(addr: int, size: int) -> bytes:
    return struct.pack(">QQ", addr, size)


def _cstrs(*vals: str) -> bytes:
    return b"".join(s.encode("utf-8") + b"\x00" for s in vals)


def _complete_synthetic_fdt() -> bytes:
    tree = {
        "#address-cells": _u32(2),
        "#size-cells": _u32(2),
        "model": _cstrs("Xiaomi Pad 7 Pro"),
        "memory@0": {
            "device_type": _cstrs("memory"),
            "reg": _u64_pair(0x80000000, 0x80000000) + _u64_pair(0x880000000, 0x280000000),
        },
        "reserved-memory": {
            "#address-cells": _u32(2),
            "#size-cells": _u32(2),
            "gunyah-hyp@80000000": {"reg": _u64_pair(0x80000000, 0x00E00000), "no-map": b""},
            "cdsp_region@99900000": {"reg": _u64_pair(0x99900000, 0x01400000), "no-map": b""},
            "q6_cdsp_dtb_region@9ad00000": {"reg": _u64_pair(0x9AD00000, 0x00080000), "no-map": b""},
            "ramoops@a7000000": {
                "compatible": _cstrs("ramoops"),
                "reg": _u64_pair(0xA7000000, 0x00100000),
                "no-map": b"",
            },
            "uefi-fd@a7100000": {"reg": _u64_pair(0xA7100000, 0x00300000), "no-map": b""},
            "framebuffer@e3940000": {"reg": _u64_pair(0xE3940000, 0x02B00000), "no-map": b""},
        },
        "soc": {
            "#address-cells": _u32(2),
            "#size-cells": _u32(2),
            "iommu@15000000": {
                "compatible": _cstrs("qcom,sm8635-smmu-500", "qcom,smmu-500"),
                "dma-coherent": b"",
            },
            "video-codec@aa00000": {
                "compatible": _cstrs("qcom,cliffs-iris"),
                "reg": _u64_pair(0x0AA00000, 0x000F0000),
                "dma-coherent": b"",
                "iommus": _u32(1, 0x1940, 0, 1, 0x1947, 0),
                "firmware-name": _cstrs("vpu30_2v.mbn"),
                "qcom,vpu-ver": _u32(2),
            },
            "kgsl-3d0@3d00000": {
                "compatible": _cstrs("qcom,kgsl-3d0"),
                "qcom,chipid": _u32(0x43050A01),
                "qcom,shader-processors": _u32(2),
                "qcom,rtu-fuse": _u32(0x1),
                "qcom,smmu-prr": _u32(1),
                "qcom,num-rings": _u32(4),
            },
            "cache-controller@25000000": {
                "compatible": _cstrs("qcom,cliffs-llcc", "qcom,llcc-v50"),
                "reg": _u64_pair(0x25034000, 0x1000) + _u64_pair(0x25800000, 0x22000),
            },
            "dsi_o81_csot_panel": {
                "compatible": _cstrs("qcom,mdss-dsi-panel"),
                "qcom,mdss-dsi-panel-name": _cstrs("xiaomi o81 csot cmd dsi panel"),
                "qcom,mdss-dsi-supported-dfps-list": _u32(120, 90, 60, 30),
                "qcom,mdss-dsi-qsync-min-refresh-rate": _u32(30),
                "qcom,mdss-dsi-dyn-fps-enabled": b"",
                "qcom,mdss-dsi-vfp-30hz": _u32(6408),
                "qcom,mdss-dsi-bl-min-level": _u32(8),
                "qcom,mdss-dsi-bl-max-level": _u32(2047),
            },
            "clock-controller@ade0000": {
                "compatible": _cstrs("qcom,cliffs-camcc"),
                "reg": _u64_pair(0x0ADE0000, 0x20000),
            },
            "csiphy@ac65000": {
                "compatible": _cstrs("qcom,csiphy-v2.2.1", "qcom,csiphy"),
                "cell-index": _u32(1),
                "reg": _u64_pair(0x0AC65000, 0x1000),
            },
            "csiphy@ac68000": {
                "compatible": _cstrs("qcom,csiphy-v2.2.1", "qcom,csiphy"),
                "cell-index": _u32(4),
                "reg": _u64_pair(0x0AC68000, 0x1000),
            },
            "cam-ife-lite@ac70000": {
                "compatible": _cstrs("qcom,ife-lite"),
                "reg": _u64_pair(0x0AC70000, 0x4000),
                "iommus": _u32(1, 0x800, 0, 1, 0x801, 0),
            },
            "cam-sensor@0": {
                "compatible": _cstrs("qcom,cam-sensor"),
                "cell-index": _u32(0),
                "cci-master": _u32(0),
                "sensor-name": _cstrs("s5kjn1sq03"),
            },
            "cam-sensor@1": {
                "compatible": _cstrs("qcom,cam-sensor"),
                "cell-index": _u32(1),
                "cci-master": _u32(1),
                "sensor-name": _cstrs("ov32d40"),
            },
            "cam-actuator@0": {
                "compatible": _cstrs("qcom,actuator"),
                "cell-index": _u32(0),
                "actuator-name": _cstrs("gt9764"),
            },
            "ssphy@88e8000": {
                "compatible": _cstrs("qcom,usb-qmp-dp-phy"),
                "reg": _u64_pair(0x088E8000, 0x3000),
                "phy-version": _u32(0x600),
                "pll-revision": _cstrs("4nm-v1.1"),
                "aux-cfg0": bytes([0x20]),
                "aux-cfg1": bytes([0x24, 0x13]),
            },
            "sde_dp@af54000": {
                "compatible": _cstrs("qcom,dp-display"),
                "qcom,max-pclk-frequency-khz": _u32(675000),
                "qcom,max-lclk-frequency-khz": _u32(810000),
                "data-lanes": _u32(0, 1),
                "qcom,widebus-supported": b"",
                "qcom,dsc-supported": b"",
                "qcom,fec-supported": b"",
            },
            "wcd939x_i2c@e": {
                "compatible": _cstrs("qcom,wcd939x-i2c"),
                "reg": _u32(0x0E),
                "reset-gpios": _u32(1, 119, 0),
                "vdd-usb-cp-supply": _u32(7),
            },
            "novatek@0": {
                "compatible": _cstrs("novatek,NVT-ts-spi"),
                "reg": _u32(0),
            },
            "pmic_glink": {
                "compatible": _cstrs("qcom,pmic-glink", "qcom,battery_charger"),
            },
            "cdsp_pas@32300000": {
                "compatible": _cstrs("qcom,cliffs-cdsp-pas"),
                "firmware-name": _cstrs("cdsp.mdt"),
                "qcom,vtcm-size": _u32(0x400000),
            },
            "qcom,msm_fastrpc_compute_cb1": {
                "compatible": _cstrs("qcom,msm-fastrpc-compute-cb"),
                "label": _cstrs("cdsp_cb1"),
                "iommus": _u32(1, 0x1021, 0),
                "qcom,nsessions": _u32(2),
                "dma-coherent": b"",
            },
            "hmx_gdsc": {
                "compatible": _cstrs("qcom,cliffs-hmx"),
            },
        },
    }
    return _build_fdt_blob(tree, memreserve=[(0x80E00000, 0x100000)])


class TestMuyuHwTruthDump(unittest.TestCase):
    def test_binary_fdt_and_full_dump_verifies_all_9_items(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            dump = Path(td)
            (dump / "fdt").write_bytes(_complete_synthetic_fdt())
            (dump / "kmsg.txt").write_text(
                "\n".join([
                    "msm_video: iris hw_version=0x30002 PROD_IRIS3_2P vpu30",
                    "llcc: CPUSS scid=1, GPU scid=9, GPUHTW scid=11, MMUHWT scid=13, WRCACHE scid=31",
                    "mdss_dsi: INTF_AVR_CONTROL=0x1 vfp_30hz=6408",
                    "novatek: nvt_pid:0x5981 nvt_set_extend_custom_cmd(sub_cmd=0x19, value=1)",
                ]) + "\n",
                encoding="utf-8",
            )
            (dump / "sensors.txt").write_text(
                "\n".join([
                    "0x00000001) bmi26x Accelerometer | Bosch",
                    "0x00000002) tcs3701 Ambient Light Sensor | ams",
                    "0x00000003) tcs3701 RGB Color Temp CCT | ams",
                ]) + "\n",
                encoding="utf-8",
            )
            pen_dir = dump / "pmic_glink"
            pen_dir.mkdir()
            (pen_dir / "PEN_HALL3").write_text("1\n", encoding="utf-8")
            (pen_dir / "PEN_HALL4").write_text("0\n", encoding="utf-8")
            (pen_dir / "REVERSE_PEN_CHG_STATE").write_text("3\n", encoding="utf-8")
            (pen_dir / "PEN_SOC").write_text("92\n", encoding="utf-8")

            shell = dump / "vendor" / "dsp" / "cdsp" / "fastrpc_shell_unsigned_3"
            shell.parent.mkdir(parents=True)
            shell.write_bytes(b"FAKE-SHELL-HEADER-BYTES")

            out_json = dump / "report.json"
            out_md = dump / "report.md"
            rc = MOD.main([
                "--sysfs-dump", str(dump),
                "--out", str(out_json),
                "--md", str(out_md),
            ])
            self.assertEqual(rc, 0)
            report = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(report["summary"]["verified"], 9)
            self.assertEqual(report["summary"]["partial"], 0)
            self.assertEqual(report["summary"]["unverified"], 0)

            by_key = {it["key"]: it for it in report["items"]}
            self.assertTrue(by_key["video_codec"]["dma_coherent"])
            self.assertEqual(by_key["video_codec"]["recommended_boot_arg"], "piano-video-coherent=1")
            self.assertEqual(by_key["gpu_llcc"]["gpu"]["shader_processors"], 2)
            self.assertEqual(by_key["gpu_llcc"]["gpu"]["ring_count"], 4)
            self.assertEqual(by_key["gpu_llcc"]["llcc"]["scids"]["WRCACHE"], 31)

            hole = by_key["panic_dram_hole"]
            self.assertTrue(hole["overlap_check_passed"])
            rec = hole["recommended"]
            self.assertEqual(rec["base"], "0xa70e0000")
            self.assertEqual(rec["end"], "0xa70ff800")
            self.assertEqual(rec["boot_arg"], "piano-panic-record=0xa70e0000")
            self.assertEqual(rec["pstore_console_cap_arg"], "pstore-console-size=0xe0000")
            self.assertEqual(rec["slot_type"], "ramoops_tail_reserved")
            self.assertNotIn(",", rec["boot_arg"])
            rec_base = int(rec["base"], 16)
            rec_end = int(rec["end"], 16)
            # Must NOT overlap capped pstore-console (0xa7000000..0xa70e0000) or uefi-fd (0xa7100000..0xa7400000)
            self.assertFalse(MOD.intervals_overlap((rec_base, rec_end), (0xA7000000, 0xA70E0000)))
            self.assertFalse(MOD.intervals_overlap((rec_base, rec_end), (0xA7100000, 0xA7400000)))

            self.assertTrue(by_key["qsh_sensors_rgb"]["true_tone_eligible"])
            self.assertEqual(by_key["panel_o81_avr_backlight"]["vfp_30hz"], 6408)
            self.assertEqual(by_key["panel_o81_avr_backlight"]["backlight_min_floor"], 8)
            self.assertTrue(all(by_key["camera_dt"]["modules"].values()))
            self.assertTrue(by_key["usb3_dp_qmp_wcd"]["dp_controller"]["hbr3_capable"])
            self.assertEqual(by_key["usb3_dp_qmp_wcd"]["wcd9395_sbu_switch"]["i2c_addr"], "0xe")
            self.assertEqual(by_key["focus_pen_pmic"]["pmic_glink_properties"]["PEN_SOC"], 92)
            self.assertTrue(by_key["hexagon_cdsp"]["fastrpc_shell_unsigned_3"]["present"])
            self.assertEqual(by_key["hexagon_cdsp"]["fastrpc_shell_unsigned_3"]["size_bytes"], 23)

            md_text = out_md.read_text(encoding="utf-8")
            self.assertIn("# SM8635 (`muyu`) Hardware Truth Dump Report", md_text)
            self.assertIn("`9` verified", md_text)

    def test_empty_inputs_mark_missing_fields_with_sentinel(self) -> None:
        report = MOD.build_truth_report(nodes={}, memreserve=[])
        self.assertEqual(report["summary"]["verified"], 0)
        self.assertEqual(report["summary"]["unverified"], 9)
        for it in report["items"]:
            self.assertEqual(it["status"], "unverified")
            self.assertTrue(it["missing_fields"])
            self.assertTrue(
                any(MOD.UNVERIFIED_SENTINEL in msg for msg in it["missing_fields"]),
                f"item {it['key']} missing sentinel in {it['missing_fields']}",
            )
        md = MOD.render_markdown(report)
        self.assertIn(MOD.UNVERIFIED_SENTINEL, md)

    def test_dts_text_parser_handles_real_repo_muyu_dts(self) -> None:
        dts_path = REPO_ROOT / "boards" / "muyu" / "muyu.dts"
        nodes, memreserve = MOD.load_fdt(dts_path)
        self.assertEqual(memreserve, [])
        self.assertIn("/reserved-memory/ramoops@a7000000", nodes)
        self.assertIn("/cache-controller@25000000", nodes)

        report = MOD.build_truth_report(nodes=nodes, memreserve=memreserve, source_mode="fdt")
        by_key = {it["key"]: it for it in report["items"]}
        self.assertEqual(by_key["panic_dram_hole"]["ramoops"]["base"], "0xa7000000")
        self.assertEqual(by_key["gpu_llcc"]["llcc"]["node_path"], "/cache-controller@25000000")

    def test_als_without_rgb_marks_true_tone_ineligible(self) -> None:
        sensors = "0x01) tcs3701 Ambient Light Sensor | ams\n0x02) icm42688 Accelerometer | TDK\n"
        report = MOD.build_truth_report(nodes={}, memreserve=[], sensors_text=sensors)
        item4 = {it["key"]: it for it in report["items"]}["qsh_sensors_rgb"]
        self.assertEqual(item4["status"], "verified")
        self.assertFalse(item4["rgb_cct_present"])
        self.assertFalse(item4["true_tone_eligible"])

    def test_adb_capture_plan_is_read_only(self) -> None:
        for use_su in (False, True):
            plan = MOD.build_adb_capture_plan(adb_bin="adb", target=None, use_su=use_su)
            self.assertGreaterEqual(len(plan), 6)
            for step in plan:
                joined = " ".join(step["cmd"])
                self.assertNotIn("flash", joined)
                self.assertNotIn("reboot", joined)
                self.assertNotIn("push", joined)
                if use_su:
                    self.assertIn("su -c", joined)
                else:
                    self.assertNotIn("su -c", joined)

    def test_downstream_sm8635_nodes_and_qcom_battery_pen_attrs(self) -> None:
        blob = _build_fdt_blob({
            "#address-cells": _u32(2),
            "#size-cells": _u32(2),
            "memory@0": {
                "device_type": _cstrs("memory"),
                "reg": _u64_pair(0xA1980000, 0x36680000),
            },
            "reserved-memory": {
                "#address-cells": _u32(2),
                "#size-cells": _u32(2),
                "ramoops_region": {
                    "reg": _u64_pair(0xA7000000, 0x00400000),
                },
            },
            "soc": {
                "#address-cells": _u32(2),
                "#size-cells": _u32(2),
                "apps-smmu@15000000": {
                    "compatible": _cstrs("qcom,qsmmu-v500"),
                    "dma-coherent": b"",
                },
                "qcom,vidc@aa00000": {
                    "compatible": _cstrs("qcom,cliffs-vidc"),
                    "reg": _u64_pair(0x0AA00000, 0x000F0000),
                    "non_secure_cb": {
                        "compatible": _cstrs("qcom,vidc,cb-ns"),
                        "dma-coherent": b"",
                        "iommus": _u32(1, 0x1940, 0),
                    },
                    "non_secure_pixel_cb": {
                        "compatible": _cstrs("qcom,vidc,cb-ns-pxl"),
                        "dma-coherent": b"",
                        "iommus": _u32(1, 0x1947, 0),
                    },
                },
                "qcom,mdss_dsi_o81_42_02_0b_dualdsi_dsc_vid": {
                    "qcom,mdss-dsi-panel-name": _cstrs("xiaomi o81 42 02 0b vid mode dualdsi dsc panel"),
                    "qcom,mdss-dsi-pan-enable-dynamic-fps": b"",
                    "qcom,mdss-dsi-pan-fps-update": _cstrs("dfps_immediate_porch_mode_vfp"),
                    "qcom,mdss-dsi-dfps-list": _u32(120, 144, 90, 60, 50, 48, 30),
                    "qcom,mdss-dsi-bl-min-level": _u32(4),
                    "qcom,mdss-dsi-bl-max-level": _u32(4095),
                    "qcom,mdss-dsi-display-timings": {
                        "timing@90": {
                            "qcom,mdss-dsi-panel-framerate": _u32(90),
                            "qcom,mdss-dsi-panel-height": _u32(2136),
                            "qcom,mdss-dsi-panel-vbp": _u32(146),
                            "qcom,mdss-dsi-panel-vsync-pulse-width": _u32(2),
                            "qcom,mdss-dsi-panel-vfp": _u32(26),
                            "mi,mdss-dsi-supported-fps-list": _u32(90, 50, 48, 30),
                        },
                    },
                },
                "ssphy@88e8000": {
                    "compatible": _cstrs("qcom,usb-ssphy-qmp-dp-combo"),
                    "reg": _u64_pair(0x088E8000, 0x3000),
                },
                "qcom,dp_display@ae154000": {
                    "compatible": _cstrs("qcom,dp-display"),
                    "qcom,max-pclk-frequency-khz": _u32(675000),
                    "qcom,max-lclk-frequency-khz": _u32(540000),
                    "qcom,widebus-enable": b"",
                    "qcom,dsc-feature-enable": b"",
                    "qcom,fec-feature-enable": b"",
                    "qcom,phy-version": _u32(0x600),
                    "qcom,pll-revision": _cstrs("4nm-v1.1"),
                    "qcom,aux-cfg0-settings": bytes([0x20, 0x00]),
                },
                "wcd939x_i2c@e": {
                    "compatible": _cstrs("qcom,wcd939x-i2c"),
                    "reg": _u32(0x0E),
                    "reset-gpios": _u32(1, 119, 0),
                    "vdd-usb-cp-supply": _u32(7),
                },
                "novatek@0": {
                    "compatible": _cstrs("novatek,NVT-ts-spi"),
                },
                "qcom,pmic_glink": {
                    "compatible": _cstrs("qcom,pmic-glink"),
                },
            },
        })
        nodes, memreserve = MOD.parse_fdt_binary(blob)
        sysfs_kv = {
            "qcom-battery/pen_hall3": "0",
            "qcom-battery/pen_hall3_s": "1",
            "qcom-battery/pen_hall4": "1",
            "qcom-battery/pen_hall4_s": "1",
            "qcom-battery/pen_place_err": "0",
            "qcom-battery/pen_soc": "100",
            "qcom-battery/reverse_chg_state": "2",
        }
        dmesg = "msm_vidc: PROD_IRIS3_2P vpu30_2v.mbn\n"
        report = MOD.build_truth_report(
            nodes=nodes,
            memreserve=memreserve,
            dmesg=dmesg,
            sysfs_kv=sysfs_kv,
        )
        by_key = {it["key"]: it for it in report["items"]}

        # Item 1: qcom,vidc@aa00000 child non-secure CBs & apps-smmu@15000000
        vid = by_key["video_codec"]
        self.assertEqual(vid["status"], "verified")
        self.assertEqual(vid["node_path"], "/soc/qcom,vidc@aa00000")
        self.assertTrue(vid["dma_coherent"])
        self.assertTrue(vid["apps_smmu_dma_coherent"])
        self.assertEqual(vid["iommu_sids"], ["0x1940", "0x1947"])
        self.assertEqual(vid["recommended_boot_arg"], "piano-video-coherent=1")

        # Item 3: 0xa70e0000 safe ramoops-tail panic slot recommendation
        hole = by_key["panic_dram_hole"]
        self.assertEqual(hole["status"], "verified")
        self.assertEqual(hole["recommended"]["base"], "0xa70e0000")
        self.assertEqual(hole["recommended"]["pstore_console_cap_arg"], "pstore-console-size=0xe0000")

        # Item 5: downstream O81 DFPS & porch-mode VFP 30 Hz derivation
        panel = by_key["panel_o81_avr_backlight"]
        self.assertEqual(panel["status"], "verified")
        self.assertEqual(panel["dfps_list_hz"], [120, 144, 90, 60, 50, 48, 30])
        self.assertEqual(panel["avr_control"]["fps_update_mode"], "dfps_immediate_porch_mode_vfp")
        self.assertEqual(panel["vfp_30hz"], 4646)
        self.assertEqual(panel["backlight_min_floor"], 4)

        # Item 7: downstream DP boolean feature props & phy_version/pll_revision fallback
        dp = by_key["usb3_dp_qmp_wcd"]
        self.assertTrue(dp["dp_controller"]["widebus"])
        self.assertTrue(dp["dp_controller"]["dsc"])
        self.assertTrue(dp["dp_controller"]["fec"])
        self.assertEqual(dp["qmp_combo_phy"]["phy_version"], "0x600")
        self.assertEqual(dp["qmp_combo_phy"]["pll_revision"], "4nm-v1.1")
        self.assertEqual(dp["qmp_combo_phy"]["aux_cfg_present"], 1)

        # Item 8: qcom-battery pen attrs (pen_hall3_s must NOT clobber pen_hall3=0)
        pen = by_key["focus_pen_pmic"]
        self.assertEqual(pen["status"], "verified")
        self.assertEqual(pen["pmic_glink_properties"]["PEN_HALL3"], 0)
        self.assertEqual(pen["pmic_glink_properties"]["PEN_HALL4"], 1)
        self.assertEqual(pen["pmic_glink_properties"]["REVERSE_PEN_CHG_STATE"], 2)
        self.assertEqual(pen["pmic_glink_properties"]["PEN_SOC"], 100)

    def test_video_codec_without_dma_coherent_recommends_zero(self) -> None:
        blob = _build_fdt_blob({
            "#address-cells": _u32(2),
            "#size-cells": _u32(2),
            "soc": {
                "#address-cells": _u32(2),
                "#size-cells": _u32(2),
                "iommu@15000000": {
                    "compatible": _cstrs("qcom,sm8635-smmu-500"),
                    "dma-coherent": b"",
                },
                "video-codec@aa00000": {
                    "compatible": _cstrs("qcom,cliffs-iris"),
                    "reg": _u64_pair(0x0AA00000, 0xF0000),
                    "qcom,vpu-ver": _u32(2),
                },
            },
        })
        nodes, memreserve = MOD.parse_fdt_binary(blob)
        report = MOD.build_truth_report(nodes=nodes, memreserve=memreserve)
        vid = {it["key"]: it for it in report["items"]}["video_codec"]
        self.assertFalse(vid["dma_coherent"])
        self.assertTrue(vid["apps_smmu_dma_coherent"])
        self.assertEqual(vid["recommended_boot_arg"], "piano-video-coherent=0")

    def test_multiple_labels_and_thermal_nodes(self) -> None:
        nodes, _ = MOD.parse_dts_text("/ { a: b: bus { backlight_therm {}; ktz8866@11 {}; }; };")
        panel = MOD._extract_item5_panel_o81(nodes, {}, "")
        self.assertEqual(panel["ktz8866_nodes"], ["/bus/ktz8866@11"])

    def test_unreserved_ddr_never_recommended(self) -> None:
        nodes, _ = MOD.parse_fdt_binary(_complete_synthetic_fdt())
        # An independent reservation covering exactly ramoops still counts.
        hole = MOD._extract_item3_panic_dram_hole(nodes, [(0xa7000000, 0x100000)])
        self.assertEqual(hole["recommended"], MOD.UNVERIFIED_SENTINEL)
        self.assertEqual(hole["status"], "partial")
        self.assertFalse(any("boot_arg" in c for c in hole["candidates"]))

    def test_invalid_device_tree_rejected(self) -> None:
        blob = _complete_synthetic_fdt()
        with self.assertRaises(ValueError):
            MOD.parse_fdt_binary(blob[:-1])
        bad = bytearray(blob)
        struct.pack_into(">I", bad, 36, 4)
        with self.assertRaises(ValueError):
            MOD.parse_fdt_binary(bad)
        with self.assertRaises(ValueError):
            MOD.parse_dts_text("/ { soc {")

    def test_no_raw_sensor_logs_or_pen_identifiers(self) -> None:
        data = MOD.build_truth_report(nodes={}, memreserve=[],
            sensors_text="0x1) RGB CCT | private-marker", sysfs_kv={
                "pen/pen_mac": "private-marker", "pen/pen_soc": "08", "pen/pen_hall3": "bad"})
        self.assertNotIn("private-marker", json.dumps(data))
        props = data["items"][7]["pmic_glink_properties"]
        self.assertEqual(props["PEN_SOC"], 8)
        self.assertEqual(props["PEN_HALL3"], MOD.UNVERIFIED_SENTINEL)
        self.assertEqual(MOD._extract_item4_qsh_sensors_rgb("", "display: RGB 888")["status"], "unverified")

    def test_su_preserves_single_read_command(self) -> None:
        for plain, root in zip(MOD.build_adb_capture_plan(), MOD.build_adb_capture_plan(use_su=True)):
            self.assertEqual(shlex.split(root["cmd"][-1]), ["su", "-c", plain["cmd"][-1]])
            self.assertNotIn("pen_mac", plain["cmd"][-1].lower())
            self.assertNotIn("*pen*", plain["cmd"][-1])

    def test_adb_failure_visible_without_serial_or_raw_output(self) -> None:
        def failed(cmd, **kwargs):
            if cmd[1:3] == ["-s", "private-marker"] and "dmesg" in cmd[-1]:
                raise subprocess.TimeoutExpired(cmd, 20)
            return subprocess.CompletedProcess(cmd, 1, stdout=b"private-marker", stderr=b"")
        with mock.patch.object(MOD.subprocess, "run", side_effect=failed), tempfile.TemporaryDirectory() as td:
            out, md = Path(td) / "out.json", Path(td) / "out.md"
            rc = MOD.main(["--adb", "--adb-target", "private-marker", "--out", str(out), "--md", str(md)])
            self.assertEqual(rc, 1)
            self.assertIn("dmesg: TimeoutExpired", json.loads(out.read_text())["capture_errors"])
            self.assertIn("fdt: exit=1", md.read_text())
            for path in (out, md):
                self.assertNotIn("private-marker", path.read_text())
                self.assertEqual(path.stat().st_mode & 0o077, 0)

    def test_mocked_adb_mode_parses_live_captured_payloads(self) -> None:
        fdt_blob = _complete_synthetic_fdt()

        def fake_run(cmd, **_kwargs):
            joined = " ".join(cmd)
            if "/sys/firmware/fdt" in joined:
                return subprocess.CompletedProcess(cmd, 0, stdout=fdt_blob, stderr=b"")
            if "dmesg" in joined:
                out = b"msm_video: vpu30 PROD_IRIS3_2P\nllcc: CPUSS scid=1 GPU scid=9 GPUHTW scid=11 MMUHWT scid=13 WRCACHE scid=31\n"
                return subprocess.CompletedProcess(cmd, 0, stdout=out, stderr=b"")
            if "sensorservice" in joined:
                return subprocess.CompletedProcess(cmd, 0, stdout=b"0x1) tcs3701 Ambient Light | ams\n", stderr=b"")
            if "fastrpc_shell_unsigned_3" in joined:
                return subprocess.CompletedProcess(cmd, 0, stdout=b"-rw-r--r-- 1 root root 1234 /vendor/dsp/cdsp/fastrpc_shell_unsigned_3\n", stderr=b"")
            if "pmic_glink" in joined:
                return subprocess.CompletedProcess(cmd, 0, stdout=b"PEN_HALL3=1\nPEN_HALL4=0\nREVERSE_PEN_CHG_STATE=2\nPEN_SOC=80\n", stderr=b"")
            return subprocess.CompletedProcess(cmd, 0, stdout=b"", stderr=b"")

        with mock.patch.object(MOD.subprocess, "run", side_effect=fake_run):
            with tempfile.TemporaryDirectory() as td:
                out_json = Path(td) / "adb_out.json"
                rc = MOD.main(["--adb", "--out", str(out_json)])
                self.assertEqual(rc, 0)
                rep = json.loads(out_json.read_text(encoding="utf-8"))
                self.assertEqual(rep["source_mode"], "adb")
                self.assertEqual(rep["summary"]["verified"], 9)

                out_su = Path(td) / "adb_su_out.json"
                rc_su = MOD.main(["--adb", "--su", "--out", str(out_su)])
                self.assertEqual(rc_su, 0)
                rep_su = json.loads(out_su.read_text(encoding="utf-8"))
                self.assertEqual(rep_su["source_mode"], "adb+su")
                self.assertEqual(rep_su["summary"]["verified"], 9)


if __name__ == "__main__":
    unittest.main()
