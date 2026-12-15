#!/usr/bin/env bash
# Flash the built firmware through Windows esptool on COM10 (override with PORT=COMx).
set -euo pipefail
cd "$(dirname "$0")/../build"
esptool.exe --chip esp32p4 -p "${PORT:-COM10}" -b 460800 write-flash "@flash_args"
