#!/bin/sh
# SPDX-License-Identifier: MIT
# The scripted terminal sessions of setup: a Python pty harness drives tests/test_setup_tty_host,
# which runs gs_setup() on a fixture host with a real terminal. Offline; nothing touches the machine it runs on.
#   usage: sh tests/setup-tty/test-setup-tty.sh   (make check builds the host first)
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH='' cd -- "$here/../.." && pwd)
GS_SETUP_TTY_HOST=${GS_SETUP_TTY_HOST:-$repo/tests/test_setup_tty_host}
export GS_SETUP_TTY_HOST
if [ ! -x "$GS_SETUP_TTY_HOST" ]; then
	echo "test-setup-tty: $GS_SETUP_TTY_HOST is missing; run make tests/test_setup_tty_host" >&2
	exit 2
fi
if ! command -v python3 >/dev/null 2>&1; then
	echo "test-setup-tty: python3 is missing; the terminal sessions cannot run" >&2
	exit 2
fi
# No bytecode: a tracked or ignored __pycache__ written by the run would make the tree dirty.
PYTHONDONTWRITEBYTECODE=1
export PYTHONDONTWRITEBYTECODE
exec python3 "$here/cases.py"
