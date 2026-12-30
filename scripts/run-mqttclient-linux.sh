#!/bin/sh
# Run MQTTClient built for Linux, from MQTTClient/data/, where save_settings
# writes mqttclient.json. Standard input and output are its MCP server, so an
# MCP client can launch this script as a stdio server. Nothing else may
# write to standard output, so errors go to standard error.
set -eu

app_root=$(CDPATH= cd -- "$(dirname -- "$0")/../MQTTClient" && pwd)
project_root=$(CDPATH= cd -- "$app_root/.." && pwd)
config="$project_root/out/config.mdy"
if [ ! -f "$config" ]; then
    echo 'MQTTClient: configure and build the Linux target first' >&2
    exit 65
fi
build_dir=$(sed -n 's/^target-build-directory: *//p' "$config")
case "$build_dir" in
    out-target-*-linux-gnu) ;;
    *) echo "MQTTClient: the configured target is not Linux: $build_dir" >&2; exit 65 ;;
esac
binary="$project_root/$build_dir/MQTTClient/mqttclient"
if [ ! -x "$binary" ]; then
    echo 'MQTTClient: executable missing; build the app first' >&2
    exit 65
fi
mkdir -p "$app_root/data"
cd "$app_root/data"
exec "$binary"
