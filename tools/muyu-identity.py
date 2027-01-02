#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Model identity preset renderer and local PlatformInfo generator for muyu.

Inspired by Snapdragon-Hackintosh's build_x1e_adt.py identity presets and
tools/gen-identity.py, adapted to Xiaomi Pad 7 Pro's board.toml + ADT pipeline.
Never modifies tools/boot/boot-build-kc.py or commits generated per-machine secrets.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import secrets
import sys
import tempfile
import tomllib

REPO = Path(__file__).resolve().parents[1]
DEFAULT_BOARD = REPO / "boards/muyu/board.toml"
DEFAULT_IDENTITIES = REPO / "boards/muyu/identities.toml"

# Apple 2021+ randomized 10-char serial alphabet (avoids vowels and look-alikes).
SERIAL_ALPHABET = "CDFGHJKLMNPQRTVWXY0123456789"
MLB_ALPHABET = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ"
ALLOWED_GAMUTS = ("P3", "sRGB", "Rec2020")

# Exact keys owned by a preset in [adt.root.*] and [adt.product.*].
ROOT_STRING_KEYS = ("model", "target-type", "target-sub-type")
ROOT_STRINGS_KEYS = ("compatible",)
PRODUCT_STRING_KEYS = (
    "product-name",
    "product-description",
    "product-soc-name",
    "fdr-product-type",
    "sub-product-type",
    "unique-model",
    "compatible-device-fallback",
    "compatible-app-variant",
    "app-macho-architecture",
    "artwork-device-idiom",
    "artwork-display-gamut",
    "ideal-screen-colorspace",
    "graphics-featureset-class",
    "graphics-featureset-fallbacks",
    "mobiledevice-min-ver",
)
PRODUCT_U32_KEYS = ("udid-version", "artwork-scale-factor")

PRESET_TO_ROOT_STRING = {
    "root_model": "model",
    "target_type": "target-type",
    "target_sub_type": "target-sub-type",
}
PRESET_TO_PRODUCT_STRING = {
    "product_name": "product-name",
    "product_description": "product-description",
    "product_soc_name": "product-soc-name",
    "fdr_product_type": "fdr-product-type",
    "sub_product_type": "sub-product-type",
    "unique_model": "unique-model",
    "compatible_device_fallback": "compatible-device-fallback",
    "compatible_app_variant": "compatible-app-variant",
    "app_macho_architecture": "app-macho-architecture",
    "artwork_device_idiom": "artwork-device-idiom",
    "artwork_display_gamut": "artwork-display-gamut",
    "ideal_screen_colorspace": "ideal-screen-colorspace",
    "graphics_featureset_class": "graphics-featureset-class",
    "graphics_featureset_fallbacks": "graphics-featureset-fallbacks",
    "mobiledevice_min_ver": "mobiledevice-min-ver",
}
PRESET_TO_PRODUCT_U32 = {
    "udid_version": "udid-version",
    "artwork_scale_factor": "artwork-scale-factor",
}


def load_presets(path: Path = DEFAULT_IDENTITIES) -> tuple[str, dict[str, dict]]:
    data = tomllib.loads(path.read_text(encoding="utf-8"))
    default_id = data["default"]
    identities = data["identities"]
    if default_id not in identities:
        raise ValueError(f"{path}: default identity {default_id!r} not in [identities]")
    return default_id, identities


def _toml_key(key: str) -> str:
    return key if re.fullmatch(r"[A-Za-z0-9_-]+", key) else json.dumps(key)


def _toml_value(value) -> str:
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, str):
        return json.dumps(value, ensure_ascii=False)
    if isinstance(value, list):
        return "[" + ", ".join(_toml_value(item) for item in value) + "]"
    raise TypeError(f"Unsupported TOML value type: {type(value).__name__}")


def _replace_section_block(text: str, header: str, entries: list[tuple[str, object]]) -> str:
    """Replace or insert a TOML table block while preserving surrounding comments/sections."""
    body = "".join(f"{_toml_key(k)} = {_toml_value(v)}\n" for k, v in entries)
    new_block = f"[{header}]\n{body}\n" if entries else ""
    pattern = re.compile(rf"(?ms)^\[{re.escape(header)}\]\n.*?(?=^\[|\Z)")
    if pattern.search(text):
        return pattern.sub(new_block, text, count=1)
    if not new_block:
        return text
    anchor = re.search(r"(?m)^\[adt\.chosen\.string\]\n", text)
    if anchor:
        return text[: anchor.start()] + new_block + text[anchor.start() :]
    return text.rstrip() + "\n\n" + new_block


def render_board_toml(
    board_path: Path,
    identities_path: Path,
    identity: str | None = None,
    *,
    root_model: str | None = None,
    product_name: str | None = None,
    display_gamut: str | None = None,
) -> tuple[str, str]:
    default_id, identities = load_presets(identities_path)
    chosen = identity or default_id
    if chosen not in identities:
        valid = ", ".join(sorted(identities))
        raise ValueError(f"Unknown model identity {chosen!r}; valid presets: {valid}")
    if display_gamut is not None and display_gamut not in ALLOWED_GAMUTS:
        raise ValueError(f"Invalid display gamut {display_gamut!r}; valid: {', '.join(ALLOWED_GAMUTS)}")

    preset = dict(identities[chosen])
    base_text = board_path.read_text(encoding="utf-8")
    base = tomllib.loads(base_text)
    adt = base.get("adt", {})

    # Build [adt.root.string] and [adt.root.strings].
    root_str = dict(adt.get("root", {}).get("string", {}))
    for k in ROOT_STRING_KEYS:
        root_str.pop(k, None)
    for src, dst in PRESET_TO_ROOT_STRING.items():
        if src in preset:
            root_str[dst] = str(preset[src])
    if root_model:
        root_str["model"] = root_model

    root_strs = dict(adt.get("root", {}).get("strings", {}))
    for k in ROOT_STRINGS_KEYS:
        root_strs.pop(k, None)
    compat = list(preset.get("compatible", [chosen]))
    effective_model = root_str.get("model", chosen)
    if effective_model not in compat:
        compat.append(effective_model)
    root_strs["compatible"] = compat
    # Never allow duplicate 'compatible' across string and strings tables.
    root_str.pop("compatible", None)

    # Build [adt.product.u32] and [adt.product.string].
    prod_u32 = dict(adt.get("product", {}).get("u32", {}))
    for k in PRODUCT_U32_KEYS:
        prod_u32.pop(k, None)
    for src, dst in PRESET_TO_PRODUCT_U32.items():
        if src in preset:
            prod_u32[dst] = int(preset[src])

    prod_str = dict(adt.get("product", {}).get("string", {}))
    for k in PRODUCT_STRING_KEYS:
        prod_str.pop(k, None)
    for src, dst in PRESET_TO_PRODUCT_STRING.items():
        if src in preset:
            prod_str[dst] = str(preset[src])
    if product_name:
        prod_str["product-name"] = product_name
    if display_gamut:
        prod_str["artwork-display-gamut"] = display_gamut

    text = base_text
    text = _replace_section_block(text, "adt.root.string", list(root_str.items()))
    text = _replace_section_block(text, "adt.root.strings", list(root_strs.items()))
    text = _replace_section_block(text, "adt.product.u32", list(prod_u32.items()))
    text = _replace_section_block(text, "adt.product.string", list(prod_str.items()))

    # Round-trip check so callers never get malformed TOML.
    parsed = tomllib.loads(text)
    assert parsed["adt"]["root"]["string"]["model"] == effective_model
    assert "compatible" not in parsed["adt"]["root"]["string"]
    assert parsed["adt"]["root"]["strings"]["compatible"] == compat
    assert parsed["adt"]["chosen"]["bytes"]["mac-address-wifi0"] == base["adt"]["chosen"]["bytes"]["mac-address-wifi0"]
    assert parsed["payload"]["adt"]["root_match_volume_uuid"] == base["payload"]["adt"]["root_match_volume_uuid"]
    return chosen, text


def generate_platform_info() -> dict[str, object]:
    """Generate fresh random per-machine PlatformInfo.Generic fields valid for muyu-validate."""
    pick = lambda alpha, n: "".join(secrets.choice(alpha) for _ in range(n))
    rom = bytearray(secrets.token_bytes(6))
    rom[0] = (rom[0] & 0xFC) | 0x02  # locally administered, unicast
    if bytes(rom) == b"\x00" * 6:
        rom[5] = 0x01
    ecid = secrets.randbits(56) or 1
    return {
        "SystemSerialNumber": pick(SERIAL_ALPHABET, 10),
        "MLB": pick(MLB_ALPHABET, 17),
        "ECID_hex": f"{ecid:016X}",
        "ROM_hex": bytes(rom).hex(),
    }


def self_test() -> None:
    default_id, identities = load_presets(DEFAULT_IDENTITIES)
    assert default_id == "Mac17,11"
    base = tomllib.loads(DEFAULT_BOARD.read_text(encoding="utf-8"))

    # 1. Default preset matches boards/muyu/board.toml exactly.
    _, rendered_default = render_board_toml(DEFAULT_BOARD, DEFAULT_IDENTITIES, default_id)
    parsed_default = tomllib.loads(rendered_default)
    assert parsed_default["adt"]["root"] == base["adt"]["root"], "Mac17,11 [adt.root] drift"
    assert parsed_default["adt"]["product"] == base["adt"]["product"], "Mac17,11 [adt.product] drift"

    # 2. Every preset renders valid TOML and satisfies devicetree.typed_properties.
    sys.path.insert(0, str(REPO / "boot/adt"))
    from unixnu import devicetree  # noqa: E402

    for name in sorted(identities):
        chosen, text = render_board_toml(DEFAULT_BOARD, DEFAULT_IDENTITIES, name)
        assert chosen == name
        parsed = tomllib.loads(text)
        devicetree.typed_properties(parsed["adt"]["root"])
        devicetree.typed_properties(parsed["adt"]["product"])
        assert parsed["adt"]["product"]["string"]["sub-product-type"] == name
        assert parsed["adt"]["product"]["string"]["fdr-product-type"] == name
        assert "[adt.chosen.string]\n" in text
        # Ensure tablet never claims fake OLED/notch/burn-in properties.
        for forbidden in ("oled-display", "partially-occluded-display", "supports-burnin-mitigation"):
            assert forbidden not in parsed["adt"]["product"].get("u32", {})

    # 3. Overrides work cleanly.
    _, text_ovr = render_board_toml(
        DEFAULT_BOARD,
        DEFAULT_IDENTITIES,
        "Mac16,1",
        root_model="Mac16,6",
        product_name="Custom Pad",
        display_gamut="sRGB",
    )
    ovr = tomllib.loads(text_ovr)
    assert ovr["adt"]["root"]["string"]["model"] == "Mac16,6"
    assert ovr["adt"]["root"]["strings"]["compatible"] == ["Mac16,1", "Mac16,6"]
    assert ovr["adt"]["product"]["string"]["product-name"] == "Custom Pad"
    assert ovr["adt"]["product"]["string"]["artwork-display-gamut"] == "sRGB"

    # 4. Invalid preset / gamut rejected.
    for bad in ("Mac99,9",):
        try:
            render_board_toml(DEFAULT_BOARD, DEFAULT_IDENTITIES, bad)
        except ValueError:
            pass
        else:
            raise AssertionError(f"Expected ValueError for {bad}")

    # 5. Generated PlatformInfo satisfies muyu-validate rules.
    for _ in range(8):
        pi = generate_platform_info()
        assert re.fullmatch(r"[A-Z0-9]{10}", str(pi["SystemSerialNumber"]))
        assert re.fullmatch(r"[A-Z0-9]{17}", str(pi["MLB"]))
        rom = bytes.fromhex(str(pi["ROM_hex"]))
        assert len(rom) == 6 and rom != b"\x00" * 6 and (rom[0] & 1) == 0 and (rom[0] & 2) == 2
        ecid = bytes.fromhex(str(pi["ECID_hex"]))
        assert len(ecid) == 8 and ecid != b"\x00" * 8

    # 6. Write round-trip check.
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "board-mac16-1.toml"
        _, txt = render_board_toml(DEFAULT_BOARD, DEFAULT_IDENTITIES, "Mac16,1")
        out.write_text(txt, encoding="utf-8")
        assert tomllib.loads(out.read_text(encoding="utf-8"))["adt"]["root"]["string"]["model"] == "Mac16,1"

    print(f"muyu-identity self-test passed ({len(identities)} presets: {', '.join(sorted(identities))})")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--self-test", action="store_true", help="run built-in validation tests")
    sub = ap.add_subparsers(dest="cmd")

    sub.add_parser("list", help="list available model identity presets")

    p_render = sub.add_parser("render", help="render a board.toml with a selected model identity preset")
    p_render.add_argument("--board", type=Path, default=DEFAULT_BOARD)
    p_render.add_argument("--identities", type=Path, default=DEFAULT_IDENTITIES)
    p_render.add_argument("--identity", default=None, help="preset name from identities.toml (default: Mac17,11)")
    p_render.add_argument("--root-model", default=None, help="override / model string")
    p_render.add_argument("--product-name", default=None, help="override /product product-name string")
    p_render.add_argument("--display-gamut", default=None, choices=ALLOWED_GAMUTS, help="override artwork-display-gamut")
    p_render.add_argument("--output", type=Path, required=True, help="output TOML path")

    p_gen = sub.add_parser("gen-platform-info", help="print a fresh random PlatformInfo.Generic identity")
    p_gen.add_argument("--json", action="store_true", help="emit JSON instead of plist snippet")

    args = ap.parse_args()
    if args.self_test:
        self_test()
        return 0
    if args.cmd == "list":
        default_id, identities = load_presets(DEFAULT_IDENTITIES)
        for name in sorted(identities):
            mark = " (default)" if name == default_id else ""
            print(f"{name}{mark}: {identities[name].get('description', '')}")
        return 0
    if args.cmd == "render":
        chosen, text = render_board_toml(
            args.board,
            args.identities,
            args.identity,
            root_model=args.root_model,
            product_name=args.product_name,
            display_gamut=args.display_gamut,
        )
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(text, encoding="utf-8")
        print(f"Rendered {args.output} (identity={chosen})")
        return 0
    if args.cmd == "gen-platform-info":
        import base64

        pi = generate_platform_info()
        if args.json:
            print(json.dumps(pi, indent=2))
        else:
            ecid_b64 = base64.b64encode(bytes.fromhex(str(pi["ECID_hex"]))).decode("ascii")
            rom_b64 = base64.b64encode(bytes.fromhex(str(pi["ROM_hex"]))).decode("ascii")
            print(
                "<key>PlatformInfo</key>\n"
                "<dict>\n"
                "  <key>Generic</key>\n"
                "  <dict>\n"
                f"    <key>ECID</key><data>{ecid_b64}</data>\n"
                f"    <key>MLB</key><string>{pi['MLB']}</string>\n"
                f"    <key>ROM</key><data>{rom_b64}</data>\n"
                f"    <key>SystemSerialNumber</key><string>{pi['SystemSerialNumber']}</string>\n"
                "  </dict>\n"
                "</dict>"
            )
        return 0
    ap.print_help()
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
