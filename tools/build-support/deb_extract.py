# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract a Debian .deb archive on hosts without dpkg-deb (e.g. macOS).

A .deb package is a standard GNU/BSD ar archive containing debian-binary,
control.tar.* and data.tar.*. When dpkg-deb is installed (Linux), it is used
directly; otherwise the data.tar.* member is parsed from the ar container and
extracted with tar.
"""
from pathlib import Path
import io
import shutil
import subprocess
import tarfile


def _ar_data_member(path):
    """Return (offset, size, name) of the data.tar.* member in a .deb ar archive."""
    with Path(path).open('rb') as stream:
        if stream.read(8) != b'!<arch>\n':
            raise ValueError(f'{path}: not a Debian ar archive')
        while True:
            header = stream.read(60)
            if not header:
                break
            if len(header) != 60 or header[58:60] != b'`\n':
                raise ValueError(f'{path}: truncated or invalid ar member header')
            name = header[:16].decode('ascii', errors='replace').strip().rstrip('/')
            size = int(header[48:58].decode('ascii').strip())
            offset = stream.tell()
            if name.startswith('data.tar'):
                return offset, size, name
            stream.seek(offset + size + (size & 1))
    raise ValueError(f'{path}: missing data.tar.* member')


def extract(package, destination):
    """Extract the payload of a .deb package into destination."""
    package = Path(package)
    destination = Path(destination)
    destination.mkdir(parents=True, exist_ok=True)
    dpkg_deb = shutil.which('dpkg-deb')
    if dpkg_deb:
        # GNU tar in the amd64 build image can fail to create nested paths
        # under x86 emulation on macOS. Let dpkg decompress the payload.
        payload = subprocess.check_output([dpkg_deb, '--fsys-tarfile', package])
        with tarfile.open(fileobj=io.BytesIO(payload), mode='r:') as archive:
            archive.extractall(destination, filter='data')
        return
    offset, size, name = _ar_data_member(package)
    with package.open('rb') as stream:
        stream.seek(offset)
        payload = stream.read(size)
    if len(payload) != size:
        raise ValueError(f'{package}: truncated {name} member')
    if name.endswith(('.tar', '.tar.gz', '.tar.xz', '.tar.bz2', '.tar.zst')):
        # Use system tar (bsdtar on macOS handles gz, xz, bz2 and zstd natively).
        subprocess.run(['tar', '-xf', '-', '-C', str(destination)], input=payload, check=True)
        return
    with tarfile.open(fileobj=None, name=str(package)) as _:
        raise ValueError(f'{package}: unsupported payload format {name}')
