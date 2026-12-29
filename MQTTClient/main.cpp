// MQTTClient: the Pico SDK pico_w/wifi/mqtt example on modules.cpp. It joins
// Wi-Fi, connects to one broker with a last will on /online, publishes the
// chip temperature every ten seconds when it changes, and answers /led,
// /print, /ping, and /exit. Every network setting comes from settings.hpp,
// which scripts/mqttclient-settings.sh writes at configure time.
#include "settings.hpp"

#include <array>
#include <charconv>
#include <cstddef>
#include <span>
#include <string_view>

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
// Console log. Without a console the app still runs; it just says nothing.

mm::stdio::Console* console = nullptr;

void log(std::string_view text) {
    if (console == nullptr) return;
    const auto bytes = std::as_bytes(std::span<const char>{text.data(), text.size()});
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        std::size_t written = 0;
        if (console->write(bytes.subspan(offset), written) != mm::stdio::Status::Ok ||
            written == 0)
            return;
        offset += written;
    }
    (void)console->flush();
}

void log_number(unsigned long value) {
    std::array<char, 24> digits{};
    const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), value).ptr;
    log({digits.data(), static_cast<std::size_t>(end - digits.data())});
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
        log("LED: none on a GPIO; /led reports state only\r\n");
        return;
    }
    led.available = mm::mcu::gpio_configure(led.gpio, mm::mcu::Direction::Out,
                                            mm::mcu::Pull::None) == mm::mcu::Status::Ok &&
                    mm::mcu::gpio_write(led.gpio, !led.active_high) == mm::mcu::Status::Ok;
    if (!led.available) log("LED: GPIO could not be configured\r\n");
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
    if (!thermometer.available) log("Temperature: no internal sensor\r\n");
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
        log("\r\n");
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
    options.will = {.topic = online_topic.view(),
                    .payload = std::as_bytes(std::span<const char>{offline.data(),
                                                                   offline.size()}),
                    .qos = Qos::AtLeastOnce,
                    .retain = true};

    log("Connecting to ");
    log(settings::broker);
    log(" as ");
    log(settings::device_name);
    log("\r\n");
    const auto status = client().connect(options);
    if (status != mm::mqtt::Status::Ok) {
        log("Connect failed: ");
        log(status_name(status));
        log("\r\n");
        return false;
    }
    for (const auto* subscription : subscriptions) {
        const auto subscribed = client().subscribe(subscription->view(), Qos::AtLeastOnce);
        if (subscribed != mm::mqtt::Status::Ok) {
            log("Subscribe to ");
            log(subscription->view());
            log(" failed: ");
            log(status_name(subscribed));
            log("\r\n");
            (void)client().disconnect();
            return false;
        }
    }
    publish(online_topic, "1", true);
    publish_led_state();
    log("Connected\r\n");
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
    const auto to = message.topic();
    const auto text = message.text();
    if (to == led_topic.view()) {
        if (equals_ignoring_case(text, "on") || text == "1") led_set(true);
        else if (equals_ignoring_case(text, "off") || text == "0") led_set(false);
        else return true;
        publish_led_state();
    } else if (to == print_topic.view()) {
        log(text);
        log("\r\n");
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

}  // namespace

int main() {
    auto& selected = mm::stdio::selected_console();
    if (selected.initialize() == mm::stdio::Status::Ok) console = &selected;
    log("\r\nMQTTClient starting\r\n");

    const auto initialized = client().initialize();
    if (initialized != mm::mqtt::Status::Ok) {
        log("MQTT unavailable: ");
        log(status_name(initialized));
        log("\r\n");
        return 2;
    }
    led_initialize();
    temperature_initialize();

    bool connected = false;
    unsigned long last_attempt = 0;
    bool attempted = false;
    unsigned long last_temperature = 0;
    bool temperature_sent = false;
    long sent_centi = 0;

    while (true) {
        unsigned long now = 0;
        (void)mm::mcu::ticks_ms(now);

        if (!connected) {
            if (attempted && now - last_attempt < reconnect_period_ms) {
                (void)mm::mcu::delay_ms(poll_period_ms);
                continue;
            }
            attempted = true;
            last_attempt = now;
            connected = connect();
            temperature_sent = false;   // publish the reading once connected
            continue;
        }

        mm::mqtt::Message message;
        bool received = false;
        while (client().receive(message, received) == mm::mqtt::Status::Ok && received) {
            if (!handle(message)) {
                log("Exit requested\r\n");
                stop();
                log("MQTTClient exiting\r\n");
                return 0;
            }
        }

        if (!temperature_sent || now - last_temperature >= temperature_period_ms) {
            last_temperature = now;
            long centi = 0;
            if (temperature_centi(centi) && (!temperature_sent || centi != sent_centi)) {
                std::array<char, 16> buffer{};
                const auto text = centi_text(centi, buffer);
                log("Temperature ");
                log(text);
                log("\r\n");
                publish(temperature_topic, text);
                sent_centi = centi;
            }
            temperature_sent = true;
        }

        bool still = false;
        if (client().connected(still) != mm::mqtt::Status::Ok || !still) {
            log("Connection lost; dropped messages ");
            log_number(client().dropped());
            log("\r\n");
            connected = false;
        }
        (void)mm::mcu::delay_ms(poll_period_ms);
    }
}
