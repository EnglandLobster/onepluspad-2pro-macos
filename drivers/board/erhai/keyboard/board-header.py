#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
from pathlib import Path
import sys
import tomllib

config = tomllib.loads(Path(sys.argv[1]).read_text())
board = config['keyboard']
sleep = config['sleep']
board.update(hall_gpio=sleep['hall_gpio'], hall_active_low=int(sleep['hall_active_low']))
lines = ['// SPDX-License-Identifier: BSD-2-Clause-Patent', '#pragma once', 'namespace erhaiboard {']
for key, value in board.items():
    lines.append(f'constexpr unsigned {key} = {value:#x}u;')
Path(sys.argv[2]).write_text('\n'.join([*lines, '}', '']))
