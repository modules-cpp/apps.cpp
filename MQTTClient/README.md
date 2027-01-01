# MQTTClient

MQTTClient is the Pico SDK `pico_w/wifi/mqtt` example rebuilt on modules.cpp's
`mm.mqtt`. It runs on the Wi-Fi Picos, Pico W (`pico-w`) and Pico 2 W
(`pico2-w-arm`, `pico2-w-riscv`), and on Linux, over libmosquitto and OpenSSL
(see [Linux](#linux)). It supports plain TCP and TLS 1.2 / 1.3 (including
mutual TLS and SNI/hostname override), and needs a modules.cpp installation
that has `mm.mqtt`, so set `MM_MODULES` to the modules.cpp tree, not v1.3.x.

## Topics

| Topic          | Direction | Payload                                              |
|----------------|-----------|------------------------------------------------------|
| `/online`      | publish   | `1` once connected (retained); the will sets `0`     |
| `/temperature` | publish   | chip temperature, e.g. `21.50`, every 10 s (settable) if changed |
| `/led`         | subscribe | `on`, `off`, `1`, `0` (case-insensitive)             |
| `/led/state`   | publish   | `On` or `Off`, after every `/led` and on connect     |
| `/print`       | subscribe | added to the log (see the `log` tool)                |
| `/ping`        | subscribe | anything; answered on `/uptime`                      |
| `/uptime`      | publish   | seconds since boot                                   |
| `/exit`        | subscribe | anything; unsubscribe, publish `0` on `/online`, disconnect |

With `MQTT_UNIQUE_TOPIC=1` every topic is prefixed with the device name, for
example `/pico1/led`, so several boards can share a broker.

If the connection drops, the client tries to reconnect every five seconds.
After `/exit` the client disconnects and stops reconnecting; the MCP
`connect` tool starts it again.

**The LED.** The Pico W's onboard LED is wired to the CYW43 radio, not to an
RP2040 GPIO, and `mm.mcu` cannot drive it. MQTTClient drives the GPIO named
by `MQTT_LED_GPIO` or the `configure_led` tool. Otherwise it uses the board's
GPIO LED, when the board reports one. With neither, it only reports the
state it was sent.

**The temperature** comes from the chip's internal sensor on its own ADC
channel, converted with the datasheet formula (27 °C at 0.706 V, −1.721 mV
per °C). It reads several degrees off unless calibrated.

## MCP server on the console

The console (USB on a Pico, standard input and output on Linux) is a Model
Context Protocol server, using modules.cpp's
`mm.mcp` over stdio: newline-delimited JSON-RPC 2.0. An MCP client on the
host, such as an AI assistant, can then inspect and drive the client:

**Status and actions**

| Tool               | Arguments                                      | Does |
|--------------------|------------------------------------------------|------|
| `status`           | none                                           | connection, TLS, and Wi-Fi state, server, client ID, LED, last temperature, uptime, message counts, where the settings came from |
| `connect`          | none                                           | connects, or reconnects, with the current settings, joining Wi-Fi as needed; reconnecting resumes |
| `disconnect`       | none                                           | publishes `0` on `/online`, disconnects, stops reconnecting; Wi-Fi stays joined |
| `wifi_status`      | none                                           | Wi-Fi state, network joined, IP address, RSSI |
| `wifi_disconnect`  | none                                           | disconnects and leaves Wi-Fi; `connect` joins again |
| `subscribe`        | `topic`                                        | subscribes to another topic (wildcards allowed), up to four, kept across reconnects |
| `unsubscribe`      | `topic`                                        | removes a topic added with `subscribe` |
| `publish`          | `topic`, optional `message`, optional `retain` | publishes at QoS 1, to the topic exactly as named |
| `messages`         | none                                           | the last eight received messages, oldest first |
| `read_temperature` | none                                           | reads the sensor now |
| `set_led`          | `on`                                           | sets the LED; publishes `/led/state` when connected |
| `log`              | none                                           | the recent log |
| `clear_log`        | none                                           | empties the log |

**Settings**

| Tool                    | Arguments (all optional)                                                        | Takes effect |
|-------------------------|---------------------------------------------------------------------------------|--------------|
| `get_settings`          | none                                                                            | lists every setting; passwords and PEM credentials show only as set or empty |
| `configure_wifi`        | `ssid`, `password`, `apply`                                                     | at the next connect, or now with `apply: true` |
| `configure_mqtt`        | `server`, `port`, `username`, `password`, `client_id`, `unique_topic`, `keep_alive_s`, `tls`, `apply` | at the next connect, or now with `apply: true` |
| `configure_tls`         | `enabled`, `verify`, `version` (`any`, `1.2`, `1.3`), `server_name`, `ca`, `cert`, `key`, `apply` | at the next connect, or now with `apply: true` (empty string clears a PEM) |
| `configure_led`         | `gpio` (-1: the board's GPIO LED, or none), `active_high`                       | now |
| `configure_temperature` | `period_s` (1 to 3600), `units` (`C` or `F`)                                     | now |
| `configure_log`         | `temperature`, `messages`: whether to log readings and received messages        | now |
| `save_settings`         | none                                                                            | stores the settings and PEM files in flash; they load at the next start |
| `reset_settings`        | none                                                                            | removes the saved settings and PEM files, back to the compiled defaults |

Settings start from the compiled ones (`settings.hpp`). Saved settings, if
any, replace them at start. Changes made with the configure tools last
until restart unless you call `save_settings`. They are checked the same way
the configure script checks them, and a call that fails changes nothing.
A typical session:

```text
configure_wifi   {"ssid": "lab", "password": "lab-passphrase"}
configure_mqtt   {"server": "10.0.0.5", "client_id": "pico7", "apply": true}
wifi_status      {}
save_settings    {}
```

Changing the network with `connect` or `apply` leaves the current one and
joins the new one. If that fails, `status`, `wifi_status`, and `log` say
why: network not found, passphrase refused, broker refused.

Saved settings are `/cfg/mqttclient.json` plus optional `/cfg/mqtt-ca.pem`,
`/cfg/mqtt-client.pem`, and `/cfg/mqtt-client.key` (up to 4 KB each). On a Pico
they live in the board's flash file system (the top 256 KB of flash, which
reflashing the app keeps); on Linux they live in the directory the app runs in.
**Passwords and client private keys are stored there in plain text**, so anyone
who can read the board's flash can recover them. `reset_settings` removes all
four files. Flash writes pause interrupts briefly, so the radio waits a few
milliseconds during `save_settings`.

On a Pico, there is no OS certificate store (so verified TLS requires a CA PEM)
and certificate validity dates are not checked at boot because the board has no
wall-clock source unless SNTP or an external RTC is added. By default, RP2040
`pico-w` builds compile TLS 1.2 and RP2350 `pico2-w-*` builds compile TLS 1.2
and TLS 1.3; set `MM_PICO_MQTT_TLS_LEVEL` (`none`, `1.2`, or `1.3`) when
building to override a board's compiled TLS level.

The console carries only the protocol, so the client writes nothing else
there. Its log is kept in RAM (the most recent 2 KB) and read with `log`.
Tools are answered between other work. While a connection attempt is
running, which can take up to 15 seconds, calls wait for it to finish. The
automatic attempts after a lost connection run every five seconds.

An MCP client launches a stdio server as a command, so bridge the USB serial
device to standard input and output with `socat`. Raw mode without echo
matters: the line discipline would otherwise echo requests back and alter
bytes. The baud rate is irrelevant for USB CDC:

```sh
socat - /dev/ttyACM0,raw,echo=0
```

Register it with your MCP client as a stdio server with that command. Many
clients take JSON like this:

```json
{
  "mcpServers": {
    "mqttclient": {
      "command": "socat",
      "args": ["-", "/dev/ttyACM0,raw,echo=0"]
    }
  }
}
```

To try it by hand, paste lines into `socat` and read the replies:

```text
{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"1"}}}
{"jsonrpc":"2.0","method":"notifications/initialized"}
{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"status","arguments":{}}}
```

Use the device the Pico appears as (`ls /dev/ttyACM*`). Only one program can
use it at a time, so close any serial terminal first.

## Configure, build, flash

The settings below are compiled in as defaults; the MCP tools can change
and save them at run time. `scripts/configure_pico_w_mqttclient.sh` writes them
to `MQTTClient/settings.hpp` from the environment and then configures the
board:

```sh
export MM_MODULES=/absolute/path/to/modules.cpp
export picotool_DIR="$MM_MODULES/platforms/pico/pico-sdk/picotool"

export WIFI_SSID=myhome WIFI_PASSWORD='my passphrase'
export MQTT_SERVER=broker.lan          # host name or IPv4 address
./scripts/configure_pico_w_mqttclient.sh            # pico-w; or pico2-w-arm
cd MQTTClient
../scripts/build.sh
../scripts/flash.sh
```

| Variable               | Default               | Meaning                                       |
|------------------------|-----------------------|-----------------------------------------------|
| `WIFI_SSID`            | —                     | network to join (required on Pico, up to 32 bytes) |
| `WIFI_PASSWORD`        | empty                 | WPA2 passphrase, 8–63 characters; empty means an open network |
| `MQTT_SERVER`          | —                     | broker host name or IPv4 address (required)   |
| `MQTT_TLS`             | 0                     | 1 connects over TLS                           |
| `MQTT_PORT`            | 1883 (8883 with TLS)  | broker port                                   |
| `MQTT_CA_FILE`         | empty                 | CA certificate PEM file (up to 4 KB; empty uses OS store on Linux, refused on Pico unless `MQTT_TLS_INSECURE=1`) |
| `MQTT_CLIENT_CERT`     | empty                 | client certificate PEM file for mutual TLS (set with `MQTT_CLIENT_KEY`) |
| `MQTT_CLIENT_KEY`      | empty                 | unencrypted client private key PEM file for mutual TLS |
| `MQTT_TLS_SERVER_NAME` | empty                 | SNI and certificate hostname check override (defaults to `MQTT_SERVER`) |
| `MQTT_TLS_VERSION`     | `any`                 | `any` (negotiate highest, 1.2+), `1.2`, or `1.3` |
| `MQTT_TLS_INSECURE`    | 0                     | 1 skips certificate verification (testing only) |
| `MQTT_USERNAME`        | empty                 | broker user name                              |
| `MQTT_PASSWORD`        | empty                 | broker password (needs a user name)           |
| `MQTT_DEVICE_NAME`     | `pico`                | MQTT client ID, unique per broker             |
| `MQTT_UNIQUE_TOPIC`    | 0                     | 1 prefixes topics with the device name        |
| `MQTT_LED_GPIO`        | none                  | GPIO for `/led` when the board has no GPIO LED |
| `TEMPERATURE_UNITS`    | C                     | C or F                                        |

`settings.hpp` holds the Wi-Fi passphrase, the broker password, and any client
private key. Git ignores it and the script writes it readable by your user
only. Rerun the configure script to change any setting.

## Linux

On Linux, MQTTClient uses modules.cpp's `platform.linux.mqtt`, which links the
system's libmosquitto and OpenSSL. Its console is standard input and output, so
an MCP client starts it directly, with no serial bridge. Install the libraries
first:

```sh
sudo apt install libmosquitto-dev libssl-dev   # and mosquitto, for a local broker
```

Configure, build, and run from the repository root:

```sh
. ./.env                                        # MM_MODULES: modules.cpp, not v1.3.x
export MQTT_SERVER=localhost                    # and the other MQTT_* settings
./scripts/configure_linux_mqttclient.sh
(cd MQTTClient && ../scripts/build.sh)
./scripts/run-mqttclient-linux.sh               # an MCP server on stdin/stdout
```

`run-mqttclient-linux.sh` runs the app from `MQTTClient/data/`, which git
ignores, so `save_settings` writes `MQTTClient/data/mqttclient.json`. Point an
MCP client at the script:

```json
{
  "mcpServers": {
    "mqttclient": {
      "command": "/absolute/path/to/apps.cpp/scripts/run-mqttclient-linux.sh"
    }
  }
}
```

What differs from a Pico:

- **Wi-Fi.** The host's own network is used. `WIFI_SSID` is not needed,
  `configure_wifi` has no effect, `wifi_status` reports the host network and
  the connection's local address, and `wifi_disconnect` only disconnects from
  the broker.
- **LED and temperature.** These need hardware the Linux board's device map
  names. Without one, `/led` reports state only and there is no temperature;
  the temperature is read only from a channel named `TEMP`.
- **Ending.** The app exits when the MCP client closes standard input. After
  a disconnect it publishes `0` on `/online`.
- **Standard output** carries only MCP replies. The log stays in RAM, as on a
  Pico; read it with the `log` tool.

A whole-tree Linux build compiles MQTTClient too, so it needs `libmosquitto-dev`
and `libssl-dev` installed.

### Testing it

`scripts/test-mqttclient-linux.sh` drives the Linux build through its MCP
server and checks the protocol, every tool, every settings and TLS refusal,
the subscribed topics, unique topics, disconnect and `/exit`, TLS 1.2 and 1.3
verification, SNI mismatch, insecure mode, mutual TLS, saving and restarting
with persisted PEM credentials, reset, and the will when the app is killed. It
starts its own broker (with plain, TLS, and mutual-TLS listeners) on free local
ports and runs the app in a temporary directory, so neither your broker nor
`MQTTClient/data/` is touched. It needs mosquitto, mosquitto-clients, and
openssl and takes under a minute:

```sh
"$MM_MODULES/out/bin/shell" --run scripts/test-mqttclient-linux.sh   # -- -v prints every reply
```

Like every script here it runs under mm.shell, modules.cpp's shell, and
under `/bin/sh`.

The test's broker is a copy of `/usr/sbin/mosquitto` run from the temporary
directory. Ubuntu's AppArmor profile for that path denies the broker its
client sockets (every client sees "The connection was lost", and the
broker logs "disconnected: Permission denied"), and a profile attaches by
path. To use the system broker yourself, find the denial with
`sudo journalctl -k | grep 'apparmor="DENIED".*mosquitto'`, or set the
profile to complain mode with `sudo aa-complain /etc/apparmor.d/mosquitto`.

## Try it

Using the Mosquitto clients on another machine:

```sh
mosquitto_sub -h "$MQTT_SERVER" -t '/online' -t '/temperature' -t '/led/state' -t '/uptime' -v
mosquitto_pub -h "$MQTT_SERVER" -t '/led' -m on
mosquitto_pub -h "$MQTT_SERVER" -t '/print' -m 'hello pico'
mosquitto_pub -h "$MQTT_SERVER" -t '/ping' -m ''
mosquitto_pub -h "$MQTT_SERVER" -t '/exit' -m ''
```

Over TLS on port 8883 with a private CA:

```sh
mosquitto_sub -h "$MQTT_SERVER" -p 8883 --cafile ca.pem -t '/online' -t '/temperature' -t '/led/state' -t '/uptime' -v
mosquitto_pub -h "$MQTT_SERVER" -p 8883 --cafile ca.pem -t '/led' -m on
```

A stock Mosquitto accepts only local clients. To let the Pico in, add this to
`/etc/mosquitto/conf.d/mosquitto.conf` and restart the service:

```text
allow_anonymous true
listener 1883 0.0.0.0
```

On a board without `mm.mqtt` support, a whole-tree build skips MQTTClient.
