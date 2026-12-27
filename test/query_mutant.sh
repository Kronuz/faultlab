#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Germán Méndez Bravo (Kronuz)
# The mutant of the device-flush query: filesystem::syncs_need_device_flush answers the opposite
# (false for macOS plain). It rebuilds model_test and runs it; the test must fail.
# usage: test/query_mutant.sh [BUILD_DIR]   (from the checkout root)
# Exits 127 when the mutant does not apply or build, which never counts as a failing test;
# otherwise the test's own status. filesystem.h is restored on exit.
build=${1:-build-mutant}
trap 'git checkout -- include/faultlab/faultfs/filesystem.h' EXIT
python3 - <<'PY' || exit 127
import sys
from pathlib import Path
path = Path("include/faultlab/faultfs/filesystem.h")
old, new = "return !persists(call_at(sync_site::file), platform_);", "return persists(call_at(sync_site::file), platform_);"
text = path.read_text()
if text.count(old) != 1:
    sys.exit(f"{path}: {text.count(old)} occurrences, expected 1")
path.write_text(text.replace(old, new))
PY
cmake -G Ninja -S . -B "$build" -DCMAKE_BUILD_TYPE=Debug >/dev/null || exit 127
cmake --build "$build" -j4 --target faultlab_model_test || exit 127
echo "mutant built: query"
"$build/faultlab_model_test"
