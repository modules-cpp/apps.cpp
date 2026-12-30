#!/bin/sh
# Write MQTTClient/settings.hpp from the environment.
#
# Required: MQTT_SERVER, and on a Wi-Fi Pico WIFI_SSID (the Pico configure
# script checks it; Linux uses the host's network). WIFI_PASSWORD may be
# empty for an open network. Optional: MQTT_PORT (1883), MQTT_USERNAME, MQTT_PASSWORD,
# MQTT_DEVICE_NAME (pico), MQTT_UNIQUE_TOPIC (0 or 1), MQTT_LED_GPIO (none),
# TEMPERATURE_UNITS (C or F).
#
# The file holds the Wi-Fi passphrase and broker password. It is ignored by
# git and written readable by its owner only.
#
# Written for mm.shell, modules.cpp's shell, as well as /bin/sh: no umask, no
# $$, no character classes in case patterns, and a function as trap action.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
settings="$script_dir/../MQTTClient/settings.hpp"

fail() {
    echo "mqttclient-settings: $*" >&2
    exit 65
}

# A value with a newline or another control character is refused rather
# than mangled. tr deletes every control byte; a value it changes had one.
# This runs before the file is written, not inside the here-document, where
# a failure would end only the substitution.
plain() {
    cleaned=$(printf '%s' "$1" | tr -d '\000-\037\177')
    [ "$cleaned" = "$1" ] || fail "$2 contains a control character"
}

# A C++ string literal body: backslash and quote escaped.
literal() {
    printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g'
}

if [ "$#" -ne 0 ]; then
    echo "usage: mqttclient-settings.sh" >&2
    exit 64
fi

[ -n "${MQTT_SERVER:-}" ] || fail "set MQTT_SERVER"
ssid=${WIFI_SSID:-}
wifi_password=${WIFI_PASSWORD:-}
server=$MQTT_SERVER
port=${MQTT_PORT:-1883}
username=${MQTT_USERNAME:-}
password=${MQTT_PASSWORD:-}
device=${MQTT_DEVICE_NAME:-pico}
unique=${MQTT_UNIQUE_TOPIC:-0}
led=${MQTT_LED_GPIO:--1}
units=${TEMPERATURE_UNITS:-C}

[ "${#ssid}" -le 32 ] || fail "WIFI_SSID is longer than 32 bytes"
[ -z "$wifi_password" ] || [ "${#wifi_password}" -ge 8 ] && [ "${#wifi_password}" -le 63 ] ||
    fail "WIFI_PASSWORD must be empty (open network) or 8 to 63 characters"
case "$port" in ''|*[!0-9]*) fail "MQTT_PORT must be a number" ;; esac
[ "$port" -ge 1 ] && [ "$port" -le 65535 ] || fail "MQTT_PORT must be 1 to 65535"
[ -z "$password" ] || [ -n "$username" ] || fail "MQTT_PASSWORD needs MQTT_USERNAME"
[ -n "$device" ] && [ "${#device}" -le 64 ] || fail "MQTT_DEVICE_NAME must be 1 to 64 bytes"
case "$unique" in 0) unique=0 ;; 1) unique=1 ;; *) fail "MQTT_UNIQUE_TOPIC must be 0 or 1" ;; esac
case "$led" in -1) ;; ''|*[!0-9]*) fail "MQTT_LED_GPIO must be a GPIO number" ;; esac
case "$units" in C|F) ;; *) fail "TEMPERATURE_UNITS must be C or F" ;; esac
plain "$ssid" WIFI_SSID
plain "$wifi_password" WIFI_PASSWORD
plain "$server" MQTT_SERVER
plain "$username" MQTT_USERNAME
plain "$password" MQTT_PASSWORD
plain "$device" MQTT_DEVICE_NAME

if [ "$unique" = 1 ]; then unique_value=true; else unique_value=false; fi

# Every literal is made before the trap is set and none inside the
# here-document: mm.shell runs the EXIT trap at the end of a command
# substitution too, which would remove the file while it is written.
ssid_literal=$(literal "$ssid")
wifi_password_literal=$(literal "$wifi_password")
server_literal=$(literal "$server")
username_literal=$(literal "$username")
password_literal=$(literal "$password")
device_literal=$(literal "$device")

# mktemp makes a unique file its owner alone can read, beside the settings
# so the rename below is atomic.
temporary=$(mktemp "$settings.tmp.XXXXXX")
remove_temporary() {
    rm -f "$temporary"
}
trap remove_temporary EXIT INT TERM
cat > "$temporary" <<HEADER
// MQTTClient settings, written by scripts/mqttclient-settings.sh.
// It holds the Wi-Fi passphrase and the broker password: never commit it.
#pragma once

#include <string_view>

namespace mqttclient::settings {

inline constexpr std::string_view wifi_ssid = "$ssid_literal";
inline constexpr std::string_view wifi_password = "$wifi_password_literal";
inline constexpr std::string_view broker = "$server_literal";
inline constexpr unsigned int port = $port;
inline constexpr std::string_view username = "$username_literal";
inline constexpr std::string_view password = "$password_literal";
inline constexpr std::string_view device_name = "$device_literal";
inline constexpr bool unique_topic = $unique_value;
inline constexpr int led_gpio = $led;
inline constexpr char temperature_units = '$units';

}  // namespace mqttclient::settings
HEADER
mv "$temporary" "$settings"
trap - EXIT INT TERM
echo "mqttclient-settings: wrote $settings for $device on $server:$port"
