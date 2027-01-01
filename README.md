# apps.cpp

C++ applications built outside the modules.cpp checkout.

## Set up modules.cpp

Build the modules.cpp host tools first in the installation you want to use.
Then set `MM_MODULES` to the **absolute path of that installation**, not to
this apps.cpp repository:

```sh
export MM_MODULES=/absolute/path/to/modules.cpp
test -x "$MM_MODULES/out/bin/configure"
```

The scripts in `scripts/` invoke `$MM_MODULES/configure`,
`$MM_MODULES/build`, `$MM_MODULES/run`, or `$MM_MODULES/flash`.
Set `MM_MODULES` in each new terminal, add the export to your shell startup
file, or keep it in a private `.env` file as described next.

## Local configuration

Keep your machine's paths and private settings in a `.env` file at the root of
this repository. Git ignores `.env` and `.env-v1.3.x`, so they stay on your
machine. No script reads either file: load one into each new terminal with
`.` (or `source`), from the root of this repository:

```sh
. ./.env
```

### What can go in `.env`

These are every environment variable the scripts in `scripts/`, the apps, and
the modules.cpp tools they call read from your environment:

| Variable | Needed for | Read by |
|----------|------------|---------|
| `MM_MODULES` | everything: absolute path of the modules.cpp installation | every `scripts/` wrapper (configure, build, run, flash, clean) and the app READMEs' `$MM_MODULES/...` commands |
| `picotool_DIR` | Pico builds and flashing: the directory holding `picotoolConfig.cmake` and `picotool` | modules.cpp `build` (Pico SDK targets) and `flash` |
| `CXX` | optional: the C++ compiler for Linux builds; default `clang++`, else `g++` | `scripts/configure-linux.sh` |
| `WIFI_SSID` | MQTTClient on a Pico: network to join (required there, unused on Linux) | `scripts/mqttclient-settings.sh`, run by `scripts/configure_pico_w_mqttclient.sh` and `scripts/configure_linux_mqttclient.sh` |
| `WIFI_PASSWORD` | MQTTClient: WPA2 passphrase, 8 to 63 characters; empty for an open network | the same |
| `MQTT_SERVER` | MQTTClient: broker host name or IPv4 address (required) | the same |
| `MQTT_TLS` | MQTTClient: `1` enables TLS, default `0` | the same |
| `MQTT_PORT` | MQTTClient: broker port, default 1883 (8883 when `MQTT_TLS=1`) | the same |
| `MQTT_CA_FILE` | MQTTClient: CA certificate PEM file (up to 4 KB) | the same |
| `MQTT_CLIENT_CERT`, `MQTT_CLIENT_KEY` | MQTTClient: client certificate and unencrypted key PEM files for mutual TLS | the same |
| `MQTT_TLS_SERVER_NAME` | MQTTClient: SNI and certificate hostname check override | the same |
| `MQTT_TLS_VERSION` | MQTTClient: `any` (default), `1.2`, or `1.3` | the same |
| `MQTT_TLS_INSECURE` | MQTTClient: `1` skips certificate verification (testing only), default `0` | the same |
| `MQTT_USERNAME`, `MQTT_PASSWORD` | MQTTClient: broker credentials, default none | the same |
| `MQTT_DEVICE_NAME` | MQTTClient: client ID, unique per broker, default `pico` | the same |
| `MQTT_UNIQUE_TOPIC` | MQTTClient: `1` prefixes topics with the device name, default `0` | the same |
| `MQTT_LED_GPIO` | MQTTClient: GPIO for `/led` on a board without a GPIO LED | the same |
| `TEMPERATURE_UNITS` | MQTTClient: `C` or `F`, default `C` | the same |

The MQTTClient settings are compiled in when `configure_pico_w_mqttclient.sh`
or `configure_linux_mqttclient.sh` runs, so after changing one in `.env`, load it again and rerun that script.
See `MQTTClient/README.md`.

These do not belong in `.env`:

- `SDL_VIDEODRIVER`, `MM_SDL_DISPLAY_SIZE`, `MM_TOUCH_SCRIPT`,
  `MM_SCREENSHOT_DIR`, `MM_SCREENSHOT_EVERY`, and `MM_SCREENSHOT_LIMIT` are
  per-run controls of the Linux SDL board. `scripts/capture-screens.sh` sets
  them itself for each run; exporting them from `.env` would make every SDL
  app you start headless or capture frames.
- The build type (`--build debug`), compilers, SDK, and board in the
  `configure_*.sh` scripts are fixed in each script, not read from the
  environment. Edit or copy the script to change them.

### A common `.env` and per-version files

`.env` holds the settings every build shares and the default installation:

```sh
# .env: common settings, and the default modules.cpp installation
export MM_MODULES="/absolute/path/to/modules.cpp"
export picotool_DIR="$MM_MODULES/platforms/pico/pico-sdk/picotool"
# export CXX=clang++

# MQTTClient's Wi-Fi and broker settings
export WIFI_SSID="your-network"
export WIFI_PASSWORD="your-passphrase"
export MQTT_SERVER="broker.lan"
# export MQTT_USERNAME="user" MQTT_PASSWORD="secret"
# export MQTT_DEVICE_NAME="pico1" MQTT_UNIQUE_TOPIC=1
```

To build against a specific version of modules.cpp, keep a per-version file
that loads `.env` first and then changes only what differs. `.env-v1.3.x` is
the example, for a v1.3.x release tree:

```sh
# .env-v1.3.x: the common settings, then the v1.3.x installation
. ./.env
export MM_MODULES="/absolute/path/to/v1.3.x"
export picotool_DIR="$MM_MODULES/platforms/pico/pico-sdk/picotool"
```

Load the version file instead of `.env`:

```sh
. ./.env-v1.3.x
```

The Wi-Fi and broker settings then come from `.env`, so they are written in
one place. Set `picotool_DIR` again after `MM_MODULES` changes: the value from
`.env` still points at the other installation. The version file loads `./.env`
by a relative path, which is why it must be loaded from the repository root.

The installations differ in what they offer, so pick the file by app:

- MQTTClient needs `mm.mqtt`, which is in modules.cpp, not v1.3.x: use `.env`.
- `scripts/capture-screens.sh` needs the Linux SDL board's touch-script and
  screenshot controls, which are in v1.3.x, not modules.cpp: use
  `.env-v1.3.x`.

Loading a file only sets variables for the current terminal. After switching,
rerun the app's configure script: the shared `out/config.mdy` records which
installation it was configured with.

`.env` is plain text. It can hold Wi-Fi and broker passwords because git
ignores it, but do not copy it anywhere shared. Keep both files readable by
your user only:

```sh
chmod 600 .env .env-v1.3.x
```

## Build all applications

The root `mm.mdy` connects AudioCommander, CHIP-8, FileCommander,
FunCommander, GPIOCommander, MIDICommander, clockal, fractals, and kalkulator. From this
repository's root, configure and build them
for Linux SDL:

```sh
./scripts/configure-linux.sh
./scripts/build.sh
```

The shared configuration is `out/config.mdy`; executables are under
`out-target-*/<app-directory>/`. Run an individual app from its directory.
For FileCommander, use `./scripts/run-filecommander-linux.sh` from the root,
which keeps its Linux files in `FileCommander/data/`.
Clockal reads `mm.rtc` for its seven-segment clock and date. See
`clockal/README.md` for the supported Pico board and RTC trust behavior.
AudioCommander needs a board with display, touch, and an `mm.audio` speaker;
the RP2350 Touch LCD 2.8 is the initial target. See
`AudioCommander/README.md` for its touch piano controls.
MIDICommander adds read-only LittleFS and FAT SD browsing for MIDI file
playback on the same board; see `MIDICommander/README.md` for format limits.
GPIOCommander shows and configures the chip's GPIOs, with an ADC
oscilloscope and a four-lane logic analyzer; see `GPIOCommander/README.md`
for the pins it reserves on each board.
MQTTClient is the Pico SDK Wi-Fi MQTT example on `mm.mqtt`, for the Pico W
and Pico 2 W and for Linux (over libmosquitto and OpenSSL), supporting plain
TCP and TLS 1.2 / 1.3 (including mutual TLS) with an MCP server on its console
that changes, saves, and applies its Wi-Fi, MQTT, and TLS settings. Configure
it with `./scripts/configure_pico_w_mqttclient.sh` or
`./scripts/configure_linux_mqttclient.sh`; the Linux tree build needs
`libmosquitto-dev` and `libssl-dev`. See `MQTTClient/README.md`.

## Capture screens on Linux

With the tree configured for Linux SDL and an app built, write a touch script
beside the app as `screens.touch` and run:

```sh
./scripts/capture-screens.sh GPIOCommander            # 240x320 by default
./scripts/capture-screens.sh kalkulator 240x320
```

The app runs headless (SDL's offscreen driver), replays the script's taps, and
writes each `shot NAME` step to `<app>/screens/NAME.ppm`, and `NAME.png` when
ImageMagick is installed. GPIOCommander and kalkulator carry scripts; the
script grammar is in modules.cpp's platforms/linux/sdl2/provider/mm.mdy.

## Build and run fractals on Linux

From this repository's `fractals/` directory:

```sh
cd fractals
../scripts/configure-linux.sh
../scripts/build.sh
../scripts/run.sh
```

The Linux configure script selects the native SDL board from the C++ compiler's
reported target. It uses `clang++` when available, otherwise `g++`. Set
`CXX` to choose another installed compiler, for example
`CXX=clang++-21 ../scripts/configure-linux.sh`. The SDL2 development package
must be installed to build the desktop display provider.

Configure writes the shared `apps.cpp/out/config.mdy`. Build and run use that
configuration; they do not configure the modules.cpp installation.

## Build and flash the RP2350 touch LCD board

From `fractals/`, with the Pico SDK and Arm toolchain available:

```sh
../scripts/configure_rp2350_touch_lcd_28.sh
export picotool_DIR=/absolute/path/to/picotool-package
../scripts/build.sh
../scripts/flash.sh
```

`picotool_DIR` names the directory containing `picotoolConfig.cmake` and the
`picotool` executable. The external build requires this variable regardless of where
picotool is installed. A failed build does not produce a flashable UF2; fix
the build error before running flash.
# ServoCommander

ServoCommander controls the Waveshare Pico Servo Driver through its 16 direct
Pico GPIO PWM outputs. It reads commands from the selected `mm.stdio` console;
with the Pico SDK board configuration this is USB CDC stdio.

The output mapping is channel 0–15 to GP0–GP15, following the Waveshare board
schematic. Each output runs at 50 Hz. Startup commands 1500 us (the nominal
center pulse) on every available channel.

Connect a serial terminal to the Pico USB CDC port and use these commands:

```text
help
list
set 0 1500
get 0
all 1500
off 0
off all
quit
```

Pulse widths are accepted from 1000 through 2000 microseconds. `get` and `list`
show the commanded output value held by the application. Standard RC servos
have no position feedback, so this cannot verify the servo's physical angle.
`off` releases PWM and stops sending pulses; `quit` leaves current output states
unchanged.

Servo power is supplied through the driver's servo power input. Use a suitable
external supply for the servos and connect its ground to the Pico/driver ground;
do not expect the Pico USB connection to power a bank of servos.

Build and flash using the apps.cpp scripts after configuring the Pico target.
