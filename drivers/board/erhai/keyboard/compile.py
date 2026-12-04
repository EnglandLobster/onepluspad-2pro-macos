#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the pogo serial transport and its physical HID clients."""
from pathlib import Path
import hashlib
import runpy
import subprocess
import sys
import tomllib

repo = Path('/project')
local = Path(__file__).resolve().parent
work = Path('/build/keyboard')
work.mkdir(exist_ok=True)
donor = work / 'donor/package/PianoWifi'
donor.mkdir(parents=True, exist_ok=True)
pin = tomllib.loads((repo/'pins/keyboard.lock.toml').read_text())['native']
native = Path('/build/driver-inputs/native')
for member, expected in pin['sha256'].items():
    if member.startswith('package/PianoWifi/'):
        src = native / member
        if not src.is_file():
            raise SystemExit(f'Missing pinned keyboard header: {src}')
        data = src.read_bytes()
        if hashlib.sha256(data).hexdigest() != expected:
            raise SystemExit(f'Keyboard header pin mismatch: {member}')
        (donor / Path(member).name).write_bytes(data)
subprocess.run([sys.executable, local/'board-header.py', repo/'boards/erhai/board.toml', work/'KeyboardBoard.h'], check=True)
drivers = runpy.run_path(str(repo/'tools/build-support/drivers.py'))
drivers['compile_driver']('ErhaiKeyboard', [local/'ErhaiKeyboard.cpp', local/'KeyboardUart.cpp', local/'QupDma.cpp', local/'ChargerService.cpp'],
                          [local, work, donor, drivers['INCLUDE']], descriptor=local/'ErhaiKeyboard.json')
