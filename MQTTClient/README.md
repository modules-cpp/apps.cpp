# MQTTClient

MQTTClient is the Pico SDK `pico_w/wifi/mqtt` example rebuilt on modules.cpp's
`mm.mqtt`. It runs on the Wi-Fi Picos: Pico W (`pico-w`) and Pico 2 W
(`pico2-w-arm`, `pico2-w-riscv`). It needs a modules.cpp installation that has
`mm.mqtt`, so set `MM_MODULES` to the modules.cpp tree, not v1.3.x.

## Topics

| Topic          | Direction | Payload                                              |
|----------------|-----------|------------------------------------------------------|
| `/online`      | publish   | `1` once connected (retained); the will sets `0`     |
| `/temperature` | publish   | chip temperature, e.g. `21.50`, every 10 s if changed |
| `/led`         | subscribe | `on`, `off`, `1`, `0` (case-insensitive)             |
| `/led/state`   | publish   | `On` or `Off`, after every `/led` and on connect     |
| `/print`       | subscribe | added to the log (see the `log` tool)                |
| `/ping`        | subscribe | anything; answered on `/uptime`                      |
| `/uptime`      | publish   | seconds since boot                                   |
| `/exit`        | subscribe | anything; unsubscribe, publish `0` on `/online`, stop MQTT |

With `MQTT_UNIQUE_TOPIC=1` every topic is prefixed with the device name, for
example `/pico1/led`, so several boards can share a broker.

If the connection drops, the client tries to reconnect every five seconds.
After `/exit` the client stops MQTT but keeps serving MCP.

**The LED.** The Pico W's onboard LED is wired to the CYW43 radio, not to an
RP2040 GPIO, and `mm.mcu` cannot drive it. MQTTClient drives the board's
GPIO LED when the board reports one. Otherwise it drives the GPIO you name
with `MQTT_LED_GPIO`, or, with neither, it only reports the state it was
sent.

**The temperature** comes from the chip's internal sensor on its own ADC
channel, converted with the datasheet formula (27 °C at 0.706 V, −1.721 mV
per °C). It reads several degrees off unless calibrated.

## MCP server on the USB console

The USB console is a Model Context Protocol server, using modules.cpp's
`mm.mcp` over stdio: newline-delimited JSON-RPC 2.0. An MCP client on the
host, such as an AI assistant, can then inspect and drive the client:

| Tool               | Arguments                                     | Does |
|--------------------|-----------------------------------------------|------|
| `status`           | none                                          | MQTT state, broker, Wi-Fi network, client ID, LED, last temperature, uptime, message counts |
| `read_temperature` | none                                          | reads the sensor now |
| `set_led`          | `on` (boolean)                                | sets the LED; publishes `/led/state` when connected |
| `publish`          | `topic`, optional `message`, optional `retain` | publishes at QoS 1, to the topic exactly as named |
| `messages`         | none                                          | the last eight received messages, oldest first |
| `log`              | none                                          | the recent log: connects, failures, temperatures, `/print` text |

The console carries only the protocol, so the client writes nothing else
there. Its log is kept in RAM (the most recent 2 KB) and read with `log`.
Tools are answered between other work. While a connection attempt is
running, which can take up to 15 seconds, calls wait for it to finish.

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

Settings are compiled in. `scripts/configure_pico_w_mqttclient.sh` writes them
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

| Variable            | Default | Meaning                                       |
|---------------------|---------|-----------------------------------------------|
| `WIFI_SSID`         | —       | network to join (required, up to 32 bytes)    |
| `WIFI_PASSWORD`     | empty   | WPA2 passphrase, 8–63 characters; empty means an open network |
| `MQTT_SERVER`       | —       | broker host name or IPv4 address (required)   |
| `MQTT_PORT`         | 1883    | broker port; TLS is not supported             |
| `MQTT_USERNAME`     | empty   | broker user name                              |
| `MQTT_PASSWORD`     | empty   | broker password (needs a user name)           |
| `MQTT_DEVICE_NAME`  | `pico`  | MQTT client ID, unique per broker             |
| `MQTT_UNIQUE_TOPIC` | 0       | 1 prefixes topics with the device name        |
| `MQTT_LED_GPIO`     | none    | GPIO for `/led` when the board has no GPIO LED |
| `TEMPERATURE_UNITS` | C       | C or F                                        |

`settings.hpp` holds the Wi-Fi passphrase and the broker password. Git ignores
it and the script writes it readable by your user only. Rerun the configure
script to change any setting.

## Try it

Using the Mosquitto clients on another machine:

```sh
mosquitto_sub -h "$MQTT_SERVER" -t '/online' -t '/temperature' -t '/led/state' -t '/uptime' -v
mosquitto_pub -h "$MQTT_SERVER" -t '/led' -m on
mosquitto_pub -h "$MQTT_SERVER" -t '/print' -m 'hello pico'
mosquitto_pub -h "$MQTT_SERVER" -t '/ping' -m ''
mosquitto_pub -h "$MQTT_SERVER" -t '/exit' -m ''
```

A stock Mosquitto accepts only local clients. To let the Pico in, add this to
`/etc/mosquitto/conf.d/mosquitto.conf` and restart the service:

```text
allow_anonymous true
listener 1883 0.0.0.0
```

On a board without `mm.mqtt` support, such as the Linux SDL board, a whole-tree
build skips MQTTClient.
