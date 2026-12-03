#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Remove project-owned user artifacts; never delete the checkout or recordings.

--legacy removes only what the kernel-module versions left in this account
(login unit, start lock, per-kernel module builds); ./install.sh uses it when
upgrading and keeps the launchers and saved settings.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

PROJECT = Path(__file__).resolve().parents[1]
LOGIN_UNIT = 'gc573-native.service'
LAUNCHERS = ('control', 'preview')


def remove(path):
    # A symlink is removed itself, never followed into another directory.
    if path.is_symlink() or path.is_file():
        path.unlink()
    elif path.is_dir():
        shutil.rmtree(path)


def config_home(home, environ):
    return Path(environ.get('XDG_CONFIG_HOME') or home / '.config')


def legacy(project, home, environ, run=subprocess.run):
    unit = config_home(home, environ) / 'systemd/user' / LOGIN_UNIT
    if unit.is_symlink() or unit.exists():
        # Stop it first so it cannot load the old module again.
        run(['systemctl', '--user', 'disable', '--now', LOGIN_UNIT], check=False)
        remove(unit)
        run(['systemctl', '--user', 'daemon-reload'], check=False)
    if environ.get('XDG_RUNTIME_DIR'):
        remove(Path(environ['XDG_RUNTIME_DIR']) / 'gc573-native-start.lock')
    remove(project / '.build/modules')
    patterns = ('*.o', '*.ko', '*.mod', '*.mod.c', '.*.cmd', '*.o.d',
                'Module.symvers', 'modules.order', '.tmp_versions')
    for pattern in patterns:
        for path in (project / 'driver').glob(pattern):
            remove(path)
    for path in (project / 'reports').glob('auto-*.log'):
        remove(path)
    remove(project / 'reports/automatic-build.log')


def cleanup(project, home, environ, keep_settings=False, run=subprocess.run):
    legacy(project, home, environ, run)
    data = Path(environ.get('XDG_DATA_HOME') or home / '.local/share')
    names = set(LAUNCHERS)
    names.update(path.stem.removeprefix('gc573-') for path in (project / 'packaging').glob('gc573-*.desktop'))
    for name in names:
        remove(home / f'.local/bin/gc573-{name}')
        remove(data / f'applications/gc573-{name}.desktop')
    if not keep_settings:
        remove(config_home(home, environ) / 'gc573-control')
    # State of a gc573d started by hand (the service keeps its own in /run/gc573).
    remove(Path(environ.get('XDG_STATE_HOME') or home / '.local/state') / 'gc573')
    if environ.get('XDG_RUNTIME_DIR'):
        remove(Path(environ['XDG_RUNTIME_DIR']) / 'gc573')
    # Only outputs of make and tools/test.sh, not .build backups, private
    # research, source archives or recordings in reports/.
    for name in ('gc573d', 'obj', 'tests'):
        remove(project / '.build' / name)
    for directory in ('app', 'tools', 'tests'):
        remove(project / directory / '__pycache__')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--keep-settings', action='store_true')
    parser.add_argument('--legacy', action='store_true')
    args = parser.parse_args()
    if os.geteuid() == 0:
        parser.error('Run ./uninstall.sh as the normal desktop user.')
    if args.legacy:
        legacy(PROJECT, Path.home(), os.environ)
    else:
        cleanup(PROJECT, Path.home(), os.environ, args.keep_settings)


if __name__ == '__main__':
    main()
