#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
apps_root=$(CDPATH= cd -- "$script_dir/.." && pwd)

if [ -z "${MM_MODULES:-}" ]; then
    echo "configure_pico_servo_driver: set MM_MODULES to the modules.cpp installation directory" >&2
    exit 2
fi
if [ ! -x "$MM_MODULES/configure" ]; then
    echo "configure_pico_servo_driver: cannot run $MM_MODULES/configure" >&2
    exit 2
fi

exec "$MM_MODULES/configure" \
    --target arm-none-eabi \
    --compiler arm-none-eabi-g++ \
    --c-compiler arm-none-eabi-gcc \
    --sdk pico-arm \
    --board pico \
    --build debug \
    "$apps_root/ServoCommander/mm.mdy"
