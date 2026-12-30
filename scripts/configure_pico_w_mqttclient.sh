#!/bin/sh
# Configure MQTTClient for a Wi-Fi Pico: pico-w by default, or the board
# given (pico2-w-arm, pico2-w-riscv). Writes MQTTClient/settings.hpp from the
# environment first; see scripts/mqttclient-settings.sh for the variables.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
apps_root=$(CDPATH= cd -- "$script_dir/.." && pwd)

if [ "$#" -gt 1 ]; then
    echo "usage: configure_pico_w_mqttclient.sh [pico-w|pico2-w-arm|pico2-w-riscv]" >&2
    exit 64
fi
board=${1:-pico-w}
case "$board" in
    pico-w|pico2-w-arm)
        sdk=pico-arm compiler=arm-none-eabi-g++ c_compiler=arm-none-eabi-gcc
        target=arm-none-eabi ;;
    pico2-w-riscv)
        sdk=pico-riscv compiler=riscv32-pico-elf-g++ c_compiler=riscv32-pico-elf-gcc
        target=riscv32-pico-elf ;;
    *)
        echo "configure_pico_w_mqttclient: $board is not a Wi-Fi Pico board" >&2
        exit 64 ;;
esac

if [ -z "${MM_MODULES:-}" ] || [ ! -x "$MM_MODULES/configure" ]; then
    echo "configure_pico_w_mqttclient: set MM_MODULES to the modules.cpp installation directory" >&2
    exit 65
fi

if [ -z "${WIFI_SSID:-}" ]; then
    echo "configure_pico_w_mqttclient: set WIFI_SSID to the network the Pico joins" >&2
    exit 65
fi

"$script_dir/mqttclient-settings.sh"

exec "$MM_MODULES/configure" \
    --target "$target" \
    --compiler "$compiler" \
    --c-compiler "$c_compiler" \
    --sdk "$sdk" \
    --board "$board" \
    --build debug \
    "$apps_root/MQTTClient/mm.mdy"
