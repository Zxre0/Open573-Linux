#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Builds gc573d and runs every test that needs no card and no root.
set -euo pipefail
project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$project"
make
mkdir -p .build/tests
# The register protocol, shared by the daemon and every C test.
sources=(driver/*.c)
for test in tests/*_test.c; do
    output=".build/tests/$(basename "$test" .c)"
    "${CC:-cc}" -std=gnu11 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
        -fno-omit-frame-pointer -Idriver "$test" "${sources[@]}" -o "$output"
    "$output"
done

# ---- Daemon unit tests (tests/daemon/*_test.c) ------------------------------
# Each runs against a fake: no card, no PipeWire. NAME, then compiler arguments.
daemon_test() {
    local name=$1
    shift
    "${CC:-cc}" -std=gnu11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
        -fno-omit-frame-pointer -pthread -Idriver -Idaemon -Itests/daemon "$@" \
        -o ".build/tests/$name"
    ".build/tests/$name"
}
daemon_test control_test tests/daemon/control_test.c daemon/control.c
daemon_test vfio_test tests/daemon/vfio_test.c daemon/vfio.c
daemon_test status_test tests/daemon/status_test.c daemon/status.c "${sources[@]}"
daemon_test engine_test tests/daemon/engine_test.c daemon/engine.c "${sources[@]}"
daemon_test startup_test tests/daemon/startup_test.c daemon/startup.c
# card.c is included by its test: once with the real engine (which the fake
# card cannot satisfy) and once with a stand-in engine that registers.
daemon_test card_test tests/daemon/card_test.c daemon/startup.c daemon/status.c \
    daemon/engine.c "${sources[@]}"
daemon_test card_stub_test -DCARD_TEST_STUB_ENGINE tests/daemon/card_test.c \
    daemon/startup.c daemon/status.c "${sources[@]}"
# ------------------------------------------------------------------------------

python3 -m unittest discover -s tests -p '*_test.py'
for script in ./*.sh tools/*.sh; do bash -n "$script"; done
if command -v shellcheck >/dev/null; then
    shellcheck ./*.sh tools/*.sh
fi
