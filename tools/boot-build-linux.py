#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Rebuild the Ubuntu arm64 Image used by the Erhai coexistence selector."""
import argparse
import concurrent.futures
import fcntl
import hashlib
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
import tomllib
import urllib.request
import zlib

REPO = Path(__file__).resolve().parents[1]
LOCK = REPO / 'pins/linux-build.lock.toml'
PIN = tomllib.loads(LOCK.read_text())
BUILD = runpy.run_path(str(REPO / 'tools/build'))
digest = BUILD['digest']


def checked(path, expected):
    if digest(path) != expected:
        raise ValueError(f'{path}: SHA-256 differs from the build lock')
    return path


def toolchain(inputs, work):
    spec = PIN['toolchain']
    dockerfile = REPO / 'boot/linux/Dockerfile'
    manifest = checked(REPO / spec['debs'], spec['debs_sha256'])
    rows = [line for line in manifest.read_text().splitlines() if line and not line.startswith('#')]
    components = [spec['container'], *rows, *(pin['sha256'] for pin in PIN['archive'])]
    identity = hashlib.sha256(dockerfile.read_bytes() + '\n'.join(components).encode()).hexdigest()
    image = f'erhai-linux-tools:{identity[:20]}'
    if subprocess.run(['docker', 'image', 'inspect', image], stdout=subprocess.DEVNULL,
                      stderr=subprocess.DEVNULL).returncode == 0:
        return image
    ctx = work / 'toolchain'
    debs = ctx / 'debs'
    archives = ctx / 'archives'
    for path in (debs, archives):
        path.mkdir(parents=True, exist_ok=True)

    def stage_deb(line):
        checksum, relative = line.split()
        dst = debs / Path(relative).name
        if dst.is_file() and digest(dst) == checksum:
            return
        source = inputs / dst.name
        if source.is_file():
            shutil.copyfile(checked(source, checksum), dst)
            return
        for mirror in spec['mirrors']:
            try:
                with urllib.request.urlopen(mirror + relative, timeout=45) as stream, dst.open('wb') as out:
                    shutil.copyfileobj(stream, out)
                checked(dst, checksum)
                return
            except (OSError, ValueError) as error:
                last_error = error
        raise RuntimeError(f'Supply {source} ({checksum})') from last_error

    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        list(pool.map(stage_deb, rows))
    for pin in PIN['archive']:
        BUILD['stage_file'](pin, inputs, archives / pin['filename'])
    subprocess.run(['docker', 'build', '--platform', 'linux/amd64', '--network=none',
                    '--build-arg', f'BASE={spec["container"]}', '-t', image, '-f', dockerfile, ctx], check=True)
    return image


def source_tree(inputs, work):
    pin = PIN['source']
    patch = checked(REPO / pin['patch'], pin['patch_sha256']) if pin.get('patch') else None
    local = inputs / 'git/linux'
    repo = local if local.is_dir() else work / 'git'
    if not local.is_dir():
        if not repo.is_dir():
            subprocess.run(['git', 'init', '-q', '--bare', repo], check=True)
        if subprocess.run(['git', '-C', repo, 'cat-file', '-e', pin['commit']], stderr=subprocess.DEVNULL).returncode:
            subprocess.run(['git', '-C', repo, 'fetch', '--depth=1', pin['url'], pin['commit']], check=True)
    tree = subprocess.check_output(['git', '-C', repo, 'rev-parse', pin['commit'] + '^{tree}'], text=True).strip()
    if tree != pin['tree']:
        raise ValueError('Linux source tree differs from its lock')
    src = work / 'src'
    if not src.is_dir():
        with tempfile.TemporaryDirectory(dir=work) as tmp:
            stage = Path(tmp) / 'src'
            stage.mkdir()
            with subprocess.Popen(['git', '-C', repo, 'archive', pin['commit']], stdout=subprocess.PIPE) as process:
                subprocess.run(['tar', '-xf', '-', '-C', stage], stdin=process.stdout, check=True)
                if process.wait():
                    raise RuntimeError('Exporting Linux failed')
            if patch is not None:
                subprocess.run(['patch', '--batch', '-p1', '-i', patch], cwd=stage, check=True)
            stage.rename(src)
    return src


def build_image(inputs, work, released):
    release = PIN['release']
    if PIN['source'].get('patch'):
        checked(REPO / PIN['source']['patch'], PIN['source']['patch_sha256'])
    work.mkdir(parents=True, exist_ok=True)
    image = work / 'Image'
    with (work / 'build.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if image.is_file() and digest(image) == release['image_sha256']:
            return image
        stamp = hashlib.sha256(LOCK.read_bytes()).hexdigest()
        cache = work / stamp[:20]
        cache.mkdir(exist_ok=True)
        obj = cache / 'obj'
        obj.mkdir(exist_ok=True)
        off = released.index(b'IKCFG_ST\x1f\x8b') + 8
        config = zlib.decompress(released[off:], wbits=31)
        if hashlib.sha256(config).hexdigest() != release['config_sha256']:
            raise ValueError('Embedded Ubuntu Linux configuration differs from the build lock')
        if not (obj / '.config').is_file() or (obj / '.config').read_bytes() != config:
            (obj / '.config').write_bytes(config)
        container = toolchain(inputs, cache)
        src = source_tree(inputs, cache)
        env = {'KBUILD_BUILD_TIMESTAMP': release['timestamp'], 'LOCALVERSION': release['localversion'],
               'KERNELRELEASE_EXPECTED': release['kernelrelease'], 'CONFIG_SHA256': release['config_sha256'],
               'GCC_SHA256': PIN['toolchain']['gcc_sha256'], 'SYMVERS_SHA256': release['vmlinux_symvers_sha256']}
        subprocess.run(['docker', 'run', '--rm', '--network=none', '--platform', 'linux/amd64',
                        '--memory', '14g', '--memory-swap', '20g', '--cpus', str(min(8, os.cpu_count() or 1)),
                        '--user', f'{os.getuid()}:{os.getgid()}', '-v', f'{src}:/build/worktrees/kernel-release:ro',
                        '-v', f'{obj}:/build/kernel-release/erhai',
                        '-v', f'{REPO}/boot/linux:/recipe:ro', '-e', 'HOME=/tmp',
                        *[arg for key, val in env.items() for arg in ('-e', f'{key}={val}')],
                        container, 'bash', '/recipe/compile.sh'], check=True)
        result = checked(obj / 'arch/arm64/boot/Image', release['image_sha256'])
        shutil.copyfile(result, work / 'Image.tmp')
        (work / 'Image.tmp').replace(image)
        return image


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--inputs', type=Path, required=True, help='download cache used by tools/build')
    cli.add_argument('--output', type=Path, required=True, help='external work and output directory')
    args = cli.parse_args()
    output = args.output.resolve()
    if output.is_relative_to(REPO):
        cli.error('Build outside the source repository')
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        work = Path(tmp)
        pin = BUILD['PIN']['linux_boot']
        package = work / pin['filename']
        BUILD['stage_file'](pin, args.inputs, package)
        coexist = runpy.run_path(str(REPO / 'tools/boot-build-coexist.py'))
        released, *_ = coexist['linux_inputs'](package, work)
        print(build_image(args.inputs.resolve(), output, released))


if __name__ == '__main__':
    main()
