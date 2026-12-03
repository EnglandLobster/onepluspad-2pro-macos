# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Native macOS APFS volume assembly and Mach-O inventory without QEMU/KVM.

Uses macOS's own raw disk image attachment (hdiutil), APFS formatter (newfs_apfs),
native kernel APFS mount (mount_apfs) and checker (fsck_apfs). Operations that
create root-owned APFS trees or read 0700 root:wheel template/dslocal paths
escalate only this helper via sudo so root:wheel ownership, user uid/gid (501:20)
and permissions are preserved on the target APFS volumes.
"""
import argparse
import base64
from contextlib import contextmanager
import filecmp
import json
import os
from pathlib import Path
import plistlib
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import uuid

HERE = Path(__file__).resolve().parent
APFS_CONTAINER_HINT = 'EF57347C-0000-11AA-AA11-00306543ECAC'
APFS_VOLUME_HINT = '41504653-0000-11AA-AA11-00306543ECAC'
MACOS_DAEMON_CLUTTER = (
    '.fseventsd',
    '.Spotlight-V100',
    '.Trashes',
    '.TemporaryItems',
    '.DocumentRevisions-V100',
)
# Match image/system-cryptex.sh, image/system-template.sh and image/data-template.sh.
SYSTEM_TEMPLATE_PATHS = (
    'System/Library/Assets',
    'System/Library/AssetsV2',
    'System/Library/PreinstalledAssets',
    'System/Library/PreinstalledAssetsV2',
    'System/Library/Speech',
    'System/Library/CoreServices/CoreTypes.bundle/Contents/Library',
    'usr/libexec/cups',
    'usr/share/snmp',
)
DROIDVM_DATA_PATHS = (
    'Library/Apple',
    'Library/Application Support/Apple',
    'Library/Documentation',
    'Library/WebServer',
)
DATA_TEMPLATE_PATHS = (
    'private/var',
    'private/etc',
    'Library',
    'Users',
    'Applications',
    'Volumes',
    'cores',
    'opt',
    'pkg',
    'usr/local',
    'System/Library/Caches',
    'System/Volumes/Hardware',
)


def _run(command, **options):
    return subprocess.run([str(c) for c in command], check=True, **options)


def fletcher64(block):
    """Compute the 8-byte little-endian APFS Fletcher-64 checksum of a 4 KiB block."""
    s1 = 0
    s2 = 0
    for (val,) in struct.iter_unpack('<I', block[8:]):
        s1 = (s1 + val) % 0xffffffff
        s2 = (s2 + s1) % 0xffffffff
    c1 = 0xffffffff - ((s1 + s2) % 0xffffffff)
    c2 = 0xffffffff - ((s1 + c1) % 0xffffffff)
    return struct.pack('<II', c1, c2)


def _patch_volume_uuid(disk, target_uuid):
    """Set apfs_vol_uuid (offset 0xF0) on valid APSB blocks using SEEK_DATA so sparse disks stay sparse."""
    raw_uuid = uuid.UUID(str(target_uuid)).bytes
    logical = Path(disk).stat().st_size
    patched = 0
    fd = os.open(disk, os.O_RDWR)
    try:
        pos = 0
        while pos < logical:
            try:
                start = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError:
                break
            end = min(os.lseek(fd, start, os.SEEK_HOLE), logical)
            block_off = (start // 4096) * 4096
            while block_off < end:
                raw = os.pread(fd, 4096, block_off)
                if len(raw) == 4096 and raw[32:36] == b'APSB' and fletcher64(raw) == raw[:8]:
                    blk = bytearray(raw)
                    blk[0xF0:0x100] = raw_uuid
                    blk[:8] = fletcher64(blk)
                    if os.pwrite(fd, bytes(blk), block_off) != 4096:
                        raise RuntimeError(f'{disk}: short pwrite at {block_off:#x}')
                    patched += 1
                block_off += 4096
            pos = end
        os.fsync(fd)
    finally:
        os.close(fd)
    if patched < 1:
        raise RuntimeError(f'{disk}: no APFS volume superblock (APSB) found to stamp UUID')


@contextmanager
def attach_raw(image, *, readonly=True, section=None):
    """Attach a raw APFS image (or byte window) without auto-mounting; yield (raw_dev, container_dev, vol_dev)."""
    cmd = ['hdiutil', 'attach', '-plist', '-imagekey', 'diskimage-class=CRawDiskImage',
           '-nomount', '-noverify']
    if readonly:
        cmd.append('-readonly')
    if section is not None:
        offset, size = section
        if offset % 512 or size % 512:
            raise ValueError(f'Section must be 512-byte aligned: offset={offset}, size={size}')
        cmd += ['-section', f'{offset // 512},{size // 512}']
    cmd.append(str(image))
    info = plistlib.loads(subprocess.check_output(cmd))
    entities = info.get('system-entities', [])
    raw_dev = next((e['dev-entry'] for e in entities if not e.get('content-hint')), None)
    if raw_dev is None and entities:
        raw_dev = entities[0]['dev-entry']
    cont_dev = next((e['dev-entry'] for e in entities if e.get('content-hint') == APFS_CONTAINER_HINT), None)
    vol_dev = next((e['dev-entry'] for e in entities if e.get('content-hint') == APFS_VOLUME_HINT), None)
    try:
        yield raw_dev, cont_dev, vol_dev
    finally:
        if raw_dev:
            subprocess.run(['hdiutil', 'detach', raw_dev], check=False, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)


@contextmanager
def mount_apfs_image(image, mountpoint, *, readonly=True, section=None):
    """Attach and mount a raw APFS image at mountpoint, detaching cleanly on exit."""
    mountpoint = Path(mountpoint)
    mountpoint.mkdir(parents=True, exist_ok=True)
    with attach_raw(image, readonly=readonly, section=section) as (_, _, vol_dev):
        if not vol_dev:
            raise RuntimeError(f'{image}: no APFS volume synthesized by hdiutil')
        opts = 'nobrowse,rdonly' if readonly else 'nobrowse,owners,noatime'
        _run(['mount_apfs', '-o', opts, vol_dev, str(mountpoint)])
        try:
            yield mountpoint
        finally:
            if not readonly:
                _cleanup_daemon_clutter(mountpoint)
                subprocess.run(['sync'], check=False)
            _run(['umount', str(mountpoint)])


def _cleanup_daemon_clutter(mountpoint):
    for name in MACOS_DAEMON_CLUTTER:
        clutter = Path(mountpoint) / name
        if clutter.is_symlink() or clutter.is_file():
            clutter.unlink(missing_ok=True)
        elif clutter.is_dir():
            shutil.rmtree(clutter, ignore_errors=True)


def format_volume(disk, label, vol_uuid):
    """Create a raw partitionless APFS container on disk with exact label and volume UUID."""
    with attach_raw(disk, readonly=False) as (raw_dev, _, _):
        _run(['newfs_apfs', '-v', label, '-U', '0', '-G', '0', raw_dev])
    _patch_volume_uuid(disk, vol_uuid)
    with attach_raw(disk, readonly=True) as (_, cont_dev, _):
        if not cont_dev:
            raise RuntimeError(f'{disk}: formatted image did not attach as an APFS container')
        apfs = plistlib.loads(subprocess.check_output(['diskutil', 'apfs', 'list', '-plist', cont_dev]))
        actual = apfs['Containers'][0]['Volumes'][0]['APFSVolumeUUID']
        if actual.upper() != str(vol_uuid).upper():
            raise RuntimeError(f'{disk}: expected volume UUID {vol_uuid}, got {actual}')


def check_volume(disk):
    """Run Apple's native fsck_apfs read-only check on a raw APFS container."""
    with attach_raw(disk, readonly=True) as (_, cont_dev, _):
        if not cont_dev:
            raise RuntimeError(f'{disk}: missing APFS container for fsck_apfs')
        _run(['fsck_apfs', '-n', '-l', cont_dev])


def _copy_tar(src_root, dst_root, targets, *, excludes=(), transform=None, no_recursion=False):
    """Stream files with macOS bsdtar preserving modes, owners, hard links, symlinks and ordinary xattrs.

    --no-mac-metadata avoids AppleDouble ._ sidecars; --no-fflags avoids SIP EPERM
    when copying SF_RESTRICTED system files on a SIP-enabled macOS build host.
    """
    Path(dst_root).mkdir(parents=True, exist_ok=True)
    src_cmd = ['tar', '-C', str(src_root), '--no-mac-metadata', '--no-fflags']
    if no_recursion:
        src_cmd.append('--no-recursion')
    for pattern in excludes:
        src_cmd += ['--exclude', pattern]
    if transform:
        src_cmd += ['-s', transform]
    src_cmd += ['-cpf', '-', *targets]
    dst_cmd = ['tar', '-C', str(dst_root), '--no-mac-metadata', '--no-fflags', '-xpf', '-']
    p_src = subprocess.Popen(src_cmd, stdout=subprocess.PIPE)
    p_dst = subprocess.Popen(dst_cmd, stdin=p_src.stdout)
    p_src.stdout.close()
    rc_dst = p_dst.wait()
    rc_src = p_src.wait()
    if rc_src or rc_dst:
        raise RuntimeError(f'tar copy failed (src={rc_src}, dst={rc_dst}): {src_root} -> {dst_root}')


def _extract_overlay(overlay_tar, dst_root):
    _run(['tar', '-C', str(dst_root), '--no-mac-metadata', '--no-fflags', '-xpf', str(overlay_tar)])


def _verify_overlay(overlay_tar, mounted_root):
    """Verify every member of overlay.tar is present on the mounted volume with matching content/link/mode."""
    mounted_root = Path(mounted_root)
    with tarfile.open(overlay_tar) as tar:
        for member in tar.getmembers():
            rel = member.name.removeprefix('./').lstrip('/')
            if not rel:
                continue
            target = mounted_root / rel
            st = target.lstat()
            if member.issym():
                if not stat.S_ISLNK(st.st_mode):
                    raise RuntimeError(f'verify: expected symlink at {rel}')
                if os.readlink(target) != member.linkname:
                    raise RuntimeError(f'verify: symlink target mismatch at {rel}')
            elif member.isfile():
                if not stat.S_ISREG(st.st_mode):
                    raise RuntimeError(f'verify: expected regular file at {rel}')
                expected = tar.extractfile(member).read()
                if target.read_bytes() != expected:
                    raise RuntimeError(f'verify: content mismatch at {rel}')
                if stat.S_IMODE(st.st_mode) != (member.mode & 0o7777):
                    raise RuntimeError(f'verify: mode mismatch at {rel}')
                if st.st_uid != member.uid or st.st_gid != member.gid:
                    raise RuntimeError(f'verify: owner mismatch at {rel}: {st.st_uid}:{st.st_gid} != {member.uid}:{member.gid}')


def _read_original_settings(os_image):
    """Read stock macOS template preference files from the pinned OS image (must run as root for 0700 dslocal)."""
    sys.path.insert(0, str(HERE))
    import seed_settings as seed
    sources = (seed.USERS, seed.STAFF, seed.ADMIN, seed.LOGIN, seed.DISABLED, seed.SETUP)
    result = {}
    with tempfile.TemporaryDirectory(prefix='erhai-prefs-') as tmp:
        with mount_apfs_image(os_image, Path(tmp) / 'os', readonly=True) as mnt:
            template = mnt / 'System/Library/Templates/Data'
            for rel in sources:
                p = template / rel
                if p.is_file():
                    result[rel] = p.read_bytes()
            tpl_dir = template / seed.TEMPLATE
            if tpl_dir.is_dir():
                for child in sorted(tpl_dir.iterdir()):
                    global_plist = child / seed.GLOBAL
                    if global_plist.is_file():
                        result[str(global_plist.relative_to(template))] = global_plist.read_bytes()
    missing = [rel for rel in (seed.ADMIN, seed.STAFF) if rel not in result]
    if missing:
        raise RuntimeError(f'{os_image}: missing required template group plists: {", ".join(missing)}')
    return result


def original_settings(os_image):
    """Read stock macOS template preference files from the pinned OS image (escalating via sudo for 0700 dslocal)."""
    if os.geteuid() != 0:
        with tempfile.TemporaryDirectory(prefix='erhai-prefs-out-') as tmp:
            out_json = Path(tmp) / 'prefs.json'
            _run_privileged('prefs', os_image, out_json, str(os.getuid()), str(os.getgid()))
            encoded = json.loads(out_json.read_text(encoding='utf-8'))
            return {k: base64.b64decode(v) for k, v in encoded.items()}
    return _read_original_settings(os_image)


def _stage_cryptex_root(disk, sys_cryptex, app_cryptex):
    with tempfile.TemporaryDirectory(prefix='erhai-cryptex-') as tmp:
        tmp = Path(tmp)
        with mount_apfs_image(disk, tmp / 'm', readonly=False) as mnt:
            with mount_apfs_image(sys_cryptex, tmp / 'sys', readonly=True) as src:
                _copy_tar(src, mnt, ['.'], excludes=(
                    './System/Library/dyld/dyld_shared_cache_x86_64*',
                    './System/Library/dyld/aot_shared_cache*',
                ))
            with mount_apfs_image(app_cryptex, tmp / 'app', readonly=True) as src:
                base = mnt / 'System/Volumes/Preboot/Cryptexes'
                (base / 'App').mkdir(parents=True, exist_ok=True)
                os_link = base / 'OS'
                if not os_link.is_symlink():
                    os.symlink('/', os_link)
                _copy_tar(src, base / 'App', ['.'])


def _stage_system_root(disk, os_image, overlay_tar):
    with tempfile.TemporaryDirectory(prefix='erhai-sys-') as tmp:
        tmp = Path(tmp)
        with mount_apfs_image(disk, tmp / 'm', readonly=False) as mnt, \
                mount_apfs_image(os_image, tmp / 'os', readonly=True) as os_mnt:
            template = os_mnt / 'System/Library/Templates/Data'
            if not (template / 'private/var').is_dir():
                raise RuntimeError(f'{os_image}: missing {template}/private/var')
            for rel in SYSTEM_TEMPLATE_PATHS:
                if (template / rel).exists() or (template / rel).is_symlink():
                    _copy_tar(template, mnt, [rel])
            for rel in DROIDVM_DATA_PATHS:
                if (template / rel).exists() or (template / rel).is_symlink():
                    _copy_tar(template, mnt / 'System/Library/DroidVMData', [rel])
            for rel in (
                'Library', 'Users', 'Applications', 'Volumes', 'cores', 'opt', 'pkg', 'usr/local',
                'System/Library/Caches', 'System/Volumes/Hardware', 'System/Volumes/Data',
                'System/Volumes/Preboot/com.apple.security.cryptexd/Cryptexes', 'sbin',
            ):
                (mnt / rel).mkdir(parents=True, exist_ok=True)
            _copy_tar(os_mnt, mnt, ['sbin'], no_recursion=True)
            _copy_tar(os_mnt, mnt, ['sbin/mount'], transform=',^sbin/mount$,sbin/mount.real,')
            fsck_path = mnt / 'sbin/fsck'
            fsck_path.write_text('#!/bin/sh\nexit 0\n', encoding='ascii')
            mount_path = mnt / 'sbin/mount'
            mount_path.write_text(
                '#!/bin/sh\ncase "$1" in -P) exit 0 ;; esac\nexec /sbin/mount.real "$@"\n',
                encoding='ascii',
            )
            os.chmod(fsck_path, 0o755)
            os.chmod(mount_path, 0o755)
            for name in ('var', 'etc', 'tmp'):
                (mnt / 'private' / name).mkdir(parents=True, exist_ok=True)
                link = mnt / name
                if not link.is_symlink():
                    os.symlink(f'private/{name}', link)
            _extract_overlay(overlay_tar, mnt)


def _stage_data_root(disk, os_image, overlay_tar, seed_user, seed_templates, premounted_uuids):
    with tempfile.TemporaryDirectory(prefix='erhai-data-') as tmp:
        tmp = Path(tmp)
        with mount_apfs_image(disk, tmp / 'm', readonly=False) as mnt, \
                mount_apfs_image(os_image, tmp / 'os', readonly=True) as os_mnt:
            template = os_mnt / 'System/Library/Templates/Data'
            if not (template / 'private/var').is_dir():
                raise RuntimeError(f'{os_image}: missing {template}/private/var')
            for rel in DATA_TEMPLATE_PATHS:
                if (template / rel).is_dir():
                    _copy_tar(template, mnt, [rel], excludes=DROIDVM_DATA_PATHS)
                else:
                    (mnt / rel).mkdir(parents=True, exist_ok=True)
            for rel in DROIDVM_DATA_PATHS:
                if (template / rel).exists() or (template / rel).is_symlink():
                    dest = mnt / rel
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    if not dest.is_symlink():
                        os.symlink(f'/System/Library/DroidVMData/{rel}', dest)
            for sub in ('tmp', 'log', 'run', 'vm', 'folders', 'db/dslocal/nodes/Default'):
                (mnt / 'private/var' / sub).mkdir(parents=True, exist_ok=True)
            (mnt / 'private/tmp').mkdir(parents=True, exist_ok=True)
            for sticky in ('private/var/tmp', 'private/tmp', 'Volumes'):
                os.chmod(mnt / sticky, 0o1777)
            cryptex_link = mnt / 'System/Cryptexes'
            cryptex_link.parent.mkdir(parents=True, exist_ok=True)
            if not cryptex_link.is_symlink():
                os.symlink('/System/Cryptexes', cryptex_link)
            fstab = mnt / 'private/etc/fstab'
            if premounted_uuids and not fstab.exists():
                fstab.parent.mkdir(parents=True, exist_ok=True)
                fstab.write_text(
                    ''.join(f'UUID={u} none apfs ro,noauto 0 0\n' for u in premounted_uuids),
                    encoding='ascii',
                )
                os.chmod(fstab, 0o644)
            if seed_user:
                home = mnt / 'Users' / seed_user
                (home / 'Library/Preferences').mkdir(parents=True, exist_ok=True)
                localized = 'English.lproj'
                for part in seed_templates:
                    if (template / 'Library/User Template' / part).is_dir():
                        localized = part
                        break
                for part in ('Non_localized', localized):
                    src = template / 'Library/User Template' / part
                    if src.is_dir():
                        _copy_tar(src, home, ['.'])
            _extract_overlay(overlay_tar, mnt)
            if seed_user:
                home = mnt / 'Users' / seed_user
                _run(['chown', '-R', '501:20', str(home)])
                os.chmod(home, 0o750)


def _stage_project_root(disk, overlay_tar):
    with tempfile.TemporaryDirectory(prefix='erhai-proj-') as tmp:
        with mount_apfs_image(disk, Path(tmp) / 'm', readonly=False) as mnt:
            _extract_overlay(overlay_tar, mnt)


def _run_privileged(subcommand, *args, log_path=None):
    """Run one writable APFS staging step as root via sudo (when not already root)."""
    cmd = [sys.executable, str(Path(__file__).resolve()), subcommand, *(str(a) for a in args)]
    if os.geteuid() != 0:
        cmd = ['sudo', *cmd]
    if log_path is not None:
        with Path(log_path).open('wb') as log:
            proc = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT)
        if proc.returncode:
            tail = '\n'.join(Path(log_path).read_text(errors='replace').splitlines()[-30:])
            raise RuntimeError(f'apfs_macos {subcommand} failed ({proc.returncode}); see {log_path}\n{tail}')
    else:
        _run(cmd)


def stage_cryptex(disk, sys_cryptex, app_cryptex, log_path):
    _run_privileged('cryptex', disk, sys_cryptex, app_cryptex, log_path=log_path)


def _verify_system_root(disk, os_image, overlay_tar):
    with tempfile.TemporaryDirectory(prefix='erhai-sys-verify-') as tmp:
        tmp = Path(tmp)
        with mount_apfs_image(disk, tmp / 'm', readonly=True) as mnt, \
                mount_apfs_image(os_image, tmp / 'os', readonly=True) as os_mnt:
            _verify_overlay(overlay_tar, mnt)
            if not filecmp.cmp(mnt / 'sbin/mount.real', os_mnt / 'sbin/mount', shallow=False):
                raise RuntimeError('verify: sbin/mount.real differs from OS sbin/mount')
            for exe in ('sbin/mount', 'sbin/fsck'):
                if not os.access(mnt / exe, os.X_OK):
                    raise RuntimeError(f'verify: {exe} is not executable')
            for name in ('var', 'etc', 'tmp'):
                if os.readlink(mnt / name) != f'private/{name}':
                    raise RuntimeError(f'verify: {name} symlink differs')
            if os.readlink(mnt / 'System/Volumes/Preboot/Cryptexes/OS') != '/':
                raise RuntimeError('verify: System/Volumes/Preboot/Cryptexes/OS symlink differs')
            if not (mnt / 'System/Library/dyld/dyld_shared_cache_arm64e').is_file():
                raise RuntimeError('verify: missing dyld_shared_cache_arm64e')


def _verify_data_root(disk, overlay_tar):
    with tempfile.TemporaryDirectory(prefix='erhai-data-verify-') as tmp:
        with mount_apfs_image(disk, Path(tmp) / 'm', readonly=True) as mnt:
            _verify_overlay(overlay_tar, mnt)
            if not (mnt / 'private/var/db/dslocal/nodes/Default/users').is_dir():
                raise RuntimeError('verify: missing dslocal users directory')


def _verify_project_root(disk, overlay_tar, mounts_file):
    with tempfile.TemporaryDirectory(prefix='erhai-proj-verify-') as tmp:
        with mount_apfs_image(disk, Path(tmp) / 'm', readonly=True) as mnt:
            _verify_overlay(overlay_tar, mnt)
            if not (mnt / mounts_file).is_file():
                raise RuntimeError(f'verify: missing {mounts_file}')


def stage_system(disk, os_image, overlay_tar, log_path):
    _run_privileged('system', disk, os_image, overlay_tar, log_path=log_path)
    check_volume(disk)
    _run_privileged('verify-system', disk, os_image, overlay_tar,
                    log_path=Path(log_path).with_name('SystemOS-verify.log'))


def stage_data(disk, os_image, overlay_tar, settings, log_path):
    sys.path.insert(0, str(HERE))
    import seed_settings as seed
    premounted = []
    if settings.get('auto_login'):
        board = tomllib.loads((HERE.parent / 'boards/erhai/board.toml').read_text())
        premounted = [
            board['payload']['adt']['root_match_volume_uuid'],
            board['adt']['chosen']['string']['owner-systemos-uuid'],
        ]
    meta = json.dumps({
        'seed_user': settings.get('user', ''),
        'seed_templates': seed.user_templates(settings),
        'premounted_uuids': premounted,
    })
    _run_privileged('data', disk, os_image, overlay_tar, meta, log_path=log_path)
    check_volume(disk)
    _run_privileged('verify-data', disk, overlay_tar,
                    log_path=Path(log_path).with_name('Data-verify.log'))


def stage_project(disk, overlay_tar, mounts_file, log_path):
    _run_privileged('project', disk, overlay_tar, log_path=log_path)
    check_volume(disk)
    _run_privileged('verify-project', disk, overlay_tar, mounts_file,
                    log_path=Path(log_path).with_name('Project-verify.log'))


def _rewrite_inventory_prefix(raw_path, dest_path, strip_prefix):
    """Rewrite MACHINV1 record paths by stripping strip_prefix so paths match /image/<label>/..."""
    prefix_bytes = strip_prefix.encode('utf-8', 'surrogateescape')
    with Path(raw_path).open('rb') as src, Path(dest_path).open('wb') as dst:
        magic = src.read(8)
        if magic != b'MACHINV1':
            raise ValueError(f'{raw_path}: incomplete Mach-O inventory')
        dst.write(magic)
        while True:
            hdr = src.read(20)
            if len(hdr) != 20:
                raise ValueError(f'{raw_path}: truncated inventory')
            length, cpu, sub, kind, size = struct.unpack('<5I', hdr)
            if not length:
                dst.write(hdr)
                break
            name = src.read(length)
            blob = src.read(size)
            if len(name) != length or len(blob) != size:
                raise ValueError(f'{raw_path}: truncated inventory record')
            if name.startswith(prefix_bytes):
                name = name[len(prefix_bytes):]
            dst.write(struct.pack('<5I', len(name), cpu, sub, kind, size))
            dst.write(name)
            dst.write(blob)


def _scan_images_local(targets, outputs, scanner, log_path):
    with Path(log_path).open('wb') as log, tempfile.TemporaryDirectory(prefix='erhai-scan-') as tmp:
        tmp = Path(tmp)
        for (image, section, label), out_path in zip(targets, outputs):
            mountpoint = tmp / 'image' / label
            raw_out = tmp / f'{label}.raw.inventory'
            with mount_apfs_image(image, mountpoint, readonly=True, section=section) as mnt:
                with raw_out.open('wb') as out_stream:
                    proc = subprocess.run([str(scanner), str(mnt)], stdout=out_stream, stderr=log)
                if proc.returncode:
                    raise RuntimeError(f'macho-inventory failed on {label} ({proc.returncode}); see {log_path}')
            _rewrite_inventory_prefix(raw_out, out_path, str(tmp))


def scan_images(targets, outputs, scanner, log_path, *, escalate=False):
    """Mount each (image_path, section_or_None, label) read-only and run macho-inventory."""
    if escalate and os.geteuid() != 0:
        spec = json.dumps({
            'targets': [[str(img), list(sec) if sec else None, lbl] for img, sec, lbl in targets],
            'outputs': [str(o) for o in outputs],
            'scanner': str(scanner),
            'log_path': str(log_path),
            'uid': os.getuid(),
            'gid': os.getgid(),
        })
        _run_privileged('scan', spec)
        return
    _scan_images_local(targets, outputs, scanner, log_path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='cmd', required=True)

    p_cryptex = sub.add_parser('cryptex')
    p_cryptex.add_argument('disk', type=Path)
    p_cryptex.add_argument('sys_cryptex', type=Path)
    p_cryptex.add_argument('app_cryptex', type=Path)

    p_sys = sub.add_parser('system')
    p_sys.add_argument('disk', type=Path)
    p_sys.add_argument('os_image', type=Path)
    p_sys.add_argument('overlay_tar', type=Path)

    p_data = sub.add_parser('data')
    p_data.add_argument('disk', type=Path)
    p_data.add_argument('os_image', type=Path)
    p_data.add_argument('overlay_tar', type=Path)
    p_data.add_argument('meta_json')

    p_proj = sub.add_parser('project')
    p_proj.add_argument('disk', type=Path)
    p_proj.add_argument('overlay_tar', type=Path)

    p_vsys = sub.add_parser('verify-system')
    p_vsys.add_argument('disk', type=Path)
    p_vsys.add_argument('os_image', type=Path)
    p_vsys.add_argument('overlay_tar', type=Path)

    p_vdata = sub.add_parser('verify-data')
    p_vdata.add_argument('disk', type=Path)
    p_vdata.add_argument('overlay_tar', type=Path)

    p_vproj = sub.add_parser('verify-project')
    p_vproj.add_argument('disk', type=Path)
    p_vproj.add_argument('overlay_tar', type=Path)
    p_vproj.add_argument('mounts_file')

    p_scan = sub.add_parser('scan')
    p_scan.add_argument('spec_json')

    p_prefs = sub.add_parser('prefs')
    p_prefs.add_argument('os_image', type=Path)
    p_prefs.add_argument('out_json', type=Path)
    p_prefs.add_argument('uid', type=int)
    p_prefs.add_argument('gid', type=int)

    args = parser.parse_args()
    if args.cmd == 'cryptex':
        _stage_cryptex_root(args.disk, args.sys_cryptex, args.app_cryptex)
    elif args.cmd == 'system':
        _stage_system_root(args.disk, args.os_image, args.overlay_tar)
    elif args.cmd == 'data':
        meta = json.loads(args.meta_json)
        _stage_data_root(args.disk, args.os_image, args.overlay_tar,
                         meta['seed_user'], meta['seed_templates'], meta['premounted_uuids'])
    elif args.cmd == 'project':
        _stage_project_root(args.disk, args.overlay_tar)
    elif args.cmd == 'verify-system':
        _verify_system_root(args.disk, args.os_image, args.overlay_tar)
    elif args.cmd == 'verify-data':
        _verify_data_root(args.disk, args.overlay_tar)
    elif args.cmd == 'verify-project':
        _verify_project_root(args.disk, args.overlay_tar, args.mounts_file)
    elif args.cmd == 'scan':
        spec = json.loads(args.spec_json)
        targets = [(Path(img), tuple(sec) if sec else None, lbl) for img, sec, lbl in spec['targets']]
        outputs = [Path(o) for o in spec['outputs']]
        _scan_images_local(targets, outputs, Path(spec['scanner']), Path(spec['log_path']))
        for p in (*outputs, Path(spec['log_path'])):
            if p.exists():
                os.chown(p, spec['uid'], spec['gid'])
    elif args.cmd == 'prefs':
        raw = _read_original_settings(args.os_image)
        encoded = {k: base64.b64encode(v).decode('ascii') for k, v in raw.items()}
        args.out_json.write_text(json.dumps(encoded), encoding='utf-8')
        os.chown(args.out_json, args.uid, args.gid)


if __name__ == '__main__':
    main()
