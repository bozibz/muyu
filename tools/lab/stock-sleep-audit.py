#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read a live muyu DTB and local Android modules, without touching a device."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import zlib


def commands(value):
    if value.startswith("<"):
        data = b"".join(int(x, 0).to_bytes(4, "big") for x in value[1:-1].split())
    elif value.startswith("["):
        data = bytes.fromhex(value[1:-1])
    else:
        raise ValueError("unsupported DSI command encoding")
    result = []
    while data:
        if len(data) < 7:
            raise ValueError("short DSI header")
        size = int.from_bytes(data[5:7], "big")
        if not size or size + 7 > len(data):
            raise ValueError("invalid DSI payload length")
        result.append(dict(type=hex(data[0]), opcode=hex(data[7]), wait_ms=data[4], size=size))
        data = data[7 + size:]
    return result


def tree(path):
    dts = subprocess.check_output(["dtc", "-qqq", "-I", "dtb", "-O", "dts", path], text=True)
    panel = re.search(r'msm_drm\.dsi_display0=([^: "\n]+)', dts)
    if not panel:
        raise ValueError("missing selected panel in live bootargs")
    nodes = {}
    stack = []
    for line in dts.splitlines():
        line = line.strip()
        if line.endswith(" {"):
            stack.append(line[:-2].split()[-1])
            nodes[tuple(stack)] = {}
        elif line == "};":
            stack.pop()
        elif stack and line.endswith(";"):
            key, _, value = line[:-1].partition(" = ")
            nodes[tuple(stack)][key] = value.strip('"')
    root, = [n for n in nodes if n[-1] == panel[1]]
    p = nodes[root]
    modes, idle = {}, []
    for n, props in nodes.items():
        if "arm,psci-suspend-param" in props:
            idle.append({k: props[k] for k in ("idle-state-name", "arm,psci-suspend-param",
                         "entry-latency-us", "exit-latency-us", "min-residency-us") if k in props})
        if n[:len(root)] == root and n[-1].startswith("timing@"):
            prefix = "qcom,mdss-dsi-"
            on = commands(props[prefix + "on-command"])
            modes[n[-1]] = dict(off=commands(props[prefix + "off-command"]), on_tail=on[-2:],
                               on_count=len(on), off_mode=props[prefix + "off-command-state"],
                               on_mode=props[prefix + "on-command-state"])
    if not modes:
        raise ValueError("no panel timings")
    sdam, = [n for n in nodes if n[-2:] == ("qcom,pmk8550@0", "sdam@7100")]
    cells = {n[-1]: props["reg"] for n, props in nodes.items() if n[:-1] == sdam}
    pon, = [props for props in nodes.values() if props.get("compatible") == "qcom,pmic-pon-log"]
    handles = {int(props["phandle"].strip("<>"), 0): "/".join(n[-2:])
               for n, props in nodes.items() if n[-1].startswith("sdam@") and "phandle" in props}
    log_nodes = [handles[int(h, 0)] for h in pon["nvmem"].strip("<>").split()]
    # Keep the physical windows and TCS layout alongside the PSCI table so
    # comparisons use the tablet's live resource controller, not another SoC's.
    apps, = [n for n, props in nodes.items() if props.get("label") == "apps_rsc"
             and props.get("compatible") == "qcom,rpmh-rsc"]
    drv = apps + ("drv@2",)
    fp, = [p for n, p in nodes.items() if n[:-1] == drv and p.get("compatible") == "qcom,dcvs-fp"]
    stats, = [props for props in nodes.values() if props.get("compatible") == "qcom,rpmh-stats-v4"]
    rpmh = dict(apps_reg=nodes[apps]["reg"], apps_reg_names=nodes[apps]["reg-names"].split('", "'),
                drv_id=nodes[drv]["qcom,drv-id"], tcs_offset=nodes[drv]["qcom,tcs-offset"],
                tcs_config=nodes[drv + ("channel@0",)]["qcom,tcs-config"], stats_reg=stats["reg"])
    state, = [props for props in nodes.values() if props.get("compatible") == "qcom,smp2p-sleepstate"]
    handles = {int(props["phandle"].strip("<>"), 0): n
               for n, props in nodes.items() if "phandle" in props}
    output, selector = (int(x, 0) for x in state["qcom,smem-states"].strip("<>").split())
    tx, rx = handles[output], handles[int(state["interrupt-parent"].strip("<>"), 0)]
    if tx[:-1] != rx[:-1] or nodes[tx[:-1]]["compatible"] != "qcom,smp2p":
        raise ValueError("inconsistent sleepstate endpoints")
    vx, = [props for props in nodes.values() if "qcom,sys-pm-cliffs" in props.get("compatible", "")]
    transport = nodes[tx[:-1]]
    sleepstate = dict(out=nodes[tx]["qcom,entry-name"], selector=selector,
                      irq_in=nodes[rx]["qcom,entry-name"], irq=state["interrupts"],
                      smem=transport["qcom,smem"], mboxes=transport["mboxes"])
    gpu, = [row for row in nodes.values() if row.get("qcom,gpu-model") == "Adreno735"]
    gmu, = [row for row in nodes.values() if row.get("compatible") == "qcom,gen7-gmu"]
    sde, = [row for row in nodes.values() if row.get("compatible") == "qcom,sde-rsc"]
    disp, = [n for n, row in nodes.items() if row.get("compatible") == "qcom,rpmh-rsc"
             and row.get("label") == "disp_rsc"]
    gdsc = nodes[handles[int(sde["vdd-supply"].strip("<>"), 0)]]
    display_rsc = dict(version=sde["qcom,sde-rsc-version"], reg=sde["reg"],
                       names=sde["reg-names"].split('", "'), clocks=sde["clocks"],
                       gdsc=gdsc["reg"], hw_trigger="qcom,support-hw-trigger" in gdsc,
                       cfg_gdscr="qcom,support-cfg-gdscr" in gdsc,
                       tcs_offset=nodes[disp + ("drv@0",)]["qcom,tcs-offset"],
                       tcs_config=nodes[disp + ("drv@0", "channel@0")]["qcom,tcs-config"])
    return dict(sdam2_cells=cells, pon_log_nodes=log_nodes, sleepstate=sleepstate, display_rsc=display_rsc,
                dcvs_fp=dict(ddr=fp["qcom,ddr-bcm-name"], llcc=fp["qcom,llcc-bcm-name"]),
                gpu={k: gpu[k] for k in ("qcom,chipid", "qcom,bus-table-ddr", "reg", "reg-names")},
                gmu={k: gmu[k] for k in ("reg", "reg-names")},
                vx=dict(reg=vx["reg"], qmp=vx["qcom,qmp"]),
                selected=root[-1], panel_id=p["mi,panel-id"], reset=p["qcom,mdss-dsi-reset-sequence"],
                lp11="qcom,mdss-dsi-lp11-init" in p, timings=modes, idle=idle, rpmh=rpmh)


def objdump():
    return ["llvm-objdump"] if shutil.which("llvm-objdump") else ["xcrun", "llvm-objdump"]


def calls(path):
    tool = objdump()
    symbols = subprocess.check_output(tool + ["-t", path], text=True)
    local = {int(row[0], 16): row[-1] for line in symbols.splitlines()
             if len(row := line.split()) >= 6 and row[2:4] == ["F", ".text"]}
    result = {name: [] for name in ("dsi_display_disable", "dsi_display_unprepare",
                                    "dsi_panel_post_unprepare", "dsi_display_prepare")}
    # Keep the branch-dependent PRE_STOP and STOP call sites in address
    # order. Resolve local symbols from the linked module, not a source tag.
    sde_targets = {"sde_encoder_resource_control", "_sde_encoder_update_rsc_client",
                   "_sde_encoder_resource_control_helper", "sde_rsc_client_state_update",
                   "sde_rsc_mode2_exit", "regulator_set_mode", "regulator_disable"}
    if hashlib.sha256(path.read_bytes()).hexdigest() == SDE_MODULE_SHA:
        result.update({name: [] for name in ("sde_encoder_virt_disable", "sde_encoder_resource_control",
                                             "_sde_encoder_update_rsc_client", "sde_rsc_state_update_v3")})
    current = None
    with subprocess.Popen(tool + ["-dr", path], stdout=subprocess.PIPE, text=True) as proc:
        for line in proc.stdout:
            if line.startswith("0") and line.endswith(">:\n"):
                current = line.split("<")[-1].split(">")[0]
            if current not in result or "R_AARCH64_CALL26" not in line:
                continue
            addr, _, target = line.split()
            if target.startswith(".text+0x"):
                target = local.get(int(target[6:], 16), target)
            if target in sde_targets or target.startswith(("dsi_", "mi_dsi_", "gpiod_", "usleep_")):
                result[current].append([hex(int(addr[:-1], 16)), target])
        if proc.wait() or not all(result.values()):
            raise ValueError("missing symbol or relocation evidence")
    return result  # Static call sites in address order, including conditional branches.


def platform_ramdisk(blob):
    """Select the single platform fragment from an Android vendor boot v4 backup."""
    if len(blob) < 2128 or blob[:8] != b"VNDRBOOT":
        raise ValueError("missing vendor boot v4 header")
    version, page, _, _, length = struct.unpack_from("<5I", blob, 8)
    header, dtb, _, table, count, stride = struct.unpack_from("<IIQIII", blob, 2096)
    if (version != 4 or page < 2048 or page > 65536 or page & (page - 1) or header != 2128 or
            stride != 108 or count * stride != table or count > 256):
        raise ValueError("unsupported vendor boot v4 layout")
    def align(n):
        return (n + page - 1) // page * page
    start = align(header)
    base = start + align(length) + align(dtb)
    if base + table > len(blob):
        raise ValueError("truncated vendor ramdisk table")
    parts = []
    for i in range(count):
        size, offset, kind = struct.unpack_from("<III", blob, base + i * stride)
        if not size or offset + size > length:
            raise ValueError("invalid ramdisk fragment")
        if kind == 1:
            parts.append(blob[start + offset:start + offset + size])
    if len(parts) != 1 or not parts[0].startswith((b"\x02\x21\x4c\x18", b"\x04\x22\x4d\x18")):
        raise ValueError("expected one LZ4 platform ramdisk")
    return parts[0]


def vx_names(path):
    """Resolve the SM8635 name pointers via ELF relocations, never another SoC's table."""
    def dump(*options):
        return subprocess.check_output(objdump() + [*options, path], text=True)
    symbols = dump("-t")
    base, size = re.search(r"^(\w+)\s+l\s+O\s+\.rodata\s+(\w+) drv_names_cliffs$", symbols, re.M).groups()
    base, size = int(base, 16), int(size, 16)
    if size != 2 * 27 * 8:
        raise ValueError("unrecognized cliffs VX name table")
    raw = bytearray()
    for row in dump("-s", "-j", ".rodata").splitlines():
        match = re.match(r"^\s*([0-9a-f]+) ((?:[0-9a-f]{8} ){1,4})", row)
        if match and int(match[1], 16) == len(raw):
            raw.extend(bytes.fromhex(match[2]))
    section = dump("-r").split("RELOCATION RECORDS FOR [.rodata]:", 1)[1].split("\n\n")[0]
    offsets = {int(k, 16): int(v or "0", 16) for k, v in re.findall(
        r"^([0-9a-f]+)\s+R_AARCH64_ABS64\s+\.rodata(?:\+0x([0-9a-f]+))?$", section, re.M)}
    result = []
    for first in (base, base + size // 2):
        names = []
        for i in range(27):
            at = offsets[first + i * 8]
            end = raw.index(0, at)
            if end == at:
                break
            names.append(raw[at:end].decode("ascii"))
        else:
            raise ValueError("unterminated VX name table")
        result.append(names)
    return result


def rpmh_layout(path):
    """Extract the table used for the APPS driver, separate from HW-channel TCSes."""
    symbols = subprocess.check_output(objdump() + ["-t", path], text=True)
    text = subprocess.check_output(objdump() + ["-s", "-j", ".data", path], text=True)
    raw = bytearray()
    for row in text.splitlines():
        match = re.match(r"^\s*([0-9a-f]+) ((?:[0-9a-f]{8} ){1,4})", row)
        if match and int(match[1], 16) == len(raw):
            raw.extend(bytes.fromhex(match[2]))
    names = ("tcs_stride", "cmd_stride", "solver", "capacity", "irq_enable", "irq_status",
             "irq_clear", "wait", "control", "status", "enable", "msgid", "addr", "data",
             "cmd_status", "response", "seq_busy", "seq_pc", "trigger", "complete", "update",
             "channel_busy", "channel_enable")
    result = {}
    for suffix in ("3_0", "3_0_hw_channel"):
        match = re.search(r"^(\w+)\s+l\s+O\s+\.data\s+(\w+)\s+rpmh_rsc_reg_offsets_ver_" +
                          suffix + "$", symbols, re.M)
        if not match or int(match[2], 16) != len(names) * 4:
            raise ValueError("unknown stock RSC layout")
        offsets = struct.unpack_from("<23I", raw, int(match[1], 16))
        result[suffix] = dict(zip(names, offsets))
    if result["3_0"]["tcs_stride"] != 672 or result["3_0_hw_channel"]["tcs_stride"] != 336:
        raise ValueError("unexpected v3 TCS geometry")
    return result


def adsp_sleep_items(text):
    """Recover the SMEM reads in the stock sleep monitor, without running it."""
    _, header, tail = text.partition("<adspsleepmon_smem_init>:\n")
    if not header:
        raise ValueError("missing ADSP sleep monitor initializer")
    args, items = {}, []
    for line in tail.split("\n\n", 1)[0].splitlines():
        mov = re.search(r"\bmov\s+w([01]),\s*#(0x[0-9a-f]+|\d+)\b", line)
        if mov:
            args[int(mov[1])] = int(mov[2], 0)
        call = re.search(r"\bR_AARCH64_CALL26\s+(\S+)", line)
        if call:
            if call[1] == "qcom_smem_get":
                if args.get(0) != 2 or 1 not in args:
                    raise ValueError("unknown ADSP sleep item owner")
                items.append(args[1])
            args.clear()
    if items != [606, 613, 624, 634]:
        raise ValueError("unexpected ADSP sleep item list")
    return dict(owner=2, items=items)


def dcvs_power_sets(text):
    """Confirm the two independent cached sets in the reviewed dcvs_fp.ko."""
    _, found, tail = text.partition("<qcom_dcvs_fp_probe>:\n")
    rows = tail.split("\n\n", 1)[0]
    if not found or not rows:
        raise ValueError("missing dcvs-fp probe")
    calls = [(int(pos, 16), name) for pos, name in re.findall(
        r"(\w+):\s+R_AARCH64_CALL26\s+(rpmh_\w+)", rows)]
    if calls != [(0x224, "rpmh_init_fast_path"), (0x23c, "rpmh_write_async"), (0x264, "rpmh_write_async")]:
        raise ValueError("unexpected dcvs-fp initialization or power sets")
    instr = {int(off, 16): " ".join(line.split()) for off, line in re.findall(
        r"^\s*([0-9a-f]+):\s+[0-9a-f]{8}\s+([^/\n]+)", rows, re.M)}
    expected = {0x200: "mov w9, #0x60000000", 0x208: "mov w2, #0x2",
                0x230: "mov w1, wzr", 0x238: "mov w3, #0x2", 0x244: "mov w8, #0x1",
                0x24c: "movk w8, #0x6000, lsl #16", 0x250: "mov w1, #0x1", 0x258: "mov w3, #0x2",
                0x25c: "str w8, [x21, #0x3c]", 0x260: "str w8, [x21, #0x48]"}
    if any(instr.get(at) != op for at, op in expected.items()):
        raise ValueError("different dcvs-fp sleep/wake operands")
    return dict(sleep="0x60000000", wake="0x60000001", calls=[hex(at) for at, _ in calls])


def qmp_power_literals(blob):
    """List complete, printable QMP templates only. This cannot detect constructed messages."""
    commands = re.findall(rb"\{\s*class\s*:\s*[ -~]{1,150}?\}", blob)
    return sorted({item.decode("ascii") for item in commands if re.match(
        rb"\{\s*class\s*:\s*(?:lpm_mon|ddr|misc_debug|aoss_slp|ddr_mol|cx_mol|clock|image|volt_flr)\s*,", item)})


def power_evidence(image, display_hash):
    """Print the branch and argument evidence for manual cross-checks, not a generic disassembler."""
    archive = subprocess.check_output(["lz4", "-dc"], input=platform_ramdisk(image.read_bytes()))
    result = {"sha256": {}, "platform_qmp_literals": qmp_power_literals(archive)}
    with tempfile.TemporaryDirectory() as tmp:
        for module in ("msm_drm", "smp2p", "smp2p_sleepstate", "qcom_rpmh", "qcom_stats", "sys_pm_vx",
                       "adsp_sleepmon", "dcvs_fp"):
            name = module + ".ko"
            # stdout only. No archive member or link can select a host output path.
            data = subprocess.check_output(["bsdtar", "-xOf", "-", "lib/modules/" + name], input=archive)
            digest = hashlib.sha256(data).hexdigest()
            result["sha256"][name] = digest
            if module == "msm_drm" and digest != display_hash:
                raise ValueError("display module does not match this vendor_boot")
            if module in ("qcom_stats", "sys_pm_vx"):
                result[module + "_messages"] = [s.decode("ascii") for s in re.findall(
                    rb"\{class: (?:lpm_mon|ddr|misc_debug, res: cx_vote)[^}\x00]*\}", data)]
            if module not in ("sys_pm_vx", "smp2p_sleepstate", "qcom_rpmh", "adsp_sleepmon", "dcvs_fp"):
                continue
            path = Path(tmp) / name
            path.write_bytes(data)
            if module == "qcom_rpmh":
                result["rpmh_layout"] = rpmh_layout(path)
                continue
            if module == "sys_pm_vx":
                result["drv_names_cliffs"] = vx_names(path)
                continue
            text = subprocess.check_output(objdump() + ["-dr", path], text=True)
            if module == "adsp_sleepmon":
                result["adsp_sleep"] = adsp_sleep_items(text)
                continue
            if module == "dcvs_fp":
                if digest != "66c5b529c50b3f91b2d3d2c22393400b4719920a76547fe43042913f20d8f5f6":
                    raise ValueError("unreviewed dcvs_fp.ko")
                result["dcvs_sets"] = dcvs_power_sets(text)
                continue
            for symbol in ("smp2p_sleepstate_probe", "sleepstate_pm_notifier", "smp2p_sleepstate_handler"):
                body = text.split(f"<{symbol}>:\n", 1)[1].split("\n\n", 1)[0]
                result[symbol] = [" ".join(line.split()).split(" //")[0] for line in body.splitlines()
                                  if re.search(r"\b(?:mov\s+w[12],|cmp\s+x1,|b(?:\.(?:eq|ne))?\s+0x|"
                                               r"R_AARCH64_CALL26\s+(?:qcom_smem_state_update_bits|pm_wakeup_ws_event))", line)]
    return result


def ddraux_layout(words):
    """Summarize the AOP boot table, never run or emit an MMIO script."""
    direct = masked = index = 0
    spans = []
    while index < len(words):
        if index + 2 > len(words):
            raise ValueError("truncated DDR AUX entry")
        addr = words[index]
        index += 2
        if not (0xde0000 <= addr < 0xde2000) or addr & 2:
            raise ValueError("unexpected DDR AUX address")
        if addr & 1:
            # The only extended form used by this table is a single mask.
            if (index + 2 > len(words) or words[index] != 0x01000001 or not words[index+1]):
                raise ValueError("unknown DDR AUX extended operation")
            index += 2
            masked += 1
        else:
            direct += 1
            if spans and spans[-1][1] + 4 == addr:
                spans[-1][1] = addr
            else:
                spans.append([addr, addr])
    return dict(words=len(words), direct=direct, masked=masked,
                long_runs=[dict(first=hex(a), last=hex(b), words=(b-a)//4+1)
                           for a, b in spans if b-a >= 4*15])


def ddraux_evidence(blob):
    # The boot code looks up a name in 22 descriptors. The table itself is
    # in the non-executable 0x81c00000 segment, separate from the handlers.
    descriptors = list(struct.iter_unpack("<3I", blob[0x13eb4:0x13eb4+22*12]))
    name, count, address = descriptors[7]
    if ((name, count, address) != (0x8212628, 974, 0x81c05f80) or
            blob[0x13628:0x1362f] != b"ddraux\0" or descriptors[8][2] != address + count * 4):
        raise ValueError("unknown DDR AUX descriptor")
    pos = 0x20000 + address - 0x81c00000
    data = blob[pos:pos+4*count]
    digest = hashlib.sha256(data).hexdigest()
    if digest != "57cc79926988ffc9fc21d6b479257e70ce360d8e48bb384e7846fde4023b9d4b":
        raise ValueError("unexpected DDR AUX table")
    words = struct.unpack("<974I", data)
    layout = ddraux_layout(words)
    # Record structural matches, not a guessed instruction set. Each of
    # the first two data runs is followed by even, in-range byte offsets.
    banks = []
    for start, length, entries in ((0, 234, 43), (277, 95, 23)):
        values = words[2*start+1:2*(start+length+entries):2]
        payload = struct.pack(f"<{length}I", *values[:length])
        indices = values[length:]
        if any(i % 2 or i >= len(payload) for i in indices):
            raise ValueError("unexpected DDR AUX index table")
        pairs = []
        for offset in range(0, len(payload)-2, 2):
            first, second = struct.unpack_from("<HH", payload, offset)
            if first >> 8 == 0x80 and second == 0x1c06:
                pairs.append(dict(offset=hex(offset), low_byte=first & 0xff))
        banks.append(dict(size=len(payload), indices=len(indices),
                          max_offset=max(indices), candidate_pairs=pairs))
    return dict(layout, offset=hex(pos), address=hex(address), sha256=digest, banks=banks)


def icb_memory_path(dal, descriptor):
    """Follow the four master/slave pairs in a cliffs DALSys ICB path."""
    def word(offset):
        if offset < 0 or offset & 7 or offset + 8 > len(dal):
            raise ValueError("invalid ICB pointer")
        return struct.unpack_from("<Q", dal, offset)[0]

    def name(node):
        start = word(node)
        value = dal[start:start+40].partition(b"\0")
        if not value[1] or not re.fullmatch(rb"[a-zA-Z0-9_]+", value[0]):
            raise ValueError("invalid ICB name")
        return value[0].decode("ascii")

    if word(descriptor) != 4:
        raise ValueError("unexpected ICB path length")
    pairs = word(descriptor + 8)
    nodes = []
    for i in range(8):
        node = word(pairs + i * 8)
        count = node + (0x98 if i % 2 else 0xd8)
        n, table = word(count), word(count + 8)
        if n > 2 or bool(n) != bool(table):
            raise ValueError("unexpected ICB BCM list")
        nodes.append(dict(name=name(node), offset=hex(node),
                          bcms=[name(word(table + j * 8)) for j in range(n)]))
    return nodes


def uefi_interconnect(path):
    """Read board data from the reviewed gzip section without executing EFI code."""
    image = path.read_bytes()
    digest = hashlib.sha256(image).hexdigest()
    if digest != "8356a5f4aebfe73d89be51b18be4297cc5ba1e7ccad62f0f6fafac0d2c0760f1":
        raise ValueError("unreviewed UEFI image, cannot reuse DALSys offsets")
    section = 0x51f78
    size = int.from_bytes(image[section:section+3], "little")
    offset, = struct.unpack_from("<H", image, section+20)
    gzip = zlib.decompressobj(16 + zlib.MAX_WBITS)
    volume = gzip.decompress(image[section+offset:section+size], 4 * 1024 * 1024)
    if not gzip.eof or gzip.unconsumed_tail or volume[0x30:0x34] != b"_FVH":
        raise ValueError("unexpected UEFI firmware volume")
    dal = volume[0x151e4c:0x151e4c+0x61000]
    dal_hash = hashlib.sha256(dal).hexdigest()
    if dal_hash != "e511494a59c666e7d6dc0685799c81a0f8d51d75d027e730897ca9aaaf2593f9":
        raise ValueError("unexpected DALSys payload")
    paths = {client: icb_memory_path(dal, pos)
             for client, pos in (("xm_ufs_mem", 0x4e860), ("xm_usb3_0", 0x4dc80))}
    for client, nodes in paths.items():
        if nodes[0]["name"] != client or nodes[-1]["name"] != "ebi":
            raise ValueError("unexpected ICB memory path")
    return dict(sha256=digest, dalsys_sha256=dal_hash, paths=paths)


def xbl_aop_windows(path):
    """Verify the named message RAM descriptors in the matched stock XBL ELF."""
    blob = path.read_bytes()
    digest = hashlib.sha256(blob).hexdigest()
    if digest != "def8e292c2b8d8c56eaa6132ac86ab9edfbbadd856b5e8ad5c65530f265ae67d":
        raise ValueError("unreviewed XBL image, cannot reuse MSGRAM layout")
    phoff, = struct.unpack_from("<Q", blob, 32)
    stride, count = struct.unpack_from("<HH", blob, 54)
    segments = [struct.unpack_from("<II6Q", blob, phoff + i * stride) for i in range(count)]

    def name(va):
        offset, = (file + va - start for kind, _, file, start, _, size, _, _ in segments
                   if kind == 1 and start <= va < start+size)
        return blob[offset:offset+40].split(b"\0", 1)[0].decode("ascii")

    entries = {}
    for page in (2, 6, 7, 11, 15):
        pos = 0xa4728 + (page-2)*32
        pa, length, title, file = struct.unpack_from("<4Q", blob, pos)
        if ((pa, length) != (0xc300000 + page * 0x10000, 0x400) or
                name(title) != f"AOP MSGRAM{page} region" or name(file) != f"MSGRAM{page}.BIN"):
            raise ValueError("unexpected XBL message RAM descriptor")
        entries[page] = dict(offset=hex(pos), base=hex(pa), length=length, label=name(title))
    return dict(sha256=digest, windows=entries)


def sensor_mode_call(start, text):
    """Check both parameters and the direct target, with PC relative to the slice."""
    if "r0 = memw(r18+#0x30)" not in text:
        raise ValueError("different sensor rail client")
    calls = re.findall(r"\bcall (0x[0-9a-f]+)\b", text)
    usage = re.findall(r"\br4 = #(0x[0-9a-f]+)\b", text)
    if len(calls) != 1 or int(calls[0], 16) + start != 0x63a5c or len(usage) != 1:
        raise ValueError("unknown sensor bandwidth call")
    if "r3:2 = combine(#0,#0x0)" in text:
        value = 0
    else:
        bw = re.findall(r"\br2 = ##(0x[0-9a-f]+)\b", text)
        if len(bw) != 1 or "r3 = #0x0" not in text:
            raise ValueError("unrecognized sensor bandwidth operand")
        value = int(bw[0], 16)
    return dict(offset=hex(start), bandwidth=value, usage=int(usage[0], 16))


def sensor_rail_evidence(directory):
    """Pin the reviewed OS4.0.4.0 QSH rail manager and DDR request call sites.

    Only file offsets are used here. Do not translate DSP-local pointers to
    physical addresses or infer the live rail lists from the static image.
    """
    parts = {n: (directory / f"adsp.b{n}").read_bytes() for n in (22, 30)}
    hashes = {n: hashlib.sha256(data).hexdigest() for n, data in parts.items()}
    if hashes != {
        22: "272ae3c41943540c6c033f0632e36b612a37b536a9ee97a32ecff4624a3ed75e",
        30: "2eda3ee0a38c4cdc20e4ded24ae540c638cedb9df9e266f0c7f5d7e8142ba6ba",
    }:
        raise ValueError("unreviewed ADSP sensor power image")
    data = parts[22]
    tags = {}
    for name, ptr, token in (("off", 0x219f7c, b"SNS_OP_MODE_OFF"),
                             ("on", 0x219fc4, b"SNS_OP_MODE_ON"),
                             ("bandwidth", 0x21d918, b"sns_ddr_bw.c:ssc_vote")):
        label = struct.unpack_from("<I", data, ptr + 8)[0] - 0xb2200000
        if not 0 <= label < len(data) or token not in data[label:label+80].partition(b"\0")[0]:
            raise ValueError("unknown QSH power log descriptor")
        tags[name] = dict(descriptor=hex(ptr), label=hex(label))
    mc = shutil.which("llvm-mc") or shutil.which("llvm-mc", path="/opt/homebrew/opt/llvm/bin:/usr/local/opt/llvm/bin")
    if not mc:
        raise ValueError("sensor rail audit requires llvm-mc with the Hexagon target")

    def decode(start, end):
        values = " ".join(hex(x) for x in data[start:end])
        p = subprocess.run([mc, "--triple=hexagon", "--mcpu=hexagonv73", "--disassemble", "--print-imm-hex"],
                           input=values, capture_output=True, text=True, check=True)
        if p.stderr.strip():
            raise ValueError("indeterminate QSH instruction packet")
        return " ".join(p.stdout.split())

    register = decode(0x51e14, 0x51e2c)
    if "r0 = ##0xb23b0879" not in register or data[0x1b0879:0x1b0885] != b"ssc_pwr_ddr\0":
        raise ValueError("unrecognized QSH DDR client")
    on = sensor_mode_call(0x51fa4, decode(0x51fa4, 0x51fb8))
    off = sensor_mode_call(0x51f3c, decode(0x51f3c, 0x51f48))
    if (on["bandwidth"], on["usage"], off["bandwidth"], off["usage"]) != (500000000, 100, 0, 0):
        raise ValueError("unexpected QSH bandwidth transition")
    return dict(sha256=hashes, descriptors=tags, client="ssc_pwr_ddr",
                rail_list_sum="0x59708", list_count_b30="0x1d3f4",
                power_mode_call="0x5976c", ddr_setter="0x63a5c", on=on, off=off)


def aop_bcm_init(blob):
    """Read the static BCM dispatch table used at AOP initialization, not a live vote."""
    # AOP's local 0x08400000 data and 0x08200000 instruction aliases map to
    # file offsets 0x16000 and 0x1000 in this reviewed OS4.0.4.0 image.
    offset, count, stride = 0x172fc, 12, 20
    if len(blob) < offset + count * stride:
        raise ValueError("truncated BCM initialization table")
    rows = []
    for i in range(count):
        ident, domain, callback, name, slot = struct.unpack_from("<5I", blob, offset + i * stride)
        if ident != domain or ident != (i if i < 2 else i + 1) or slot:
            raise ValueError("unexpected BCM initialization record")
        if not name:
            if callback:
                raise ValueError("unnamed BCM callback")
            continue
        pos = name - 0x08200000 + 0x1000
        if not 0x1000 <= pos < 0x15328 or (callback and not 0x08200000 <= callback < 0x08214328):
            raise ValueError("BCM initialization pointer outside reviewed image")
        label, sep, _ = blob[pos:pos+9].partition(b"\0")
        if not sep or not re.fullmatch(rb"[A-Z][A-Z0-9]{1,7}", label):
            raise ValueError("invalid BCM initialization name")
        rows.append(dict(index=ident, name=label.decode("ascii"), callback=hex(callback)))
    if [(r["index"], r["name"], r["callback"]) for r in rows[:2]] != [
            (0, "MC0", "0x821177e"), (1, "SH0", "0x821177e")]:
        raise ValueError("unrecognized MC0/SH0 initialization callbacks")
    return dict(file_offset=hex(offset), count=count, stride=stride, named=rows)


def aop_evidence(path):
    """Reproduce the reviewed RV32 instruction ranges in the OS4.0.4.0 AOP.

    Addresses below are firmware ELF addresses. They are not AP MMIO addresses.
    Never apply this map to an AOP image with different code.
    """
    blob = path.read_bytes()
    digest = hashlib.sha256(blob).hexdigest()
    if digest != "ebad61e42e0c5a785811fd7c98574b1d1bceccae8b4cde3d992777a08d6a5f1e":
        raise ValueError("unreviewed AOP image, cannot reuse OS4.0.4.0 instruction offsets")
    mc = shutil.which("llvm-mc") or shutil.which("llvm-mc", path="/opt/homebrew/opt/llvm/bin:/usr/local/opt/llvm/bin")
    if not mc:
        raise ValueError("AOP audit requires llvm-mc with the RISC-V target")
    # Use file-backed PT_LOAD ranges. The image has no section table and
    # the zero-fill tail of the second executable segment extends past EOF.
    phoff, = struct.unpack_from("<I", blob, 28)
    stride, count = struct.unpack_from("<HH", blob, 42)
    segments = []
    for i in range(count):
        kind, off, addr, _, size, _, flags, _ = struct.unpack_from("<8I", blob, phoff + i * stride)
        if kind == 1 and flags & 1:
            segments.append((addr, addr + size, off))
    ranges = {
        "vx_dispatch": (0xb0100c8, 0xb010126),
        "rbsc_table_ref": (0xb000874, 0xb00087a),
        "rbsc_clients": (0xb000c40, 0xb000c72),
        "vx_record_layout": (0xb00fea8, 0xb00ff10),
        "cxpc_clients": (0xb00091c, 0xb000938),
        "cxpc_increment": (0xb00ff5c, 0xb00ff82),
        "mode_tags": (0xb0101f2, 0xb010218),
        "ddr_stats_init": (0x81c24a80, 0x81c24ae2),
        "ddr_vote_table": (0xb00a45e, 0xb00a528),
        "bcm_init_call": (0x81c1ce80, 0x81c1ce9a),
        "bcm_init_dispatch": (0xb0112c6, 0xb01135e),
        "bcm_mc0_sh0_init": (0xb01177e, 0xb0117dc),
        "sample_type": (0xb0008fa, 0xb00091c),
        "rdsyst_arc": (0xb000ae8, 0xb000b5e),
        "rdsyst_bcm": (0xb000b5e, 0xb000bd0),
        "cx_vote_table": (0xb0103e0, 0xb01048e),
        "ddr_mol_mapping": (0xb008ca0, 0xb008d7e),
        "ddr_mode_accounting": (0xb00970c, 0xb0097b2),
        "ddr_sync_accounting": (0xb00b0fe, 0xb00b114),
        "aoss_control_init": (0x81c1cfac, 0x81c1d030),
        "aoss_sleep_control": (0x81c258b6, 0x81c2598e),
        "ddr_mol_control": (0x81c2599e, 0x81c25aa4),
        "aux_to_aop_dispatch": (0xb00ae92, 0xb00aeea),
        "aux_enter": (0xb00b12e, 0xb00b190),
        "aux_exit": (0xb00aeea, 0xb00af30),
        "stat_exit": (0xb00d196, 0xb00d206),
        "ddraux_init": (0x81c24b66, 0x81c24bc0),
        "ddraux_lookup": (0xb00b5bc, 0xb00b62a),
        "boot_table_entry": (0x81c24c44, 0x81c24ca8),
        "boot_table_mask": (0x81c24cd8, 0x81c24d00),
        "boot_table_store": (0x81c25108, 0x81c25124),
        "aop_services_init": (0x81c1cc52, 0x81c1ccae),
        "aop_services_needs": (0xb00e61a, 0xb00e658),
        "aop_ddr_acquire": (0xb00f388, 0xb00f404),
        "aop_resource_changes": (0xb00f43e, 0xb00f530),
        "aop_ddr_release": (0xb00f564, 0xb00f5ce),
        "aop_ddr_call": (0xb00f678, 0xb00f684),
        "aop_log_init": (0x81c1cbdc, 0x81c1cc06),
        "aop_log_counter": (0xb002dd4, 0xb002df6),
        "aop_log_write": (0xb00e9e8, 0xb00ea90),
        "ddr_log_init": (0x81c24a0a, 0x81c24a50),
        "ddr_log_copy": (0xb009a12, 0xb009afc),
        "ddr_event_init": (0x81c24b32, 0x81c24b5a),
        "ddr_event_write": (0xb009566, 0xb0095f2),
        "aux_event_label": (0xb00ad88, 0xb00ada6),
    }
    code = {}
    for key, (first, last) in ranges.items():
        pos, = (off + first - lo for lo, hi, off in segments if lo <= first < last <= hi)
        values = " ".join(hex(x) for x in blob[pos:pos+last-first])
        decoded = subprocess.run(
            [mc, "--disassemble", "--triple=riscv32", "--mattr=+c,+m", "--print-imm-hex"],
            input=values + "\n", text=True, capture_output=True, check=True)
        if "invalid instruction encoding" in decoded.stderr:
            raise ValueError(f"invalid instruction boundary in {key}")
        output = decoded.stdout
        code[key] = dict(address=hex(first), offset=hex(pos),
                         instructions=[" ".join(row.split()) for row in output.splitlines() if row.strip()])
    # This image indexes 25 u32 shifts at gp+0x62c, reusing a bit for
    # related clients. The raw storage indices differ from the 15 group
    # names in sys_pm_vx.ko. A -1 entry is not a named RBSC client.
    rbsc = list(struct.unpack_from("<25i", blob, 0x16e2c))
    if set(rbsc) != set(range(-1, 15)):
        raise ValueError("unknown RBSC bit map")
    # AOP's own service requests are distinct from both the display solver
    # and the per-DRV CXPC/RBSC samples. Only initial values are file-backed.
    services = []
    for i in range(17):
        name, default, runtime, _ = struct.unpack_from("<4I", blob, 0x16ec0 + i * 16)
        start = name - 0x8200000 + 0x1000
        label = blob[start:start+9].partition(b"\0")[0].decode("ascii").strip()
        if not label.isprintable() or not label or runtime:
            raise ValueError("invalid AOP service table")
        services.append(dict(name=label, initial_request=default))
    return {"sha256": digest, "ranges": code, "rbsc_bits": rbsc, "ddraux": ddraux_evidence(blob),
            "aop_services_at_boot": services, "bcm_init": aop_bcm_init(blob)}


SDE_MODULE_SHA = "96bc14120da7c145bbbb54aa6e9f1f791b4b882d8399c7e2479c235e1d72dfc4"
SDE_PROGRAM_SHA = "efb8348551ae2ce5f24371ceccbedeb6ddfe3069182ad49fdca017faa0ef902e"


def sde_words(lines):
    """Evaluate just the V3 immediate writes in the reviewed rsc_hw_init_v3.

    The major > 2 branch sets w23 at 0x11dd78 and skips the older layouts.
    Track caller-saved registers across each dss_reg_w relocation explicitly.
    """
    regs = {"w23": 0x550}
    words = []
    for line in lines:
        line = line.partition("//")[0].strip()
        if "R_AARCH64_CALL26" in line:
            if (line.split()[-1] != "dss_reg_w" or regs.get("w1") != 0x550 + 4 * len(words)
                    or "w2" not in regs or len(words) >= 17):
                raise ValueError("unexpected display RSC write")
            words.append(regs["w2"])
            regs = {k: v for k, v in regs.items() if k in ("w23", "w25")}
            continue
        instr = re.fullmatch(r"[0-9a-f]+:\s+(\w+)\s+(w(?:1|2|8|25)),\s+(.+)", line)
        if not instr:
            continue
        op, dst, args = instr.groups()
        args = [s.strip() for s in args.split(",")]

        def operand(s):
            if s.startswith("#"):
                return int(s[1:], 0)
            if s not in regs:
                raise ValueError("missing display RSC operand")
            return regs[s]

        if op == "mov" and len(args) == 1:
            value = operand(args[0])
        elif op == "movk" and len(args) == 2 and args[1] == "lsl #16":
            value = (operand(dst) & 65535) | (operand(args[0]) << 16)
        elif op in ("orr", "add") and len(args) == 2:
            a, b = map(operand, args)
            value = a | b if op == "orr" else a + b
        else:
            raise ValueError("unknown display RSC operand encoding")
        regs[dst] = value & 0xffffffff
    if len(words) != 17:
        raise ValueError("incomplete display RSC program")
    return words


def verify_sde_layout(layout):
    def cells(key):
        return [int(x, 0) for x in layout[key].strip("<>").split()]
    if (cells("version") != [5] or layout["names"] != ["drv", "wrapper"] or
            cells("reg") != [0xaf20000, 0x4d68, 0xaf30000, 0x3fd4] or
            cells("gdsc") != [0xaf09000, 4] or not layout["hw_trigger"] or not layout["cfg_gdscr"] or
            cells("tcs_offset") != [0x1c00] or cells("tcs_config") != [2, 0, 0, 1, 1, 1, 3, 0, 4, 0]):
        raise ValueError("unexpected display RSC resources")


def sde_program(module, output):
    """Generate a local build input. Never import the firmware into this tree."""
    if hashlib.sha256(module.read_bytes()).hexdigest() != SDE_MODULE_SHA:
        raise ValueError("unreviewed display module, cannot reuse V3 offsets")
    raw = subprocess.check_output(objdump() + [
        "-dr", "-j", ".text", "--no-show-raw-insn",
        "--start-address=0x11ddb8", "--stop-address=0x11df58", module], text=True)
    words = sde_words(raw.splitlines())
    digest = hashlib.sha256(struct.pack("<17I", *words)).hexdigest()
    if digest != SDE_PROGRAM_SHA:
        raise ValueError("mismatched SDE RSC program")
    header = ("// Local OS4.0.4.0 display sequencer data. Do not redistribute.\n"
              "#pragma once\n#include <stdint.h>\n"
              "static constexpr uint32_t kMuyuSdeRscProgram[] = {\n"
              + "".join(f"    0x{v:08x}u,\n" for v in words) + "};\n")
    if output.exists() and output.read_text() != header:
        raise ValueError("refusing to overwrite a different header")
    if not output.exists():
        with output.open("x") as stream:
            stream.write(header)
    return dict(words=len(words), offset=hex(0x550), sha256=digest)


def gpu_evidence(path):
    """Collect Gen7 sequence operands and call targets from the local KGSL module."""
    wanted = ("gen7_rscc_sleep_sequence", "gen7_rscc_wakeup_sequence", "gen7_gmu_wait_for_idle",
              "gen7_gmu_power_off", "gen7_hwsched_gmu_power_off", "gen7_load_rsc_ucode")
    result = {symbol: [] for symbol in wanted}
    current = None
    with subprocess.Popen(objdump() + ["-dr", path], stdout=subprocess.PIPE, text=True) as proc:
        for line in proc.stdout:
            match = re.match(r"^[0-9a-f]+ <([^>]+)>:", line)
            if match:
                current = match[1]
                continue
            if current not in result:
                continue
            if re.search(r"R_AARCH64_CALL26|\b(?:movk?|add|tb[n]?z|dsb|cmp|csel|bl)\s", line):
                result[current].append(" ".join(line.split()).split(" //")[0])
        if proc.wait() or not all(result.values()):
            raise ValueError("missing Gen7 KGSL sequence evidence")
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dtb", type=Path)
    parser.add_argument("module", type=Path)
    parser.add_argument("--vendor-boot", type=Path, help="Also check power modules in a local stock v4 image")
    parser.add_argument("--aop", type=Path, help="Also disassemble known ranges of the stock OS4.0.4.0 aop.mbn")
    parser.add_argument("--adsp-dir", type=Path, help="Verify the stock adsp.b22 and adsp.b30 sensor power paths")
    parser.add_argument("--xbl-ramdump", type=Path, help="Verify the matched XblRamdump.elf message RAM table")
    parser.add_argument("--uefi", type=Path, help="Follow the OS4.0.4.0 UFS and USB memory paths in uefi.elf")
    parser.add_argument("--kgsl", type=Path, help="Also inspect a local unstripped msm_kgsl.ko")
    parser.add_argument("--sde-header", type=Path, help="Generate a local MuyuSdeRscProgram.h from OS4.0.4.0 msm_drm.ko")
    args = parser.parse_args()
    hashes = {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in (args.dtb, args.module)}
    report = dict(sha256=hashes, fdt=tree(args.dtb), call_sites=calls(args.module))
    if args.vendor_boot:
        hashes[args.vendor_boot.name] = hashlib.sha256(args.vendor_boot.read_bytes()).hexdigest()
        report["power"] = power_evidence(args.vendor_boot, hashes[args.module.name])
    if args.aop:
        report["aop"] = aop_evidence(args.aop)
    if args.adsp_dir:
        report["sensor_rails"] = sensor_rail_evidence(args.adsp_dir)
    if args.xbl_ramdump:
        report["xbl"] = xbl_aop_windows(args.xbl_ramdump)
    if args.uefi:
        report["uefi"] = uefi_interconnect(args.uefi)
    if args.kgsl:
        hashes[args.kgsl.name] = hashlib.sha256(args.kgsl.read_bytes()).hexdigest()
        report["kgsl"] = gpu_evidence(args.kgsl)
    if args.sde_header:
        verify_sde_layout(report["fdt"]["display_rsc"])
        report["sde_program"] = sde_program(args.module, args.sde_header)
    print(json.dumps(report, indent=2))
