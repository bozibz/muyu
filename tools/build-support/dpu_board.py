# SPDX-License-Identifier: BSD-2-Clause-Patent
import json
import tomllib


# CSOT O81 (mdss_dsi_o81_42_02_0b_dualdsi_dsc_vid) 7-step seamless refresh table,
# aligned to the 3 verified DCS rate groups in drivers/soc/display/PianoDpu/DpuModes.h:
#   - Group 0 (timing@120, DCS ff 10 / fb 01 / b2 91 / b3 40): 120, 60 Hz (htotal=572, VFP-only)
#   - Group 1 (timing@144, DCS ff 10 / fb 01 / b2 00 / b3 00): 144 Hz (htotal=477, HFP mode)
#   - Group 2 (timing@90,  DCS ff 10 / fb 01 / b2 00 / b3 80): 90, 50, 48, 30 Hz (htotal=572, exact pclk VFP steps)
# Keep (120, 60, 144) as kModes[0..2] for existing index assumptions.
RATE_GROUPS = {
    0: ('timing@120', ((0xFF, 0x10), (0xFB, 0x01), (0xB2, 0x91), (0xB3, 0x40))),
    1: ('timing@144', ((0xFF, 0x10), (0xFB, 0x01), (0xB2, 0x00), (0xB3, 0x00))),
    2: ('timing@90',  ((0xFF, 0x10), (0xFB, 0x01), (0xB2, 0x00), (0xB3, 0x80))),
}

# Tuple layout: (hz, hfp_full, hsync_full, hbp_full, vfp, vsync, vbp, rate_group_id)
MODES = (
    (120, 226, 32, 32,   26, 2, 146, 0),
    ( 60, 226, 32, 32, 2336, 2, 146, 0),
    (144,  36, 32, 32,   26, 2, 146, 1),
    ( 90, 226, 32, 32,  796, 2, 146, 2),
    ( 50, 226, 32, 32, 3260, 2, 146, 2),
    ( 48, 226, 32, 32, 3491, 2, 146, 2),
    ( 30, 226, 32, 32, 6956, 2, 146, 2),
)


def _format_modes():
    lines = []
    last_group = None
    for hz, hfp, hsync, hbp, vfp, vsync, vbp, group in MODES:
        if group != last_group:
            name, dcs = RATE_GROUPS[group]
            dcs_s = ' / '.join(f'{c:02x} {p:02x}' for c, p in dcs)
            lines.append(f'  // Group {group} ({name}, DCS {dcs_s}):')
            last_group = group
        lines.append(f'  {{{hz}, {hfp}, {hsync}, {hbp}, {vfp}, {vsync}, {vbp}}},')
    return '\n'.join(lines) + '\n'


def compute_hidpi_table(cfg):
    display = cfg['display']
    panel = display['panel']
    hidpi = display['hidpi']
    pw, ph = panel['active']
    if 'logical_sizes' in hidpi:
        logical = [(int(w), int(h)) for w, h in hidpi['logical_sizes']]
    else:
        logical = [((pw * 100 + p // 2) // p, (ph * 100 + p // 2) // p) for p in hidpi['scales_percent']]
    backing = [(2 * w, 2 * h) for w, h in logical]
    max_w = (max(w for w, _ in backing) + 127) & ~127
    max_h = (max(h for _, h in backing) + 127) & ~127
    # Four trailing guard pages plus one page of base-offset slack, rounded to power-of-two >= 32 MiB.
    needed_bytes = max_w * max_h * 4 + 5 * 4096
    slot_bytes = 32 << 20
    while slot_bytes < needed_bytes:
        slot_bytes <<= 1
    return logical, backing, max_w, max_h, slot_bytes


def _format_logical_sizes(logical):
    return '\n'.join(f'  {{{w}u, {h}u}},' for w, h in logical) + '\n'


def write_header(project, include):
    cfg = tomllib.loads((project / 'boards/muyu/board.toml').read_text())
    display = cfg['display']
    panel = display['panel']
    hidpi = display['hidpi']
    gop = tomllib.loads((project / 'boards/muyu/gop.toml').read_text())['arm-io']['gop-display']
    geom, mem = gop['u32'], gop['u64']
    logical, _backing, max_w, max_h, slot_bytes = compute_hidpi_table(cfg)
    product_id = int(hidpi['product_id'])
    builtin_id = int.from_bytes(('A' + str(product_id)).encode('ascii'), 'little')
    (include / 'ErhaiDpuBoard.h').write_text(
        '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
        '#pragma once\n'
        '#include <stdint.h>\n'
        f'#define ERHAI_DPU_PANEL_NAME {json.dumps(panel["model"])}\n'
        'namespace pianodpu {\n'
        f'constexpr uint32_t kPanelWidth = {geom["framebuffer-width"]};\n'
        f'constexpr uint32_t kPanelHeight = {geom["framebuffer-height"]};\n'
        f'constexpr uint32_t kSplashStride = {geom["framebuffer-stride"]};\n'
        f'constexpr uint64_t kSplash = {mem["framebuffer-base"]:#x}ULL;\n'
        f'constexpr uint64_t kSplashBytes = {mem["framebuffer-size"]:#x}ULL;\n'
        f'constexpr uint32_t kRenderMaxWidth = {max_w}u;\n'
        f'constexpr uint32_t kRenderMaxHeight = {max_h}u;\n'
        f'constexpr uint32_t kSmmuSlotBytes = {slot_bytes:#x}u;\n'
        f'constexpr uint32_t kProductId = {product_id:#x}u;\n'
        f'constexpr uint64_t kBuiltinProductId = {builtin_id:#x}ULL;\n'
        'struct LogicalSize { uint32_t width, height; };\n'
        'constexpr LogicalSize kHidpiLogicalSizes[] = {\n'
        + _format_logical_sizes(logical)
        + '};\n'
        'constexpr unsigned kHidpiLogicalSizeCount = sizeof(kHidpiLogicalSizes) / sizeof(kHidpiLogicalSizes[0]);\n'
        '// CSOT O81 (mdss_dsi_o81_42_02_0b_dualdsi_dsc_vid) live-verified SM8635 timings:\n'
        '// Per-link 120 Hz: htotal=572 (hsync=16 hbp=16 active=427 hfp=113), vtotal=2310 (vsync=2 vbp=146 active=2136 vfp=26).\n'
        'constexpr uint32_t kBoardLinkHtotal120 = 572u;\n'
        'constexpr uint32_t kBoardVtotal120 = 2310u;\n'
        'constexpr uint32_t kBoardVtotal60 = 4620u;\n'
        'constexpr uint32_t kBoardVActiveEnd = 2284u;\n'
        'constexpr uint64_t kBoardLinkPixelClockHz = 158558400ULL;\n'
        'constexpr uint32_t kBoardLineNs120 = 3607u;\n'
        'constexpr uint32_t kDscMinor = 1u;\n'
        'constexpr uint32_t kDscBpc = 10u;\n'
        'constexpr uint32_t kDscBpp = 8u;\n'
        'constexpr uint32_t kSliceWidth = 800u;\n'
        'constexpr uint32_t kSliceHeight = 24u;\n'
        'constexpr uint32_t kSlicesPerLink = 2u;\n'
        'constexpr bool kDscBlockPrediction = true;\n'
        'struct Mode { unsigned hz, hfp, hsync, hbp, vfp, vsync, vbp; };\n'
        'constexpr Mode kModes[] = {\n'
        + _format_modes()
        + '};\n'
        '} // namespace pianodpu\n'
    )
