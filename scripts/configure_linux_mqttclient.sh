#!/bin/sh
# Configure MQTTClient for this Linux machine. Writes MQTTClient/settings.hpp
# from the environment first (MQTT_SERVER is required; the Wi-Fi settings
# are not used, since Linux uses the host's network), then configures the
# native SDL board as configure-linux.sh does. Building needs
# libmosquitto-dev and libssl-dev; see MQTTClient/README.md.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
apps_root=$(CDPATH= cd -- "$script_dir/.." && pwd)

if [ "$#" -ne 0 ]; then
    echo "usage: configure_linux_mqttclient.sh" >&2
    exit 64
fi
if ! pkg-config --exists libmosquitto openssl 2>/dev/null; then
    echo "configure_linux_mqttclient: libmosquitto or OpenSSL is not installed (apt install libmosquitto-dev libssl-dev)" >&2
    exit 65
fi

"$script_dir/mqttclient-settings.sh"
exec "$script_dir/configure-linux.sh" "$apps_root/MQTTClient/mm.mdy"
