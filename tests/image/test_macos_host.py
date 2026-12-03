# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Tests for macOS host build support (native APFS, ld-classic bridge, LZFSE, deb extraction)."""
import ctypes
import io
import json
import lzma
from pathlib import Path
import runpy
import socket
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'image'))
sys.path.insert(0, str(REPO / 'tools'))
sys.path.insert(0, str(REPO / 'tools/build-support'))


def _make_ar(members):
    buf = bytearray(b'!<arch>\n')
    for name, data in members:
        header = (f'{name:<16}{0:<12}{0:<6}{0:<6}{100644:<8}{len(data):<10}`\n').encode('ascii')
        assert len(header) == 60
        buf += header + data
        if len(data) & 1:
            buf += b'\n'
    return bytes(buf)


class DebExtractTest(unittest.TestCase):
    def test_extracts_ar_deb_without_dpkg_deb(self):
        import deb_extract
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            tar_buf = io.BytesIO()
            with tarfile.open(fileobj=tar_buf, mode='w') as tar:
                payload = b'erhai-deb-test\n'
                info = tarfile.TarInfo('usr/share/erhai/test.txt')
                info.size = len(payload)
                info.mode = 0o644
                tar.addfile(info, io.BytesIO(payload))
            data_xz = lzma.compress(tar_buf.getvalue())
            deb = tmp / 'sample.deb'
            deb.write_bytes(_make_ar([
                ('debian-binary', b'2.0\n'),
                ('control.tar.xz', lzma.compress(b'')),
                ('data.tar.xz', data_xz),
            ]))
            dest = tmp / 'out'
            from unittest import mock
            with mock.patch.object(deb_extract.shutil, 'which', return_value=None):
                deb_extract.extract(deb, dest)
            self.assertEqual((dest / 'usr/share/erhai/test.txt').read_bytes(), b'erhai-deb-test\n')


class TrustGateVirtioFSTest(unittest.TestCase):
    def test_root_matches_across_darwin_virtiofs_mount(self):
        from unittest import mock
        import trust_gate
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'root.img'
            root.write_bytes(b'SHNGROOT' + b'\x01' * 4088)
            st = trust_gate.root_stat(root)
            header = trust_gate.root_header_sha256(root)
            # Exact stat always matches.
            inv = {'root_stat': st, 'root_platform': 'darwin', 'root_header_sha256': header}
            self.assertTrue(trust_gate.root_matches(inv, root))
            # Simulated VirtioFS mount in a Linux container changes st_dev/st_ino only.
            virtio_stat = [999, 13731, st[2], st[3]]
            with mock.patch.object(trust_gate, 'root_stat', return_value=virtio_stat), \
                 mock.patch.object(trust_gate.sys, 'platform', 'linux'):
                self.assertTrue(trust_gate.root_matches(inv, root))
                # Any size, mtime, header or platform mismatch must still be rejected.
                self.assertFalse(trust_gate.root_matches({**inv, 'root_platform': 'linux'}, root))
                self.assertFalse(trust_gate.root_matches({**inv, 'root_header_sha256': '0' * 64}, root))
                self.assertFalse(trust_gate.root_matches({**inv, 'root_header_sha256': ''}, root))
                self.assertFalse(trust_gate.root_matches({**inv, 'root_stat': [st[0], st[1], st[2] + 1, st[3]]}, root))
                self.assertFalse(trust_gate.root_matches({**inv, 'root_stat': [st[0], st[1], st[2], st[3] + 1]}, root))
            # On darwin itself, synthetic dev/ino differences must never be accepted.
            with mock.patch.object(trust_gate, 'root_stat', return_value=virtio_stat), \
                 mock.patch.object(trust_gate.sys, 'platform', 'darwin'):
                self.assertFalse(trust_gate.root_matches(inv, root))


@unittest.skipUnless(sys.platform == 'darwin', 'macOS host tests')
class MacOSHostSupportTest(unittest.TestCase):
    def test_lzfse_uses_native_libcompression(self):
        import types
        injected = {}
        try:
            import apple_aea
        except ModuleNotFoundError as exc:
            if exc.name != 'cryptography':
                raise
            # Stub cryptography submodules so _Lzfse can be tested before cryptography is installed.
            for mod in (
                'cryptography',
                'cryptography.hazmat',
                'cryptography.hazmat.primitives',
                'cryptography.hazmat.primitives.serialization',
                'cryptography.hazmat.primitives.asymmetric',
                'cryptography.hazmat.primitives.asymmetric.ec',
                'cryptography.hazmat.primitives.ciphers',
                'cryptography.hazmat.primitives.ciphers.aead',
            ):
                injected[mod] = sys.modules.get(mod)
                m = types.ModuleType(mod)
                if mod.endswith('.primitives'):
                    m.serialization = object()
                elif mod.endswith('.asymmetric'):
                    m.ec = object()
                elif mod.endswith('.ciphers'):
                    m.Cipher = m.algorithms = m.modes = object()
                elif mod.endswith('.aead'):
                    m.AESGCM = object()
                sys.modules[mod] = m
            import apple_aea
        try:
            lib = ctypes.CDLL('/usr/lib/libcompression.dylib')
            enc = lib.compression_encode_buffer
            enc.restype = ctypes.c_size_t
            enc.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p,
                            ctypes.c_size_t, ctypes.c_void_p, ctypes.c_int]
            sample = b'OnePlus Pad 2 Pro native macOS build! ' * 512
            out = ctypes.create_string_buffer(len(sample) + 4096)
            packed_len = enc(out, len(out), sample, len(sample), None, 0x801)
            self.assertGreater(packed_len, 0)
            decoder = apple_aea._Lzfse()
            self.assertEqual(decoder(out.raw[:packed_len], len(sample)), sample)
        finally:
            if injected:
                sys.modules.pop('apple_aea', None)
                for mod, old in injected.items():
                    if old is None:
                        sys.modules.pop(mod, None)
                    else:
                        sys.modules[mod] = old

    def test_darling_macos_linker_service_and_auth(self):
        import darling_macos
        if darling_macos.find_ld_classic() is None:
            self.skipTest('ld-classic not installed')
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            out_dir = tmp / 'build'
            proj_dir = tmp / 'project'
            out_dir.mkdir()
            proj_dir.mkdir()
            # Compile a tiny arm64 object file on macOS and link it via the TCP ld-classic service.
            src = proj_dir / 'hello.c'
            src.write_text('int main(void) { return 0; }\n')
            obj = out_dir / 'hello.o'
            subprocess.run(['cc', '-arch', 'arm64', '-c', str(src), '-o', str(obj)], check=True)
            sdk = subprocess.check_output(['xcrun', '--show-sdk-path'], text=True).strip()
            rsp = out_dir / 'objs.rsp'
            rsp.write_text('/build/hello.o\n')
            with darling_macos.linker(out_dir, proj_dir) as link_dir:
                cfg = json.loads((Path(link_dir) / 'tcp.json').read_text())
                # 1. Unauthorized token must be rejected.
                with socket.create_connection(('127.0.0.1', int(cfg['port']))) as conn:
                    conn.sendall((json.dumps(['bad-token', '/build', ['-v']]) + '\n').encode())
                    status, report = json.load(conn.makefile('rb'))
                self.assertNotEqual(status, 0)
                self.assertIn('unauthorized', report)
                # 2. Authorized request links /build/hello.o via @/build/objs.rsp into /build/hello.
                args = ['-arch', 'arm64', '-platform_version', 'macos', '14.0', '14.0',
                        '-syslibroot', sdk, '-e', '_main', '-o', '/build/hello',
                        '@/build/objs.rsp', '-lSystem']
                with socket.create_connection(('127.0.0.1', int(cfg['port']))) as conn:
                    conn.sendall((json.dumps([cfg['token'], '/build', args]) + '\n').encode())
                    status, report = json.load(conn.makefile('rb'))
                self.assertEqual(status, 0, report)
                linked = out_dir / 'hello'
                self.assertTrue(linked.is_file())
                self.assertEqual(linked.read_bytes()[:4], b'\xcf\xfa\xed\xfe')

    def test_apfs_format_check_and_section_scan(self):
        import apfs_macos
        import trust_gate
        target_uuid = '8846FE78-2910-4297-AF97-D59BB6F8FC16'
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            vol = tmp / 'systemos.img'
            with vol.open('wb') as f:
                f.truncate(64 << 20)
            apfs_macos.format_volume(vol, 'SystemOS', target_uuid)
            apfs_macos.check_volume(vol)
            # Embed raw APFS container at 1 MiB offset (SHNGROOT window layout) and scan unprivileged.
            root = tmp / 'root.img'
            raw = vol.read_bytes()
            with root.open('wb') as f:
                f.truncate((1 << 20) + len(raw))
                f.seek(1 << 20)
                f.write(raw)
            scanner = trust_gate.prepare_scanner(tmp / 'work')
            self.assertTrue(scanner.is_file())
            inv_out = tmp / 'SystemOS.inventory'
            apfs_macos.scan_images(
                [(root, (1 << 20, len(raw)), 'SystemOS')],
                [inv_out],
                scanner,
                tmp / 'scan.log',
            )
            records = trust_gate.inventory_records(inv_out)
            self.assertEqual(records, [])

    def test_original_settings_escalates_and_requires_group_plists(self):
        import base64
        from contextlib import contextmanager
        from unittest import mock
        import apfs_macos
        import seed_settings as seed
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            # Missing admin/staff plists must fail loudly instead of silently producing a non-admin account.
            empty_mnt = tmp / 'empty'
            (empty_mnt / 'System/Library/Templates/Data').mkdir(parents=True)

            @contextmanager
            def fake_mount(img, mountpoint, readonly=True, section=None):
                yield empty_mnt

            with mock.patch.object(apfs_macos, 'mount_apfs_image', side_effect=fake_mount):
                with self.assertRaisesRegex(RuntimeError, 'missing required template group plists'):
                    apfs_macos._read_original_settings(tmp / 'os.dmg')

            # Unprivileged original_settings() must escalate via _run_privileged('prefs', ...).
            def fake_priv(cmd, os_img, out_json, uid, gid):
                self.assertEqual(cmd, 'prefs')
                payload = {
                    seed.ADMIN: base64.b64encode(b'admin-bytes').decode('ascii'),
                    seed.STAFF: base64.b64encode(b'staff-bytes').decode('ascii'),
                }
                Path(out_json).write_text(json.dumps(payload), encoding='utf-8')

            with mock.patch.object(apfs_macos.os, 'geteuid', return_value=501), \
                 mock.patch.object(apfs_macos, '_run_privileged', side_effect=fake_priv):
                got = apfs_macos.original_settings(tmp / 'os.dmg')
            self.assertEqual(got[seed.ADMIN], b'admin-bytes')
            self.assertEqual(got[seed.STAFF], b'staff-bytes')


if __name__ == '__main__':
    unittest.main()
