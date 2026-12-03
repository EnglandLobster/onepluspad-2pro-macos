#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract and stage the pinned OPD2413 VPU firmware from local stock files."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import tomllib

REPO = Path(__file__).resolve().parents[2]
BOARD = tomllib.loads((REPO / 'boards/erhai/board.toml').read_text())['video']
STOCK = tomllib.loads((REPO / 'pins/video.lock.toml').read_text())['firmware']
ESP_PATH = 'EFI/DARWIN/FIRMWARE/' + BOARD['firmware_path']
ROLE = 'video_firmware'


def allowed_digests():
    digests = [BOARD['firmware_sha256']]
    digests.extend(BOARD.get('firmware_sha256_extra', ()))
    return set(digests)


def validate(path):
    if not path.is_file() or path.stat().st_size != BOARD['firmware_size']:
        raise ValueError(f'Expected {BOARD["firmware_size"]} bytes of OPD2413 VPU firmware at {path}')
    with path.open('rb') as stream:
        if hashlib.file_digest(stream, 'sha256').hexdigest() not in allowed_digests():
            raise ValueError(f'OPD2413 VPU firmware SHA-256 mismatch at {path}')
    return path


def extract_vendor(image, work):
    """Read only the selected file from a raw vendor filesystem image."""
    with image.open('rb') as stream:
        stream.seek(1024)
        superblock = stream.read(60)
    member = '/' + STOCK['member']
    if superblock[:4] == b'\xe2\xe1\xf5\xe0':
        directory = work / 'erofs'
        subprocess.run(['fsck.erofs', f'--extract={directory}', f'--path={member}', str(image)], check=True)
        # fsck.erofs extracts the selected inode at the exact destination.
        return directory
    if superblock[56:58] == b'\x53\xef':
        # debugfs defaults to read-only. Use a relative output in its own cwd.
        subprocess.run(['debugfs', '-R', f'dump {member} extracted.mbn', str(image)], cwd=work, check=True)
        return work / 'extracted.mbn'
    raise ValueError('Expected a raw EROFS or ext4 vendor image')


def stage(source, kind, esp_files):
    dest = (esp_files / ESP_PATH).resolve()
    if dest.is_relative_to(REPO) or dest != esp_files.resolve() / ESP_PATH:
        raise ValueError('Stage to a private directory outside the repository, with no ESP path symlinks')
    with tempfile.TemporaryDirectory(prefix='erhai-video-fw-') as directory:
        work = Path(directory)
        source = source.resolve(strict=True)
        if kind == 'ota':
            subprocess.run(['payload-dumper-go', '-p', STOCK['partition'], '-o', str(work), str(source)], check=True)
            source = work / (STOCK['partition'] + '.img')
        if kind != 'firmware':
            source = extract_vendor(source, work)
        validate(source)
        dest.parent.mkdir(parents=True, exist_ok=True)
        # FAT exports and bundles may already have a good copy. Keep it on
        # extraction, copy, or validation failure.
        with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as stream:
            candidate = Path(stream.name)
        try:
            shutil.copyfile(source, candidate)
            validate(candidate)
            os.replace(candidate, dest)
        finally:
            candidate.unlink(missing_ok=True)
    return dest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument('--ota', type=Path, help='full stock OTA ZIP (requires payload-dumper-go)')
    inputs.add_argument('--vendor', type=Path, help='raw vendor/vendor_a image (requires fsck.erofs or debugfs)')
    inputs.add_argument('--firmware', type=Path, help='firmware file already extracted from stock Android')
    parser.add_argument('--esp-files', type=Path, required=True, help='private output directory for tools/build bundle')
    args = parser.parse_args()
    kind, source = next((kind, getattr(args, kind)) for kind in ('ota', 'vendor', 'firmware') if getattr(args, kind))
    try:
        print(stage(source, kind, args.esp_files))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    main()
