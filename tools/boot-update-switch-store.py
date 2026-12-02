#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Align the Erhai Ubuntu switch archive with an already verified slot A boot."""
import argparse
import ctypes
from datetime import datetime, timezone
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import sys
import tempfile

STORE = Path('/var/lib/erhai/switch')
PARTS = ('boot', 'init_boot', 'vendor_boot')
# meta.json in the Linux boot deb pinned in pins/kernel-build.lock.toml.
KERNEL_ID = '2bf1435b7a9acadd6e56373999f93eccbc4241de1c7b2549f90cea609f3207fe'
# This utility can run as a single file on Ubuntu. Restore the two arm64 Image
# fields overwritten by the selector before identifying the executable.
LINUX_BYTES = 51089920
LINUX_CODE1 = 0x1486a83b
LINUX_SPAN = 51904512
LINUX_SHA256 = '845e2277a030e2cf93b480972a521f885b254f8ca71c8c7660a0edf4f471527b'


def require(condition, message):
    if not condition:
        raise ValueError(message)


def regular(path):
    require(stat.S_ISREG(path.lstat().st_mode), f'Expected a regular file: {path}')
    return path


def checksum(path):
    with regular(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def sync(path):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def read_json(path):
    return json.loads(regular(path).read_bytes())


def write_json(path, data):
    path.write_text(json.dumps(data, indent=2) + '\n')
    sync(path)


def exchange(first, second):
    # Linux ext4 supports an atomic swap even for non-empty directories.
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.renameat2(-100, os.fsencode(first), -100, os.fsencode(second), 2):
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err))


def verify_candidate(path, kernel, *, existing=False):
    size = kernel['avb']['partitions']['boot']['partition_size']
    require(regular(path).stat().st_size == size, 'Expected a whole boot partition image')
    with path.open('rb') as stream:
        header = stream.read(4096)
        require(header[:8] == b'ANDROID!' and struct.unpack_from('<II', header, 36) == (4096, 2),
                'Expected a sealed combined Erhai boot image')
        combined_size, = struct.unpack_from('<I', header, 8)
        raw = bytearray(stream.read(LINUX_BYTES))
        require(len(raw) == LINUX_BYTES and raw[56:60] == b'ARMd', 'Missing Linux Image')
        require(LINUX_SPAN < combined_size < size and struct.unpack_from('<Q', raw, 16)[0] == combined_size
                and struct.unpack_from('<I', raw, 4)[0] == (0x14000000 | ((LINUX_SPAN - 4) // 4)),
                'Unexpected Linux selector header')
        struct.pack_into('<I', raw, 4, LINUX_CODE1)
        struct.pack_into('<Q', raw, 16, LINUX_SPAN)
        image_hash = hashlib.sha256(raw).hexdigest()
        historical = existing and image_hash == kernel['inputs_sha256']['Image']
        require(historical or image_hash == LINUX_SHA256, 'Unexpected Linux executable in combined image')
        stream.seek(-64, os.SEEK_END)
        footer = stream.read(64)
        # The host sealer verifies AVB. Read its algorithm identifier here
        # to record the deployment accurately even with a different input.
        magic, major, _, payload_size, vbmeta, vbmeta_size = struct.unpack_from('>4sIIQQQ', footer)
        require(magic == b'AVBf' and major == 1 and 0 < payload_size <= vbmeta
                and 256 <= vbmeta_size <= size - 64 - vbmeta, 'Invalid AVB footer bounds')
        stream.seek(vbmeta)
        avb = stream.read(256)
        require(avb[:4] == b'AVB0', 'Invalid AVB header')
        auth_size, aux_size, algorithm = struct.unpack_from('>QQI', avb, 12)
        pub_offset, pub_size = struct.unpack_from('>QQ', avb, 64)
        require(256 + auth_size + aux_size <= vbmeta_size and pub_offset + pub_size <= aux_size,
                'Invalid AVB authentication or public key bounds')
        if algorithm == 0 and not auth_size and not pub_size:
            signing = {'avb_algorithm': 'NONE'}
        elif algorithm == 2 and auth_size and pub_size == 1032:
            stream.seek(vbmeta + 256 + auth_size + pub_offset)
            public = stream.read(pub_size)
            require(len(public) == pub_size and struct.unpack_from('>I', public)[0] == 4096,
                    'Invalid AVB RSA-4096 public key')
            signing = {'avb_algorithm': 'SHA256_RSA4096', 'avb_public_key_sha256': hashlib.sha256(public).hexdigest()}
        else:
            raise ValueError('Unsupported AVB signing metadata')
    require(header[64:576] == kernel['cmdline'].encode().ljust(512, b'\0') and not any(header[608:1632]),
            'The switching archive requires the released Linux command line')
    return dict(linux_image_sha256=image_hash, **signing)


def check_archive(ubuntu):
    require(checksum(ubuntu / 'kernel.json') == KERNEL_ID, 'Ubuntu archive belongs to another Linux release')
    kernel = read_json(ubuntu / 'kernel.json')
    hashes = {p: checksum(ubuntu / (p + '.img')) for p in PARTS}
    expected = {f'{digest}  {name}.img' for name, digest in hashes.items()}
    lines = regular(ubuntu / 'SHA256SUMS').read_text().splitlines()
    require(len(lines) == len(expected) and set(lines) == expected, 'Ubuntu archive fails its SHA256SUMS')
    source = kernel['images_sha256']
    require(all(hashes[p] == source[p] for p in PARTS[1:]), 'Ubuntu companion images differ from the Linux release')
    meta = read_json(ubuntu / 'meta.json')
    require(meta.get('set') == 'ubuntu', 'Expected Ubuntu installation metadata')
    identity = meta.get('coexist_boot')
    if identity:
        signing = verify_candidate(ubuntu / 'boot.img', kernel, existing=True)
        require(identity['sha256'] == hashes['boot'] and identity['base_boot_sha256'] == source['boot'] and
                identity.get('linux_image_sha256', signing['linux_image_sha256']) == signing['linux_image_sha256'] and
                identity.get('avb_algorithm') == signing['avb_algorithm'] and
                identity.get('avb_public_key_sha256') == signing.get('avb_public_key_sha256'),
                'Ubuntu coexistence metadata differs from the stored image')
    else:
        require(hashes['boot'] == source['boot'], 'Expected the original release boot or a recorded coexistence boot')
    return kernel, hashes, meta


def save_original(ubuntu, backup, source_hash, work):
    if not backup.exists():
        require(checksum(ubuntu / 'boot.img') == source_hash, 'Original Ubuntu boot unavailable')
        staged = work / 'backup'
        staged.mkdir(mode=0o700)
        for name in ('boot.img', 'meta.json', 'SHA256SUMS'):
            shutil.copyfile(regular(ubuntu / name), staged / name)
            sync(staged / name)
        require(checksum(staged / 'boot.img') == source_hash, 'Original boot backup differs')
        sync(staged)
        staged.rename(backup)
        sync(backup.parent)
    require(backup.is_dir() and not backup.is_symlink() and checksum(backup / 'boot.img') == source_hash,
            'Invalid original Ubuntu boot backup')
    original = read_json(backup / 'meta.json')
    require(original.get('set') == 'ubuntu' and 'coexist_boot' not in original, 'Invalid original Ubuntu deployment record')


def apply(store, image, live_hash):
    ubuntu = store / 'ubuntu'
    backup = store / 'ubuntu-coexist-original'
    require(ubuntu.is_dir() and not ubuntu.is_symlink(), 'Missing Ubuntu archive')
    require(not (store / '.switch-incomplete').exists(), 'Recover the interrupted system switch first')
    state_path = store / 'state.json'
    state = read_json(state_path)
    require(state.get('installed') == 'ubuntu' and state.get('slot_suffix') == '_a', 'Expected active Ubuntu on slot A')
    require(re.fullmatch('[0-9a-f]{64}', state.get('boot_sha256', '')), 'Invalid recorded boot SHA-256')
    kernel, hashes, meta = check_archive(ubuntu)
    original = kernel['images_sha256']['boot']
    desired = original
    if image:
        signing = verify_candidate(image, kernel)
        desired = checksum(image)
    else:
        require(backup.is_dir(), 'No original Ubuntu boot has been saved by this tool')
    require(desired == live_hash, 'Expected the independently read back SHA-256 of the installed boot_a')
    timestamp = datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')
    with tempfile.TemporaryDirectory(prefix='.coexist-work-', dir=store) as tmp:
        work = Path(tmp)
        save_original(ubuntu, backup, original, work)
        recorded = meta.get('coexist_boot') or {}
        missing_identity = image is not None and recorded.get('linux_image_sha256') != signing['linux_image_sha256']
        if hashes['boot'] != desired or missing_identity:
            staging = work / 'ubuntu'
            staging.mkdir()
            shutil.copymode(ubuntu, staging)
            for entry in ubuntu.iterdir():
                if entry.name not in ('boot.img', 'meta.json', 'SHA256SUMS'):
                    os.link(regular(entry), staging / entry.name)
            shutil.copyfile(image if image else backup / 'boot.img', staging / 'boot.img')
            shutil.copymode(ubuntu / 'boot.img', staging / 'boot.img')
            require(checksum(staging / 'boot.img') == desired, 'Staged boot differs from readback')
            sync(staging / 'boot.img')
            if image:
                meta['installed'] = timestamp
                meta['coexist_boot'] = dict(sha256=desired, base_boot_sha256=original, **signing)
                write_json(staging / 'meta.json', meta)
                hashes['boot'] = desired
                (staging / 'SHA256SUMS').write_text(''.join(f'{hashes[p]}  {p}.img\n' for p in PARTS))
            else:
                for name in ('meta.json', 'SHA256SUMS'):
                    shutil.copyfile(regular(backup / name), staging / name)
            for name in ('meta.json', 'SHA256SUMS'):
                shutil.copymode(ubuntu / name, staging / name)
                sync(staging / name)
            check_archive(staging)
            sync(staging)
            exchange(staging, ubuntu)
            sync(store)
            sync(work)
        if state['boot_sha256'] != desired:
            state.update(boot_sha256=desired, updated=timestamp)
            staged_state = work / 'state.json'
            write_json(staged_state, state)
            staged_state.replace(state_path)
            sync(store)
    print(f'Ubuntu archive and recorded boot_a SHA-256: {desired}')
    print(f'Original Ubuntu boot: {backup / "boot.img"}')


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    action = cli.add_mutually_exclusive_group(required=True)
    action.add_argument('--install', type=Path, metavar='SEALED_BOOT')
    action.add_argument('--restore', action='store_true', help='restore original boot and deployment metadata')
    cli.add_argument('--live-boot-sha256', required=True, help='SHA-256 read back from the installed boot_a')
    cli.add_argument('--store', type=Path, default=STORE, help='erhai-switch store directory')
    args = cli.parse_args()
    require(re.fullmatch('[0-9a-f]{64}', args.live_boot_sha256), 'Invalid live SHA-256')
    with regular(args.store / '.lock').open('rb') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        apply(args.store, args.install, args.live_boot_sha256)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError) as error:
        sys.exit(str(error))
