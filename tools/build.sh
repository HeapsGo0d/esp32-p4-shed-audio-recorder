#!/usr/bin/env bash
# Build the P4 firmware. Wi-Fi details come from wifi.local (SSID=... / PASSWORD=...),
# which is never committed. Usage: tools/build.sh [c6update] [test]  (each adds sdkconfig.<name>)
set -euo pipefail
cd "$(dirname "$0")/.."
source ~/esp/esp-idf/export.sh >/dev/null 2>&1

defaults="sdkconfig.defaults"
if [ -f wifi.local ]; then
    esc() { sed -e 's/\r$//' -e 's/\\/\\\\/g' -e 's/"/\\"/g'; }
    ssid=$(grep -m1 '^SSID=' wifi.local | cut -d= -f2- | esc)
    pass=$(grep -m1 '^PASSWORD=' wifi.local | cut -d= -f2- | esc)
    printf 'CONFIG_SHED_WIFI_SSID="%s"\nCONFIG_SHED_WIFI_PASSWORD="%s"\n' "$ssid" "$pass" > sdkconfig.wifi
    defaults="$defaults;sdkconfig.wifi"
fi
for opt in "$@"; do [ -f "sdkconfig.$opt" ] && defaults="$defaults;sdkconfig.$opt"; done
if false; then
    defaults="$defaults;sdkconfig.c6update"
fi
rm -f sdkconfig
idf.py -DSDKCONFIG_DEFAULTS="$defaults" build
