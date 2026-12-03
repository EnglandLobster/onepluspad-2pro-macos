# SPDX-License-Identifier: BSD-2-Clause-Patent
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/installer'))
import video_firmware as video


class VideoFirmwareTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name)
        self.output = self.work / 'esp'
        self.image = self.work / 'vendor.img'
        self.blob = b'fixture firmware'
        self.source = self.work / 'owner.mbn'
        self.source.write_bytes(self.blob)
        pin = patch.dict(video.BOARD, firmware_size=len(self.blob),
                         firmware_sha256=hashlib.sha256(self.blob).hexdigest(),
                         firmware_sha256_extra=[])
        pin.start()
        self.addCleanup(pin.stop)

    def test_accepts_extra_pinned_digest_and_rejects_unlisted(self):
        alt = b'alternate pinned'
        alt_sha = hashlib.sha256(alt).hexdigest()
        self.source.write_bytes(alt)
        with patch.dict(video.BOARD, firmware_sha256_extra=[alt_sha]):
            dest = video.stage(self.source, 'firmware', self.output)
            self.assertEqual(dest.read_bytes(), alt)
            self.source.write_bytes(b'unlisted payload')
            with self.assertRaises(ValueError):
                video.stage(self.source, 'firmware', self.output)

    def test_stages_exact_path_and_preserves_a_valid_copy(self):
        dest = video.stage(self.source, 'firmware', self.output)
        self.assertEqual(dest, (self.output / video.ESP_PATH).resolve())
        self.assertEqual(dest.read_bytes(), self.blob)
        for invalid in (self.blob[:-1], self.blob[::-1]):
            self.source.write_bytes(invalid)
            with self.assertRaises(ValueError):
                video.stage(self.source, 'firmware', self.output)
            self.assertEqual(dest.read_bytes(), self.blob)
            self.assertEqual(list(dest.parent.iterdir()), [dest])

    def test_refuses_repo_and_symlinked_target(self):
        with self.assertRaises(ValueError):
            video.stage(self.source, 'firmware', video.REPO)
        self.output.mkdir()
        (self.output / 'EFI').symlink_to(self.work / 'elsewhere')
        with self.assertRaises(ValueError):
            video.stage(self.source, 'firmware', self.output)

    def test_rejects_unknown_image(self):
        self.image.write_bytes(b'not a filesystem')
        with self.assertRaisesRegex(ValueError, 'raw EROFS or ext4'):
            video.stage(self.image, 'vendor', self.output)
        self.assertFalse(self.output.exists())

    def test_ota_only_extracts_the_vendor_partition(self):
        with patch.object(video.subprocess, 'run') as run, patch.object(video, 'extract_vendor', return_value=self.source) as extract:
            dest = video.stage(self.source, 'ota', self.output)
            (command,), kwargs = run.call_args
            self.assertEqual(command[:4], ['payload-dumper-go', '-p', 'vendor', '-o'])
            self.assertEqual(command[-1], str(self.source.resolve()))
            self.assertTrue(kwargs['check'])
            extract.assert_called_once_with(Path(command[4]) / 'vendor.img', Path(command[4]))
            self.assertEqual(dest.read_bytes(), self.blob)

    def test_extractor_failure_leaves_no_staged_file(self):
        failure = subprocess.CalledProcessError(1, 'payload-dumper-go')
        with patch.object(video.subprocess, 'run', side_effect=failure), self.assertRaises(subprocess.CalledProcessError):
            video.stage(self.source, 'ota', self.output)
        self.assertFalse(self.output.exists())

    @unittest.skipUnless(shutil.which('mkfs.erofs') and shutil.which('fsck.erofs'), 'requires erofs-utils')
    def test_extracts_member_from_erofs_without_altering_image(self):
        source = self.work / 'vendor' / video.STOCK['member']
        source.parent.mkdir(parents=True)
        source.write_bytes(self.blob)
        subprocess.run(['mkfs.erofs', str(self.image), str(self.work / 'vendor')],
                       check=True, capture_output=True)
        image = self.image.read_bytes()
        self.assertEqual(video.stage(self.image, 'vendor', self.output).read_bytes(), self.blob)
        self.assertEqual(self.image.read_bytes(), image)

    @unittest.skipUnless(shutil.which('mke2fs') and shutil.which('debugfs'), 'requires e2fsprogs')
    def test_extracts_member_from_ext4_without_altering_image(self):
        source = self.work / 'vendor' / video.STOCK['member']
        source.parent.mkdir(parents=True)
        source.write_bytes(self.blob)
        subprocess.run(['mke2fs', '-q', '-t', 'ext4', '-d', str(self.work / 'vendor'), str(self.image), '4096'],
                       check=True, capture_output=True)
        image = self.image.read_bytes()
        self.assertEqual(video.stage(self.image, 'vendor', self.output).read_bytes(), self.blob)
        self.assertEqual(self.image.read_bytes(), image)


if __name__ == '__main__':
    unittest.main()
