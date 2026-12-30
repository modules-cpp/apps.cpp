#!/bin/sh
# Test MQTTClient's Linux build end to end through its MCP server.
#
#   shell --run scripts/test-mqttclient-linux.sh [-- -v]
#
# Written for mm.shell, modules.cpp's shell, and therefore within its
# subset: no background jobs, no $$, a builtin or function only as the first
# stage of a pipeline, and no redirection on a later stage or on a brace
# group. It runs under /bin/sh as well.
#
# It starts a private MQTT broker as a daemon on a local port, runs the app
# in a temporary directory, so MQTTClient/data/ is never touched, and points
# it at that broker with configure_mqtt. Each app session is a function that
# writes MCP requests to the app with pauses between them, publishes stimuli
# with mosquitto_pub, and reads retained topics with mosquitto_sub; the app's
# replies are checked afterwards, one line per request id. What the app
# publishes is seen through its own subscribe and messages tools.
#
# The broker is a copy of /usr/sbin/mosquitto run from the temporary
# directory: Ubuntu's AppArmor profile for /usr/sbin/mosquitto denies the
# broker its client sockets, and a profile attaches by path.
#
# Needs: the Linux build (scripts/configure_linux_mqttclient.sh, then build
# in MQTTClient/), mosquitto, and mosquitto-clients. -v prints every reply.
#
# Cleanup is explicit rather than an EXIT trap, because mm.shell also runs an
# EXIT trap when a command substitution ends, which would stop the broker
# mid-test; and there is no set -e, so no failure can skip it. INT and TERM
# are trapped, which substitutions do not inherit.
set -u

verbose=0
case "${1:-}" in
    -v) verbose=1 ;;
    "") ;;
    *) echo "usage: test-mqttclient-linux.sh [-v]" >&2; exit 64 ;;
esac

apps_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
binary="$apps_root/out-target-$(uname -m)-linux-gnu/MQTTClient/mqttclient"
if [ ! -x "$binary" ]; then
    echo "test-mqttclient-linux: no Linux build at $binary; run" \
        "scripts/configure_linux_mqttclient.sh, then build in MQTTClient/" >&2
    exit 65
fi
for tool in mosquitto_sub mosquitto_pub pgrep; do
    if ! command -v "$tool" > /dev/null 2>&1; then
        echo "test-mqttclient-linux: $tool is not installed" >&2
        exit 65
    fi
done
if [ ! -x /usr/sbin/mosquitto ]; then
    echo "test-mqttclient-linux: /usr/sbin/mosquitto is not installed" >&2
    exit 65
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/mqttclient-test.XXXXXX")
data="$work/data"
host=127.0.0.1

cleanup() {
    if [ -f "$work/broker.pid" ]; then
        pid=$(cat "$work/broker.pid")
        kill "$pid" 2> /dev/null || true
        for _ in 1 2 3 4 5 6 7 8 9 10; do
            if ! kill -0 "$pid" 2> /dev/null; then break; fi
            sleep 0.2
        done
        kill -9 "$pid" 2> /dev/null || true
    fi
    rm -rf -- "$work"
}
interrupted() {
    cleanup
    exit 130
}
trap interrupted INT TERM

# ---------------------------------------------------------------------------
# The broker: a daemon on a port derived from the clock, retried on a clash.

cp /usr/sbin/mosquitto "$work/broker"
port=
for attempt in 1 2 3 4 5; do
    seed=$(date +%s%N)
    candidate=$((20000 + seed % 40000))
    cat > "$work/broker.conf" <<EOF
listener $candidate $host
allow_anonymous true
persistence false
pid_file $work/broker.pid
log_dest file $work/broker.log
EOF
    rm -f "$work/broker.pid"
    "$work/broker" -c "$work/broker.conf" -d 2> /dev/null || true
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        if mosquitto_pub -h "$host" -p "$candidate" -t probe -n > /dev/null 2>&1; then
            port=$candidate
            break
        fi
        sleep 0.2
    done
    if [ -n "$port" ]; then break; fi
done
if [ -z "$port" ]; then
    echo "test-mqttclient-linux: the private broker did not start; its log:" >&2
    cat "$work/broker.log" >&2 || true
    cleanup
    exit 65
fi

client_id="mqttclient-test-$(date +%s%N)"
mkdir -p "$data"
# As scripts/run-mqttclient-linux.sh prepares it: the saved settings hold
# passwords, so the directory is its user's alone.
chmod 700 "$data"

# ---------------------------------------------------------------------------
# Requests, stimuli, and checks.

request() {        # ID METHOD [PARAMS]
    if [ $# -eq 3 ]; then
        printf '{"jsonrpc":"2.0","id":%s,"method":"%s","params":%s}\n' "$1" "$2" "$3"
    else
        printf '{"jsonrpc":"2.0","id":%s,"method":"%s"}\n' "$1" "$2"
    fi
}
call() {           # ID TOOL [ARGUMENTS]
    arguments='{}'
    if [ $# -eq 3 ]; then arguments=$3; fi
    printf '{"jsonrpc":"2.0","id":%s,"method":"tools/call","params":{"name":"%s","arguments":%s}}\n' \
        "$1" "$2" "$arguments"
}
initialize() {
    request 1 initialize \
        '{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"test","version":"1"}}'
    printf '{"jsonrpc":"2.0","method":"notifications/initialized"}\n'
}
outside() {        # TOPIC MESSAGE: publish as another client would
    mosquitto_pub -h "$host" -p "$port" -t "$1" -m "$2" > /dev/null 2>&1
}
retained() {       # TOPIC FILE: what a new subscriber is sent, "1 PAYLOAD" if retained
    mosquitto_sub -h "$host" -p "$port" -t "$1" -C 1 -W 1 -F '%r %p' > "$2" 2> /dev/null || true
}
clear_retained() { # TOPIC
    mosquitto_pub -h "$host" -p "$port" -t "$1" -r -n > /dev/null 2>&1 || true
}

passed=0
failed=0
replies=
pass() { passed=$((passed + 1)); echo "  pass  $1"; }
fail() { failed=$((failed + 1)); echo "  FAIL  $1"; }
reply() {          # ID: the reply line
    grep -F "\"id\":$1," "$replies" || true
}
has() {            # ID TEXT DESCRIPTION
    if reply "$1" | grep -q -F -- "$2"; then pass "$3"; else fail "$3"; fi
}
lacks() {          # ID TEXT DESCRIPTION
    if reply "$1" | grep -q -F -- "$2"; then fail "$3"; else pass "$3"; fi
}
ok() {             # ID DESCRIPTION: a tool call that succeeded
    has "$1" '"isError":false' "$2"
}
refused() {        # ID DESCRIPTION: a tool call the app refused
    has "$1" '"isError":true' "$2"
}
error_code() {     # ID CODE DESCRIPTION
    has "$1" "\"error\":{\"code\":$2," "$3"
}
file_is() {        # FILE TEXT DESCRIPTION
    got=
    if [ -f "$1" ]; then got=$(cat "$1"); fi
    if [ "$got" = "$2" ]; then pass "$3"; else fail "$3 (got: $got)"; fi
}
show() {           # FILE: with -v, every reply
    if [ "$verbose" = 1 ]; then cat "$1"; fi
}
run() {            # SESSION REPLIES: run the app with that session as its input
    replies=$2
    status=0
    "$1" > "$replies" || status=$?
    show "$replies"
}

broker="{\"server\":\"$host\",\"port\":$port,\"client_id\":\"$client_id\""
big=$(head -c 200 /dev/zero | tr '\000' z)
shown=$(head -c 96 /dev/zero | tr '\000' z)
long_topic=$(head -c 129 /dev/zero | tr '\000' x)

# ---------------------------------------------------------------------------
# Session one: the protocol, validation, the broker, every topic and tool.

feed_one() {
    initialize
    request 2 tools/list
    printf '{not json\n'
    request 3 tools/call '{"name":"no_such_tool","arguments":{}}'
    request 4 resources/list
    request 5 ping

    call 10 get_settings
    call 11 configure_mqtt '{"password":"secret"}'
    call 12 configure_mqtt '{"port":0}'
    call 13 configure_mqtt '{"client_id":""}'
    call 14 configure_wifi '{"password":"short"}'
    call 15 configure_led '{"gpio":99}'
    call 16 configure_temperature '{"units":"K"}'
    call 17 configure_temperature '{"period_s":0}'
    call 18 configure_log '{"messages":"yes"}'
    call 19 publish '{"message":"x"}'
    call 20 subscribe "{\"topic\":\"$long_topic\"}"
    call 21 set_led '{}'
    call 22 get_settings
    call 23 publish '{"topic":"lab/x","message":"y"}'
    call 24 read_temperature

    call 30 configure_mqtt "$broker,\"apply\":true}"
    sleep 2
    retained /online "$work/online-connected"
    call 31 status
    call 32 wifi_status
    call 33 subscribe '{"topic":"/led/state"}'
    call 34 subscribe '{"topic":"/uptime"}'
    call 35 subscribe '{"topic":"lab/#"}'
    sleep 0.5
    outside /led on
    sleep 0.5
    outside /led OFF
    sleep 0.5
    outside /print "hello from the test"
    outside /ping ""
    sleep 1
    call 36 messages
    call 37 log
    call 38 status
    call 39 set_led '{"on":true}'
    sleep 0.5
    call 40 messages

    call 41 subscribe '{"topic":"lab/#"}'
    call 42 publish '{"topic":"lab/a","message":"from MCP"}'
    outside lab/b "from outside"
    sleep 0.5
    call 43 messages
    outside lab/big "$big"
    sleep 0.5
    call 44 messages
    call 45 unsubscribe '{"topic":"lab/#"}'
    call 46 unsubscribe '{"topic":"/led"}'
    # The app reads requests between other work: let the UNSUBSCRIBE reach the
    # broker before the next message does.
    sleep 0.5
    outside lab/c after
    sleep 0.5
    call 47 messages

    call 50 configure_log '{"messages":false}'
    call 51 clear_log
    sleep 0.5
    outside /print quiet
    sleep 0.5
    call 52 log
    call 53 configure_log '{"messages":true}'
    sleep 0.5
    outside /print loud
    sleep 0.5
    call 54 log
    call 55 clear_log
    call 56 log

    call 57 wifi_disconnect
    sleep 0.5
    call 58 status
    call 59 connect
    sleep 1

    call 60 set_led '{"on":false}'
    call 61 configure_mqtt '{"unique_topic":true,"apply":true}'
    sleep 2
    retained "/$client_id/online" "$work/online-unique"
    retained /online "$work/online-bare"
    outside "/$client_id/led" on
    sleep 0.5
    call 62 status
    outside /led off
    sleep 0.5
    call 63 status
    call 64 configure_mqtt '{"unique_topic":false,"apply":true}'
    sleep 2

    call 65 disconnect
    sleep 1
    retained /online "$work/online-disconnected"
    sleep 6
    call 66 status
    call 67 connect
    sleep 2
    outside /exit ""
    sleep 1.5
    retained /online "$work/online-exit"
    call 68 status
    call 69 connect
    sleep 2

    call 70 configure_temperature '{"period_s":2,"units":"f"}'
    call 71 configure_led '{"gpio":-1}'
    call 72 save_settings
    sleep 0.5
    retained /online "$work/online-before-end"
}
session_one() { feed_one | "$binary"; }

# Session two: the saved settings load, and the broker sends the will when
# the app vanishes.
feed_two() {
    initialize
    call 2 get_settings
    sleep 3
    call 3 status
    sleep 0.5
    retained /online "$work/online-restarted"
    kill -9 "$(pgrep -n -f -x "$binary")" 2> /dev/null || true
    sleep 2
    retained /online "$work/online-killed"
}
session_two() { feed_two | "$binary"; }

# Session three: reset.
feed_three() {
    initialize
    call 2 reset_settings
    call 3 get_settings
}
session_three() { feed_three | "$binary"; }

echo "MQTTClient Linux test: broker $host:$port, app $binary"
cd "$data"

run session_one "$work/one.txt"
end_status=$status
retained /online "$work/online-ended"

echo "MCP protocol"
has 1 '"protocolVersion":"2025-06-18"' "initialize answers the revision"
has 1 '"serverInfo":{"name":"mqttclient"' "and names the server"
tools=$(reply 2 | grep -o '"inputSchema":{"type":"object"' | wc -l)
if [ "$tools" -eq 21 ]; then pass "tools/list gives 21 tools, every schema an object"; else fail "tools/list gives 21 tools ($tools)"; fi
if grep -q -F '"id":null,"error":{"code":-32700,' "$replies"; then pass "malformed JSON is a parse error"; else fail "malformed JSON is a parse error"; fi
error_code 3 -32602 "an unknown tool is invalid params"
error_code 4 -32601 "an unknown method is method not found"
has 5 '"result":{}' "ping answers"

echo "Settings are validated and a refusal changes nothing"
refused 11 "a password without a username is refused"
refused 12 "port 0 is refused"
refused 13 "an empty client_id is refused"
refused 14 "a Wi-Fi passphrase under 8 characters is refused"
refused 15 "GPIO 99 is refused"
refused 16 "units K are refused"
refused 17 "a zero temperature period is refused"
refused 18 "a string for a boolean is refused"
refused 19 "publish without a topic is refused"
refused 20 "a 129-byte topic is refused"
refused 21 "set_led without on is refused"
before=$(reply 10 | sed 's/"id":[0-9]*,//')
after=$(reply 22 | sed 's/"id":[0-9]*,//')
if [ -n "$before" ] && [ "$before" = "$after" ]; then pass "the settings are unchanged"; else fail "the settings are unchanged"; fi
has 23 'not connected to the broker' "publish needs a connection"
refused 24 "no temperature sensor on the Linux board"

echo "Connecting to the broker"
has 30 'connected to 127.0.0.1' "configure_mqtt with apply connects"
has 31 'mqtt: connected' "status says connected"
has 31 "client_id: $client_id" "with the configured client ID"
file_is "$work/online-connected" "1 1" "/online 1 is published and retained"
has 32 "the host's own network" "wifi_status reports the host network"
has 32 'address: 127.0.0.1' "and the connection's local address"

echo "Topics the app answers"
has 36 '/led/state: On' "/led on is answered on /led/state"
has 36 '/led/state: Off' "/led OFF, in capitals, is answered too"
has 36 '/uptime: ' "/ping is answered on /uptime"
has 37 'print: hello from the test' "/print text reaches the log"
has 38 'led: off' "status follows the LED"
ok 39 "set_led"
has 40 '/led/state: On' "set_led publishes /led/state"

echo "Subscribe, publish, messages"
ok 35 "subscribe lab/#"
refused 41 "subscribing twice is refused"
ok 42 "publish"
has 43 'lab/a: from MCP' "the app's publish reaches the broker and comes back"
has 43 'lab/b: from outside' "another client's message arrives"
has 44 "lab/big: $shown ..." "a long payload is shown truncated"
ok 45 "unsubscribe lab/#"
refused 46 "a built-in topic cannot be unsubscribed"
lacks 47 'lab/c' "nothing arrives after unsubscribing"

echo "Logging"
ok 50 "configure_log messages off"
has 52 'print: quiet' "/print is still logged"
lacks 52 'rx /print' "received messages are not"
has 54 'rx /print: loud' "and are again when turned on"
ok 55 "clear_log"
has 56 '(empty)' "the log is empty"

echo "Wi-Fi on Linux"
refused 57 "wifi_disconnect cannot leave the host network"
has 57 "host's own network" "and says why"
has 58 'mqtt: disconnected' "it disconnected from the broker"
has 59 'connected to 127.0.0.1' "connect reconnects"

echo "Unique topics"
ok 61 "configure_mqtt unique_topic with apply"
file_is "$work/online-unique" "1 1" "/online is prefixed with the client ID"
file_is "$work/online-bare" "1 0" "and the bare /online was set to 0"
has 62 'led: on' "the prefixed /led is answered"
has 63 'led: on' "the bare /led is not"

echo "Disconnect, reconnect, /exit"
file_is "$work/online-disconnected" "1 0" "disconnect publishes /online 0, retained"
has 66 'mqtt: disconnected\n' "and stays disconnected past the reconnect period"
has 67 'connected to 127.0.0.1' "connect resumes"
file_is "$work/online-exit" "1 0" "/exit publishes /online 0"
has 68 'mqtt: disconnected\n' "and stops reconnecting"
has 69 'connected to 127.0.0.1' "connect resumes after /exit"

echo "Temperature and LED settings"
has 70 'every 2 s in F' "configure_temperature accepts lower-case units"
has 71 'state only' "no GPIO LED on the Linux board"

echo "Saving, ending, restarting"
ok 72 "save_settings"
saved="$data/mqttclient.json"
if [ -f "$saved" ]; then pass "mqttclient.json is written in the working directory"; else fail "mqttclient.json is written in the working directory"; fi
if grep -q -F "\"server\":\"$host\",\"port\":$port," "$saved" 2> /dev/null &&
    grep -q -F "\"client_id\":\"$client_id\"" "$saved" &&
    grep -q -F '"units":"F"' "$saved"; then
    pass "the file holds the current settings"
else
    fail "the file holds the current settings"
fi
mode=$(stat -c %a "$data")
if [ "$mode" = 700 ]; then pass "its directory is its user's alone ($mode)"; else fail "its directory is its user's alone ($mode)"; fi
file_is "$work/online-before-end" "1 1" "the app is online before its input ends"
if [ "$end_status" -eq 0 ]; then pass "it exits 0 when its input ends"; else fail "it exits 0 when its input ends ($end_status)"; fi
file_is "$work/online-ended" "1 0" "and publishes /online 0 as it leaves"

run session_two "$work/two.txt"
has 2 'source: saved' "a new start loads the saved settings"
has 2 "mqtt.client_id: $client_id" "with the saved client ID"
has 2 'temperature.units: F' "and the saved units"
has 3 'mqtt: connected' "and connects with them on its own"
file_is "$work/online-restarted" "1 1" "it is online again"
if [ "$status" -ne 0 ]; then pass "killed, it ends abnormally ($status)"; else fail "killed, it ends abnormally"; fi
file_is "$work/online-killed" "1 0" "the broker publishes the will, /online 0 retained"

run session_three "$work/three.txt"
ok 2 "reset_settings"
if [ ! -f "$saved" ]; then pass "it removes the saved file"; else fail "it removes the saved file"; fi
has 3 'source: compiled defaults' "and restores the compiled defaults"
if [ "$status" -eq 0 ]; then pass "it exits 0"; else fail "it exits 0 ($status)"; fi

clear_retained /online
clear_retained "/$client_id/online"
cd "$apps_root"
cleanup
echo "$passed/$((passed + failed)) checks passed"
if [ "$failed" -ne 0 ]; then exit 1; fi
