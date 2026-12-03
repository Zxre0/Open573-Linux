#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Card discovery and the diagnostic report, on a fake sysfs tree."""
import importlib.util
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

from client_test import READY, DaemonCase

TOOLS = Path(__file__).resolve().parents[1] / 'tools'
spec = importlib.util.spec_from_file_location('discovery', TOOLS / 'find-card.py')
discovery = importlib.util.module_from_spec(spec)
spec.loader.exec_module(discovery)
spec = importlib.util.spec_from_file_location('collect', TOOLS / 'collect.py')
collect = importlib.util.module_from_spec(spec)
spec.loader.exec_module(collect)


class DiscoveryTest(unittest.TestCase):
    def test_identity_and_ambiguity(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with self.assertRaises(ValueError):
                discovery.find_card(root=root)
            for address in ('0000:03:00.0', '0000:04:00.0'):
                dev = root / address
                dev.mkdir()
                for key, value in discovery.IDS.items():
                    (dev / key).write_text(value + '\n')
                self.assertEqual(discovery.find_card(address, root), address)
            with self.assertRaises(ValueError):
                discovery.find_card(root=root)
            (root / '0000:04:00.0/subsystem_device').write_text('0x9999')
            self.assertEqual(discovery.find_card(root=root), '0000:03:00.0')
            with self.assertRaises(ValueError):
                discovery.find_card('../../etc', root)


class CollectTest(DaemonCase):
    def fake_sysfs(self):
        root = self.root / 'sys'
        card = root / 'devices/0000:05:00.0'
        audio = root / 'devices/0000:05:00.1'
        group = root / 'kernel/iommu_groups/14'
        for path in (card, audio, group / 'devices', root / 'drivers/vfio-pci', self.root / 'vfio'):
            path.mkdir(parents=True)
        for key, value in discovery.IDS.items():
            (card / key).write_text(value + '\n')
        (card / 'current_link_speed').write_text('5.0 GT/s PCIe\n')
        (card / 'current_link_width').write_text('4\n')
        header = bytearray(64)
        header[0:4] = bytes.fromhex('61145400')
        header[4] = 0x02  # memory decoding on, bus mastering off
        (card / 'config').write_bytes(bytes(header))
        (card / 'driver').symlink_to(root / 'drivers/vfio-pci')
        (card / 'iommu_group').symlink_to(group)
        (group / 'devices/0000:05:00.0').symlink_to(card)
        (group / 'devices/0000:05:00.1').symlink_to(audio)
        (self.root / 'vfio/14').write_text('')
        return root / 'devices'

    def test_pci_facts_for_vfio(self):
        self.start_daemon({'status': READY})
        report = collect.collect_pci('0000:05:00.0', self.fake_sysfs(), self.root / 'vfio')
        self.assertEqual(report['driver'], 'vfio-pci')
        self.assertEqual(report['iommu_group'], '14')
        self.assertEqual(report['iommu_group_devices'], {'0000:05:00.0': 'vfio-pci', '0000:05:00.1': None})
        self.assertEqual(report['vfio_group_node']['exists'], True)
        self.assertEqual(report['pci']['current_link_width'], '4')
        self.assertEqual(report['pci_header']['vendor'], '0x1461')
        self.assertFalse(report['pci_header']['bus_master_enabled'])
        with self.assertRaises(ValueError):
            collect.collect_pci('0000:06:00.0', self.root / 'sys/devices')

    def test_daemon_status_and_check(self):
        self.start_daemon({'status': READY})
        self.assertEqual(collect.collect_daemon()['status']['input_width'], 1920)
        fake = self.root / 'gc573d'
        fake.write_text('#!/bin/sh\n[ "$1" = --check ] && echo "vfio-pci: bound" && exit 1\nexit 2\n')
        os.chmod(fake, 0o755)
        self.assertEqual(collect.run_check(str(fake)), {
            'binary': str(fake), 'exit_status': 1, 'output': ['vfio-pci: bound'], 'errors': []})
        self.assertIn('not found', collect.run_check(None)['error'])
        self.daemon.close()
        self.daemon.path.unlink()
        self.assertEqual(collect.collect_daemon()['running'], False)

    def test_report_without_a_card(self):
        self.start_daemon({'status': READY})
        with mock.patch.object(collect, 'find_card', side_effect=ValueError('Expected one GC573, found 0')), \
                mock.patch.object(collect, 'find_gc573d', return_value=None):
            report = collect.collect(None)
        self.assertEqual(report['card'], {'error': 'Expected one GC573, found 0'})
        self.assertTrue(report['daemon']['running'])
        self.assertIn('memlock_limit', report)


if __name__ == '__main__':
    unittest.main()
