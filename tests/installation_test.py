#!/usr/bin/env python3
"""Exercise installation, upgrade and removal in a temporary filesystem, never on hardware."""
import importlib.util
import os
from pathlib import Path
import re
import stat
import subprocess
import tempfile
import unittest

PROJECT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('remove_user', PROJECT / 'tools/remove-user.py')
remove_user = importlib.util.module_from_spec(spec)
spec.loader.exec_module(remove_user)

FIXED_PATH = 'export PATH=/usr/sbin:/usr/bin:/sbin:/bin'
# Packages only the kernel-module versions needed.
MODULE_ERA = ('clang', 'llvm', 'headers', 'kernel-devel', 'akmods', 'mokutil', 'kmodgenca',
              'v4l-utils', 'alsa-utils', 'elfutils', 'openssl-devel')


class Fixture(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.project = self.root / 'checkout with spaces'
        self.project.mkdir()
        self.home = self.root / 'home'
        self.home.mkdir()
        self.bin = self.root / 'bin'
        self.bin.mkdir()
        self.calls = self.root / 'calls'
        self.env = dict(os.environ, HOME=str(self.home), XDG_CONFIG_HOME=str(self.home / 'config'),
                        XDG_DATA_HOME=str(self.home / 'data'), XDG_STATE_HOME=str(self.home / 'state'),
                        XDG_RUNTIME_DIR=str(self.home / 'run'),
                        PATH=f'{self.bin}:/usr/bin:/bin', CALLS=str(self.calls))

    def put(self, path, text='test', executable=False):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        if executable:
            path.chmod(0o755)
        return path

    def fake(self, name, body=''):
        return self.put(self.bin / name, '#!/bin/bash\necho "' + name + ' $*" >> "$CALLS"\n' + body, True)

    def called(self):
        return self.calls.read_text() if self.calls.exists() else ''

    def system_script(self, name, extra=()):
        """A copy of a root script with every system path moved under self.root."""
        source = (PROJECT / 'tools' / name).read_text()
        self.assertIn(FIXED_PATH, source)
        source = source.replace(FIXED_PATH, 'export PATH="$PATH"')
        source = source.replace('$EUID -eq 0', '1 -eq 1')
        for prefix in ('/etc/', '/usr/local/', '/run/', '/sys/') + tuple(extra):
            source = re.sub(r'(?<![\w.])' + re.escape(prefix), str(self.root) + prefix, source)
        return self.put(self.project / 'tools' / name, source, True)

    def run_script(self, *args, **env):
        return subprocess.run([str(a) for a in args], env=dict(self.env, **env), capture_output=True, text=True)


class UserCleanupTest(Fixture):
    def test_user_cleanup_is_complete_repeatable_and_preserves_personal_files(self):
        removed = [self.home / '.local/bin/gc573-control', self.home / 'data/applications/gc573-control.desktop',
                   self.home / '.local/bin/gc573-preview', self.home / 'data/applications/gc573-preview.desktop',
                   self.home / 'config/gc573-control/settings.json', self.home / 'run/gc573-native-start.lock',
                   self.home / 'config/systemd/user/gc573-native.service',
                   self.home / 'state/gc573/startup.json', self.home / 'run/gc573/control.sock']
        removed += [self.project / item for item in (
            '.build/modules/kernel/gc573_native.ko', '.build/tests/block_test', '.build/gc573d',
            '.build/obj/daemon/main.o', 'driver/gc573_pci.o', 'driver/.gc573_pci.o.cmd',
            'driver/gc573_native.mod.c', 'driver/Module.symvers', 'driver/modules.order',
            'app/__pycache__/test.pyc', 'reports/auto-test.log', 'reports/automatic-build.log')]
        preserved = [self.project / item for item in ('driver/gc573_hdmi.c', '.build/obs-backup/user.ini',
                     'reports/capture.mkv', 'reports/evidence.log', 'reports/probe-x.log',
                     '.reference/research.bin', 'README.md')]
        preserved += [self.home / 'config/obs-studio/basic.ini', self.home / '.local/bin/other-tool']
        for path in removed + preserved:
            self.put(path)
        commands = []
        for _ in range(2):
            remove_user.cleanup(self.project, self.home, self.env, run=lambda c, **_: commands.append(c))
        self.assertEqual([p for p in removed if p.exists()], [])
        self.assertTrue(all(p.exists() for p in preserved))
        # The old login unit is stopped before its file goes; only once.
        self.assertEqual(commands, [['systemctl', '--user', 'disable', '--now', 'gc573-native.service'],
                                    ['systemctl', '--user', 'daemon-reload']])

    def test_settings_can_be_kept_and_symlink_targets_are_preserved(self):
        settings = self.put(self.home / 'config/gc573-control/settings.json')
        outside = self.put(self.root / 'outside/keep.txt')
        (self.project / '.build').mkdir()
        (self.project / '.build/modules').symlink_to(outside.parent, target_is_directory=True)
        remove_user.cleanup(self.project, self.home, self.env, keep_settings=True, run=lambda *a, **k: None)
        self.assertTrue(settings.exists())
        self.assertTrue(outside.exists())
        self.assertFalse((self.project / '.build/modules').is_symlink())

    def test_upgrade_cleanup_keeps_apps_settings_and_the_new_build(self):
        kept = [self.put(self.home / '.local/bin/gc573-control'),
                self.put(self.home / 'config/gc573-control/mode', 'scaled\n'),
                self.put(self.project / '.build/gc573d'), self.put(self.project / 'driver/gc573_hdmi.c')]
        gone = [self.put(self.home / 'config/systemd/user/gc573-native.service'),
                self.put(self.home / 'run/gc573-native-start.lock'),
                self.put(self.project / '.build/modules/k/gc573_native.ko'),
                self.put(self.project / 'driver/gc573_native.ko')]
        remove_user.legacy(self.project, self.home, self.env, run=lambda *a, **k: None)
        self.assertTrue(all(p.exists() for p in kept))
        self.assertEqual([p for p in gone if p.exists()], [])

    def test_installed_apps_follow_packaging(self):
        tools = self.project / 'tools'
        self.put(tools / 'install-app.sh', (PROJECT / 'tools/install-app.sh').read_text(), True)
        for app in ('control', 'preview', 'orphan'):
            self.put(self.project / f'packaging/gc573-{app}.desktop',
                     f'[Desktop Entry]\nName=GC573 {app.title()}\nExec=gc573-{app}\n')
        for app in ('control', 'preview'):
            self.put(self.project / f'app/gc573_{app}.py')
        result = self.run_script(tools / 'install-app.sh')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('GC573 Control, GC573 Preview', result.stdout)
        launcher = self.home / '.local/bin/gc573-preview'
        self.assertIn(str(self.project / 'app/gc573_preview.py').replace(' ', '\\ '), launcher.read_text())
        entry = (self.home / 'data/applications/gc573-control.desktop').read_text()
        self.assertIn(f'Exec="{self.home}/.local/bin/gc573-control"', entry)
        self.assertFalse((self.home / '.local/bin/gc573-orphan').exists())


class InstallerTest(Fixture):
    def installer(self):
        source = (PROJECT / 'install.sh').read_text().replace('$EUID -ne 0', '1 -eq 1')
        source = source.replace('/run/systemd/system', str(self.root))
        self.fake('python3')
        self.fake('sudo', '"$@"\n')
        self.fake('systemctl', '[[ $1 != restart ]] || exit "${RESTART_EXIT:-0}"\n')
        self.fake('systemd-run', 'echo "ok: test"\nexit "${CHECK_EXIT:-0}"\n')
        self.fake('pkg-config', 'exit "${PKG_EXIT:-0}"\n')
        self.fake('make', 'exit "${BUILD_EXIT:-0}"\n')
        for tool in ('install-system.sh', 'install-app.sh'):
            body = '#!/bin/bash\necho "' + tool + ' $*" >> "$CALLS"\n'
            if tool == 'install-system.sh':
                body += 'exit "${SYSTEM_EXIT:-0}"\n'
            self.put(self.project / 'tools' / tool, body, True)
        return self.put(self.project / 'install.sh', source, True)

    def distro(self, script, name):
        source = script.read_text()
        for other in ('pacman', 'apt-get', 'dnf'):
            if other != name:
                source = source.replace(f'command -v {other} >/dev/null', 'false')
        script.write_text(source)
        self.fake(name, 'exit "${PKG_MANAGER_EXIT:-0}"\n')
        return script

    def test_build_failure_never_changes_the_system(self):
        script = self.installer()
        result = self.run_script(script, '--skip-deps', BUILD_EXIT='1')
        self.assertEqual(result.returncode, 1)
        self.assertNotIn('sudo', self.called())
        self.assertIn('Installation did not finish', result.stderr)

    def test_missing_pipewire_headers_stop_before_build(self):
        script = self.installer()
        result = self.run_script(script, '--skip-deps', PKG_EXIT='1')
        self.assertEqual(result.returncode, 1)
        self.assertIn('libpipewire-0.3', result.stderr)
        self.assertNotIn('make -C', self.called())

    def test_install_builds_as_user_then_installs_starts_and_checks(self):
        script = self.installer()
        result = self.run_script(script, '--skip-deps')
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = self.called()
        order = [f'make -C {self.project}', 'tools/remove-user.py --legacy', 'install-app.sh',
                 'sudo ' + str(self.project / 'tools/install-system.sh'),
                 'systemctl restart gc573d.service', 'systemctl status gc573d.service --no-pager',
                 'systemd-run --quiet --wait --pipe --collect --uid=']
        positions = [calls.index(item) for item in order]
        self.assertEqual(positions, sorted(positions), calls)
        self.assertNotIn('sudo make', calls)
        user = subprocess.run(['id', '-un'], capture_output=True, text=True).stdout.strip()
        self.assertIn(f'--uid={user} -p LimitMEMLOCK=infinity /usr/local/bin/gc573d --check', calls)
        self.assertIn('ok: test', result.stdout)
        self.assertIn('gc573d.service is running', result.stdout)

    def test_failed_start_or_check_is_reported_with_status(self):
        for env in ({'RESTART_EXIT': '1'}, {'CHECK_EXIT': '1'}):
            with self.subTest(env=env):
                self.calls.unlink(missing_ok=True)
                result = self.run_script(self.installer(), '--skip-deps', **env)
                self.assertEqual(result.returncode, 1)
                self.assertIn('systemctl status gc573d.service', self.called())
                self.assertIn('journalctl -u gc573d.service', result.stdout)

    def test_old_module_still_loaded_defers_start_to_reboot(self):
        result = self.run_script(self.installer(), '--skip-deps', SYSTEM_EXIT='3')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('Reboot', result.stdout)
        self.assertNotIn('restart', self.called())

    def test_system_install_failure_stops(self):
        result = self.run_script(self.installer(), '--skip-deps', SYSTEM_EXIT='1')
        self.assertEqual(result.returncode, 1)
        self.assertNotIn('systemctl', self.called())

    def check_packages(self, manager, expected):
        script = self.distro(self.installer(), manager)
        result = self.run_script(script, PKG_MANAGER_EXIT='42')
        self.assertEqual(result.returncode, 42)
        self.assertNotIn('make -C', self.called())
        self.calls.unlink()
        result = self.run_script(script)
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = self.called()
        install = next(line for line in calls.splitlines()
                       if line.startswith(manager) and (' -S ' in line or ' install ' in line))
        packages = set(install.split())
        self.assertLessEqual(set(expected), packages, install)
        self.assertEqual([p for p in packages if any(old in p for old in MODULE_ERA)], [], install)
        self.assertLess(calls.index(install), calls.index('make -C'))
        return packages

    def test_arch_dependencies(self):
        self.check_packages('pacman', ['base-devel', 'libpipewire', 'gst-plugin-pipewire', 'gtk4',
                                       'python-gobject', 'gst-plugins-good', 'kmod', 'obs-studio'])

    def test_debian_dependencies(self):
        self.check_packages('apt-get', ['build-essential', 'pkg-config', 'libpipewire-0.3-dev',
                                        'gstreamer1.0-pipewire', 'gir1.2-gtk-4.0', 'python3-gi', 'kmod'])
        self.assertIn('apt-get update', self.called())

    def test_fedora_dependencies(self):
        self.check_packages('dnf', ['gcc', 'make', 'pkgconf-pkg-config', 'pipewire-devel',
                                    'pipewire-gstreamer', 'python3-gobject', 'gtk4', 'kmod'])

    def test_unknown_distribution_asks_for_skip_deps(self):
        script = self.installer()
        source = script.read_text()
        for manager in ('pacman', 'apt-get', 'dnf'):
            source = source.replace(f'command -v {manager} >/dev/null', 'false')
        script.write_text(source)
        result = self.run_script(script)
        self.assertEqual(result.returncode, 1)
        self.assertIn('--skip-deps', result.stderr)
        self.assertNotIn('make -C', self.called())

    def test_rejects_unknown_options(self):
        result = self.run_script(self.installer(), '--sign-module')
        self.assertEqual(result.returncode, 2)
        self.assertFalse(self.calls.exists())


class SystemInstallTest(Fixture):
    def setUp(self):
        super().setUp()
        self.fake('systemctl')
        self.fake('id', '[[ ${@: -1} == gamer ]] && echo 1000 || exit 1\n')
        # install(1) without the root ownership change, which needs root.
        self.fake('install', 'args=(); skip=0; for a; do if ((skip)); then skip=0; continue; fi;'
                  ' case $a in -o|-g) skip=1 ;; *) args+=("$a") ;; esac; done; exec /usr/bin/install "${args[@]}"\n')
        self.put(self.project / 'packaging/gc573d.service.in',
                 (PROJECT / 'packaging/gc573d.service.in').read_text())
        self.put(self.project / 'tools/vfio-bind.sh', (PROJECT / 'tools/vfio-bind.sh').read_text(), True)
        self.put(self.project / 'tools/retire-legacy.sh',
                 '#!/bin/bash\necho "retire-legacy" >> "$CALLS"\nexit "${LEGACY_EXIT:-0}"\n', True)
        self.put(self.project / '.build/gc573d', '#!/bin/sh\necho built\n', True)
        (self.root / 'etc/systemd/system').mkdir(parents=True)
        (self.root / 'usr/local/bin').mkdir(parents=True)
        (self.root / 'usr/local/lib').mkdir(parents=True)
        self.script = self.system_script('install-system.sh')
        self.unit = self.root / 'etc/systemd/system/gc573d.service'
        self.daemon = self.root / 'usr/local/bin/gc573d'
        self.bind = self.root / 'usr/local/lib/gc573/vfio-bind'

    def test_installs_root_copies_and_enables_the_service(self):
        result = self.run_script(self.script, SUDO_USER='gamer')
        self.assertEqual(result.returncode, 0, result.stderr)
        for path, source in ((self.daemon, self.project / '.build/gc573d'),
                             (self.bind, self.project / 'tools/vfio-bind.sh')):
            self.assertFalse(path.is_symlink())
            self.assertEqual(path.read_bytes(), source.read_bytes())
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o755)
        self.assertEqual(stat.S_IMODE(self.unit.stat().st_mode), 0o644)
        unit = self.unit.read_text()
        for line in ('User=gamer', 'Environment=XDG_RUNTIME_DIR=/run/user/1000',
                     'ExecStartPre=+/usr/local/lib/gc573/vfio-bind gamer', 'ExecStart=/usr/local/bin/gc573d'):
            self.assertIn('\n' + line + '\n', unit)
        self.assertNotIn('@', unit)
        calls = self.called()
        self.assertLess(calls.index('retire-legacy'), calls.index('systemctl daemon-reload'))
        self.assertLess(calls.index('systemctl daemon-reload'), calls.index('systemctl enable gc573d.service'))
        self.assertEqual(sorted(p.name for p in (self.root / 'usr/local/lib/gc573').iterdir()), ['vfio-bind'])
        # Reinstall replaces in place.
        self.put(self.project / '.build/gc573d', '#!/bin/sh\necho rebuilt\n', True)
        self.assertEqual(self.run_script(self.script, SUDO_USER='gamer').returncode, 0)
        self.assertIn('rebuilt', self.daemon.read_text())

    def test_a_planted_link_is_replaced_not_followed(self):
        elsewhere = self.root / 'user-writable'
        elsewhere.mkdir()
        (self.root / 'usr/local/lib/gc573').symlink_to(elsewhere, target_is_directory=True)
        result = self.run_script(self.script, SUDO_USER='gamer')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((self.root / 'usr/local/lib/gc573').is_symlink())
        self.assertEqual(list(elsewhere.iterdir()), [])

    def test_module_still_loaded_installs_and_reports_reboot(self):
        result = self.run_script(self.script, SUDO_USER='gamer', LEGACY_EXIT='3')
        self.assertEqual(result.returncode, 3)
        self.assertTrue(self.unit.exists() and self.daemon.exists())
        self.assertIn('systemctl enable gc573d.service', self.called())

    def test_failures_install_nothing(self):
        cases = [dict(SUDO_USER='root'), dict(SUDO_USER='gam er'), dict(SUDO_USER='%n'), dict(SUDO_USER=''),
                 dict(SUDO_USER='nobody-here'), dict(SUDO_USER='gamer', LEGACY_EXIT='1')]
        for env in cases:
            with self.subTest(env=env):
                result = self.run_script(self.script, **env)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(self.unit.exists() or self.daemon.exists() or self.bind.exists())
        (self.project / '.build/gc573d').unlink()
        result = self.run_script(self.script, SUDO_USER='gamer')
        self.assertEqual(result.returncode, 1)
        self.assertIn('make', result.stderr)
        self.assertFalse(self.unit.exists())


class LegacyRemovalTest(Fixture):
    OLD = ('etc/systemd/system/gc573-native-boot.service', 'etc/systemd/system/gc573-native-system.service',
           'usr/local/lib/gc573-native/tools/system-start.sh', 'usr/local/lib/gc573-native.old/x',
           'usr/local/lib/.gc573-native.abcdefgh/x', 'etc/sudoers.d/gc573-codex',
           'usr/local/sbin/gc573-codex-probe', 'run/gc573-codex/startup-card.json',
           'run/gc573-codex/probe.lock', 'run/gc573-native-boot/gc573-native-start.lock')

    def setUp(self):
        super().setUp()
        self.fake('systemctl')
        self.fake('rmmod', 'exit "${BUSY:-0}"\n')
        for item in self.OLD:
            self.put(self.root / item)
        self.kept = [self.put(self.root / 'etc/sudoers.d/other'), self.put(self.root / 'usr/local/lib/other/x'),
                     self.put(self.root / 'etc/pki/akmods/certs/public_key.der')]
        (self.root / 'sys/module/gc573_native').mkdir(parents=True)
        self.script = self.system_script('retire-legacy.sh')

    def test_removes_everything_the_module_era_installed(self):
        result = self.run_script(self.script)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([i for i in self.OLD if (self.root / i).exists()], [])
        self.assertFalse((self.root / 'run/gc573-codex').exists())
        self.assertTrue(all(p.exists() for p in self.kept))
        calls = self.called()
        self.assertIn('systemctl disable --now gc573-native-system.service', calls)
        self.assertIn('systemctl disable --now gc573-native-boot.service', calls)
        self.assertIn('rmmod gc573_native', calls)
        self.assertNotIn('rmmod -f', calls)

    def test_busy_module_reports_reboot_after_removing_the_rest(self):
        result = self.run_script(self.script, BUSY='1')
        self.assertEqual(result.returncode, 3)
        self.assertIn('reboot', result.stderr)
        self.assertEqual([i for i in self.OLD if (self.root / i).exists()], [])

    def test_clean_system_is_a_no_op(self):
        self.assertEqual(self.run_script(self.script).returncode, 0)
        (self.root / 'sys/module/gc573_native').rmdir()
        self.calls.unlink()
        result = self.run_script(self.script)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.called(), '')


class RemovalTest(Fixture):
    def setUp(self):
        super().setUp()
        self.fake('systemctl')
        self.put(self.project / 'tools/vfio-bind.sh',
                 '#!/bin/bash\necho "vfio-bind $*" >> "$CALLS"\nexit "${RELEASE_EXIT:-0}"\n', True)
        self.put(self.project / 'tools/retire-legacy.sh',
                 '#!/bin/bash\necho "retire-legacy" >> "$CALLS"\nexit "${LEGACY_EXIT:-0}"\n', True)
        self.files = [self.put(self.root / 'etc/systemd/system/gc573d.service'),
                      self.put(self.root / 'usr/local/bin/gc573d'),
                      self.put(self.root / 'usr/local/lib/gc573/vfio-bind'),
                      self.put(self.root / 'run/gc573/control.sock')]
        self.script = self.system_script('remove-system.sh')

    def test_stops_service_releases_card_and_removes_files(self):
        for _ in range(2):
            result = self.run_script(self.script)
            self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([p for p in self.files if p.exists()], [])
        self.assertFalse((self.root / 'usr/local/lib/gc573').exists())
        calls = self.called().splitlines()
        self.assertEqual(calls[:4], ['systemctl disable --now gc573d.service', 'systemctl daemon-reload',
                                     'vfio-bind --release', 'retire-legacy'])

    def test_release_failure_still_removes_and_old_module_is_reported(self):
        result = self.run_script(self.script, RELEASE_EXIT='1', LEGACY_EXIT='3')
        self.assertEqual(result.returncode, 3)
        self.assertIn('reboot', result.stderr)
        self.assertEqual([p for p in self.files if p.exists()], [])

    def uninstaller(self):
        source = (PROJECT / 'uninstall.sh').read_text().replace('$EUID -ne 0', '1 -eq 1')
        self.fake('sudo', 'exit "${SUDO_EXIT:-0}"\n')
        self.fake('python3')
        return self.put(self.project / 'uninstall.sh', source, True)

    def test_uninstall_runs_user_cleanup_after_system_removal(self):
        script = self.uninstaller()
        result = self.run_script(script, '--keep-settings')
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = self.called()
        self.assertLess(calls.index('sudo ' + str(self.project / 'tools/remove-system.sh')),
                        calls.index('remove-user.py --keep-settings'))
        self.calls.unlink()
        result = self.run_script(script, SUDO_EXIT='3')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('reboot', result.stdout)
        self.assertIn('remove-user.py', self.called())

    def test_uninstall_stops_when_system_removal_fails(self):
        result = self.run_script(self.uninstaller(), SUDO_EXIT='1')
        self.assertEqual(result.returncode, 1)
        self.assertNotIn('python3', self.called())


class ServicePolicyTest(unittest.TestCase):
    """Static checks: nothing the desktop user can change runs as root."""
    unit = (PROJECT / 'packaging/gc573d.service.in').read_text()

    def directives(self):
        pairs = [line.split('=', 1) for line in self.unit.splitlines() if '=' in line and not line.startswith('#')]
        return {key: value for key, value in pairs}, pairs

    def test_unit_runs_the_daemon_as_the_user_with_only_the_needed_limits(self):
        values, pairs = self.directives()
        expected = {'Type': 'notify', 'User': '@USER@', 'Environment': 'XDG_RUNTIME_DIR=/run/user/@UID@',
                    'RuntimeDirectory': 'gc573', 'RuntimeDirectoryMode': '0700',
                    'RuntimeDirectoryPreserve': 'yes', 'LimitMEMLOCK': 'infinity', 'LimitRTPRIO': '20',
                    'ExecStartPre': '+/usr/local/lib/gc573/vfio-bind @USER@',
                    'ExecStart': '/usr/local/bin/gc573d', 'Restart': 'on-failure',
                    'WantedBy': 'multi-user.target'}
        self.assertEqual({k: values.get(k) for k in expected}, expected)
        for key in ('RestartSec', 'TimeoutStopSec'):
            self.assertIn(key, values)
        keys = [key for key, _ in pairs]
        for forbidden in ('AmbientCapabilities', 'CapabilityBoundingSet', 'Group', 'SupplementaryGroups',
                          'PermissionsStartOnly', 'ExecStartPost', 'ExecStopPost', 'ExecReload'):
            self.assertNotIn(forbidden, keys)
        self.assertEqual(len([k for k in keys if k.startswith('Exec')]), 2)
        self.assertEqual(keys.count('User'), 1)

    def test_root_scripts_use_fixed_paths_and_never_link(self):
        for name in ('install-system.sh', 'remove-system.sh', 'retire-legacy.sh', 'vfio-bind.sh'):
            source = (PROJECT / 'tools' / name).read_text()
            code = '\n'.join(line for line in source.splitlines() if not line.lstrip().startswith('#'))
            with self.subTest(name):
                self.assertIn(FIXED_PATH, source)
                self.assertTrue(source.startswith('#!/'))
                self.assertIn('set -euo pipefail', source)
                self.assertNotRegex(code, re.compile(r'\bln\b|\bsource\b|^\s*\.\s', re.M))
                self.assertNotIn('sudoers', code if name != 'retire-legacy.sh' else '')
        installer = (PROJECT / 'tools/install-system.sh').read_text()
        self.assertIn('"$project/tools/vfio-bind.sh" "$lib/.vfio-bind.new"', installer)
        self.assertNotIn('setcap', installer)

    def test_vfio_bind_reads_nothing_from_its_environment(self):
        source = (PROJECT / 'tools/vfio-bind.sh').read_text()
        self.assertEqual(sorted(set(re.findall(r'\$\{?([A-Z_][A-Z0-9_]*)', source))), ['EUID'])

    def test_desktop_user_tools_never_run_the_checkout_as_root(self):
        for name in ('install.sh', 'uninstall.sh'):
            source = (PROJECT / name).read_text()
            for line in re.findall(r'sudo (.*)', source):
                with self.subTest(line=line):
                    # Root runs only fixed system commands or checkout scripts the
                    # user explicitly invokes; never the built daemon.
                    self.assertNotIn('.build', line)
                    self.assertNotIn('make', line.split()[0])


if __name__ == '__main__':
    unittest.main()
