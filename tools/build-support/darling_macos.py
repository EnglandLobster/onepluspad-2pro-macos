# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the host macOS ld-classic directly for the Linux cross-compiler container.

Replaces the privileged Darling container used on Linux hosts. The container
connects over host.docker.internal to an ephemeral loopback TCP server guarded
by a per-session random token written into the mounted /link-service directory.
"""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import secrets
import shutil
import socketserver
import subprocess
import tempfile
import threading

PATH_PREFIXES = ('', '-F', '-L', '-I', '-o')
CONTAINER_ROOTS = ('/build', '/project')


def find_ld_classic():
    """Return the path to Apple's native ld-classic on macOS, or None."""
    result = subprocess.run(['xcrun', '--find', 'ld-classic'], capture_output=True, text=True)
    if result.returncode == 0 and result.stdout.strip():
        candidate = Path(result.stdout.strip())
        if candidate.is_file():
            return candidate
    for fallback in (
        Path('/Library/Developer/CommandLineTools/usr/bin/ld-classic'),
        Path('/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/ld-classic'),
    ):
        if fallback.is_file():
            return fallback
    return None


def translate_path(value, output, project):
    """Map container /build and /project paths to host paths."""
    mapping = {'/build': str(output), '/project': str(project)}
    for root, host_root in mapping.items():
        if value == root:
            return host_root
        if value.startswith(root + '/'):
            return host_root + value[len(root):]
    return value


def translate_arg(value, output, project, rsp_dir):
    """Translate one ld-classic argument, including @response files."""
    if value.startswith('@'):
        rsp_host = Path(translate_path(value[1:], output, project))
        if rsp_host.is_file():
            raw = rsp_host.read_text(encoding='utf-8', errors='surrogateescape')
            rewritten = []
            for token in raw.splitlines():
                rewritten.append(translate_arg(token, output, project, rsp_dir))
            copy = rsp_dir / f'{secrets.token_hex(8)}.rsp'
            copy.write_text('\n'.join(rewritten) + '\n', encoding='utf-8', errors='surrogateescape')
            return '@' + str(copy)
        return '@' + str(rsp_host)
    for prefix in PATH_PREFIXES:
        if prefix and not value.startswith(prefix):
            continue
        rest = value[len(prefix):]
        translated = translate_path(rest, output, project)
        if translated != rest:
            return prefix + translated
    return value


class _ThreadingTCPServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True


@contextmanager
def linker(output, project):
    """Serve native macOS ld-classic requests for a build container."""
    ld_classic = find_ld_classic()
    if ld_classic is None:
        raise RuntimeError(
            'Apple ld-classic not found; install Xcode Command Line Tools (xcode-select --install)')
    output = Path(output).resolve()
    project = Path(project).resolve()
    token = secrets.token_hex(32)

    class Handler(socketserver.StreamRequestHandler):
        def handle(self):
            try:
                payload = json.loads(self.rfile.readline())
                if not isinstance(payload, list) or len(payload) != 3:
                    result = [1, 'ld-classic: invalid request\n']
                else:
                    req_token, cwd, args = payload
                    if not isinstance(req_token, str) or not secrets.compare_digest(req_token, token):
                        result = [1, 'ld-classic: unauthorized request\n']
                    else:
                        host_cwd = translate_path(cwd, output, project)
                        with tempfile.TemporaryDirectory(prefix='erhai-rsp-') as rsp_tmp:
                            host_args = [translate_arg(a, output, project, Path(rsp_tmp)) for a in args]
                            process = subprocess.run(
                                [str(ld_classic), *host_args],
                                cwd=host_cwd,
                                text=True,
                                stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT,
                            )
                            result = [process.returncode, process.stdout]
            except Exception as exc:
                result = [1, f'ld-classic: {exc}\n']
            self.wfile.write(json.dumps(result).encode())

    server = _ThreadingTCPServer(('127.0.0.1', 0), Handler)
    port = server.server_address[1]
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        with tempfile.TemporaryDirectory(prefix='erhai-ld-') as directory:
            config = Path(directory) / 'tcp.json'
            fd = os.open(config, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with os.fdopen(fd, 'w', encoding='utf-8') as stream:
                json.dump({'port': port, 'token': token}, stream)
            yield directory
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
