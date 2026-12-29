// MQTTClient: the Pico SDK pico_w/wifi/mqtt example on modules.cpp. It joins
// Wi-Fi, connects to one broker with a last will on /online, publishes the
// chip temperature every ten seconds when it changes, and answers /led,
// /print, /ping, and /exit. Every network setting comes from settings.hpp,
// which scripts/mqttclient-settings.sh writes at configure time.
//
// The USB console is an MCP server over stdio (mm.mcp): an MCP client on the
// host reads status, the temperature, received messages, and the log, sets
// the LED, and publishes. The console carries only the protocol, so the log
// is kept in RAM and read with the log tool.
#include "settings.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <span>
#include <string_view>

import mm.mcp;
import mm.mcu;
import mm.mqtt;
import mm.stdio;

namespace {

namespace settings = mqttclient::settings;
using mm::mqtt::Qos;

constexpr unsigned long temperature_period_ms = 10'000;
constexpr unsigned long reconnect_period_ms = 5'000;
constexpr unsigned long poll_period_ms = 10;

// ---------------------------------------------------------------------------
// The log, kept in RAM because the console belongs to the MCP server. The
// newest text overwrites the oldest; the log tool reads it back in order.

struct LogRing {
    std::array<char, 2048> text{};
    std::size_t next = 0;      // where the next byte goes
    bool wrapped = false;
};

LogRing log_ring;

void log(std::string_view text) {
    for (const char ch : text) {
        log_ring.text[log_ring.next++] = ch;
        if (log_ring.next == log_ring.text.size()) {
            log_ring.next = 0;
            log_ring.wrapped = true;
        }
    }
}

std::string_view status_name(mm::mqtt::Status status) {
    switch (status) {
        case mm::mqtt::Status::Ok: return "ok";
        case mm::mqtt::Status::BadArgument: return "bad argument";
        case mm::mqtt::Status::Unsupported: return "unsupported";
        case mm::mqtt::Status::NotInitialized: return "not initialized";
        case mm::mqtt::Status::NotConnected: return "not connected";
        case mm::mqtt::Status::Busy: return "busy";
        case mm::mqtt::Status::Timeout: return "timeout";
        case mm::mqtt::Status::Refused: return "refused";
        case mm::mqtt::Status::NetworkError: return "network error";
        case mm::mqtt::Status::TransportError: return "transport error";
    }
    return "unknown";
}

// The most recent received messages, for the messages tool: each topic and
// the head of its payload.
struct Received {
    std::array<char, 64> topic{};
    std::size_t topic_length = 0;
    std::array<char, 96> payload{};
    std::size_t payload_length = 0;
    bool truncated = false;
};

std::array<Received, 8> received_ring{};
std::size_t received_next = 0;
std::size_t received_count = 0;

void remember(const mm::mqtt::Message& message) {
    auto& slot = received_ring[received_next];
    const auto topic = message.topic();
    const auto text = message.text();
    slot.topic_length = topic.size() < slot.topic.size() ? topic.size() : slot.topic.size();
    std::copy_n(topic.data(), slot.topic_length, slot.topic.data());
    slot.payload_length = text.size() < slot.payload.size() ? text.size() : slot.payload.size();
    std::copy_n(text.data(), slot.payload_length, slot.payload.data());
    slot.truncated = message.truncated || text.size() > slot.payload.size() ||
                     topic.size() > slot.topic.size();
    received_next = (received_next + 1) % received_ring.size();
    if (received_count < received_ring.size()) ++received_count;
}

// What the status tool reports.
struct State {
    bool connected = false;
    bool stopped = false;          // /exit was received, or MQTT is unavailable
    bool unavailable = false;      // the radio or MQTT did not initialize
    unsigned long connects = 0;
    mm::mqtt::Status last_connect = mm::mqtt::Status::Ok;
    bool attempted = false;
    bool temperature_valid = false;
    long temperature_centi = 0;
};

State state;

// ---------------------------------------------------------------------------
// Topics: /name, or /<device>/name when settings ask for unique topics so
// that several boards can share one broker.

struct Topic {
    std::array<char, mm::mqtt::max_topic_length> text{};
    std::size_t length = 0;

    [[nodiscard]] std::string_view view() const { return {text.data(), length}; }
};

Topic topic(std::string_view name) {
    Topic result;
    const auto append = [&result](std::string_view part) {
        for (const char ch : part)
            if (result.length < result.text.size()) result.text[result.length++] = ch;
    };
    if (settings::unique_topic) {
        append("/");
        append(settings::device_name);
    }
    append(name);
    return result;
}

const Topic online_topic = topic("/online");
const Topic led_topic = topic("/led");
const Topic led_state_topic = topic("/led/state");
const Topic print_topic = topic("/print");
const Topic ping_topic = topic("/ping");
const Topic uptime_topic = topic("/uptime");
const Topic exit_topic = topic("/exit");
const Topic temperature_topic = topic("/temperature");

const std::array<const Topic*, 4> subscriptions = {&led_topic, &print_topic, &ping_topic,
                                                   &exit_topic};

// ---------------------------------------------------------------------------
// The LED. The Pico W's own LED is on the CYW43 radio, which mm.mcu does not
// reach, so this drives the board's GPIO LED when it reports one, otherwise
// the GPIO settings name, and otherwise only reports the state it was told.

struct Led {
    bool available = false;
    unsigned int gpio = 0;
    bool active_high = true;
    bool on = false;
};

Led led;

void led_initialize() {
    const auto board = mm::mcu::board();
    if (board.led) {
        led.gpio = board.led->gpio;
        led.active_high = board.led->active_high;
    } else if (settings::led_gpio >= 0) {
        led.gpio = static_cast<unsigned int>(settings::led_gpio);
    } else {
        log("LED: none on a GPIO; /led reports state only\n");
        return;
    }
    led.available = mm::mcu::gpio_configure(led.gpio, mm::mcu::Direction::Out,
                                            mm::mcu::Pull::None) == mm::mcu::Status::Ok &&
                    mm::mcu::gpio_write(led.gpio, !led.active_high) == mm::mcu::Status::Ok;
    if (!led.available) log("LED: GPIO could not be configured\n");
}

void led_set(bool on) {
    led.on = on;
    if (led.available) (void)mm::mcu::gpio_write(led.gpio, on == led.active_high);
}

// ---------------------------------------------------------------------------
// Temperature, from the chip's internal sensor on its own ADC channel, with
// the RP2040 datasheet's conversion: 27 C at 0.706 V, -1.721 mV per degree.

struct Thermometer {
    bool available = false;
    unsigned int channel = 0;
    unsigned int bits = 12;
    unsigned int reference_mv = 3300;
};

Thermometer thermometer;

void temperature_initialize() {
    const auto description = mm::mcu::adc_description();
    bool found = false;
    for (const auto& channel : description.channels) {
        // The internal sensor is the channel attached to no pad. It reports
        // no reference of its own; the pin channels share the converter's.
        if (!channel.gpio && !found) {
            thermometer.channel = channel.number;
            thermometer.bits = channel.bits;
            found = true;
        }
        if (channel.gpio && channel.reference_millivolts != 0)
            thermometer.reference_mv = channel.reference_millivolts;
    }
    thermometer.available =
        found && mm::mcu::adc_configure(thermometer.channel) == mm::mcu::Status::Ok;
    if (!thermometer.available) log("Temperature: no internal sensor\n");
}

// The temperature in hundredths of a degree.
bool temperature_centi(long& centi) {
    unsigned int count = 0;
    if (!thermometer.available ||
        mm::mcu::adc_read(thermometer.channel, count) != mm::mcu::Status::Ok)
        return false;
    const double volts = static_cast<double>(count) * thermometer.reference_mv / 1000.0 /
                         static_cast<double>(1u << thermometer.bits);
    double degrees = 27.0 - (volts - 0.706) / 0.001721;
    if (settings::temperature_units == 'F') degrees = degrees * 9.0 / 5.0 + 32.0;
    centi = static_cast<long>(degrees * 100.0 + (degrees < 0 ? -0.5 : 0.5));
    return true;
}

// "21.50" from 2150.
std::string_view centi_text(long centi, std::array<char, 16>& buffer) {
    char* cursor = buffer.data();
    if (centi < 0) {
        *cursor++ = '-';
        centi = -centi;
    }
    cursor = std::to_chars(cursor, buffer.data() + buffer.size() - 3, centi / 100).ptr;
    *cursor++ = '.';
    *cursor++ = static_cast<char>('0' + (centi % 100) / 10);
    *cursor++ = static_cast<char>('0' + centi % 10);
    return {buffer.data(), static_cast<std::size_t>(cursor - buffer.data())};
}

// ---------------------------------------------------------------------------
// MQTT.

// Looked up at use rather than bound at static initialisation: the board's
// provider registers itself during static initialisation of another unit.
mm::mqtt::Client& client() { return mm::mqtt::selected_client(); }

bool equals_ignoring_case(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        auto a = left[i];
        auto b = right[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

void publish(const Topic& to, std::string_view text, bool retain = false) {
    const auto status = client().publish(to.view(), text, Qos::AtLeastOnce, retain);
    if (status != mm::mqtt::Status::Ok) {
        log("Publish to ");
        log(to.view());
        log(" failed: ");
        log(status_name(status));
        log("\n");
    }
}

void publish_led_state() { publish(led_state_topic, led.on ? "On" : "Off"); }

bool connect() {
    constexpr std::string_view offline = "0";
    mm::mqtt::Options options;
    options.network = settings::wifi_ssid;
    options.network_secret = settings::wifi_password;
    options.broker = settings::broker;
    options.port = settings::port;
    options.client_id = settings::device_name;
    options.username = settings::username;
    options.password = settings::password;
    options.keep_alive_s = 60;
    // connect blocks, and the MCP server waits with it: keep it short.
    options.timeout_ms = 15'000;
    options.will = {.topic = online_topic.view(),
                    .payload = std::as_bytes(std::span<const char>{offline.data(),
                                                                   offline.size()}),
                    .qos = Qos::AtLeastOnce,
                    .retain = true};

    log("Connecting to ");
    log(settings::broker);
    log(" as ");
    log(settings::device_name);
    log("\n");
    const auto status = client().connect(options);
    state.attempted = true;
    state.last_connect = status;
    if (status != mm::mqtt::Status::Ok) {
        log("Connect failed: ");
        log(status_name(status));
        log("\n");
        return false;
    }
    for (const auto* subscription : subscriptions) {
        const auto subscribed = client().subscribe(subscription->view(), Qos::AtLeastOnce);
        if (subscribed != mm::mqtt::Status::Ok) {
            log("Subscribe to ");
            log(subscription->view());
            log(" failed: ");
            log(status_name(subscribed));
            log("\n");
            (void)client().disconnect();
            return false;
        }
    }
    publish(online_topic, "1", true);
    publish_led_state();
    ++state.connects;
    log("Connected\n");
    return true;
}

// The client stops when asked to: it says it is offline, since a clean
// disconnect makes the broker discard the will, then leaves.
void stop() {
    for (const auto* subscription : subscriptions)
        (void)client().unsubscribe(subscription->view());
    publish(online_topic, "0", true);
    (void)client().disconnect();
}

// Answers one message; false when it was /exit.
bool handle(const mm::mqtt::Message& message) {
    remember(message);
    const auto to = message.topic();
    const auto text = message.text();
    if (to == led_topic.view()) {
        if (equals_ignoring_case(text, "on") || text == "1") led_set(true);
        else if (equals_ignoring_case(text, "off") || text == "0") led_set(false);
        else return true;
        publish_led_state();
    } else if (to == print_topic.view()) {
        log("print: ");
        log(text);
        log("\n");
    } else if (to == ping_topic.view()) {
        unsigned long ticks = 0;
        (void)mm::mcu::ticks_ms(ticks);
        std::array<char, 24> digits{};
        const auto end =
            std::to_chars(digits.data(), digits.data() + digits.size(), ticks / 1000).ptr;
        publish(uptime_topic, {digits.data(), static_cast<std::size_t>(end - digits.data())});
    } else if (to == exit_topic.view()) {
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// MCP tools. Each reply is built in one buffer, which the server writes
// before the next call.

struct Reply {
    std::array<char, 2560> text{};
    std::size_t length = 0;

    void clear() { length = 0; }
    void add(std::string_view part) {
        for (const char ch : part)
            if (length < text.size()) text[length++] = ch;
    }
    void add_number(unsigned long value) {
        std::array<char, 24> digits{};
        const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), value).ptr;
        add({digits.data(), static_cast<std::size_t>(end - digits.data())});
    }
    [[nodiscard]] mm::mcp::ToolResult result(bool is_error = false) const {
        return {{text.data(), length}, is_error};
    }
};

Reply reply;

mm::mcp::ToolResult fail(std::string_view why) {
    reply.clear();
    reply.add(why);
    return reply.result(true);
}

void add_temperature(long centi) {
    std::array<char, 16> buffer{};
    reply.add(centi_text(centi, buffer));
    reply.add(settings::temperature_units == 'F' ? " F" : " C");
}

mm::mcp::ToolResult status_tool(const mm::mcp::Arguments&, void*) {
    unsigned long ticks = 0;
    (void)mm::mcu::ticks_ms(ticks);
    reply.clear();
    reply.add("mqtt: ");
    if (state.unavailable) reply.add("unavailable");
    else if (state.stopped) reply.add("stopped by /exit");
    else reply.add(state.connected ? "connected" : "disconnected");
    reply.add("\nbroker: ");
    reply.add(settings::broker);
    reply.add(":");
    reply.add_number(settings::port);
    reply.add("\nwifi: ");
    reply.add(settings::wifi_ssid);
    reply.add("\nclient_id: ");
    reply.add(settings::device_name);
    reply.add("\ntopic_prefix: ");
    reply.add(settings::unique_topic ? topic("").view() : std::string_view{"(none)"});
    if (state.attempted && state.last_connect != mm::mqtt::Status::Ok) {
        reply.add("\nlast_connect: ");
        reply.add(status_name(state.last_connect));
    }
    reply.add("\nconnects: ");
    reply.add_number(state.connects);
    reply.add("\nled: ");
    reply.add(led.on ? "on" : "off");
    if (!led.available) reply.add(" (state only, no GPIO LED)");
    reply.add("\ntemperature: ");
    if (state.temperature_valid) add_temperature(state.temperature_centi);
    else reply.add("unknown");
    reply.add("\nuptime_s: ");
    reply.add_number(ticks / 1000);
    reply.add("\nreceived: ");
    reply.add_number(received_count);
    reply.add("\ndropped: ");
    reply.add_number(client().dropped());
    return reply.result();
}

mm::mcp::ToolResult temperature_tool(const mm::mcp::Arguments&, void*) {
    long centi = 0;
    if (!temperature_centi(centi)) return fail("no temperature sensor reading");
    state.temperature_valid = true;
    state.temperature_centi = centi;
    reply.clear();
    add_temperature(centi);
    return reply.result();
}

mm::mcp::ToolResult led_tool(const mm::mcp::Arguments& arguments, void*) {
    bool on = false;
    if (arguments.boolean("on", on) != mm::mcp::Status::Ok)
        return fail("on must be true or false");
    led_set(on);
    if (state.connected) publish_led_state();
    reply.clear();
    reply.add(on ? "LED on" : "LED off");
    if (!led.available) reply.add(" (no GPIO LED: state only)");
    return reply.result();
}

mm::mcp::ToolResult publish_tool(const mm::mcp::Arguments& arguments, void*) {
    // Static, as every large buffer here is: the Pico's main stack is 2 KB.
    static std::array<char, mm::mqtt::max_topic_length> to{};
    static std::array<char, mm::mqtt::max_payload_length> message{};
    std::size_t to_length = 0;
    std::size_t message_length = 0;
    if (arguments.string("topic", to, to_length) != mm::mcp::Status::Ok || to_length == 0)
        return fail("topic must be a non-empty string of at most 128 bytes");
    const auto has_message = arguments.string("message", message, message_length);
    if (has_message != mm::mcp::Status::Ok && has_message != mm::mcp::Status::NotFound)
        return fail("message must be a string of at most 512 bytes");
    bool retain = false;
    const auto has_retain = arguments.boolean("retain", retain);
    if (has_retain != mm::mcp::Status::Ok && has_retain != mm::mcp::Status::NotFound)
        return fail("retain must be true or false");
    if (!state.connected) return fail("not connected to the broker");
    const std::string_view topic_text{to.data(), to_length};
    const auto status = client().publish(topic_text, {message.data(), message_length},
                                         Qos::AtLeastOnce, retain);
    if (status != mm::mqtt::Status::Ok) {
        reply.clear();
        reply.add("publish failed: ");
        reply.add(status_name(status));
        return reply.result(true);
    }
    reply.clear();
    reply.add("published ");
    reply.add_number(message_length);
    reply.add(" bytes to ");
    reply.add(topic_text);
    return reply.result();
}

mm::mcp::ToolResult messages_tool(const mm::mcp::Arguments&, void*) {
    reply.clear();
    if (received_count == 0) {
        reply.add("no messages received");
        return reply.result();
    }
    // Oldest first.
    const auto first = (received_next + received_ring.size() - received_count) %
                       received_ring.size();
    for (std::size_t i = 0; i < received_count; ++i) {
        const auto& item = received_ring[(first + i) % received_ring.size()];
        reply.add({item.topic.data(), item.topic_length});
        reply.add(": ");
        reply.add({item.payload.data(), item.payload_length});
        if (item.truncated) reply.add(" ...");
        reply.add("\n");
    }
    return reply.result();
}

mm::mcp::ToolResult log_tool(const mm::mcp::Arguments&, void*) {
    reply.clear();
    if (log_ring.wrapped) {
        reply.add("...");
        reply.add({log_ring.text.data() + log_ring.next, log_ring.text.size() - log_ring.next});
    }
    reply.add({log_ring.text.data(), log_ring.next});
    return reply.result();
}

constexpr std::string_view no_arguments = R"({"type":"object","properties":{}})";

std::array<mm::mcp::Tool, 6> tools{};
std::array<char, 1024> line{};

void add_tools(mm::mcp::Server& server) {
    (void)server.add_tool({.name = "status",
                           .description = "MQTT connection, broker, Wi-Fi network, client ID, "
                                          "LED, last temperature, uptime, and message counts.",
                           .input_schema = no_arguments,
                           .handler = &status_tool});
    (void)server.add_tool({.name = "read_temperature",
                           .description = "Read the chip's internal temperature sensor now.",
                           .input_schema = no_arguments,
                           .handler = &temperature_tool});
    (void)server.add_tool({.name = "set_led",
                           .description = "Turn the LED on or off, and publish /led/state "
                                          "when connected.",
                           .input_schema = R"({"type":"object","properties":{"on":)"
                                           R"({"type":"boolean"}},"required":["on"]})",
                           .handler = &led_tool});
    (void)server.add_tool({.name = "publish",
                           .description = "Publish a message to an MQTT topic, exactly as "
                                          "named (no device prefix), at QoS 1.",
                           .input_schema =
                               R"({"type":"object","properties":{)"
                               R"("topic":{"type":"string","maxLength":128},)"
                               R"("message":{"type":"string","maxLength":512},)"
                               R"("retain":{"type":"boolean"}},"required":["topic"]})",
                           .handler = &publish_tool});
    (void)server.add_tool({.name = "messages",
                           .description = "The last eight MQTT messages received on the "
                                          "subscribed topics, oldest first.",
                           .input_schema = no_arguments,
                           .handler = &messages_tool});
    (void)server.add_tool({.name = "log",
                           .description = "The client's recent log: connects, failures, "
                                          "temperatures, and /print text.",
                           .input_schema = no_arguments,
                           .handler = &log_tool});
}

}  // namespace

int main() {
    log("MQTTClient starting\n");

    // The console carries MCP only. Without one the client still runs.
    auto& console = mm::stdio::selected_console();
    const bool serving = console.initialize() == mm::stdio::Status::Ok;
    static mm::mcp::Server server{tools, line, console};
    server.set_identity({.name = "mqttclient",
                         .version = "0.1.0",
                         .instructions = "A Pico W MQTT client. Use status first; "
                                         "publish sends to any topic."});
    add_tools(server);

    const auto initialized = client().initialize();
    if (initialized != mm::mqtt::Status::Ok) {
        log("MQTT unavailable: ");
        log(status_name(initialized));
        log("\n");
        state.unavailable = true;
        state.stopped = true;
    }
    led_initialize();
    temperature_initialize();

    unsigned long last_attempt = 0;
    unsigned long last_temperature = 0;
    bool temperature_sent = false;
    long sent_centi = 0;

    while (true) {
        // A reply the host does not take is TransportError: nobody is
        // listening, which is not a reason to stop.
        if (serving) (void)server.poll();
        (void)mm::mcu::delay_ms(poll_period_ms);
        if (state.stopped) continue;   // MCP only, after /exit

        unsigned long now = 0;
        (void)mm::mcu::ticks_ms(now);

        if (!state.connected) {
            if (state.attempted && now - last_attempt < reconnect_period_ms) continue;
            last_attempt = now;
            state.connected = connect();
            temperature_sent = false;   // publish the reading once connected
            continue;
        }

        static mm::mqtt::Message message;
        bool received = false;
        while (client().receive(message, received) == mm::mqtt::Status::Ok && received) {
            if (!handle(message)) {
                log("Exit requested\n");
                stop();
                state.connected = false;
                state.stopped = true;
                log("MQTT stopped; MCP still served\n");
                break;
            }
        }
        if (state.stopped) continue;

        if (!temperature_sent || now - last_temperature >= temperature_period_ms) {
            last_temperature = now;
            long centi = 0;
            if (temperature_centi(centi)) {
                state.temperature_valid = true;
                state.temperature_centi = centi;
                if (!temperature_sent || centi != sent_centi) {
                    sent_centi = centi;
                    std::array<char, 16> buffer{};
                    const auto text = centi_text(centi, buffer);
                    log("Temperature ");
                    log(text);
                    log("\n");
                    publish(temperature_topic, text);
                }
            }
            temperature_sent = true;
        }

        bool still = false;
        if (client().connected(still) != mm::mqtt::Status::Ok || !still) {
            log("Connection lost\n");
            state.connected = false;
        }
    }
}
