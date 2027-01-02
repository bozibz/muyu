# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The stock power audit must find the platform fragment, not recovery or DTB bytes."""
from pathlib import Path
import runpy
import struct
import tempfile


audit = runpy.run_path(str(Path(__file__).resolve().parents[2] / "tools/lab/stock-sleep-audit.py"))
extract = audit["platform_ramdisk"]


def test_uefi_interconnect():
    decode = audit["icb_memory_path"]
    dal = bytearray(0x1200)
    struct.pack_into("<QQ", dal, 8, 4, 32)
    for i in range(8):
        node = 0x100 + 0x100 * i
        struct.pack_into("<Q", dal, 32 + i * 8, node)
        struct.pack_into("<Q", dal, node, 0x1000 + i * 8)
        dal[0x1000 + i * 8] = ord("a") + i
    for node, delta in ((0x300, 0xd8), (0x800, 0x98)):
        struct.pack_into("<QQ", dal, node + delta, 2, 0x908)
    struct.pack_into("<QQQQ", dal, 0x908, 0x918, 0x920, 0x930, 0x934)
    dal[0x930:0x938] = b"SN2\0SN0\0"
    path = decode(dal, 8)
    assert [n["name"] for n in path] == list("abcdefgh")
    assert path[2]["bcms"] == path[7]["bcms"] == ["SN2", "SN0"]
    assert not path[0]["bcms"]
    for pos, value in ((8, 3), (16, 31), (32, len(dal)), (0x3d8, 3),
                       (0x3e0, 0), (0x918, 0xffffffff), (0x920, 0x1001)):
        bad = dal.copy()
        struct.pack_into("<Q", bad, pos, value)
        try:
            decode(bad, 8)
        except ValueError:
            continue
        raise AssertionError("invalid ICB path accepted")
    with tempfile.TemporaryDirectory() as tmp:
        unknown = Path(tmp) / "uefi.elf"
        unknown.write_bytes(dal)
        try:
            audit["uefi_interconnect"](unknown)
        except ValueError as err:
            assert "unreviewed UEFI" in str(err)
        else:
            raise AssertionError("unknown UEFI image accepted")


def test_power_literals():
    find = audit["qmp_power_literals"]
    stats = b"{class: ddr, res: drvs_ddr_votes}"
    clock = b"{class: clock, res: qdss, val: 0}"
    payload = (stats + b"\0" + clock + b"\0" + stats + b"\0{class: ddr_mol, partial\0}"
               + b"\0{class: ddr_fake, x: 0}\0{class: clock, x:\xff}\0{class: unknown, other: yes}")
    assert find(payload) == [clock.decode(), stats.decode()]
    assert find(b"{class: ddr, " + b"x" * 300 + b"}") == []


def test_platform_ramdisk():
    page = 4096
    table = page * 3
    stock = bytearray(table + 216)
    payload = b"\x02\x21\x4c\x18muyu"
    struct.pack_into("<8s5I", stock, 0, b"VNDRBOOT", 4, page, 0, 0, 256)
    struct.pack_into("<IIQIII", stock, 2096, 2128, 190, 0, 216, 2, 108)
    struct.pack_into("<III", stock, table, 128, 0, 2)
    struct.pack_into("<III", stock, table + 108, len(payload), 128, 1)
    stock[page + 128:page + 128 + len(payload)] = payload
    assert extract(stock) == payload
    for offset, value in ((0, 0), (8, 3), (12, 0), (12, 3072), (24, 132), (2096, 2000),
                          (2100, 0), (2112, 108), (2116, 1), (2120, 0), (table + 8, 1),
                          (table + 108, 0), (table + 112, 250), (table + 116, 3),
                          (page + 128, 0)):
        broken = stock.copy()
        struct.pack_into("<I", broken, offset, value)
        try:
            extract(broken)
        except ValueError:
            continue
        raise AssertionError(f"accepted corrupt vendor boot field at {offset}")
    for length in (0, 2127, page, table, table + 215):
        try:
            extract(stock[:length])
        except ValueError:
            continue
        raise AssertionError(f"accepted truncated vendor boot of {length} bytes")


def test_display_program():
    verify = audit["verify_sde_layout"]
    layout = dict(version="<5>", names=["drv", "wrapper"], reg="<0xaf20000 0x4d68 0xaf30000 0x3fd4>",
                  gdsc="<0xaf09000 4>", hw_trigger=True, cfg_gdscr=True, tcs_offset="<0x1c00>",
                  tcs_config="<2 0 0 1 1 1 3 0 4 0>")
    verify(layout)
    for key, bad in (("version", "<4>"), ("names", ["wrapper", "drv"]), ("reg", "<0xaf20000>"),
                     ("gdsc", "<0xaf0b000 4>"), ("hw_trigger", False), ("cfg_gdscr", False),
                     ("tcs_offset", "<0xd00>"), ("tcs_config", "<2 1 0 1 1 1 3 0 4 0>")):
        try:
            verify({**layout, key: bad})
        except ValueError:
            continue
        raise AssertionError(f"unsupported display RSC field {key} accepted")

    rows = []
    for i in range(17):
        rows += [f"100: add w1, w23, #{i * 4}", "104: mov w8, #2", "108: movk w8, #0x43, lsl #16",
                 "10c: orr w2, w8, #0x10", "110: R_AARCH64_CALL26 dss_reg_w"]
    parse = audit["sde_words"]
    assert parse(rows) == [0x430012] * 17
    for bad in (rows[:-1], rows + rows, rows[5:], rows[:6] + rows[9:],
                rows[:-1] + ["110: R_AARCH64_CALL26 something_else"]):
        try:
            parse(bad)
        except ValueError:
            continue
        raise AssertionError("bad program accepted")
    with tempfile.TemporaryDirectory() as tmp:
        module, header = Path(tmp) / "unreviewed.ko", Path(tmp) / "program.h"
        module.write_bytes(b"test data")
        try:
            audit["sde_program"](module, header)
        except ValueError:
            assert not header.exists()
        else:
            raise AssertionError("unreviewed module accepted")


def test_adsp_items():
    parse = audit["adsp_sleep_items"]
    code = "<adspsleepmon_smem_init>:\n" + "".join(
        f"mov w0, #0x2\nmov w1, #{item:#x}\nR_AARCH64_CALL26 qcom_smem_get\n"
        for item in (606, 613, 624, 634))
    assert parse(code) == dict(owner=2, items=[606, 613, 624, 634])
    for bad in (code.replace("smem_init", "other"), code.replace("#0x270", "#0x271"),
                code.replace("#0x2\n", "#0x5\n", 1), code.replace("mov w1, #0x27a", ""),
                code.replace("qcom_smem_get", "qcom_other", 1)):
        try:
            parse(bad)
        except ValueError:
            continue
        raise AssertionError("accepted a different SMEM owner or item list")


def test_dcvs_sets():
    parse = audit["dcvs_power_sets"]
    lines = ["<qcom_dcvs_fp_probe>:"]
    for off, op in ((0x200, "mov w9, #0x60000000"), (0x208, "mov w2, #0x2"),
                    (0x230, "mov w1, wzr"), (0x238, "mov w3, #0x2"),
                    (0x244, "mov w8, #0x1"), (0x24c, "movk w8, #0x6000, lsl #16"),
                    (0x250, "mov w1, #0x1"), (0x258, "mov w3, #0x2"),
                    (0x25c, "str w8, [x21, #0x3c]"), (0x260, "str w8, [x21, #0x48]")):
        lines.append(f" {off:x}: 00000000  {op} // test")
    lines += ["224: R_AARCH64_CALL26 rpmh_init_fast_path", "23c: R_AARCH64_CALL26 rpmh_write_async",
              "264: R_AARCH64_CALL26 rpmh_write_async"]
    text = "\n".join(lines)
    result = parse(text)
    assert (result["sleep"], result["wake"]) == ("0x60000000", "0x60000001")
    for a, b in (("264:", "268:"), ("rpmh_init_fast_path", "rpmh_write"), ("wzr", "#0x1"),
                 ("#0x60000000", "#0x40000000"), ("#0x3c", "#0x48"), ("w3, #0x2", "w3, #0x1")):
        try:
            parse(text.replace(a, b, 1))
        except ValueError:
            continue
        raise AssertionError("accepted different DCVS power sets")


def test_qsh_rail_calls():
    parse = audit["sensor_mode_call"]
    off = "{ call 0x11b20 r4 = #0x0 r3:2 = combine(#0,#0x0) r0 = memw(r18+#0x30) }"
    on = "{ r3 = #0x0 r2 = ##0x1dcd6500 r0 = memw(r18+#0x30) } { call 0x11ab8 r4 = #0x64 }"
    assert parse(0x51f3c, off)["bandwidth"] == 0
    assert parse(0x51fa4, on) == dict(offset="0x51fa4", bandwidth=500000000, usage=100)
    for broken in (on.replace("0x11ab8", "0x11abc"), on.replace("#0x30", "#0x34"),
                   on.replace("r3 = #0x0", "r3 = #0x1"), on.replace("r4 =", "r5 ="), on + on):
        try:
            parse(0x51fa4, broken)
        except ValueError:
            continue
        raise AssertionError("accepted an unrelated bandwidth request")
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        for name in ("adsp.b22", "adsp.b30"):
            (d / name).write_bytes(b"unknown")
        try:
            audit["sensor_rail_evidence"](d)
        except ValueError:
            return
        raise AssertionError("accepted unreviewed ADSP firmware")


def test_aop_bcm_init():
    parse = audit["aop_bcm_init"]
    base = 0x172fc
    blob = bytearray(base + 12 * 20)
    blob[0x13db6:0x13dbe] = b"MC0\0SH0\0"
    for i in range(12):
        index = i if i < 2 else i + 1
        name = 0x8212db6 + i * 4 if i < 2 else 0
        struct.pack_into("<5I", blob, base + i * 20, index, index, 0x821177e if name else 0, name, 0)
    assert [r["name"] for r in parse(blob)["named"]] == ["MC0", "SH0"]
    # An altered callback, misattributed resource, prefilled slot or invalid
    # string pointer cannot substantiate the firmware initialization path.
    invalid = [blob[:-1]]
    for off, val in ((0, 1), (4, 2), (8, 0x82117dc), (12, 0x8212dba), (12, 0),
                     (12, 0x8000000), (12, 0x8214328), (16, 1), (48, 0x821177e)):
        bad = blob.copy()
        struct.pack_into("<I", bad, base + off, val)
        invalid.append(bad)
    for bad in invalid:
        try:
            parse(bad)
        except ValueError:
            continue
        raise AssertionError("invalid BCM initialization table accepted")


def test_ddraux_table():
    layout = audit["ddraux_layout"]
    words = [0xde1000, 2, 0xde0001, 3, 0x01000001, 0xff]
    assert layout(words) == dict(words=6, direct=1, masked=1, long_runs=[])
    for bad in (words[:-1], words[:-2], words[:1], [0xde2000, 0], [0xde0002, 0],
                words[:4] + [0x01000002, 0xff], words[:-1] + [0]):
        try:
            layout(bad)
        except ValueError:
            continue
        raise AssertionError("unrecognized DDR AUX layout accepted")


if __name__ == "__main__":
    test_uefi_interconnect()
    test_power_literals()
    test_platform_ramdisk()
    test_display_program()
    test_adsp_items()
    test_dcvs_sets()
    test_qsh_rail_calls()
    test_aop_bcm_init()
    test_ddraux_table()
