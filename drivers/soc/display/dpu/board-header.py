#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the immutable panel description and use the GOP's own geometry."""
import json
from pathlib import Path
import sys
import tomllib


def generate(board):
    display = tomllib.loads(board.read_text())['display']
    panel = display['panel']
    max_width, max_height = display['render']['max_source']
    if not (0 < max_width <= 8192 and 0 < max_height <= 8192):
        raise ValueError('invalid render canvas dimensions')
    max_row_bytes = (max_width * 4 + 255) & ~255
    if max_row_bytes * max_height > 64 * 1024 * 1024:
        raise ValueError('render canvas exceeds the guarded 64 MiB RGB window')
    if max_width < panel['active'][0] or max_height < panel['active'][1]:
        raise ValueError('render canvas does not contain the native panel')
    gop = tomllib.loads(board.with_name('gop.toml').read_text())['arm-io']['gop-display']
    geometry = gop['u32']
    memory = gop['u64']
    lines = ['// SPDX-License-Identifier: BSD-2-Clause-Patent', '#pragma once',
             '#include <stdint.h>', f'#define ERHAI_DPU_PANEL_NAME {json.dumps(panel["model"])}',
             'namespace pianodpu {']
    for name, field in [('kPanelWidth', 'width'), ('kPanelHeight', 'height'), ('kSplashStride', 'stride')]:
        lines.append(f'constexpr uint32_t {name} = {geometry["framebuffer-" + field]};')
    for name, field in [('kSplash', 'base'), ('kSplashBytes', 'size')]:
        lines.append(f'constexpr uint64_t {name} = {memory["framebuffer-" + field]:#x}ULL;')
    lines += [f'constexpr uint32_t kRenderMaxWidth = {max_width};',
              f'constexpr uint32_t kRenderMaxHeight = {max_height};']
    lines += ['struct Mode { unsigned hz, hfp, hsync, hbp, vfp, vsync, vbp; };',
              'constexpr Mode kModes[] = {']
    for mode in panel['modes']:
        hfp, hsync, hbp = mode['horizontal_per_link']
        row = (mode['hz'], 2 * hfp, 2 * hsync, 2 * hbp, *mode['vertical'])
        lines.append('  {' + ', '.join(map(str, row)) + '},')
    return '\n'.join([*lines, '};', '} // namespace pianodpu', ''])


if __name__ == '__main__':
    Path(sys.argv[2]).write_text(generate(Path(sys.argv[1])))
