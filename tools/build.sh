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
rm -f sdkconfig
# The build date and time shown on the page are fixed when this one file is compiled,
# so have it compiled afresh each time.
rm -f build/esp-idf/esp_app_format/CMakeFiles/__idf_esp_app_format.dir/esp_app_desc.c.obj
idf.py -DSDKCONFIG_DEFAULTS="$defaults" build
