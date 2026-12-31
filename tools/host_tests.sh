#!/usr/bin/env bash
# Tests of the recorder's file handling and the firmware-update check, run on this PC
# against a temporary folder: no board, no card. Usage: tools/host_tests.sh [source-dir] [case]
# source-dir defaults to main/; give another copy of it to test an earlier version.
set -uo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
src="$(realpath "${1:-$here/main}")"
cd "$here/test/host"
export HOST_TMP="${HOST_TMP:-$(mktemp -d)}"
flags="-std=gnu11 -O0 -g -Wall -Wno-unused-function -Wno-unused-variable -Istubs -I$src -DCONFIG_SHED_FILE_SECONDS=900 -DCONFIG_SHED_TEST_MAX_FILES=0"
wraps="-Wl,--wrap=stat,--wrap=open,--wrap=unlink,--wrap=rename,--wrap=truncate,--wrap=mkdir,--wrap=opendir,--wrap=write,--wrap=gettimeofday"
status=0
gcc $flags -DRECORDER_C="\"$src/recorder.c\"" t_recorder.c -o "$HOST_TMP/t_recorder" $wraps -lm || exit 2
"$HOST_TMP/t_recorder" ${2:-} || status=1
if [ -f t_ota.c ] && [ -z "${2:-}" ]; then
    gcc $flags -DOTA_C="\"$src/ota_confirm.c\"" t_ota.c -o "$HOST_TMP/t_ota" || exit 2
    "$HOST_TMP/t_ota" || status=1
fi
rm -rf "$HOST_TMP"
exit $status
