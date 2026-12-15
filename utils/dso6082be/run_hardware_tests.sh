#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Run the DSO-6082BE hardware tests (scope connected, CH1 probe on the probe compensation
# output, CH2 open). Uses python3-usb and python3-pytest if installed, otherwise a private
# virtual environment in ~/.cache/openhantek/dso6082be-venv.
# Extra arguments are passed to pytest, e.g. -k samplerate
set -e
here=$(cd "$(dirname "$0")" && pwd)
if python3 -c 'import usb, pytest' 2>/dev/null; then
    python=python3
else
    venv=${XDG_CACHE_HOME:-$HOME/.cache}/openhantek/dso6082be-venv
    if [ ! -x "$venv/bin/python" ]; then
        echo "creating $venv"
        python3 -m venv "$venv"
        "$venv/bin/pip" install -q -r "$here/requirements.txt"
    fi
    python=$venv/bin/python
fi
cd "$here"
exec "$python" -m pytest -v -p no:cacheprovider test_hardware.py "$@"
