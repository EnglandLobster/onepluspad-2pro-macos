# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-mainline
# 0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf, tools/install.py (adapted workflow).
"""Standalone host installation, upgrade and recovery transactions."""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import runpy
import shlex
import shutil
import sys
import tarfile
import tempfile
import time
import uuid
from dataclasses import asdict, replace

from layout import CFG, GIB, SECTOR, TYPES, Partition, Table, commands, need, parse, plan, show, validate
import identity
import sensors
import video_firmware
from sparse import encode, empty_overlay, logical_size
from transport import Fastboot, Serial, preflight, quote

TRIPLET = ('boot_a', 'init_boot_a', 'vendor_boot_a')
MEMORY_RULES = Path(__file__).resolve().parents[1] / 'erhai-memory.py'
COMPOSER = Path(__file__).resolve().parents[2] / 'boot/select/compose-coexist'


def digest(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def save_json(path, obj):
    with Path(path).open('x') as stream:
        json.dump(obj, stream, indent=2)
        stream.write('\n')
        stream.flush()
        os.fsync(stream.fileno())


def memory_identity(record):
    """SHA-256 of the RAM layout that tools/erhai-memory.py derives from a memory map (the record its extract()
    returns for a live device tree, or the erhai-memory.json saved from one): the DDR banks, the main range, the
    holes in it and the low runs outside it, which a build compiles into its firmware and device tree."""
    layout = runpy.run_path(str(MEMORY_RULES))['physical_layout'](record['banks'], record['granted'], record['reserved'])
    fields = {name: layout[name] for name in ('banks', 'main', 'excluded', 'outside')}
    return hashlib.sha256(json.dumps(fields, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def entry_differs(live, entry_file):
    """Whether a boot_a image that is a coexistence entry composed on the tablet carries another selector or BootShim
    than the bundle's macOS entry file; None when boot_a is not such an entry."""
    composer = runpy.run_path(str(COMPOSER))
    parts = composer['read_v2'](live)
    linux = parts and composer['split_kernel'](parts['kernel'])
    if not linux:
        return None
    entry = composer['read_entry'](entry_file)
    return composer['compose_kernel'](linux, entry['selector'], entry['shim']) != parts['kernel']


class Installer:
    def __init__(self, args, fastboot=None, serial=None):
        self.args = args
        self.fb = fastboot or Fastboot(args.serial, args.fastboot)
        self.channel = serial
        self.work = args.work.resolve()
        self.bundle = args.bundle.resolve() if args.bundle else None
        self.manifest = json.loads((self.bundle / 'install.json').read_text()) if self.bundle else None
        # update writes only boot_a and the ESP: --execute; --erase-android remains its alias.
        self.apply = args.erase_android or args.execute
        self.verified = set()

    def file(self, role):
        entry = self.manifest['files'][role]
        path = self.bundle / entry['name']
        need(path.is_file(), f'Missing {role}: {path}')
        need(path.stat().st_size == entry['bytes'], f'{role} file size differs')
        return path

    def verify_files(self, roles):
        for role in roles:
            if role not in self.verified:
                need(digest(self.file(role)) == self.manifest['files'][role]['sha256'], f'{role} digest differs')
                self.verified.add(role)

    def connect(self):
        need(self.fb.variable('current-slot') == 'a', 'Only active slot A is supported')
        need(self.fb.variable('is-userspace') == 'no', 'Use bootloader fastboot, not fastbootd')
        need(self.fb.variable('unlocked').lower() in ('yes', 'true'), 'Unlock the tablet before installation')
        if not self.args.installer_image:
            self.verify_files(['installer'])
        image = self.args.installer_image or self.file('installer')
        if self.channel is None:
            preflight()
        self.fb.run('boot', image)
        if self.channel is None:
            self.channel = Serial(self.args.port)
        raw = self.channel.run('installer-device inspect')
        model = re.search(r'^MODEL=(.*)$', raw, re.M)
        cmdline = re.search(r'^CMDLINE=(.*)$', raw, re.M)
        need(model and (model[1] == 'OnePlus Pad 2 Pro' or ',erhai-' in model[1]), 'Wrong tablet model')
        need(cmdline is not None, 'Missing bootloader identity')
        words = cmdline[1].split()
        need('oplusboot.prjname=' + CFG['project_id'] in words, 'Wrong board project ID')
        need(any(s in words for s in ('oplusboot.serialno=' + self.args.serial, 'androidboot.serialno=' + self.args.serial)),
             'Serial port belongs to a different tablet')
        need('rdinit=/init' in words and 'erhai.installer=1' in words, 'Not running the RAM installer')
        mounts = raw.partition('\nMOUNTS\n')[2]
        need(not re.search(r'^/dev/(?:sd|disk/)', mounts, re.M), 'A storage filesystem is already mounted')
        self.raw = raw
        self.table = parse(raw)
        self.existing = validate(self.table)
        show(self.table)

    def inspect(self):
        if self.args.memory_output:
            save_json(self.args.memory_output, self.live_memory())
            print('Saved board memory grant: ' + str(self.args.memory_output))

    def live_memory(self):
        """This tablet's memory map, extracted from its live device tree."""
        with tempfile.TemporaryDirectory() as temporary:
            fdt = Path(temporary) / 'live.dtb'
            self.channel.download('/sys/firmware/fdt', fdt)
            return runpy.run_path(str(MEMORY_RULES))['extract'](fdt)

    def check_memory(self):
        """The bundle's firmware and device tree carry the memory map it was built with; on a tablet with another
        map (12 GB and 16 GB models, or a map copied from someone else's inputs) macOS would fail at the first
        start after the disk was erased. Read-only, before anything is written."""
        expected = self.manifest.get('memory_sha256')
        need(expected, 'This bundle does not record the memory map it was built for; rebuild it')
        need(memory_identity(self.live_memory()) == expected,
             'This bundle was built for a different memory map than this tablet\'s (memory_sha256); nothing was '
             'written. Remove erhai-memory.json from the build\'s inputs directory and build the bundle again with '
             '--serial, which reads this tablet\'s map')

    def preview(self, command):
        print('PLAN ' + command, flush=True)

    def boot_info(self):
        text = self.channel.run('installer-device boot-info')
        result = {}
        for name in TRIPLET:
            size = re.search(r'^' + name + r' (\d+)$', text, re.M)
            sha = re.search(r'^([a-f0-9]{64})\s+/dev/disk/by-partlabel/' + name + r'$', text, re.M)
            need(size and sha, f'Missing full-partition identity for {name}')
            result[name] = {'bytes': int(size[1]), 'sha256': sha[1]}
        return result

    def backup(self, info):
        # New directory only: failed runs never overwrite a known recovery set.
        backup = self.work / 'backup'
        need(not backup.exists(), 'Backup already exists; choose a new --work directory and retain the old backup')
        backup.mkdir(parents=True)
        self.channel.run('sgdisk --backup=/run/gpt.bin ' + CFG['disk'])
        self.channel.download('/run/gpt.bin', backup / 'gpt.bin')
        need(digest(backup / 'gpt.bin') == self.channel.run('sha256sum /run/gpt.bin').split()[0],
             'GPT backup transfer mismatch; refusing writes')
        (backup / 'table.txt').write_text(self.raw)
        current = backup / 'current'
        current.mkdir()
        for name in TRIPLET:
            path = current / (name + '.img')
            self.channel.download('/dev/disk/by-partlabel/' + name, path)
            need(path.stat().st_size == info[name]['bytes'] and digest(path) == info[name]['sha256'],
                 f'Incomplete {name} backup; refusing writes')
        android = backup / 'android'
        android.mkdir()
        android_info = {}
        if self.args.android_backup:
            source = 'host-archive'
            for name in TRIPLET:
                original = self.args.android_backup / (name + '.img')
                need(original.is_file() and original.stat().st_size == info[name]['bytes'],
                     f'Supply a full original {name}.img in --android-backup')
                shutil.copyfile(original, android / original.name)
        elif self.existing == 'stock':
            # A stock GPT alone does not prove a stock boot. Refuse the known
            # mainline marker; an explicitly supplied archive covers custom boot.
            with (current / 'boot_a.img').open('rb') as stream:
                head = stream.read(4096)
            # An earlier run parks the RAM installer in boot_a before it changes the table; if it stopped in between,
            # the table is still stock and boot_a is not Android's.
            need(b'erhai.installer=1' not in head,
                 'boot_a holds the RAM installer that an earlier installation put there before it stopped; it is not '
                 'the original Android boot. Run again with that installation\'s Android backup, '
                 '--android-backup EARLIER_WORK/backup/android, or first flash EARLIER_WORK/backup/current/boot_a.img '
                 'to boot_a')
            need(b'erhai.boot=mainline' not in head, 'Current boot is Linux; supply --android-backup')
            source = 'current-stock-layout'
            for name in TRIPLET:
                os.link(current / (name + '.img'), android / (name + '.img'))
        elif any(p.name == 'linux_rootfs' for p in self.table.parts):
            source = 'erhai-switch-android-archive'
            self.channel.run('installer-device android-archive')
            try:
                for name in TRIPLET:
                    remote = '/run/linux/var/lib/erhai/switch/android/' + name.removesuffix('_a') + '.img'
                    path = android / (name + '.img')
                    self.channel.download(remote, path)
                    expected = self.channel.run('sha256sum ' + quote(remote)).split()[0]
                    need(path.stat().st_size == info[name]['bytes'] and digest(path) == expected,
                         f'Incomplete original {name} backup')
            finally:
                self.channel.run('umount /run/linux')
        else:
            raise ValueError('Reinstallation needs the original --android-backup triplet')
        for name in TRIPLET:
            path = android / (name + '.img')
            android_info[name] = {'bytes': path.stat().st_size, 'sha256': digest(path)}
        save_json(backup / 'backup.json', dict(serial=self.args.serial, disk_guid=self.table.guid,
                  table_sha256=digest(backup / 'table.txt'), gpt_sha256=digest(backup / 'gpt.bin'),
                  current=info, android=android_info, android_source=source))
        return backup

    def validate_bundle(self):
        need(self.manifest and self.manifest.get('format') == 1, 'Expected installer bundle format 1')
        need(self.manifest['data_bytes'] > 0, 'Invalid logical Data size')
        need(logical_size(self.file('root')) == self.manifest['root_bytes'], 'Root logical size differs')
        need(self.file('esp').stat().st_size == GIB, 'Expected a 1 GiB ESP')

    def install(self):
        self.validate_bundle()
        self.check_memory()
        need(self.manifest.get('layout', self.args.layout) == self.args.layout,
             'Bundle was built for a different layout')
        new = plan(self.table, self.args.layout, self.manifest['root_bytes'], self.manifest['data_bytes'])
        print('Proposed layout (all Android, Linux and macOS user data will be lost):')
        show(new)
        new.parts = [replace(p, guid=str(uuid.uuid4()).upper()) if not p.guid else p for p in new.parts]
        cmd = commands(self.table, new)
        boot_roles = ['boot_macos'] if self.args.layout == 'macos' else []
        if self.args.layout == 'dual':
            self.linux_next()
        self.preview('installer-device boot-info')
        self.preview_sensor_read()
        self.preview('sgdisk --backup=/run/gpt.bin ' + CFG['disk'])
        self.preview('download /run/gpt.bin -> ' + str(self.work / 'backup/gpt.bin'))
        self.preview('sha256sum /run/gpt.bin')
        for name in TRIPLET:
            self.preview('download /dev/disk/by-partlabel/' + name + ' -> ' +
                         str(self.work / 'backup/current' / (name + '.img')))
        if self.args.android_backup:
            self.preview('copy original host Android triplet -> ' + str(self.work / 'backup/android'))
        elif self.existing == 'stock':
            self.preview('retain current stock triplet -> ' + str(self.work / 'backup/android'))
        elif any(p.name == 'linux_rootfs' for p in self.table.parts):
            self.preview('installer-device android-archive')
            for name in TRIPLET:
                remote = '/run/linux/var/lib/erhai/switch/android/' + name.removesuffix('_a') + '.img'
                self.preview('download ' + remote + ' -> ' + str(self.work / 'backup/android' / (name + '.img')))
                self.preview('sha256sum ' + remote)
            self.preview('umount /run/linux')
        self.preview('sync; reboot-bootloader; fastboot flash boot_a installer.img; fastboot boot installer.img; '
                     'sha256sum /dev/disk/by-partlabel/boot_a')
        self.preview('installer-device inspect')
        self.preview('blockdev --setrw ' + CFG['disk'])
        self.preview(shlex.join(cmd))
        self.preview('sgdisk --verify ' + CFG['disk'])
        self.preview('installer-device inspect')
        self.preview('sync; reboot-bootloader')
        for part in new.parts[14:]:
            self.preview(shlex.join([*self.fb.base, 'getvar', 'partition-size:' + part.name]))
        for name in ('userdata', 'metadata'):
            self.preview(shlex.join([*self.fb.base, 'erase', name]))
        for name, file in [('macos_esp', self.work / 'esp.sparse'), ('macos_root', self.file('root')),
                           ('macos_data', self.work / 'data-init.sparse')]:
            self.preview(shlex.join([*self.fb.base, '-S', '256M', 'flash', name, str(file)]))
        self.preview_device_files(new)
        if self.args.layout == 'macos':
            self.preview(shlex.join([*self.fb.base, '-S', '256M', 'flash', 'boot_a', str(self.file('boot_macos'))]))
        if not self.apply:
            print('Read-only plan. Add --erase-android to execute this destructive installation.')
            return
        self.verify_files(['root', 'esp', *boot_roles])
        live_sizes = self.boot_info()
        need(all(self.file(role).stat().st_size == live_sizes['boot_a']['bytes'] for role in boot_roles),
             'Sealed boot image must fill the boot_a partition')
        self.work.mkdir(parents=True, exist_ok=True)
        # Prepare host images before touching the GPT or erasing any partition.
        encode(self.file('esp'), self.work / 'esp.sparse', first_lba=new.part('macos_esp').first)
        empty_overlay(self.work / 'data-init.sparse', new.part('macos_data').size, self.manifest['data_bytes'])
        # Read-only, before any write. Without a pack the installation goes on; only the sensors stay off.
        self.sensor_pack()
        self.identity_file()
        self.backup(live_sizes)
        self.state = dict(serial=self.args.serial, layout=self.args.layout,
                          manifest_sha256=digest(self.bundle / 'install.json'),
                          table=asdict(new), completed=[])
        self.save_state()
        self.channel.reboot_bootloader()
        need(self.fb.variable('current-slot') == 'a', 'Active slot changed')
        original = self.table
        self.park_boot()
        # Compare the complete live GPT after potentially long backup transfers.
        need(parse(self.channel.run('installer-device inspect')) == original, 'GPT changed since planning')
        self.channel.run('blockdev --setrw ' + CFG['disk'])
        self.channel.run(shlex.join(cmd))
        checked = self.channel.run('sgdisk --verify ' + CFG['disk'])
        need('No problems found' in checked, 'GPT verification failed; keep backup and stop')
        actual = parse(self.channel.run('installer-device inspect'))
        need(actual == new, 'Written GPT differs from plan')
        self.finish_install(new)

    def reconnect(self):
        self.channel.close()
        self.channel = None
        self.connect()

    def park_boot(self):
        """Put the sealed RAM installer in boot_a before the table changes, then start it again.
        An old system left in boot_a would start after any reset on partitions the new table re-points;
        an erased boot_a is no way out either, as this bootloader then refuses `fastboot boot` (Load
        Error). A reset now starts the read-only RAM installer, whose session ends in fastboot."""
        image = self.args.installer_image or self.file('installer')
        with image.open('rb') as stream:
            stream.seek(-64, os.SEEK_END)
            sealed = stream.read(4) == b'AVBf'
        need(sealed and image.stat().st_size == int(self.fb.variable('partition-size:boot_a'), 16),
             'The RAM installer image must be AVB sealed to fill boot_a')
        self.fb.flash('boot_a', image)
        self.reconnect()
        text = self.channel.run('sha256sum /dev/disk/by-partlabel/boot_a')
        need(text.split()[:1] == [digest(image)], 'boot_a does not hold the RAM installer; the GPT is unchanged, stop')

    def save_state(self):
        path = self.work / 'install-state.json'
        temporary = path.with_suffix('.tmp')
        with temporary.open('w') as stream:
            json.dump(self.state, stream, indent=2)
            stream.flush()
            os.fsync(stream.fileno())
        temporary.replace(path)
        fd = os.open(self.work, os.O_RDONLY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)

    def resume(self):
        self.validate_bundle()
        self.state = json.loads((self.work / 'install-state.json').read_text())
        need(self.state['serial'] == self.args.serial and
             self.state['manifest_sha256'] == digest(self.bundle / 'install.json'),
             'Resume requires the original tablet and bundle')
        self.args.layout = self.state['layout']
        saved = self.state['table']
        new = Table(saved['sectors'], saved['last'], saved['guid'],
                    [Partition(**p) for p in saved['parts']])
        need(self.table == new, 'Live GPT differs from saved plan; restore GPT before continuing')
        need('No problems found' in self.channel.run('sgdisk --verify ' + CFG['disk']),
             'Live GPT is invalid')
        show(new)
        if not self.apply:
            print('Read-only resume plan. Add --erase-android to finish installation.')
            return
        self.verify_files(['root', 'esp', *(['boot_macos'] if self.args.layout == 'macos' else [])])
        encode(self.file('esp'), self.work / 'esp.sparse', first_lba=new.part('macos_esp').first)
        empty_overlay(self.work / 'data-init.sparse', new.part('macos_data').size, self.manifest['data_bytes'])
        if 'device-files:macos_esp' not in self.state['completed'] and not (self.work / 'sensors/erhai-sensors.pack').is_file():
            self.sensor_pack()
        self.finish_install(new)

    def preview_sensor_read(self):
        self.preview('installer-device sensors')
        self.preview('download /run/sensors/persist.tar -> ' + str(self.work / 'sensors/persist.tar'))
        self.preview('sha256sum /run/sensors/persist.tar')
        self.preview('make-erhai-sensor-pack.py -> ' + str(self.work / 'sensors/erhai-sensors.pack'))

    def sensor_pack(self):
        """This tablet's sensor pack, built on the host from its persist registry and SoC identity; the RAM
        environment mounts persist read-only and ends the read within its own deadline. None, with a warning,
        when the pack cannot be built: macOS still installs and runs, without automatic brightness and rotation."""
        stage = self.work / 'sensors'
        try:
            text = self.channel.run('installer-device sensors', timeout=120)
            shutil.rmtree(stage, ignore_errors=True)
            stage.mkdir(parents=True)
            self.channel.download('/run/sensors/persist.tar', stage / 'persist.tar')
            need(digest(stage / 'persist.tar') == self.channel.run('sha256sum /run/sensors/persist.tar').split()[0],
                 'Sensor registry transfer mismatch')
            return sensors.build(text, stage)
        except (RuntimeError, ValueError, tarfile.TarError) as error:
            shutil.rmtree(stage, ignore_errors=True)
            print('WARNING No sensor pack was built: ' + ' '.join(str(error).split()), flush=True)
            print('WARNING macOS works without it, but automatic brightness and automatic rotation stay off. '
                  'To add it later, run update with this bundle; it builds the pack when the ESP has none:', flush=True)
            print('WARNING   ' + shlex.join(['python3', 'tools/install', 'update', '--serial', self.args.serial,
                                           '--bundle', str(self.bundle), '--work', '/path/to/new-private-work',
                                           '--execute']), flush=True)
            return None

    def identity_file(self, directory=None):
        """The identity this run writes to the ESP (tools/installer/identity.py), generated once on the host and kept:
        in --work/identity for an installation, in the run's backup directory for an update."""
        path = (directory or self.work / 'identity') / 'IDENTITY.BIN'
        if not path.is_file():
            path.parent.mkdir(parents=True, exist_ok=True)
            with path.open('xb') as stream:
                stream.write(identity.generate())
                stream.flush()
                os.fsync(stream.fileno())
        return path

    def device_files(self):
        """This tablet's own ESP files, as (host file, ESP path): its identity, and its sensor pack when one was built."""
        pack = self.work / 'sensors/erhai-sensors.pack'
        return [(self.identity_file(), identity.FILE)] + ([(pack, sensors.PACK)] if pack.is_file() else [])

    def preview_device_files(self, table):
        esp = CFG['disk'] + str(table.part('macos_esp').number)
        files = [(self.work / 'identity/IDENTITY.BIN', identity.FILE),
                 (str(self.work / 'sensors/erhai-sensors.pack') + ' (when built)', sensors.PACK)]
        self.preview('fastboot boot installer.img')
        for local, target in files:
            staged = '/run/' + PurePosixPath(target).name
            self.preview(f'upload {local} -> {staged}; sha256sum {staged}')
        self.preview(f'blockdev --setrw {CFG["disk"]}; mount -t vfat -o rw {esp} /run/esp')
        for _, target in files:
            path = '/run/esp/' + target
            self.preview(f'cp /run/{PurePosixPath(target).name} {path}.NEW && sync && mv {path}.NEW {path} && sync; '
                         f'sha256sum {path}')
        self.preview('umount /run/esp; sync; reboot-bootloader')

    def write_device_files(self, table):
        """Add this tablet's files to the freshly written ESP from the RAM installer, which boot_a still holds."""
        self.reconnect()
        self.install_files(self.device_files(), CFG['disk'] + str(table.part('macos_esp').number))
        self.channel.reboot_bootloader()
        need(self.fb.variable('current-slot') == 'a', 'Active slot changed')

    def install_files(self, files, esp):
        """Write (host file, ESP path) pairs from the RAM installer: each file is staged in RAM and checked before the
        ESP becomes writable, then copied beside its target as .NEW, synced, renamed over it and read back."""
        for local, target in files:
            staged = '/run/' + PurePosixPath(target).name
            self.channel.upload(local, staged)
            need(self.channel.run('sha256sum ' + staged).split()[0] == digest(local), f'{target} transfer mismatch')
        self.channel.run('blockdev --setrw ' + CFG['disk'])
        self.channel.run(f'mkdir -p /run/esp; mount -t vfat -o rw {esp} /run/esp')
        try:
            for local, target in files:
                path = '/run/esp/' + target
                if PurePosixPath(target).parent != PurePosixPath('EFI/DARWIN'):
                    self.channel.run(f'mkdir -p {PurePosixPath(path).parent}')
                self.channel.run(f'cp /run/{PurePosixPath(target).name} {path}.NEW && sync')
                need(self.channel.run('sha256sum ' + path + '.NEW').split()[0] == digest(local),
                     f'{target}.NEW readback mismatch')
                self.channel.run(f'mv {path}.NEW {path} && sync')
                need(self.channel.run('sha256sum ' + path).split()[0] == digest(local), f'{target} readback mismatch')
        finally:
            self.channel.run('if grep -q " /run/esp " /proc/mounts; then umount /run/esp; fi')

    def finish_install(self, new):
        self.channel.reboot_bootloader()
        need(self.fb.variable('current-slot') == 'a', 'Active slot changed')
        for part in new.parts[14:]:
            size = int(self.fb.variable('partition-size:' + part.name), 16)
            need(size == part.size, f'Fastboot has stale geometry for {part.name}')
        actions = [('erase', name, None) for name in ('userdata', 'metadata')]
        actions += [('flash', name, file) for name, file in [
            ('macos_esp', self.work / 'esp.sparse'), ('macos_root', self.file('root')),
            ('macos_data', self.work / 'data-init.sparse')]]
        # The identity always, the sensor pack when it was built: one RAM session for both.
        actions.append(('device-files', 'macos_esp', None))
        if self.args.layout == 'macos':
            actions.append(('flash', 'boot_a', self.file('boot_macos')))
        for operation, name, file in actions:
            key = operation + ':' + name
            if key in self.state['completed']:
                continue
            if operation == 'erase':
                self.fb.run('erase', name)
            elif operation == 'device-files':
                self.write_device_files(new)
            else:
                self.fb.flash(name, file)
            self.state['completed'].append(key)
            self.save_state()
        print('Installation written. Keep the complete host backup.')
        if self.args.layout == 'dual':
            print('boot_a holds the RAM installer: until Linux is installed, a reset starts it and it returns to fastboot.')
            self.linux_next()
        else:
            self.fb.run('reboot')

    def linux_next(self):
        print('Linux partitions are empty. Install Linux using its own installer before booting the selector.')
        prefix = 'python3 /path/to/onepluspad-2pro-mainline/tools/install.py'
        base = prefix + ' --serial ' + quote(self.args.serial) + ' --work /path/to/linux-install'
        print('NEXT Restore the saved original Android triplet to boot Android for the Linux installer:')
        for name in TRIPLET:
            print(shlex.join([*self.fb.base, 'flash', name, str(self.work / 'backup/android' / (name + '.img'))]))
        print(shlex.join([*self.fb.base, 'reboot']))
        print(base + ' --phase backup')
        print(base + ' --phase prepare --rootfs /path/to/rootfs.squashfs')
        print(base + ' --phase install --erase-linux')
        print('Once Ubuntu has started, install the macOS entry in it; see step 3 of Dual boot in docs/INSTALL.en.md:')
        print('sudo boot/select/launcher/install /path/to/' + self.file('entry').name)

    def installed_version(self):
        need(all(any(p.name == name and p.kind == kind for p in self.table.parts)
                 for name, kind in TYPES.items() if name.startswith('macos_')), 'Missing typed macOS partitions')
        text = self.channel.run('installer-device version')
        print('Installed VERSION: ' + text)
        print('Candidate VERSION: ' + self.manifest['version'])
        try:
            installed = json.loads(text)
        except json.JSONDecodeError:
            return None
        if self.manifest.get('project_sha256'):
            # BOOT.BIN carries the project's components with the kernel collection and the trust cache for them.
            before = installed.get('project_sha256') if isinstance(installed, dict) else None
            print('Project image: ' + (before or 'none (components in the Data volume; the image takes their place)') +
                  ' -> ' + self.manifest['project_sha256'])
        return installed

    def update(self):
        self.validate_bundle()
        self.check_memory()
        installed = self.installed_version()
        esp_device = CFG['disk'] + str(self.table.part('macos_esp').number)
        # In the dual layout boot_a belongs to erhai-switch in Ubuntu, which writes the entry the tablet composes;
        # update reads it only to compare the entry's macOS half with this bundle's.
        dual = any(p.name == 'linux_rootfs' for p in self.table.parts)
        info = self.boot_info()
        boot_changes = not dual and info['boot_a']['sha256'] != self.manifest['files']['boot_macos']['sha256']
        # One directory per run, so the same --work serves every later upgrade and each run keeps its own backup.
        backup = self.work / 'update-backup' / time.strftime('%Y%m%dT%H%M%SZ', time.gmtime())
        self.preview(f'mkdir -p /run/esp; mount -t vfat -o ro {esp_device} /run/esp')
        for name in ('BOOT.BIN', 'VERSION'):
            self.preview('sha256sum /run/esp/EFI/DARWIN/' + name)
        for name in ('BOOT.BIN', 'VERSION'):
            self.preview('download /run/esp/EFI/DARWIN/' + name + ' -> ' + str(backup / name) +
                         ' (when either differs from the bundle)')
        if video_firmware.ROLE in self.manifest['files']:
            self.preview(f'record prior presence of /run/esp/{video_firmware.ESP_PATH}; back up and verify old '
                         'firmware when its digest differs')
        self.preview(f'test -f /run/esp/{sensors.PACK}')
        self.preview(f'test -f /run/esp/{identity.FILE}')
        if boot_changes or dual:
            self.preview('download /dev/disk/by-partlabel/boot_a -> ' + str(backup / 'boot_a.img'))
        self.preview('umount /run/esp')
        self.preview('when the ESP has no sensor pack:')
        self.preview_sensor_read()
        self.preview('when the ESP has no identity: generate ' + str(backup / 'IDENTITY.BIN'))
        if video_firmware.ROLE in self.manifest['files']:
            self.preview(f'if missing or different, install pinned firmware at /run/esp/{video_firmware.ESP_PATH}; '
                         'verify .NEW before rename and verify the final file before updating BOOT.BIN')
        for role, name in [('payload', 'BOOT.NEW'), ('version', 'VERSION.NEW')]:
            self.preview('upload ' + str(self.file(role)) + ' -> /run/' + name)
            self.preview('sha256sum /run/' + name)
        self.preview('blockdev --setrw ' + CFG['disk'])
        self.preview(f'mount -t vfat -o rw {esp_device} /run/esp')
        self.preview('cp /run/BOOT.NEW /run/esp/EFI/DARWIN/BOOT.NEW && cp /run/VERSION.NEW /run/esp/EFI/DARWIN/VERSION.NEW && sync')
        self.preview('mv /run/esp/EFI/DARWIN/BOOT.NEW /run/esp/EFI/DARWIN/BOOT.BIN && mv /run/esp/EFI/DARWIN/VERSION.NEW /run/esp/EFI/DARWIN/VERSION && sync')
        for name in ('BOOT.BIN', 'VERSION'):
            self.preview('sha256sum /run/esp/EFI/DARWIN/' + name)
        self.preview('umount /run/esp')
        self.preview(f'when a sensor pack was built or an identity generated: upload, mount -t vfat -o rw {esp_device} '
                     f'/run/esp, cp and mv /run/esp/{sensors.PACK} and /run/esp/{identity.FILE}, sha256sum, umount')
        self.preview('sync; reboot-bootloader')
        if boot_changes:
            self.preview(shlex.join([*self.fb.base, '-S', '256M', 'flash', 'boot_a', str(self.file('boot_macos'))]))
            self.preview('fastboot boot installer.img; sha256sum /dev/disk/by-partlabel/boot_a; reboot-bootloader')
        if not self.apply:
            print('Conditional read-only update plan, pending installed-system compatibility and firmware checks. Add --execute to write it; update never erases Android or Data.')
            return
        need(isinstance(installed, dict), 'The ESP has no readable VERSION; a boot-only update cannot check compatibility')
        # A boot payload fits the installed system volume when its trust cache covers the same Mach-O code; the
        # APFS image bytes differ between builds. Installations from before the code identity compare the image.
        if 'root_code_sha256' in installed and 'root_code_sha256' in self.manifest:
            need(installed['root_code_sha256'] == self.manifest['root_code_sha256'],
                 'The programs on the installed system volume differ from this bundle\'s (root_code_sha256); '
                 'reinstall the system volume')
            # The rest of the volume (scripts, mount points, firmware files) follows from its inputs.
            if 'root_inputs_sha256' in installed and 'root_inputs_sha256' in self.manifest:
                need(installed['root_inputs_sha256'] == self.manifest['root_inputs_sha256'],
                     'The installed system volume was built from other inputs than this bundle\'s (root_inputs_sha256: '
                     'the Apple images, its files or the scripts that assemble it); reinstall the system volume')
        else:
            need(installed.get('root_sha256') == self.manifest['root_sha256'],
                 'The installed system volume image differs from this bundle\'s (root_sha256; installed before code '
                 'identities were recorded); reinstall the system volume')
        need(installed['data_bytes'] == self.manifest['data_bytes'], 'The logical Data size differs from this bundle\'s')
        self.verify_files(['payload', 'version', 'entry' if dual else 'boot_macos'])
        need(dual or self.file('boot_macos').stat().st_size == info['boot_a']['bytes'], 'boot_a image capacity differs')
        video = None
        if video_firmware.ROLE in self.manifest['files']:
            self.verify_files([video_firmware.ROLE])
            video = video_firmware.validate(self.file(video_firmware.ROLE))
        backup.mkdir(parents=True)
        self.channel.run(f'mkdir -p /run/esp; mount -t vfat -o ro {esp_device} /run/esp')
        try:
            live = {name: self.channel.run('sha256sum /run/esp/EFI/DARWIN/' + name).split()[0]
                    for name in ('BOOT.BIN', 'VERSION')}
            esp_changes = (live['BOOT.BIN'], live['VERSION']) != (self.manifest['files']['payload']['sha256'],
                                                                  self.manifest['files']['version']['sha256'])
            present = lambda name: self.channel.run(f'if [ -f /run/esp/{name} ]; then echo present; fi') == 'present'
            has_pack, has_identity = present(sensors.PACK), present(identity.FILE)
            if video:
                target = video_firmware.ESP_PATH
                previous = dict(path=target, present=present(target))
                if previous['present']:
                    path = '/run/esp/' + target
                    previous['sha256'] = self.channel.run('sha256sum ' + path).split()[0]
                    if previous['sha256'] == self.manifest['files'][video_firmware.ROLE]['sha256']:
                        video = None
                    else:
                        previous['file'] = PurePosixPath(target).name
                        saved = backup / previous['file']
                        self.channel.download(path, saved)
                        need(digest(saved) == previous['sha256'], 'Video firmware backup transfer mismatch')
                save_json(backup / 'video-firmware.json', previous)
            if esp_changes:
                for name in ('BOOT.BIN', 'VERSION'):
                    self.channel.download('/run/esp/EFI/DARWIN/' + name, backup / name)
                    need(digest(backup / name) == live[name], f'{name} backup transfer mismatch')
            if boot_changes or dual:
                self.channel.download('/dev/disk/by-partlabel/boot_a', backup / 'boot_a.img')
                need(digest(backup / 'boot_a.img') == info['boot_a']['sha256'], 'boot_a backup mismatch')
            self.channel.run('umount /run/esp')
            # An installation that could not build the sensor pack gets it now; the read is read-only.
            pack = None if has_pack else self.sensor_pack()
            if video:
                # Install and verify firmware before publishing the boot payload that can use it.
                self.install_files([(video, video_firmware.ESP_PATH)], esp_device)
            if esp_changes:
                # Both new files are staged in RAM and checked before ESP becomes writable.
                for role, name in [('payload', 'BOOT.NEW'), ('version', 'VERSION.NEW')]:
                    self.channel.upload(self.file(role), '/run/' + name)
                    need(self.channel.run('sha256sum /run/' + name).split()[0] == self.manifest['files'][role]['sha256'],
                         f'{name} transfer mismatch')
                self.channel.run('blockdev --setrw ' + CFG['disk'])
                self.channel.run(f'mount -t vfat -o rw {esp_device} /run/esp')
                self.channel.run('cp /run/BOOT.NEW /run/esp/EFI/DARWIN/BOOT.NEW && '
                                 'cp /run/VERSION.NEW /run/esp/EFI/DARWIN/VERSION.NEW && sync && '
                                 'mv /run/esp/EFI/DARWIN/BOOT.NEW /run/esp/EFI/DARWIN/BOOT.BIN && '
                                 'mv /run/esp/EFI/DARWIN/VERSION.NEW /run/esp/EFI/DARWIN/VERSION && sync')
                for role, name in [('payload', 'BOOT.BIN'), ('version', 'VERSION')]:
                    need(self.channel.run('sha256sum /run/esp/EFI/DARWIN/' + name).split()[0] ==
                         self.manifest['files'][role]['sha256'], 'ESP update readback mismatch')
        finally:
            self.channel.run('if grep -q " /run/esp " /proc/mounts; then umount /run/esp; fi')
        # An existing identity stays: the hardware UUID and the addresses derived from it do not change.
        files = ([] if has_identity else [(self.identity_file(backup), identity.FILE)]) + ([(pack, sensors.PACK)] if pack else [])
        if files:
            self.install_files(files, esp_device)
        self.channel.reboot_bootloader()
        if boot_changes:
            need(self.fb.variable('current-slot') == 'a', 'Active slot changed')
            self.fb.flash('boot_a', self.file('boot_macos'))
            self.reconnect()
            need(self.channel.run('sha256sum /dev/disk/by-partlabel/boot_a').split()[:1] == [digest(self.file('boot_macos'))],
                 'boot_a readback differs from the written image; the backup is in ' + str(backup))
            self.channel.reboot_bootloader()
        print('Boot payload ' + ('updated' if esp_changes else 'unchanged') +
              ('; sensor pack added' if pack else '') + ('' if has_identity else '; identity added') +
              ('; boot_a written and read back' if boot_changes else '') + '. Root and Data were not written.')
        if dual and entry_differs((backup / 'boot_a.img').read_bytes(), self.file('entry')):
            print('NEXT boot_a holds the macOS entry of another build. In Ubuntu, install this bundle\'s '
                  'macos-entry.bin; see step 3 of Dual boot in docs/INSTALL.en.md.')
        self.fb.run('reboot')

    def restore_android(self):
        backup = self.args.backup.resolve()
        record = json.loads((backup / 'backup.json').read_text())
        need(record['serial'] == self.args.serial and record['disk_guid'] == self.table.guid,
             'Backup belongs to a different tablet or disk')
        need(digest(backup / 'table.txt') == record['table_sha256'] and
             digest(backup / 'gpt.bin') == record['gpt_sha256'], 'GPT backup differs from saved record')
        original = parse((backup / 'table.txt').read_text())
        validate(original)
        need(original.parts[:14] == self.table.parts[:14], 'Protected partitions differ from backup')
        for name in TRIPLET:
            path = backup / 'android' / (name + '.img')
            need(path.stat().st_size == record['android'][name]['bytes'] and
                 digest(path) == record['android'][name]['sha256'], 'Original Android triplet backup differs')
        show(original)
        self.preview('sync; reboot-bootloader; fastboot flash boot_a installer.img; fastboot boot installer.img; '
                     'sha256sum /dev/disk/by-partlabel/boot_a')
        self.preview('upload saved gpt.bin to RAM; sgdisk --load-backup=/run/restore-gpt.bin ' + CFG['disk'])
        self.preview('fastboot erase userdata; fastboot erase metadata')
        for name in ('init_boot_a', 'vendor_boot_a', 'boot_a'):
            self.preview(shlex.join([*self.fb.base, '-S', '256M', 'flash', name, str(backup / 'android' / (name + '.img'))]))
        self.preview('fastboot reboot')
        if not self.apply:
            print('Read-only recovery plan. Add --erase-android to restore and erase Android data.')
            return
        self.channel.reboot_bootloader()
        need(self.fb.variable('current-slot') == 'a', 'Active slot changed')
        self.park_boot()
        self.channel.upload(backup / 'gpt.bin', '/run/restore-gpt.bin')
        need(self.channel.run('sha256sum /run/restore-gpt.bin').split()[0] == record['gpt_sha256'], 'GPT transfer mismatch')
        self.channel.run('blockdev --setrw ' + CFG['disk'])
        self.channel.run('sgdisk --load-backup=/run/restore-gpt.bin ' + CFG['disk'])
        need('No problems found' in self.channel.run('sgdisk --verify ' + CFG['disk']), 'Restored GPT is invalid')
        need(parse(self.channel.run('installer-device inspect')) == original, 'Restored GPT differs')
        self.channel.reboot_bootloader()
        need(self.fb.variable('current-slot') == 'a', 'Active slot changed')
        for name in ('userdata', 'metadata'):
            self.fb.run('erase', name)
        for name in ('init_boot_a', 'vendor_boot_a', 'boot_a'):
            self.fb.flash(name, backup / 'android' / (name + '.img'))
        self.fb.run('reboot')
        print('Original Android boot and saved GPT restored. Complete Android setup again.')
        print('This does not recover erased files or old Linux/macOS filesystems. Keep the bootloader unlocked.')


def cli(argv=None):
    p = argparse.ArgumentParser(description='Standalone Erhai installer. Default: read-only plan.')
    p.add_argument('action', nargs='?', choices=('inspect', 'install', 'resume', 'update', 'restore-android'), default='install')
    p.add_argument('--serial', required=True)
    p.add_argument('--bundle', type=Path, help='Local bundle produced by tools/installer-pack')
    p.add_argument('--layout', choices=('macos', 'dual'), default='macos')
    p.add_argument('--work', type=Path, default=Path('erhai-install'), help='Private host backup and scratch directory')
    p.add_argument('--backup', type=Path, help='Saved backup directory for restore-android')
    p.add_argument('--android-backup', type=Path, help='Original full boot_a.img/init_boot_a.img/vendor_boot_a.img')
    p.add_argument('--installer-image', type=Path, help='RAM image, required for restore without a bundle')
    p.add_argument('--memory-output', type=Path, help='inspect: export this tablet memory map for the build')
    p.add_argument('--port', help='Optional USB ACM path; auto-detected when exactly one exists')
    p.add_argument('--fastboot', default='fastboot', help='Fastboot executable')
    p.add_argument('--erase-android', action='store_true', help='Execute the printed transaction (install/restore destroy data)')
    p.add_argument('--execute', action='store_true', help='update: write the printed boot_a and ESP changes')
    args = p.parse_args(argv)
    if args.action in ('install', 'resume', 'update') and not args.bundle:
        p.error('--bundle is required')
    if args.action == 'inspect' and not (args.bundle or args.installer_image):
        p.error('inspect needs --installer-image or --bundle')
    if args.action == 'inspect' and (args.erase_android or args.execute):
        p.error('inspect is always read-only; omit --erase-android and --execute')
    if args.execute and args.action != 'update':
        p.error('--execute applies to update; install, resume and restore-android need --erase-android')
    if args.action == 'restore-android' and (not args.backup or not (args.bundle or args.installer_image)):
        p.error('restore-android needs --backup and --bundle or --installer-image')
    if not re.fullmatch(r'[A-Za-z0-9_-]+', args.serial):
        p.error('Invalid serial')
    os.umask(0o077)
    app = Installer(args)
    if app.apply and app.manifest and args.action in ('install', 'resume', 'update'):
        # Hash the bundle (the root image alone is tens of GB) before the RAM installer's session timer starts.
        app.verify_files([role for role in ('root', 'esp', 'payload', 'version', 'boot_macos', 'entry', video_firmware.ROLE)
                          if role in app.manifest['files']])
    try:
        app.connect()
        getattr(app, args.action.replace('-', '_'))()
        if not app.apply:
            app.channel.reboot_bootloader()
            need(app.fb.variable('current-slot') == 'a', 'RAM session did not return to slot-A fastboot')
            print('Returned to fastboot without issuing storage write commands.')
    finally:
        if app.channel:
            app.channel.close()


if __name__ == '__main__':
    cli()
