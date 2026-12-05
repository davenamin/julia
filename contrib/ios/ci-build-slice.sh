#!/usr/bin/env bash
# Wrapper around contrib/ios/build-xcframework.sh for CI jobs: streams the log
# and, on failure, surfaces the first failing make targets and compiler /
# configure errors in collapsible GitHub Actions groups.

set -euo pipefail

out_dir="${1:?usage: ci-build-slice.sh <output-dir> [log-file]}"
log="${2:-${RUNNER_TEMP:-/tmp}/ios-build.log}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if ! "$SCRIPT_DIR/build-xcframework.sh" "$out_dir" 2>&1 | tee "$log"; then
    echo "::group::first failing make targets, with the output before each"
    grep -v 'Waiting for unfinished jobs' "$log" \
        | grep -n -m 3 -B 30 -E 'make(\[[0-9]+\])?: \*\*\* ' || true
    echo "::endgroup::"
    echo "::group::compiler and configure errors"
    grep -E -A 3 '(^|[^-])error: |fatal error|configure: error|CMake Error|^ld: [^w]|Undefined symbols' "$log" \
        | awk '!seen[$0]++' | head -80 || true
    echo "::endgroup::"
    exit 1
fi
