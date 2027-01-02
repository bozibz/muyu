#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the video DMA clients in a supplied Muyu FDT. No device or bus access."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import tomllib

HERE = Path(__file__).resolve().parent
BOARD = tomllib.loads((HERE.parents[1] / "boards/muyu/board.toml").read_text())["video"]
parse = runpy.run_path(str(HERE / "muyu-hw-truth-dump.py"))["parse_fdt_binary"]


def words(value):
    if len(value) % 4:
        raise ValueError("unaligned cells")
    return struct.unpack(">" + str(len(value) // 4) + "I", value)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def check(nodes):
    def active(path, name):
        data = nodes[path]
        compat = data["compatible"]
        require(compat.endswith(b"\0") and name.encode() in compat[:-1].split(b"\0"), path + " compatible")
        require(data.get("status", b"okay\0") in (b"ok\0", b"okay\0"), path + " disabled")
        return data

    core = f"/soc/qcom,vidc@{BOARD['core_base']:x}"
    provider = f"/soc/apps-smmu@{BOARD['smmu_base']:x}"
    vidc = active(core, BOARD["compatible"])
    require(words(vidc["reg"]) == (BOARD["core_base"], BOARD["core_size"]), "video registers")
    require(words(vidc["interrupts"]) == (0, BOARD["gic_spi"], 4), "video interrupt")
    smmu = active(provider, "qcom,qsmmu-v500")
    require(words(smmu["reg"])[:2] == (BOARD["smmu_base"], BOARD["smmu_size"]), "SMMU registers")
    require(words(smmu["#iommu-cells"]) == (2,), "SMMU cells")
    handle, = words(smmu["phandle"])
    require(handle not in (0, 0xffffffff) and
            sum(n.get("phandle") == smmu["phandle"] for n in nodes.values()) == 1, "ambiguous SMMU")
    require(smmu.get("dma-coherent") == b"" and "dma-noncoherent" not in smmu, "SMMU coherency")
    clients = []
    # DMA is described on the two device clients. The provider's property
    # alone is not evidence for either of them.
    names = (("non_secure_cb", "qcom,vidc,cb-ns"),
             ("non_secure_pixel_cb", "qcom,vidc,cb-ns-pxl"))
    for (child, kind), stream in zip(names, BOARD["smmu_streams"], strict=True):
        bank = active(core + "/" + child, kind)
        require(words(bank["iommus"]) == (handle, stream, 0), child + " route")
        require("qcom,secure-context-bank" not in bank, child + " bank type")
        require(bank.get("dma-coherent") == b"" and "dma-noncoherent" not in bank, child + " coherency")
        clients.append(dict(client=child, stream=hex(stream), coherent=True))
    return dict(controller=BOARD["compatible"], gic_spi=BOARD["gic_spi"], clients=clients,
                smmu_coherent=True, verified_by_device_test=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fdt", type=Path)
    args = parser.parse_args()
    try:
        data = args.fdt.read_bytes()
        result = check(parse(data)[0])
        result["fdt_sha256"] = hashlib.sha256(data).hexdigest()
        print(json.dumps(result, indent=2))
    except (KeyError, ValueError, OSError, struct.error) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
