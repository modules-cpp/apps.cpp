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
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
settings="$script_dir/../MQTTClient/settings.hpp"

fail() {
    echo "mqttclient-settings: $*" >&2
    exit 65
}

# A C++ string literal body: backslash and quote escaped. A value with a
# newline or another control character is refused rather than mangled.
literal() {
    case "$1" in
        *[[:cntrl:]]*) fail "$2 contains a control character" ;;
    esac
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

if [ "$unique" = 1 ]; then unique_value=true; else unique_value=false; fi

umask 077
temporary="$settings.tmp.$$"
trap 'rm -f "$temporary"' EXIT
cat > "$temporary" <<HEADER
// MQTTClient settings, written by scripts/mqttclient-settings.sh.
// It holds the Wi-Fi passphrase and the broker password: never commit it.
#pragma once

#include <string_view>

namespace mqttclient::settings {

inline constexpr std::string_view wifi_ssid = "$(literal "$ssid" WIFI_SSID)";
inline constexpr std::string_view wifi_password = "$(literal "$wifi_password" WIFI_PASSWORD)";
inline constexpr std::string_view broker = "$(literal "$server" MQTT_SERVER)";
inline constexpr unsigned int port = $port;
inline constexpr std::string_view username = "$(literal "$username" MQTT_USERNAME)";
inline constexpr std::string_view password = "$(literal "$password" MQTT_PASSWORD)";
inline constexpr std::string_view device_name = "$(literal "$device" MQTT_DEVICE_NAME)";
inline constexpr bool unique_topic = $unique_value;
inline constexpr int led_gpio = $led;
inline constexpr char temperature_units = '$units';

}  // namespace mqttclient::settings
HEADER
mv "$temporary" "$settings"
trap - EXIT
echo "mqttclient-settings: wrote $settings for $device on $server:$port"
