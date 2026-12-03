#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Switch the GC573 operating mode through the running gc573d driver.

The driver saves an accepted mode for its next start. It needs no administrator rights.
"""
import argparse
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'app'))
import gc573_client as client  # noqa: E402

ACQUISITION_SECONDS = 30


def check_acquisition(mode, status=client.status, sleep=time.sleep):
    """Follow HDMI setup after the switch; raise if it stopped."""
    for _ in range(ACQUISITION_SECONDS):
        data = status()
        if data.get('daemon_state') == 'stopped':
            raise RuntimeError(data.get('daemon_last_error') or 'the driver stopped the card')
        if data.get('daemon_busy') == 1 or 'input_present' not in data:
            sleep(1)
            continue
        if (bool(data.get('passthrough_only')) != (mode == 'passthrough') or
                bool(data.get('scaled_capture')) != (mode == 'scaled')):
            raise RuntimeError('Loaded mode does not match the requested mode')
        prefix = 'external' if mode == 'passthrough' else 'combined' if mode == 'scaled' else 'hdmi'
        if data.get(prefix + '_error', 0):
            raise RuntimeError(f"stopped at phase {data.get(prefix + '_phase')}, "
                               f"error {data[prefix + '_error']}")
        if data.get('external_active' if mode == 'passthrough' else 'hdmi_ready') == 1:
            return True
        sleep(1)
    return False


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('mode', choices=client.MODES)
    parser.add_argument('--no-wait', action='store_true',
                        help='return once the driver accepted the mode')
    args = parser.parse_args(argv)
    if args.mode == 'passthrough':
        print('Passthrough mode disables host video and audio capture.', flush=True)
    print(f'Switching to {args.mode} mode; this can take up to a minute…', flush=True)
    try:
        reply = client.set_mode(args.mode)
    except (client.Unavailable, client.RequestFailed) as exc:
        return f'Mode switch failed; the saved mode was not changed: {exc}'
    if reply:
        print(f'Saved {args.mode} mode; {reply.partition(":")[2].strip() or reply}. '
              'Setup finishes by itself when the signal appears.')
        return 0
    print(f'Saved {args.mode} mode for the next start.', flush=True)
    if args.no_wait:
        return 0
    try:
        if not check_acquisition(args.mode):
            print('Still waiting for HDMI acquisition; GC573 Control shows its progress.')
    except client.Unavailable as exc:
        return f'Lost contact with the driver after the switch: {exc}'
    except RuntimeError as exc:
        return f'{args.mode.capitalize()} mode is active, but HDMI setup failed: {exc}'
    return 0


if __name__ == '__main__':
    sys.exit(main())
