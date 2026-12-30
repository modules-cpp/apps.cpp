#!/bin/sh
# Run MQTTClient built for Linux, from MQTTClient/data/, where save_settings
# writes mqttclient.json. Standard input and output are its MCP server, so an
# MCP client can launch this script as a stdio server. Nothing else may
# write to standard output, so errors go to standard error.
set -eu

app_root=$(CDPATH= cd -- "$(dirname -- "$0")/../MQTTClient" && pwd)
project_root=$(CDPATH= cd -- "$app_root/.." && pwd)
# The Linux build for this machine's architecture, wherever the shared
# configuration points now: configuring a Pico afterwards leaves it in place.
build_dir="out-target-$(uname -m)-linux-gnu"
binary="$project_root/$build_dir/MQTTClient/mqttclient"
if [ ! -x "$binary" ]; then
    echo "MQTTClient: no Linux build in $build_dir; run" \
        "scripts/configure_linux_mqttclient.sh, then build in MQTTClient/" >&2
    exit 65
fi
# The saved settings hold passwords in plain text, so the directory they are
# saved in is its user's alone. (mm.shell has no umask; the directory's mode
# protects the file whatever mode the app creates it with.)
mkdir -p "$app_root/data"
chmod 700 "$app_root/data"
cd "$app_root/data"
exec "$binary"
