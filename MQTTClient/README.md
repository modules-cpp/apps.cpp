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
| `/print`       | subscribe | printed on the USB console                           |
| `/ping`        | subscribe | anything; answered on `/uptime`                      |
| `/uptime`      | publish   | seconds since boot                                   |
| `/exit`        | subscribe | anything; unsubscribe, publish `0` on `/online`, stop |

With `MQTT_UNIQUE_TOPIC=1` every topic is prefixed with the device name, for
example `/pico1/led`, so several boards can share a broker.

If the connection drops, the client tries to reconnect every five seconds.
The USB console logs what it is doing.

**The LED.** The Pico W's onboard LED is wired to the CYW43 radio, not to an
RP2040 GPIO, and `mm.mcu` cannot drive it. MQTTClient drives the board's
GPIO LED when the board reports one. Otherwise it drives the GPIO you name
with `MQTT_LED_GPIO`, or, with neither, it only reports the state it was
sent.

**The temperature** comes from the chip's internal sensor on its own ADC
channel, converted with the datasheet formula (27 °C at 0.706 V, −1.721 mV
per °C). It reads several degrees off unless calibrated.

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
