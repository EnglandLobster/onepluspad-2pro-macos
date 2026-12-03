#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the immutable panel description and use the GOP's own geometry."""
import json
from pathlib import Path
import sys
import tomllib


def generate(board):
    panel = tomllib.loads(board.read_text())['display']['panel']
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
    lines += ['struct Mode { unsigned hz, hfp, hsync, hbp, vfp, vsync, vbp; };',
              'constexpr Mode kModes[] = {']
    for mode in panel['modes']:
        hfp, hsync, hbp = mode['horizontal_per_link']
        row = (mode['hz'], 2 * hfp, 2 * hsync, 2 * hbp, *mode['vertical'])
        lines.append('  {' + ', '.join(map(str, row)) + '},')
    return '\n'.join([*lines, '};', '} // namespace pianodpu', ''])


if __name__ == '__main__':
    Path(sys.argv[2]).write_text(generate(Path(sys.argv[1])))
