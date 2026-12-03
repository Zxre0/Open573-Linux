#!/usr/bin/env python3
"""Run tools/vfio-bind.sh against a fake sysfs and /dev; no root, card or IOMMU needed."""
import os
from pathlib import Path
import re
import stat
import subprocess
import tempfile
import threading
import time
import unittest

PROJECT = Path(__file__).resolve().parents[1]
BDF = '0000:05:00.0'
SOURCE = (PROJECT / 'tools/vfio-bind.sh').read_text()
BLOCK = re.compile(r'# BEGIN system paths.*?# END system paths\.\n', re.S)


class VfioBindTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.sys = self.root / 'sys'
        self.dev = self.root / 'dev'
        self.bin = self.root / 'bin'
        self.calls = self.root / 'calls'
        self.bin.mkdir()
        for name, body in (('id', '[[ ${@: -1} == gamer ]] && echo 1000 || exit 1'),
                           ('chown', ''),
                           ('modprobe', f'mkdir -p "{self.sys}/bus/pci/drivers/$1"')):
            self.fake(name, body)
        fakes = (f'export PATH="{self.bin}:/usr/bin:/bin"\nsysfs="{self.sys}"\ndev="{self.dev}"\n'
                 'is_device() { [[ -f $1 && ! -L $1 ]]; }\nwait_step() { sleep 0.01; }\n'
                 'is_root() { true; }\n')
        self.assertRegex(SOURCE, BLOCK)
        self.script = self.root / 'vfio-bind'
        self.script.write_text(BLOCK.sub(lambda _: fakes, SOURCE))
        self.script.chmod(0o755)
        self.put(self.dev / 'vfio/vfio')
        for name in ('drivers/vfio-pci', 'drivers/pcieport', 'drivers/nvme', 'drivers/gc573_native',
                     'drivers/snd_hda_intel'):
            (self.sys / 'bus/pci' / name).mkdir(parents=True)
        self.put(self.sys / 'bus/pci/drivers_probe', '')
        self.put(self.sys / 'bus/pci/drivers/vfio-pci/unbind', '')
        self.card = self.device(BDF, group=14)

    def fake(self, name, body):
        self.put(self.bin / name, f'#!/bin/bash\necho "{name} $*" >> "{self.calls}"\n{body}\n', 0o755)

    def put(self, path, text='', mode=None):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        if mode:
            path.chmod(mode)
        return path

    def device(self, bdf, ids=('0x1461', '0x0054', '0x1461', '0x5730'), group=None, driver=None):
        path = self.sys / 'devices/pci0000:00' / bdf
        for name, value in zip(('vendor', 'device', 'subsystem_vendor', 'subsystem_device'), ids):
            self.put(path / name, value + '\n')
        self.put(path / 'driver_override', '(null)\n')
        link = self.sys / 'bus/pci/devices' / bdf
        link.parent.mkdir(parents=True, exist_ok=True)
        link.symlink_to(path)
        if group is not None:
            groups = self.sys / 'kernel/iommu_groups' / str(group)
            (groups / 'devices').mkdir(parents=True, exist_ok=True)
            (path / 'iommu_group').symlink_to(groups)
            (groups / 'devices' / bdf).symlink_to(path)
        if driver:
            self.bind(path, driver)
        return path

    def bind(self, path, driver):
        (path / 'driver').unlink(missing_ok=True)
        (path / 'driver').symlink_to(self.sys / 'bus/pci/drivers' / driver)

    def kernel(self, creates_node=True):
        """Stands in for the PCI core and udev: bind on drivers_probe, then add the node."""
        stop = threading.Event()

        def watch():
            while not stop.is_set():
                probe = (self.sys / 'bus/pci/drivers_probe').read_text()
                override = (self.card / 'driver_override').read_text()
                if probe == BDF and override == 'vfio-pci' and not (self.card / 'driver').exists():
                    self.bind(self.card, 'vfio-pci')
                    if creates_node:
                        time.sleep(0.05)
                        self.put(self.dev / 'vfio/14')
                time.sleep(0.005)
        thread = threading.Thread(target=watch)
        thread.start()
        self.addCleanup(thread.join)
        self.addCleanup(stop.set)

    def run_bind(self, *args):
        return subprocess.run([str(self.script), *args], capture_output=True, text=True)

    def called(self):
        return self.calls.read_text() if self.calls.exists() else ''

    def test_binds_an_unbound_card_and_gives_the_group_to_the_user(self):
        (self.sys / 'bus/pci/drivers/vfio-pci/unbind').unlink()
        (self.sys / 'bus/pci/drivers/vfio-pci').rmdir()
        self.kernel()
        result = self.run_bind('gamer')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.sys / 'bus/pci/drivers_probe').read_text(), BDF)
        self.assertEqual(os.readlink(self.card / 'driver'), str(self.sys / 'bus/pci/drivers/vfio-pci'))
        self.assertEqual(stat.S_IMODE((self.dev / 'vfio/14').stat().st_mode), 0o600)
        calls = self.called()
        self.assertIn('modprobe vfio-pci', calls)
        self.assertIn(f'chown -- 1000 {self.dev}/vfio/14', calls)
        self.assertIn('Gave', result.stdout)

    def test_already_bound_card_only_gets_its_node_owner_refreshed(self):
        self.bind(self.card, 'vfio-pci')
        self.put(self.dev / 'vfio/14', mode=0o644)
        result = self.run_bind('gamer')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.card / 'driver_override').read_text(), '(null)\n')
        self.assertEqual((self.sys / 'bus/pci/drivers_probe').read_text(), '')
        self.assertNotIn('modprobe', self.called())
        self.assertEqual(stat.S_IMODE((self.dev / 'vfio/14').stat().st_mode), 0o600)

    def assert_refused(self, *fragments, args=('gamer',)):
        before = {p: p.read_text() for p in self.sys.rglob('*') if p.is_file() and not p.is_symlink()}
        result = self.run_bind(*args)
        self.assertNotEqual(result.returncode, 0)
        for fragment in fragments:
            self.assertIn(fragment, result.stderr)
        after = {p: p.read_text() for p in before}
        self.assertEqual(before, after, 'sysfs was written')
        self.assertNotIn('chown', self.called())
        return result

    def test_refuses_without_exactly_one_card(self):
        self.device('0000:06:00.0', group=15)
        self.assert_refused('Found 2 GC573 cards', '0000:05:00.0', '0000:06:00.0')

    def test_refuses_without_a_card(self):
        for path in (self.sys / 'bus/pci/devices').iterdir():
            path.unlink()
        self.device('0000:07:00.0', ids=('0x1461', '0x0054', '0x1461', '0x1234'))
        self.assert_refused('0000:07:00.0', 'another subsystem')
        (self.sys / 'bus/pci/devices/0000:07:00.0').unlink()
        self.device('0000:08:00.0', ids=('0x8086', '0x1234', '0x8086', '0x0000'))
        self.assert_refused('No AVerMedia GC573')

    def test_never_unbinds_another_driver(self):
        self.bind(self.card, 'gc573_native')
        self.assert_refused('gc573_native', './install.sh', 'reboot')
        self.bind(self.card, 'snd_hda_intel')
        self.assert_refused('snd_hda_intel', 'never unbinds')

    def test_refuses_without_iommu(self):
        (self.card / 'iommu_group').unlink()
        self.assert_refused('IOMMU is off', 'intel_iommu=on', 'VT-d', 'AMD', 'amd_iommu')

    def test_refuses_a_group_shared_with_a_device_in_use(self):
        self.device('0000:00:1c.0', ids=('0x8086', '0x0001', '0x8086', '0x0000'), group=14, driver='pcieport')
        self.device('0000:05:00.1', ids=('0x1461', '0x0055', '0x0000', '0x0000'), group=14)
        self.device('0000:05:00.2', ids=('0x144d', '0xa808', '0x144d', '0xa801'), group=14, driver='nvme')
        result = self.assert_refused('0000:05:00.2', 'nvme', 'IOMMU group 14')
        self.assertNotIn('0000:00:1c.0', result.stderr)

    def test_bridges_and_unbound_devices_may_share_the_group(self):
        self.device('0000:00:1c.0', ids=('0x8086', '0x0001', '0x8086', '0x0000'), group=14, driver='pcieport')
        self.device('0000:05:00.1', ids=('0x1461', '0x0055', '0x0000', '0x0000'), group=14)
        self.kernel()
        result = self.run_bind('gamer')
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_validates_its_user_argument(self):
        for args in (('root',), ('../gamer',), ('gam er',), ('%n',), ('',), ('nobody-here',),
                     ('gamer', 'extra'), ()):
            with self.subTest(args=args):
                result = self.run_bind(*args)
                self.assertIn(result.returncode, (1, 2))
                self.assertEqual((self.card / 'driver_override').read_text(), '(null)\n')
        self.assertEqual(self.run_bind('--other').returncode, 2)

    def test_failed_bind_clears_the_override(self):
        result = self.run_bind('gamer')  # No fake kernel: nothing binds.
        self.assertEqual(result.returncode, 1)
        self.assertIn('did not bind', result.stderr)
        self.assertEqual((self.card / 'driver_override').read_text(), '\n')

    def test_missing_group_node_is_reported(self):
        self.kernel(creates_node=False)
        result = self.run_bind('gamer')
        self.assertEqual(result.returncode, 1)
        self.assertIn(f'{self.dev}/vfio/14 did not appear', result.stderr)
        self.assertNotIn('chown', self.called())

    def test_release_gives_the_card_back(self):
        self.bind(self.card, 'vfio-pci')
        (self.card / 'driver_override').write_text('vfio-pci\n')
        result = self.run_bind('--release')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.card / 'driver_override').read_text(), '\n')
        self.assertEqual((self.sys / 'bus/pci/drivers/vfio-pci/unbind').read_text(), BDF)

    def test_release_leaves_other_drivers_alone(self):
        self.bind(self.card, 'gc573_native')
        result = self.run_bind('--release')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('left unchanged', result.stdout)
        self.assertEqual((self.sys / 'bus/pci/drivers/vfio-pci/unbind').read_text(), '')
        self.assertEqual((self.card / 'driver_override').read_text(), '(null)\n')

    def test_production_paths_are_fixed(self):
        block = BLOCK.search(SOURCE).group()
        for line in ('export PATH=/usr/sbin:/usr/bin:/sbin:/bin', 'sysfs=/sys', 'dev=/dev',
                     'is_device() { [[ -c $1 && ! -L $1 ]]; }', 'is_root() { [[ $EUID -eq 0 ]]; }'):
            self.assertIn(line + '\n', block)
        unprivileged = subprocess.run([str(PROJECT / 'tools/vfio-bind.sh'), 'gamer'], capture_output=True, text=True)
        if os.geteuid() != 0:
            self.assertEqual(unprivileged.returncode, 1)
            self.assertIn('as root', unprivileged.stderr)


if __name__ == '__main__':
    unittest.main()
