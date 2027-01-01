#!/bin/sh
# Write MQTTClient/settings.hpp from the environment.
#
# Required: MQTT_SERVER, and on a Wi-Fi Pico WIFI_SSID (the Pico configure
# script checks it; Linux uses the host's network). WIFI_PASSWORD may be
# empty for an open network. Optional: MQTT_TLS (0 or 1), MQTT_PORT (1883, or
# 8883 when MQTT_TLS=1), MQTT_CA_FILE, MQTT_CLIENT_CERT, MQTT_CLIENT_KEY,
# MQTT_TLS_SERVER_NAME, MQTT_TLS_VERSION (any, 1.2, or 1.3), MQTT_TLS_INSECURE
# (0 or 1), MQTT_USERNAME, MQTT_PASSWORD, MQTT_DEVICE_NAME (pico),
# MQTT_UNIQUE_TOPIC (0 or 1), MQTT_LED_GPIO (none), TEMPERATURE_UNITS (C or F).
#
# The file holds the Wi-Fi passphrase, broker password, and optional client
# private key. It is ignored by git and written readable by its owner only.
#
# Written for mm.shell, modules.cpp's shell, as well as /bin/sh.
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

check_pem_file() { # FILE VAR KIND (cert|key)
    [ -f "$1" ] && [ -r "$1" ] || fail "$2 is not a readable file: $1"
    size=$(wc -c < "$1")
    [ "$size" -ge 1 ] && [ "$size" -le 4096 ] || fail "$2 must be 1 to 4096 bytes"
    bad_bytes=$(tr -d '\011\012\015\040-\176' < "$1" | wc -c)
    [ "$bad_bytes" -eq 0 ] || fail "$2 must be a PEM text file"
    case "$3" in
        cert)
            grep -q -- '-----BEGIN CERTIFICATE-----' "$1" &&
                grep -q -- '-----END CERTIFICATE-----' "$1" ||
                fail "$2 does not contain a PEM certificate"
            ;;
        key)
            if grep -q -- 'ENCRYPTED' "$1"; then
                fail "$2 must not be an encrypted private key"
            fi
            grep -q -- '-----BEGIN .*PRIVATE KEY-----' "$1" &&
                grep -q -- '-----END .*PRIVATE KEY-----' "$1" ||
                fail "$2 does not contain a PEM private key"
            ;;
    esac
}

pem_literal() {
    if [ -z "$1" ]; then
        printf '    ""'
        return
    fi
    tr -d '\015' < "$1" | sed 's/\\/\\\\/g; s/"/\\"/g; s/^/    "/; s/$/\\n"/'
}

if [ "$#" -ne 0 ]; then
    echo "usage: mqttclient-settings.sh" >&2
    exit 64
fi

[ -n "${MQTT_SERVER:-}" ] || fail "set MQTT_SERVER"
ssid=${WIFI_SSID:-}
wifi_password=${WIFI_PASSWORD:-}
server=$MQTT_SERVER
tls=${MQTT_TLS:-0}
case "$tls" in 0) default_port=1883 ;; 1) default_port=8883 ;; *) fail "MQTT_TLS must be 0 or 1" ;; esac
port=${MQTT_PORT:-$default_port}
tls_insecure=${MQTT_TLS_INSECURE:-0}
tls_version=${MQTT_TLS_VERSION:-any}
tls_server_name=${MQTT_TLS_SERVER_NAME:-}
ca_file=${MQTT_CA_FILE:-}
client_cert_file=${MQTT_CLIENT_CERT:-}
client_key_file=${MQTT_CLIENT_KEY:-}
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
case "$tls_insecure" in 0|1) ;; *) fail "MQTT_TLS_INSECURE must be 0 or 1" ;; esac
case "$tls_version" in
    any|ANY) tls_version=any ;;
    1.2|1.3) ;;
    *) fail "MQTT_TLS_VERSION must be any, 1.2, or 1.3" ;;
esac
[ "${#tls_server_name}" -le 128 ] || fail "MQTT_TLS_SERVER_NAME is longer than 128 bytes"
has_cert=0
if [ -n "$client_cert_file" ]; then has_cert=1; fi
has_key=0
if [ -n "$client_key_file" ]; then has_key=1; fi
[ "$has_cert" = "$has_key" ] || fail "MQTT_CLIENT_CERT and MQTT_CLIENT_KEY must be set together"
[ -z "$ca_file" ] || check_pem_file "$ca_file" MQTT_CA_FILE cert
[ -z "$client_cert_file" ] || check_pem_file "$client_cert_file" MQTT_CLIENT_CERT cert
[ -z "$client_key_file" ] || check_pem_file "$client_key_file" MQTT_CLIENT_KEY key
[ -z "$password" ] || [ -n "$username" ] || fail "MQTT_PASSWORD needs MQTT_USERNAME"
[ -n "$device" ] && [ "${#device}" -le 64 ] || fail "MQTT_DEVICE_NAME must be 1 to 64 bytes"
case "$unique" in 0) unique=0 ;; 1) unique=1 ;; *) fail "MQTT_UNIQUE_TOPIC must be 0 or 1" ;; esac
case "$led" in -1) ;; ''|*[!0-9]*) fail "MQTT_LED_GPIO must be a GPIO number" ;; esac
case "$units" in C|F) ;; *) fail "TEMPERATURE_UNITS must be C or F" ;; esac
plain "$ssid" WIFI_SSID
plain "$wifi_password" WIFI_PASSWORD
plain "$server" MQTT_SERVER
plain "$tls_server_name" MQTT_TLS_SERVER_NAME
plain "$username" MQTT_USERNAME
plain "$password" MQTT_PASSWORD
plain "$device" MQTT_DEVICE_NAME

if [ "$unique" = 1 ]; then unique_value=true; else unique_value=false; fi
if [ "$tls" = 1 ]; then tls_value=true; else tls_value=false; fi
if [ "$tls_insecure" = 1 ]; then tls_verify_value=false; else tls_verify_value=true; fi

ssid_literal=$(literal "$ssid")
wifi_password_literal=$(literal "$wifi_password")
server_literal=$(literal "$server")
tls_server_name_literal=$(literal "$tls_server_name")
username_literal=$(literal "$username")
password_literal=$(literal "$password")
device_literal=$(literal "$device")
ca_pem_literal=$(pem_literal "$ca_file")
client_cert_literal=$(pem_literal "$client_cert_file")
client_key_literal=$(pem_literal "$client_key_file")

# mktemp makes a unique file its owner alone can read, beside the settings
# so the rename below is atomic.
temporary=$(mktemp "$settings.tmp.XXXXXX")
remove_temporary() {
    rm -f "$temporary"
}
trap remove_temporary EXIT INT TERM
cat > "$temporary" <<HEADER
// MQTTClient settings, written by scripts/mqttclient-settings.sh.
// It holds the Wi-Fi passphrase, broker password, and TLS key: never commit it.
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
inline constexpr bool tls = $tls_value;
inline constexpr bool tls_verify = $tls_verify_value;
inline constexpr std::string_view tls_version = "$tls_version";
inline constexpr std::string_view tls_server_name = "$tls_server_name_literal";
inline constexpr std::string_view ca_pem =
$ca_pem_literal;
inline constexpr std::string_view client_cert_pem =
$client_cert_literal;
inline constexpr std::string_view client_key_pem =
$client_key_literal;

}  // namespace mqttclient::settings
HEADER
mv "$temporary" "$settings"
trap - EXIT INT TERM
if [ "$tls" = 1 ]; then
    echo "mqttclient-settings: wrote $settings for $device on $server:$port (TLS)"
else
    echo "mqttclient-settings: wrote $settings for $device on $server:$port"
fi
