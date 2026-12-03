#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The experimental 144 Hz opt-in never offers capture above 60 fps.

Formerly this checked the V4L2 frame-interval enumerator. The PipeWire
source now offers rates from the shared helpers in driver/gc573_modes.h
(gc573_capture_profile_max_fps, then gc573_capture_rate), so the same
guarantees are checked there. Host-side only, not hardware evidence.
"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

PROJECT = Path(__file__).resolve().parents[1]
PROGRAM = r'''
#include <assert.h>
#include "gc573_modes.h"
int main(void) {
    unsigned int requested, maximum;
    /* Gen2 x4: native 1440p120 is offered without the opt-in. */
    assert(gc573_capture_profile_max_fps(2560, 1440, 16000, 0) == 120);
    assert(gc573_capture_rate(120, gc573_capture_profile_max_fps(2560, 1440, 16000, 0)) == 120);
    /* With the opt-in, every offered rate stays at or below 60. */
    maximum = gc573_capture_profile_max_fps(2560, 1440, 16000, 1);
    assert(maximum == 60);
    for (requested = 0; requested <= 240; requested++)
        assert(gc573_capture_rate(requested, maximum) <= 60);
    /* A narrower link offers no 1440p capture at all, opt-in or not. */
    assert(!gc573_capture_profile_max_fps(2560, 1440, 15999, 0));
    assert(!gc573_capture_profile_max_fps(2560, 1440, 15999, 1));
    assert(!gc573_capture_rate(60, 0));
    /* 1080p and 720p stay at 60 in every case. */
    assert(gc573_capture_profile_max_fps(1920, 1080, 8000, 1) == 60);
    assert(gc573_capture_profile_max_fps(1280, 720, 16000, 0) == 60);
    return 0;
}
'''


class ExperimentalRatesTest(unittest.TestCase):
    def test_opt_in_never_offers_more_than_60(self):
        with tempfile.TemporaryDirectory(prefix='gc573-rates-') as temp:
            path = Path(temp)
            (path / 'test.c').write_text(PROGRAM)
            compiled = subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11',
                '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                '-fno-omit-frame-pointer', '-I' + str(PROJECT.parent / 'driver'),
                str(path / 'test.c'), '-o', str(path / 'test')], capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            result = subprocess.run([str(path / 'test')], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == '__main__':
    unittest.main()
