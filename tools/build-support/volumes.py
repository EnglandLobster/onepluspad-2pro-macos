#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the OS/SystemOS root container, the packed APFS Data and the packed project image on Linux."""
import errno
import hashlib
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import tomllib

REPO = Path(__file__).resolve().parents[2]
IMAGE = REPO / 'image'
COMPONENTS = {'OS', 'Cryptex1,SystemOS', 'Cryptex1,AppOS', 'StaticTrustCache',
              'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache'}


def stage_encrypted(source, target, member):
    archive = source / member['file']
    saved = target / member['file']
    if archive.is_file() and not (saved.is_file() and not saved.is_symlink() and saved.samefile(archive)):
        with tempfile.TemporaryDirectory(dir=target) as temp:
            staged = Path(temp) / archive.name
            try:
                os.link(archive.resolve(), staged)
            except OSError as error:
                if error.errno not in (errno.EXDEV, errno.EPERM, errno.EACCES, errno.EOPNOTSUPP, errno.EMLINK):
                    raise
                shutil.copyfile(archive, staged)
            os.replace(staged, saved)
    key = Path('keys') / (member['file'] + '.fcs.pem')
    if (source / key).is_file():
        pem = (source / key).read_bytes()
        if hashlib.sha256(pem).hexdigest() != member['fcs_key_sha256']:
            raise ValueError(f'Wrong FCS key digest: {source / key}')
        (target / key.parent).mkdir(exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=target / key.parent, delete=False) as tmp:
            tmp.write(pem)
        os.replace(tmp.name, target / key)


def prepare_guest(work, inputs, guest):
    base = work / 'tools'
    base.mkdir(exist_ok=True)
    root = base / ('guest-' + guest['release'])
    if root.is_dir():
        return root
    stage_file = runpy.run_path(str(REPO / 'tools/build'))['stage_file']
    with tempfile.TemporaryDirectory(dir=base) as temp:
        extracted = Path(temp) / 'root'
        for pin in guest['debs']:
            deb = Path(temp) / pin['filename']
            try:
                stage_file(pin, inputs, deb)
            except SystemExit:
                if (inputs / pin['filename']).is_file():
                    raise
                print(f"Trying Ubuntu's Launchpad copy of {pin['filename']}", file=sys.stderr)
                stage_file(dict(pin, url=pin['mirror']), inputs, deb)
            subprocess.run(['dpkg-deb', '-x', deb, extracted], check=True)
        try:
            extracted.rename(root)
        except OSError as error:
            if error.errno not in (errno.EEXIST, errno.ENOTEMPTY) or not root.is_dir():
                raise
    return root


def build(output, inputs, recipe, size):
    """size: the Data capacity in MiB, or a function of the assembled root.img that returns it."""
    source_lock = REPO / 'pins/apple.lock.toml'
    lock = tomllib.loads(source_lock.read_text())
    build_pin = tomllib.loads((REPO / 'pins/kernel-build.lock.toml').read_text())
    version = build_pin['desktop_collection']['build']
    work = output / 'volumes'
    work.mkdir(parents=True, exist_ok=True)
    cache = work / 'apple' / version
    cache.mkdir(parents=True, exist_ok=True)
    # fetch-inputs records verified digests. Keep that mutable state beside the output.
    fetch_lock = work / 'apple.lock.toml'
    shutil.copyfile(source_lock, fetch_lock)
    images = {}
    for m in lock['member']:
        if m['source'] != version or m['component'] not in COMPONENTS:
            continue
        name = m.get('plain', m['file'])
        local = inputs / 'apple' / version / name
        if (cache / name).is_file():
            pass
        elif local.is_file():
            (cache / name).symlink_to(local.resolve())
        else:
            if m.get('plain'):
                stage_encrypted(inputs / 'apple' / version, cache, m)
            subprocess.run([sys.executable, REPO / 'tools/fetch-inputs.py', 'fetch', '--lock', fetch_lock, '--cache', cache.parent,
                            '--source', version, '--only', m['file']], check=True)
        path = cache / name
        with path.open('rb') as stream:
            if hashlib.file_digest(stream, 'sha256').hexdigest() != m.get('plain_sha256', m['sha256']):
                raise ValueError(f'Wrong {name} digest; supply the pinned input at {local}')
        images[m['component']] = path
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1')
    tools = tomllib.loads((REPO / 'pins/image-tools.lock.toml').read_text())
    for name in ('apfsprogs', 'linux-apfs-rw'):
        pin = tools[name]
        archive = inputs / (name + '-' + pin['commit'][:8] + '.tar.gz')
        if archive.is_file():
            env[pin['archive_env']] = str(archive)
    for volume in ('SystemOS', 'Data', 'Project'):
        if volume == 'Data':
            # The root comes first: an install layout derives the Data capacity from its length.
            if not all((work / name).is_file() for name in ('root.img', 'root.json')):
                subprocess.run([sys.executable, IMAGE / 'assemble_root.py', images['OS'], work / 'systemos.img', work],
                               check=True, env=env)
            mib = size(work / 'root.img') if callable(size) else size
            if (work / 'data.img').is_file() and (work / 'data.img').stat().st_size != mib << 20:
                for stale in ('data.img', 'scratch-data.img'):
                    (work / stale).unlink(missing_ok=True)
        finished = {'SystemOS': ['systemos.img'], 'Data': ['data.img', 'scratch-data.img'],
                    'Project': ['project.img', 'scratch-project.img']}[volume]
        if all((work / name).is_file() for name in finished) or (volume == 'Project' and not recipe):
            continue
        if sys.platform != 'darwin':
            env['APFS_GUEST_ROOT'] = str(prepare_guest(work, inputs, tools['guest']))
        command = [sys.executable, IMAGE / 'build_volumes.py', volume, cache, work]
        if recipe:
            command += ['--recipe', recipe.resolve()]
        if volume == 'Data':
            command += ['--size-mib', str(mib)]
        subprocess.run(command, check=True, env=env)
    if not (work / 'apple.trustcache').is_file():
        subprocess.run([sys.executable, IMAGE / 'apple_trust.py', cache, work / 'apple.trustcache'],
                       check=True, env=env)
    print(f'{work / "root.img"}\n{work / "scratch-data.img"}\n{work / "apple.trustcache"}')
    if (work / 'scratch-project.img').is_file():
        print(work / 'scratch-project.img')
