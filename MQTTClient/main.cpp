// MQTTClient: the Pico SDK pico_w/wifi/mqtt example on modules.cpp. It joins
// Wi-Fi, connects to one broker with a last will on /online, publishes the
// chip temperature periodically when it changes, and answers /led, /print,
// /ping, and /exit.
//
// It builds for the Wi-Fi Picos and for Linux, where the MQTT provider is
// libmosquitto and the console is standard input and output.
//
// The console is an MCP server over stdio (mm.mcp). An MCP client on the
// host reads status and the log, changes every Wi-Fi, MQTT, LED,
// temperature, and log setting, connects and disconnects, subscribes, and
// publishes. Settings start from settings.hpp, which
// scripts/mqttclient-settings.sh writes at configure time; save_settings
// stores the current ones in flash, and they are loaded at the next start.
// The console carries only the protocol, so the log is kept in RAM.
#include "settings.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <span>
#include <string_view>

import mm.fs;
import mm.fs.local;
import mm.mcp;
import mm.mcu;
import mm.mqtt;
import mm.stdio;

namespace {

namespace defaults = mqttclient::settings;
using mm::mqtt::Qos;

constexpr unsigned long reconnect_period_ms = 5'000;
constexpr unsigned long poll_period_ms = 10;
// connect blocks, and the MCP server waits with it: keep it short.
constexpr unsigned int connect_timeout_ms = 15'000;

constexpr std::string_view settings_mount = "/cfg";
constexpr std::string_view settings_path = "/cfg/mqttclient.json";
constexpr std::string_view ca_pem_path = "/cfg/mqtt-ca.pem";
constexpr std::string_view client_cert_path = "/cfg/mqtt-client.pem";
constexpr std::string_view client_key_path = "/cfg/mqtt-client.key";
constexpr std::size_t max_pem_length = 4096;

// ---------------------------------------------------------------------------
// Text.

// A fixed buffer for one setting or topic.
struct Field {
    std::array<char, 128> data{};
    std::size_t length = 0;

    [[nodiscard]] std::string_view view() const { return {data.data(), length}; }
    bool set(std::string_view text) {
        if (text.size() > data.size()) return false;
        std::copy(text.begin(), text.end(), data.begin());
        length = text.size();
        return true;
    }
};

// A fixed buffer for an optional PEM certificate chain or private key.
struct Pem {
    std::array<char, max_pem_length> data{};
    std::size_t length = 0;

    [[nodiscard]] std::string_view view() const { return {data.data(), length}; }
    [[nodiscard]] std::span<const std::byte> bytes() const {
        return std::as_bytes(std::span<const char>{data.data(), length});
    }
    bool set(std::string_view text) {
        const bool needs_newline = !text.empty() && text.back() != '\n';
        if (text.size() + (needs_newline ? 1u : 0u) > data.size()) return false;
        std::copy(text.begin(), text.end(), data.begin());
        length = text.size();
        if (needs_newline) data[length++] = '\n';
        return true;
    }
};

struct TlsPems {
    Pem ca;
    Pem cert;
    Pem key;
};

// An output buffer that drops what does not fit.
struct Text {
    std::span<char> data;
    std::size_t length = 0;

    void clear() { length = 0; }
    void add(std::string_view part) {
        for (const char ch : part)
            if (length < data.size()) data[length++] = ch;
    }
    void add_number(long value) {
        std::array<char, 24> digits{};
        const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), value).ptr;
        add({digits.data(), static_cast<std::size_t>(end - digits.data())});
    }
    // A JSON string, quoted and escaped.
    void add_json(std::string_view text) {
        constexpr std::string_view hex = "0123456789abcdef";
        add("\"");
        for (const char ch : text) {
            const auto byte = static_cast<unsigned char>(ch);
            if (ch == '"' || ch == '\\') {
                add("\\");
                add({&ch, 1});
            } else if (byte < 0x20) {
                add("\\u00");
                add({&hex[byte >> 4], 1});
                add({&hex[byte & 0x0f], 1});
            } else {
                add({&ch, 1});
            }
        }
        add("\"");
    }
    [[nodiscard]] std::string_view view() const { return {data.data(), length}; }
};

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
        case mm::mqtt::Status::TlsError: return "TLS error";
        case mm::mqtt::Status::TransportError: return "transport error";
    }
    return "unknown";
}

std::string_view tls_version_name(mm::mqtt::TlsVersion version) {
    switch (version) {
        case mm::mqtt::TlsVersion::Any: return "any";
        case mm::mqtt::TlsVersion::Tls1_2: return "1.2";
        case mm::mqtt::TlsVersion::Tls1_3: return "1.3";
    }
    return "any";
}

bool parse_tls_version(std::string_view text, mm::mqtt::TlsVersion& out) {
    if (equals_ignoring_case(text, "any")) {
        out = mm::mqtt::TlsVersion::Any;
        return true;
    }
    if (text == "1.2") {
        out = mm::mqtt::TlsVersion::Tls1_2;
        return true;
    }
    if (text == "1.3") {
        out = mm::mqtt::TlsVersion::Tls1_3;
        return true;
    }
    return false;
}

bool has_control_char(std::string_view text) {
    for (const char ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20 || byte == 0x7f) return true;
    }
    return false;
}

bool valid_certificate_pem(std::string_view text) {
    if (text.empty()) return true;
    if (text.find('\0') != std::string_view::npos) return false;
    return text.find("-----BEGIN CERTIFICATE-----") != std::string_view::npos &&
           text.find("-----END CERTIFICATE-----") != std::string_view::npos;
}

bool valid_private_key_pem(std::string_view text) {
    if (text.empty()) return true;
    if (text.find('\0') != std::string_view::npos) return false;
    if (text.find("ENCRYPTED") != std::string_view::npos) return false;
    return text.find("-----BEGIN ") != std::string_view::npos &&
           text.find("PRIVATE KEY-----") != std::string_view::npos &&
           text.find("-----END ") != std::string_view::npos;
}

std::string_view network_state_name(mm::mqtt::NetworkState state) {
    switch (state) {
        case mm::mqtt::NetworkState::Down: return "down";
        case mm::mqtt::NetworkState::Joining: return "joining";
        case mm::mqtt::NetworkState::NoAddress: return "joined, waiting for an address";
        case mm::mqtt::NetworkState::Up: return "up";
        case mm::mqtt::NetworkState::Failed: return "join failed";
        case mm::mqtt::NetworkState::NotFound: return "network not found";
        case mm::mqtt::NetworkState::BadAuth: return "passphrase refused";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// Settings: the compiled defaults, then what save_settings stored, then what
// the configure tools change. Connection settings take effect at the next
// connect; LED, temperature, and log settings at once.

struct Config {
    Field ssid;
    Field wifi_password;
    Field server;
    Field username;
    Field password;
    Field client_id;
    unsigned int port = 1883;
    unsigned int keep_alive_s = 60;
    bool unique_topic = false;
    bool tls = false;
    bool tls_verify = true;
    mm::mqtt::TlsVersion tls_version = mm::mqtt::TlsVersion::Any;
    Field tls_server_name;
    int led_gpio = -1;
    bool led_active_high = true;
    unsigned int temperature_period_s = 10;
    char temperature_units = 'C';
    bool log_temperature = true;
    bool log_messages = true;
    bool auto_connect = true;   // connect at start and after a lost connection
};

Config config;
TlsPems pems;
TlsPems staged_pems;
bool settings_saved = false;     // a saved file was loaded or written
bool settings_changed = false;   // changed since then
bool storage_mounted = false;

void load_defaults(Config& c, TlsPems& p) {
    c = Config{};
    p = TlsPems{};
    (void)c.ssid.set(defaults::wifi_ssid);
    (void)c.wifi_password.set(defaults::wifi_password);
    (void)c.server.set(defaults::broker);
    (void)c.username.set(defaults::username);
    (void)c.password.set(defaults::password);
    (void)c.client_id.set(defaults::device_name);
    c.port = defaults::port;
    c.unique_topic = defaults::unique_topic;
    c.tls = defaults::tls;
    c.tls_verify = defaults::tls_verify;
    (void)parse_tls_version(defaults::tls_version, c.tls_version);
    (void)c.tls_server_name.set(defaults::tls_server_name);
    (void)p.ca.set(defaults::ca_pem);
    (void)p.cert.set(defaults::client_cert_pem);
    (void)p.key.set(defaults::client_key_pem);
    c.led_gpio = defaults::led_gpio;
    c.temperature_units = defaults::temperature_units;
}

// Each apply_* reads the members it knows from arguments into c, leaving the
// others alone, and answers an error message, empty when every member given
// was valid. The configure tools and the saved file use the same names.

using mm::mcp::Arguments;
using mm::mcp::Status;

std::string_view read_field(const Arguments& a, std::string_view key, Field& out,
                            std::size_t minimum, std::size_t maximum,
                            std::string_view error) {
    std::array<char, 128> buffer{};
    std::size_t length = 0;
    const auto status = a.string(key, buffer, length);
    if (status == Status::NotFound) return {};
    if (status != Status::Ok || length < minimum || length > maximum) return error;
    (void)out.set({buffer.data(), length});
    return {};
}

std::string_view read_flag(const Arguments& a, std::string_view key, bool& out,
                           std::string_view error) {
    bool value = false;
    const auto status = a.boolean(key, value);
    if (status == Status::NotFound) return {};
    if (status != Status::Ok) return error;
    out = value;
    return {};
}

std::string_view read_count(const Arguments& a, std::string_view key, long long minimum,
                            long long maximum, long long& out, bool& present,
                            std::string_view error) {
    present = false;
    long long value = 0;
    const auto status = a.integer(key, value);
    if (status == Status::NotFound) return {};
    if (status != Status::Ok || value < minimum || value > maximum) return error;
    out = value;
    present = true;
    return {};
}

std::string_view apply_wifi(const Arguments& a, Config& c) {
    // Empty means no Wi-Fi network: Linux uses the host's, and a Pico then
    // cannot connect until one is set.
    if (auto e = read_field(a, "ssid", c.ssid, 0, 32, "ssid must be at most 32 bytes");
        !e.empty())
        return e;
    if (a.has("password")) {
        Field secret;
        if (auto e = read_field(a, "password", secret, 0, 63,
                                "password must be empty or 8 to 63 characters");
            !e.empty())
            return e;
        if (secret.length != 0 && secret.length < 8)
            return "password must be empty or 8 to 63 characters";
        c.wifi_password = secret;
    }
    return {};
}

std::string_view apply_mqtt(const Arguments& a, Config& c) {
    if (auto e = read_field(a, "server", c.server, 1, 128,
                            "server must be a host name or address of 1 to 128 bytes");
        !e.empty())
        return e;
    if (auto e = read_field(a, "username", c.username, 0, 64,
                            "username must be at most 64 bytes");
        !e.empty())
        return e;
    if (auto e = read_field(a, "password", c.password, 0, 64,
                            "password must be at most 64 bytes");
        !e.empty())
        return e;
    if (auto e = read_field(a, "client_id", c.client_id, 1, 64,
                            "client_id must be 1 to 64 bytes");
        !e.empty())
        return e;
    long long value = 0;
    bool present = false;
    if (auto e = read_count(a, "port", 1, 65535, value, present, "port must be 1 to 65535");
        !e.empty())
        return e;
    if (present) c.port = static_cast<unsigned int>(value);
    if (auto e = read_count(a, "keep_alive_s", 0, 65535, value, present,
                            "keep_alive_s must be 0 to 65535");
        !e.empty())
        return e;
    if (present) c.keep_alive_s = static_cast<unsigned int>(value);
    if (auto e = read_flag(a, "unique_topic", c.unique_topic, "unique_topic must be a boolean");
        !e.empty())
        return e;
    if (auto e = read_flag(a, "tls", c.tls, "tls must be a boolean"); !e.empty()) return e;
    if (c.password.length != 0 && c.username.length == 0)
        return "an MQTT password needs a username";
    return {};
}

std::string_view read_pem_argument(const Arguments& a, std::string_view key, Pem& out,
                                   bool (*check)(std::string_view), std::string_view error) {
    static Pem scratch;
    std::size_t length = 0;
    const auto status = a.string(key, scratch.data, length);
    if (status == Status::NotFound) return {};
    if (status != Status::Ok) return error;
    const std::string_view text{scratch.data.data(), length};
    if (!check(text) || !out.set(text)) return error;
    return {};
}

std::string_view apply_tls_options(const Arguments& a, Config& c) {
    if (auto e = read_flag(a, "enabled", c.tls, "enabled must be a boolean"); !e.empty())
        return e;
    if (auto e = read_flag(a, "verify", c.tls_verify, "verify must be a boolean"); !e.empty())
        return e;
    if (a.has("version")) {
        Field version_text;
        if (auto e = read_field(a, "version", version_text, 1, 8,
                                "version must be any, 1.2, or 1.3");
            !e.empty())
            return e;
        if (!parse_tls_version(version_text.view(), c.tls_version))
            return "version must be any, 1.2, or 1.3";
    }
    if (a.has("server_name")) {
        Field host;
        if (auto e = read_field(a, "server_name", host, 0, 128,
                                "server_name must be at most 128 bytes");
            !e.empty())
            return e;
        if (has_control_char(host.view()))
            return "server_name must not contain control characters";
        c.tls_server_name = host;
    }
    return {};
}

std::string_view apply_tls_pems(const Arguments& a, TlsPems& p) {
    if (auto e = read_pem_argument(a, "ca", p.ca, &valid_certificate_pem,
                                   "ca must be empty or a PEM certificate of at most 4096 bytes");
        !e.empty())
        return e;
    if (auto e =
            read_pem_argument(a, "cert", p.cert, &valid_certificate_pem,
                              "cert must be empty or a PEM certificate of at most 4096 bytes");
        !e.empty())
        return e;
    if (auto e = read_pem_argument(
            a, "key", p.key, &valid_private_key_pem,
            "key must be empty or an unencrypted PEM private key of at most 4096 bytes");
        !e.empty())
        return e;
    if ((p.cert.length == 0) != (p.key.length == 0))
        return "client cert and key must be set or cleared together";
    return {};
}

std::string_view apply_led(const Arguments& a, Config& c) {
    long long value = 0;
    bool present = false;
    if (auto e = read_count(a, "gpio", -1, 47, value, present,
                            "gpio must be a GPIO number, or -1 for none");
        !e.empty())
        return e;
    if (present) c.led_gpio = static_cast<int>(value);
    return read_flag(a, "active_high", c.led_active_high, "active_high must be a boolean");
}

std::string_view apply_temperature(const Arguments& a, Config& c) {
    long long value = 0;
    bool present = false;
    if (auto e = read_count(a, "period_s", 1, 3600, value, present,
                            "period_s must be 1 to 3600");
        !e.empty())
        return e;
    if (present) c.temperature_period_s = static_cast<unsigned int>(value);
    Field units;
    if (auto e = read_field(a, "units", units, 1, 1, "units must be C or F"); !e.empty())
        return e;
    if (units.length == 1) {
        const char given = units.data[0];
        const char unit = given == 'f' ? 'F' : (given == 'c' ? 'C' : given);
        if (unit != 'C' && unit != 'F') return "units must be C or F";
        c.temperature_units = unit;
    }
    return {};
}

std::string_view apply_log(const Arguments& a, Config& c) {
    if (auto e = read_flag(a, "temperature", c.log_temperature, "temperature must be a boolean");
        !e.empty())
        return e;
    return read_flag(a, "messages", c.log_messages, "messages must be a boolean");
}

// ---------------------------------------------------------------------------
// The log, kept in RAM because the console belongs to the MCP server. The
// newest text overwrites the oldest; the log tool reads it back in order.

struct LogRing {
    std::array<char, 2048> text{};
    std::size_t next = 0;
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

// ---------------------------------------------------------------------------
// Persistence: one JSON document in the board's flash file system, in the
// same shape the configure tools take, so the same apply_* read it. PEM
// credentials live in their own files beside it so the JSON stays small.

std::array<char, 2048> file_buffer{};

bool write_file_bytes(std::string_view path, std::span<const std::byte> bytes) {
    mm::fs::File file;
    if (mm::fs::open(path, mm::fs::Access::Write, mm::fs::Disposition::CreateOrTruncate, file) !=
        mm::fs::Status::Ok)
        return false;
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        std::size_t written = 0;
        if (file.write(bytes.subspan(offset), written) != mm::fs::Status::Ok || written == 0)
            return false;
        offset += written;
    }
    return file.sync() == mm::fs::Status::Ok && file.close() == mm::fs::Status::Ok;
}

bool remove_file_if_present(std::string_view path) {
    const auto status = mm::fs::remove(path);
    return status == mm::fs::Status::Ok || status == mm::fs::Status::NotFound;
}

bool read_pem_file(std::string_view path, Pem& out) {
    mm::fs::File file;
    if (mm::fs::open(path, mm::fs::Access::Read, mm::fs::Disposition::OpenExisting, file) !=
        mm::fs::Status::Ok)
        return false;
    std::size_t total = 0;
    while (total < out.data.size()) {
        std::size_t count = 0;
        if (file.read(std::as_writable_bytes(
                          std::span<char>{out.data.data() + total, out.data.size() - total}),
                      count) != mm::fs::Status::Ok)
            return false;
        if (count == 0) break;
        total += count;
    }
    std::array<std::byte, 1> extra{};
    std::size_t extra_count_read = 0;
    if (file.read(extra, extra_count_read) != mm::fs::Status::Ok || extra_count_read != 0)
        return false;
    (void)file.close();
    if (total == 0) return false;
    out.length = total;
    if (out.data[out.length - 1] != '\n') {
        if (out.length == out.data.size()) return false;
        out.data[out.length++] = '\n';
    }
    return true;
}

bool load_saved_pem_slot(const Arguments& tls_section, std::string_view key,
                         std::string_view path, Pem& slot, bool (*check)(std::string_view)) {
    bool present = false;
    const auto status = tls_section.boolean(key, present);
    if (status == Status::NotFound) return true;
    if (status != Status::Ok) return false;
    if (!present) {
        slot.length = 0;
        return true;
    }
    return read_pem_file(path, slot) && check(slot.view());
}

std::string_view load_saved(Config& c, TlsPems& p) {
    mm::fs::File file;
    const auto opened =
        mm::fs::open(settings_path, mm::fs::Access::Read, mm::fs::Disposition::OpenExisting, file);
    if (opened == mm::fs::Status::NotFound) return "none";
    if (opened != mm::fs::Status::Ok) return "unreadable";
    std::size_t total = 0;
    while (total < file_buffer.size()) {
        std::size_t count = 0;
        if (file.read(std::as_writable_bytes(std::span<char>{file_buffer.data() + total,
                                                             file_buffer.size() - total}),
                      count) != mm::fs::Status::Ok)
            return "unreadable";
        if (count == 0) break;
        total += count;
    }
    (void)file.close();
    const Arguments saved{std::string_view{file_buffer.data(), total}};
    static Config candidate;
    candidate = c;
    staged_pems = p;
    Arguments part;
    if (saved.object("wifi", part) == Status::Ok && !apply_wifi(part, candidate).empty())
        return "invalid wifi section";
    if (saved.object("mqtt", part) == Status::Ok && !apply_mqtt(part, candidate).empty())
        return "invalid mqtt section";
    if (saved.object("tls", part) == Status::Ok) {
        if (!apply_tls_options(part, candidate).empty()) return "invalid tls section";
        if (!load_saved_pem_slot(part, "ca", ca_pem_path, staged_pems.ca, &valid_certificate_pem) ||
            !load_saved_pem_slot(part, "cert", client_cert_path, staged_pems.cert,
                                 &valid_certificate_pem) ||
            !load_saved_pem_slot(part, "key", client_key_path, staged_pems.key,
                                 &valid_private_key_pem) ||
            (staged_pems.cert.length == 0) != (staged_pems.key.length == 0))
            return "invalid saved TLS credentials";
    }
    if (saved.object("led", part) == Status::Ok && !apply_led(part, candidate).empty())
        return "invalid led section";
    if (saved.object("temperature", part) == Status::Ok &&
        !apply_temperature(part, candidate).empty())
        return "invalid temperature section";
    if (saved.object("log", part) == Status::Ok && !apply_log(part, candidate).empty())
        return "invalid log section";
    if (!read_flag(saved, "auto_connect", candidate.auto_connect, "invalid").empty())
        return "invalid auto_connect";
    c = candidate;
    p = staged_pems;
    return {};
}

bool save_pem_slot(std::string_view path, const Pem& slot) {
    if (slot.length == 0) return remove_file_if_present(path);
    return write_file_bytes(path, slot.bytes());
}

std::string_view save(const Config& c, const TlsPems& p) {
    if (!storage_mounted) return "no local file system to save to";
    if (!save_pem_slot(ca_pem_path, p.ca) || !save_pem_slot(client_cert_path, p.cert) ||
        !save_pem_slot(client_key_path, p.key))
        return "cannot write the TLS credential files";

    Text out{file_buffer};
    out.add("{\"wifi\":{\"ssid\":");
    out.add_json(c.ssid.view());
    out.add(",\"password\":");
    out.add_json(c.wifi_password.view());
    out.add("},\"mqtt\":{\"server\":");
    out.add_json(c.server.view());
    out.add(",\"port\":");
    out.add_number(c.port);
    out.add(",\"username\":");
    out.add_json(c.username.view());
    out.add(",\"password\":");
    out.add_json(c.password.view());
    out.add(",\"client_id\":");
    out.add_json(c.client_id.view());
    out.add(",\"unique_topic\":");
    out.add(c.unique_topic ? "true" : "false");
    out.add(",\"keep_alive_s\":");
    out.add_number(c.keep_alive_s);
    out.add("},\"tls\":{\"enabled\":");
    out.add(c.tls ? "true" : "false");
    out.add(",\"verify\":");
    out.add(c.tls_verify ? "true" : "false");
    out.add(",\"version\":");
    out.add_json(tls_version_name(c.tls_version));
    out.add(",\"server_name\":");
    out.add_json(c.tls_server_name.view());
    out.add(",\"ca\":");
    out.add(p.ca.length != 0 ? "true" : "false");
    out.add(",\"cert\":");
    out.add(p.cert.length != 0 ? "true" : "false");
    out.add(",\"key\":");
    out.add(p.key.length != 0 ? "true" : "false");
    out.add("},\"led\":{\"gpio\":");
    out.add_number(c.led_gpio);
    out.add(",\"active_high\":");
    out.add(c.led_active_high ? "true" : "false");
    out.add("},\"temperature\":{\"period_s\":");
    out.add_number(c.temperature_period_s);
    out.add(",\"units\":");
    out.add_json({&c.temperature_units, 1});
    out.add("},\"log\":{\"temperature\":");
    out.add(c.log_temperature ? "true" : "false");
    out.add(",\"messages\":");
    out.add(c.log_messages ? "true" : "false");
    out.add("},\"auto_connect\":");
    out.add(c.auto_connect ? "true" : "false");
    out.add("}\n");
    if (out.length == file_buffer.size()) return "settings do not fit the file buffer";

    if (!write_file_bytes(settings_path,
                          std::as_bytes(std::span<const char>{file_buffer.data(), out.length})))
        return "cannot write the settings file";
    return {};
}

// ---------------------------------------------------------------------------
// Topics: /name, or /<client_id>/name with unique_topic, so several boards
// can share one broker. Rebuilt at every connect from the settings then.

struct Topics {
    Field online, led, led_state, print, ping, uptime, exit, temperature;
};

Topics topics;

Field topic(std::string_view name) {
    Field result;
    Text text{result.data};
    if (config.unique_topic) {
        text.add("/");
        text.add(config.client_id.view());
    }
    text.add(name);
    result.length = text.length;
    return result;
}

void build_topics() {
    topics.online = topic("/online");
    topics.led = topic("/led");
    topics.led_state = topic("/led/state");
    topics.print = topic("/print");
    topics.ping = topic("/ping");
    topics.uptime = topic("/uptime");
    topics.exit = topic("/exit");
    topics.temperature = topic("/temperature");
}

// Topics an MCP client subscribed to, kept across reconnects.
std::array<Field, 4> extra_topics{};
std::size_t extra_count = 0;

// ---------------------------------------------------------------------------
// Received messages, for the messages tool: each topic and the head of its
// payload.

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
    const auto to = message.topic();
    const auto text = message.text();
    slot.topic_length = std::min(to.size(), slot.topic.size());
    std::copy_n(to.data(), slot.topic_length, slot.topic.data());
    slot.payload_length = std::min(text.size(), slot.payload.size());
    std::copy_n(text.data(), slot.payload_length, slot.payload.data());
    slot.truncated = message.truncated || text.size() > slot.payload.size() ||
                     to.size() > slot.topic.size();
    received_next = (received_next + 1) % received_ring.size();
    if (received_count < received_ring.size()) ++received_count;
}

// ---------------------------------------------------------------------------
// The LED. The Pico W's own LED is on the CYW43 radio, which mm.mcu does not
// reach. The GPIO the settings name wins; otherwise the board's GPIO LED,
// when it reports one; otherwise the app only reports the state.

struct Led {
    bool available = false;
    bool board_led = false;
    unsigned int gpio = 0;
    bool active_high = true;
    bool on = false;
};

Led led;

void led_write() {
    if (led.available) (void)mm::mcu::gpio_write(led.gpio, led.on == led.active_high);
}

void led_initialize() {
    led.available = false;
    led.board_led = false;
    const auto board = mm::mcu::board();
    if (config.led_gpio >= 0) {
        led.gpio = static_cast<unsigned int>(config.led_gpio);
        led.active_high = config.led_active_high;
    } else if (board.led) {
        led.gpio = board.led->gpio;
        led.active_high = board.led->active_high;
        led.board_led = true;
    } else {
        return;
    }
    led.available = mm::mcu::gpio_configure(led.gpio, mm::mcu::Direction::Out,
                                            mm::mcu::Pull::None) == mm::mcu::Status::Ok;
    if (!led.available) log("LED: GPIO could not be configured\n");
    led_write();
}

// ---------------------------------------------------------------------------
// Temperature, from the RP2040 and RP2350 internal sensor on its own ADC
// channel, which the Pico provider names TEMP, with the datasheet's
// conversion: 27 C at 0.706 V, -1.721 mV per degree. Another platform's
// channels are not that sensor, whatever they are called, so on Linux the
// thermometer is absent unless a device map names a channel TEMP.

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
        // The internal sensor is attached to no pad. It reports no reference
        // of its own; the pin channels share the converter's.
        if (!channel.gpio && channel.name == "TEMP" && !found) {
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

// The temperature in hundredths of a degree, in the configured units.
bool temperature_centi(long& centi) {
    unsigned int count = 0;
    if (!thermometer.available ||
        mm::mcu::adc_read(thermometer.channel, count) != mm::mcu::Status::Ok)
        return false;
    const double volts = static_cast<double>(count) * thermometer.reference_mv / 1000.0 /
                         static_cast<double>(1u << thermometer.bits);
    double degrees = 27.0 - (volts - 0.706) / 0.001721;
    if (config.temperature_units == 'F') degrees = degrees * 9.0 / 5.0 + 32.0;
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

struct State {
    bool radio = false;            // the radio and MQTT initialized
    bool connected = false;
    unsigned long connects = 0;
    bool attempted = false;
    mm::mqtt::Status last_connect = mm::mqtt::Status::Ok;
    unsigned long last_attempt_ms = 0;
    bool temperature_valid = false;
    long temperature_centi = 0;
    bool temperature_sent = false; // published since the last connect
    long sent_centi = 0;
    unsigned long last_temperature_ms = 0;
};

State state;

void log_status(std::string_view what, std::string_view where, mm::mqtt::Status status) {
    log(what);
    log(where);
    log(" failed: ");
    log(status_name(status));
    log("\n");
}

mm::mqtt::Status publish(std::string_view to, std::string_view text, bool retain = false) {
    const auto status = client().publish(to, text, Qos::AtLeastOnce, retain);
    if (status != mm::mqtt::Status::Ok) log_status("Publish to ", to, status);
    return status;
}

void publish_led_state() {
    if (state.connected) (void)publish(topics.led_state.view(), led.on ? "On" : "Off");
}

void led_set(bool on) {
    led.on = on;
    led_write();
    publish_led_state();
}

const std::array<const Field*, 4> built_in_subscriptions = {&topics.led, &topics.print,
                                                            &topics.ping, &topics.exit};

// Connects with the current settings; the result is also kept for status.
mm::mqtt::Status connect() {
    constexpr std::string_view offline = "0";
    build_topics();
    mm::mqtt::Options options;
    options.network = config.ssid.view();
    options.network_secret = config.wifi_password.view();
    options.broker = config.server.view();
    options.port = config.port;
    options.client_id = config.client_id.view();
    options.username = config.username.view();
    options.password = config.password.view();
    options.keep_alive_s = config.keep_alive_s;
    options.timeout_ms = connect_timeout_ms;
    options.will = {.topic = topics.online.view(),
                    .payload = std::as_bytes(std::span<const char>{offline.data(),
                                                                   offline.size()}),
                    .qos = Qos::AtLeastOnce,
                    .retain = true};
    options.tls = {.enabled = config.tls,
                   .ca_pem = pems.ca.bytes(),
                   .client_cert_pem = pems.cert.bytes(),
                   .client_key_pem = pems.key.bytes(),
                   .server_name = config.tls_server_name.view(),
                   .verify = config.tls_verify,
                   .version = config.tls_version};

    log("Connecting to ");
    log(config.server.view());
    if (config.tls) log(" (TLS)");
    if (config.ssid.length != 0) {
        log(" via ");
        log(config.ssid.view());
    }
    log(" as ");
    log(config.client_id.view());
    log("\n");
    (void)mm::mcu::ticks_ms(state.last_attempt_ms);
    state.attempted = true;
    auto status = client().connect(options);
    if (status == mm::mqtt::Status::Ok) {
        for (const auto* to : built_in_subscriptions) {
            status = client().subscribe(to->view(), Qos::AtLeastOnce);
            if (status != mm::mqtt::Status::Ok) {
                log_status("Subscribe to ", to->view(), status);
                break;
            }
        }
        for (std::size_t i = 0; status == mm::mqtt::Status::Ok && i < extra_count; ++i) {
            status = client().subscribe(extra_topics[i].view(), Qos::AtLeastOnce);
            if (status != mm::mqtt::Status::Ok)
                log_status("Subscribe to ", extra_topics[i].view(), status);
        }
        if (status != mm::mqtt::Status::Ok) (void)client().disconnect();
    } else {
        log_status("Connect", "", status);
    }
    state.last_connect = status;
    state.connected = status == mm::mqtt::Status::Ok;
    if (state.connected) {
        ++state.connects;
        state.temperature_sent = false;   // publish the reading once connected
        log("Connected\n");
        (void)publish(topics.online.view(), "1", true);
        publish_led_state();
    }
    return status;
}

// A clean disconnect makes the broker discard the will, so say offline first.
void disconnect() {
    if (state.connected) {
        (void)publish(topics.online.view(), "0", true);
        (void)client().disconnect();
        log("Disconnected\n");
    }
    state.connected = false;
}

// Answers one message.
void handle(const mm::mqtt::Message& message) {
    remember(message);
    const auto to = message.topic();
    const auto text = message.text();
    if (config.log_messages) {
        log("rx ");
        log(to);
        log(": ");
        log(text.substr(0, 80));
        log("\n");
    }
    if (to == topics.led.view()) {
        if (equals_ignoring_case(text, "on") || text == "1") led_set(true);
        else if (equals_ignoring_case(text, "off") || text == "0") led_set(false);
    } else if (to == topics.print.view()) {
        log("print: ");
        log(text);
        log("\n");
    } else if (to == topics.ping.view()) {
        unsigned long ticks = 0;
        (void)mm::mcu::ticks_ms(ticks);
        std::array<char, 24> digits{};
        const auto end =
            std::to_chars(digits.data(), digits.data() + digits.size(), ticks / 1000).ptr;
        (void)publish(topics.uptime.view(),
                      {digits.data(), static_cast<std::size_t>(end - digits.data())});
    } else if (to == topics.exit.view()) {
        log("Exit requested; the connect tool resumes\n");
        for (const auto* t : built_in_subscriptions) (void)client().unsubscribe(t->view());
        disconnect();
        config.auto_connect = false;
    }
}

void sample_temperature(unsigned long now) {
    const unsigned long period = config.temperature_period_s * 1000ul;
    if (state.temperature_sent && now - state.last_temperature_ms < period) return;
    state.last_temperature_ms = now;
    long centi = 0;
    if (temperature_centi(centi)) {
        state.temperature_valid = true;
        state.temperature_centi = centi;
        if (!state.temperature_sent || centi != state.sent_centi) {
            state.sent_centi = centi;
            std::array<char, 16> buffer{};
            const auto text = centi_text(centi, buffer);
            if (config.log_temperature) {
                log("Temperature ");
                log(text);
                log("\n");
            }
            (void)publish(topics.temperature.view(), text);
        }
    }
    state.temperature_sent = true;
}

// ---------------------------------------------------------------------------
// MCP tools. Each reply is built in one buffer, which the server writes
// before the next call.

std::array<char, 3072> reply_buffer{};
Text reply{reply_buffer};

mm::mcp::ToolResult done(bool is_error = false) { return {reply.view(), is_error}; }

mm::mcp::ToolResult fail(std::string_view why) {
    reply.clear();
    reply.add(why);
    return done(true);
}

void add_temperature(long centi) {
    std::array<char, 16> buffer{};
    reply.add(centi_text(centi, buffer));
    reply.add(config.temperature_units == 'F' ? " F" : " C");
}

void add_line(std::string_view key, std::string_view value) {
    reply.add(key);
    reply.add(": ");
    reply.add(value);
    reply.add("\n");
}

void add_line_number(std::string_view key, long value) {
    reply.add(key);
    reply.add(": ");
    reply.add_number(value);
    reply.add("\n");
}

std::string_view secret(const Field& field) { return field.length == 0 ? "(empty)" : "(set)"; }
std::string_view secret_pem(const Pem& pem) { return pem.length == 0 ? "(empty)" : "(set)"; }
std::string_view yes_no(bool value) { return value ? "yes" : "no"; }

std::string_view settings_source() {
    return settings_changed ? "changed, not saved"
           : settings_saved ? "saved"
                            : "compiled defaults";
}

void add_connection_result(mm::mqtt::Status status) {
    if (status == mm::mqtt::Status::Ok) {
        reply.add("connected to ");
        reply.add(config.server.view());
    } else {
        reply.add("connect failed: ");
        reply.add(status_name(status));
        reply.add(" (see wifi_status and log)");
    }
}

// Reconnects with the current settings and keeps reconnecting.
mm::mcp::ToolResult reconnect_reply() {
    if (!state.radio) return fail("MQTT is unavailable on this board");
    disconnect();
    config.auto_connect = true;
    const auto status = connect();
    add_connection_result(status);
    return done(status != mm::mqtt::Status::Ok);
}

// After a configure tool changed connection settings: kept, and with apply
// put into effect by reconnecting.
mm::mcp::ToolResult configured(std::string_view what, const Arguments& arguments) {
    settings_changed = true;
    bool apply = false;
    (void)arguments.boolean("apply", apply);
    reply.clear();
    reply.add(what);
    reply.add(" settings changed");
    if (!apply) {
        reply.add("; they take effect at the next connect");
        return done();
    }
    reply.add("; ");
    return reconnect_reply();
}

mm::mcp::ToolResult status_tool(const Arguments&, void*) {
    unsigned long ticks = 0;
    (void)mm::mcu::ticks_ms(ticks);
    reply.clear();
    add_line("mqtt", !state.radio            ? "unavailable"
                     : state.connected        ? "connected"
                     : config.auto_connect    ? "disconnected, reconnecting"
                                              : "disconnected");
    if (state.attempted && state.last_connect != mm::mqtt::Status::Ok)
        add_line("last_connect", status_name(state.last_connect));
    add_line_number("connects", static_cast<long>(state.connects));
    mm::mqtt::NetworkInfo network;
    if (client().network(network) == mm::mqtt::Status::Ok)
        add_line("wifi", network_state_name(network.state));
    add_line("server", config.server.view());
    add_line("tls", !config.tls ? "off"
                    : pems.cert.length != 0
                        ? (config.tls_verify ? "on (mutual)" : "on (mutual, no verify)")
                        : (config.tls_verify ? "on" : "on (no verify)"));
    add_line("client_id", config.client_id.view());
    add_line("led", led.on ? (led.available ? "on" : "on (state only)")
                           : (led.available ? "off" : "off (state only)"));
    reply.add("temperature: ");
    if (state.temperature_valid) add_temperature(state.temperature_centi);
    else reply.add("unknown");
    reply.add("\n");
    add_line_number("uptime_s", static_cast<long>(ticks / 1000));
    add_line_number("received", static_cast<long>(received_count));
    add_line_number("dropped", static_cast<long>(client().dropped()));
    add_line("settings", settings_source());
    return done();
}

mm::mcp::ToolResult get_settings_tool(const Arguments&, void*) {
    reply.clear();
    add_line("wifi.ssid", config.ssid.view());
    add_line("wifi.password", secret(config.wifi_password));
    add_line("mqtt.server", config.server.view());
    add_line_number("mqtt.port", static_cast<long>(config.port));
    add_line("mqtt.username",
             config.username.length == 0 ? std::string_view{"(empty)"} : config.username.view());
    add_line("mqtt.password", secret(config.password));
    add_line("mqtt.client_id", config.client_id.view());
    add_line("mqtt.unique_topic", yes_no(config.unique_topic));
    add_line_number("mqtt.keep_alive_s", static_cast<long>(config.keep_alive_s));
    add_line("mqtt.auto_connect", yes_no(config.auto_connect));
    add_line("tls.enabled", yes_no(config.tls));
    add_line("tls.verify", yes_no(config.tls_verify));
    add_line("tls.version", tls_version_name(config.tls_version));
    add_line("tls.server_name",
             config.tls_server_name.length == 0 ? std::string_view{"(broker)"}
                                                : config.tls_server_name.view());
    add_line("tls.ca", secret_pem(pems.ca));
    add_line("tls.cert", secret_pem(pems.cert));
    add_line("tls.key", secret_pem(pems.key));
    reply.add("led.gpio: ");
    if (config.led_gpio >= 0) reply.add_number(config.led_gpio);
    else reply.add(led.board_led ? "-1 (board LED)" : "-1 (none)");
    reply.add("\n");
    add_line("led.active_high", yes_no(config.led_active_high));
    add_line_number("temperature.period_s", static_cast<long>(config.temperature_period_s));
    add_line("temperature.units", {&config.temperature_units, 1});
    add_line("log.temperature", yes_no(config.log_temperature));
    add_line("log.messages", yes_no(config.log_messages));
    reply.add("subscriptions:");
    if (extra_count == 0) reply.add(" (none added)");
    for (std::size_t i = 0; i < extra_count; ++i) {
        reply.add(" ");
        reply.add(extra_topics[i].view());
    }
    reply.add("\n");
    add_line("source", settings_source());
    return done();
}

mm::mcp::ToolResult configure_wifi_tool(const Arguments& arguments, void*) {
    static Config candidate;
    candidate = config;
    if (const auto e = apply_wifi(arguments, candidate); !e.empty()) return fail(e);
    config = candidate;
    return configured("Wi-Fi", arguments);
}

mm::mcp::ToolResult configure_mqtt_tool(const Arguments& arguments, void*) {
    static Config candidate;
    candidate = config;
    if (const auto e = apply_mqtt(arguments, candidate); !e.empty()) return fail(e);
    config = candidate;
    return configured("MQTT", arguments);
}

mm::mcp::ToolResult configure_tls_tool(const Arguments& arguments, void*) {
    static Config candidate;
    candidate = config;
    staged_pems = pems;
    if (const auto e = apply_tls_options(arguments, candidate); !e.empty()) return fail(e);
    if (const auto e = apply_tls_pems(arguments, staged_pems); !e.empty()) return fail(e);
    config = candidate;
    pems = staged_pems;
    return configured("TLS", arguments);
}

mm::mcp::ToolResult configure_led_tool(const Arguments& arguments, void*) {
    static Config candidate;
    candidate = config;
    if (const auto e = apply_led(arguments, candidate); !e.empty()) return fail(e);
    config = candidate;
    settings_changed = true;
    led_initialize();
    reply.clear();
    if (led.available) {
        reply.add("LED on GPIO ");
        reply.add_number(led.gpio);
        reply.add(led.active_high ? ", active high" : ", active low");
    } else {
        reply.add("no GPIO LED: /led and set_led report state only");
    }
    return done();
}

mm::mcp::ToolResult configure_temperature_tool(const Arguments& arguments, void*) {
    static Config candidate;
    candidate = config;
    if (const auto e = apply_temperature(arguments, candidate); !e.empty()) return fail(e);
    const bool units_changed = candidate.temperature_units != config.temperature_units;
    config = candidate;
    settings_changed = true;
    if (units_changed) {
        state.temperature_valid = false;
        state.temperature_sent = false;   // publish in the new units soon
    }
    reply.clear();
    reply.add("temperature every ");
    reply.add_number(config.temperature_period_s);
    reply.add(" s in ");
    reply.add({&config.temperature_units, 1});
    return done();
}

mm::mcp::ToolResult configure_log_tool(const Arguments& arguments, void*) {
    static Config candidate;
    candidate = config;
    if (const auto e = apply_log(arguments, candidate); !e.empty()) return fail(e);
    config = candidate;
    settings_changed = true;
    reply.clear();
    reply.add("logging temperature ");
    reply.add(yes_no(config.log_temperature));
    reply.add(", messages ");
    reply.add(yes_no(config.log_messages));
    return done();
}

mm::mcp::ToolResult save_settings_tool(const Arguments&, void*) {
    if (const auto e = save(config, pems); !e.empty()) return fail(e);
    settings_saved = true;
    settings_changed = false;
    reply.clear();
    reply.add("settings saved; they load at the next start");
    return done();
}

mm::mcp::ToolResult reset_settings_tool(const Arguments&, void*) {
    if (storage_mounted) {
        if (!remove_file_if_present(settings_path) || !remove_file_if_present(ca_pem_path) ||
            !remove_file_if_present(client_cert_path) || !remove_file_if_present(client_key_path))
            return fail("cannot remove the saved settings");
    }
    load_defaults(config, pems);
    settings_saved = false;
    settings_changed = false;
    led_initialize();
    reply.clear();
    reply.add("saved settings removed and compiled defaults restored; connection "
              "settings take effect at the next connect");
    return done();
}

mm::mcp::ToolResult connect_tool(const Arguments&, void*) {
    reply.clear();
    return reconnect_reply();
}

mm::mcp::ToolResult disconnect_tool(const Arguments&, void*) {
    config.auto_connect = false;
    const bool was = state.connected;
    disconnect();
    reply.clear();
    reply.add(was ? "disconnected; connect resumes"
                  : "not connected; reconnecting stopped");
    return done();
}

mm::mcp::ToolResult wifi_status_tool(const Arguments&, void*) {
    mm::mqtt::NetworkInfo network;
    const auto status = client().network(network);
    if (status != mm::mqtt::Status::Ok) return fail(status_name(status));
    reply.clear();
    add_line("state", network_state_name(network.state));
    const bool host_network =
        network.state == mm::mqtt::NetworkState::Up && network.name().empty();
    add_line("network", host_network            ? std::string_view{"the host's own network"}
                        : network.name().empty() ? std::string_view{"(none joined)"}
                                                 : network.name());
    if (network.state == mm::mqtt::NetworkState::Up) {
        reply.add("address: ");
        for (std::size_t i = 0; i < network.address.size(); ++i) {
            if (i != 0) reply.add(".");
            reply.add_number(network.address[i]);
        }
        reply.add("\n");
    }
    if (network.rssi_known) {
        reply.add("rssi: ");
        reply.add_number(network.rssi_dbm);
        reply.add(" dBm\n");
    }
    add_line("configured", host_network ? std::string_view{"(not used on this platform)"}
                                        : config.ssid.view());
    return done();
}

mm::mcp::ToolResult wifi_disconnect_tool(const Arguments&, void*) {
    if (!state.radio) return fail("MQTT is unavailable on this board");
    config.auto_connect = false;
    disconnect();
    const auto status = client().leave_network();
    if (status == mm::mqtt::Status::Unsupported)
        return fail("disconnected from the broker; this platform uses the host's own "
                    "network, which the client does not leave");
    if (status != mm::mqtt::Status::Ok) return fail(status_name(status));
    log("Left Wi-Fi\n");
    reply.clear();
    reply.add("left the Wi-Fi network; connect joins again");
    return done();
}

bool read_topic(const Arguments& arguments, Field& to) {
    return read_field(arguments, "topic", to, 1, mm::mqtt::max_topic_length, "x").empty() &&
           to.length != 0;
}

mm::mcp::ToolResult subscribe_tool(const Arguments& arguments, void*) {
    Field to;
    if (!read_topic(arguments, to)) return fail("topic must be 1 to 128 bytes");
    for (std::size_t i = 0; i < extra_count; ++i)
        if (extra_topics[i].view() == to.view()) return fail("already subscribed");
    if (extra_count == extra_topics.size()) return fail("at most four added subscriptions");
    if (state.connected) {
        const auto status = client().subscribe(to.view(), Qos::AtLeastOnce);
        if (status != mm::mqtt::Status::Ok) return fail(status_name(status));
    }
    extra_topics[extra_count++] = to;
    reply.clear();
    reply.add("subscribed to ");
    reply.add(to.view());
    if (!state.connected) reply.add(" from the next connect");
    reply.add("; read with messages");
    return done();
}

mm::mcp::ToolResult unsubscribe_tool(const Arguments& arguments, void*) {
    Field to;
    if (!read_topic(arguments, to)) return fail("topic must be 1 to 128 bytes");
    for (std::size_t i = 0; i < extra_count; ++i) {
        if (extra_topics[i].view() != to.view()) continue;
        if (state.connected) (void)client().unsubscribe(to.view());
        for (std::size_t j = i + 1; j < extra_count; ++j) extra_topics[j - 1] = extra_topics[j];
        --extra_count;
        reply.clear();
        reply.add("unsubscribed from ");
        reply.add(to.view());
        return done();
    }
    return fail("not an added subscription; the built-in topics stay subscribed");
}

mm::mcp::ToolResult temperature_tool(const Arguments&, void*) {
    long centi = 0;
    if (!temperature_centi(centi)) return fail("no temperature sensor reading");
    state.temperature_valid = true;
    state.temperature_centi = centi;
    reply.clear();
    add_temperature(centi);
    return done();
}

mm::mcp::ToolResult led_tool(const Arguments& arguments, void*) {
    bool on = false;
    if (arguments.boolean("on", on) != Status::Ok) return fail("on must be true or false");
    led_set(on);
    reply.clear();
    reply.add(on ? "LED on" : "LED off");
    if (!led.available) reply.add(" (no GPIO LED: state only)");
    return done();
}

mm::mcp::ToolResult publish_tool(const Arguments& arguments, void*) {
    // Static, as every large buffer here is: the Pico's main stack is 2 KB.
    static std::array<char, mm::mqtt::max_payload_length> message{};
    Field to;
    if (!read_topic(arguments, to)) return fail("topic must be 1 to 128 bytes");
    std::size_t message_length = 0;
    const auto has_message = arguments.string("message", message, message_length);
    if (has_message != Status::Ok && has_message != Status::NotFound)
        return fail("message must be a string of at most 512 bytes");
    bool retain = false;
    if (!read_flag(arguments, "retain", retain, "invalid").empty())
        return fail("retain must be true or false");
    if (!state.connected) return fail("not connected to the broker");
    const auto status = client().publish(to.view(), {message.data(), message_length},
                                         Qos::AtLeastOnce, retain);
    if (status != mm::mqtt::Status::Ok) {
        reply.clear();
        reply.add("publish failed: ");
        reply.add(status_name(status));
        return done(true);
    }
    reply.clear();
    reply.add("published ");
    reply.add_number(static_cast<long>(message_length));
    reply.add(" bytes to ");
    reply.add(to.view());
    return done();
}

mm::mcp::ToolResult messages_tool(const Arguments&, void*) {
    reply.clear();
    if (received_count == 0) {
        reply.add("no messages received");
        return done();
    }
    const auto first =
        (received_next + received_ring.size() - received_count) % received_ring.size();
    for (std::size_t i = 0; i < received_count; ++i) {
        const auto& item = received_ring[(first + i) % received_ring.size()];
        reply.add({item.topic.data(), item.topic_length});
        reply.add(": ");
        reply.add({item.payload.data(), item.payload_length});
        if (item.truncated) reply.add(" ...");
        reply.add("\n");
    }
    return done();
}

mm::mcp::ToolResult log_tool(const Arguments&, void*) {
    reply.clear();
    if (log_ring.wrapped) {
        reply.add("...");
        reply.add({log_ring.text.data() + log_ring.next, log_ring.text.size() - log_ring.next});
    }
    reply.add({log_ring.text.data(), log_ring.next});
    if (reply.length == 0) reply.add("(empty)");
    return done();
}

mm::mcp::ToolResult clear_log_tool(const Arguments&, void*) {
    log_ring.next = 0;
    log_ring.wrapped = false;
    reply.clear();
    reply.add("log cleared");
    return done();
}

constexpr std::string_view no_arguments = R"({"type":"object","properties":{}})";
constexpr std::string_view topic_argument =
    R"({"type":"object","properties":{"topic":)"
    R"({"type":"string","minLength":1,"maxLength":128}},"required":["topic"]})";

constexpr std::size_t tool_count = 22;
std::array<mm::mcp::Tool, tool_count> tools{};
std::array<char, 14336> line{};

const std::array<mm::mcp::Tool, tool_count> tool_table = {{
    {.name = "status",
     .description = "Connection and Wi-Fi state, server, client ID, LED, last "
                    "temperature, uptime, message counts, and where the settings "
                    "came from.",
     .input_schema = no_arguments,
     .handler = &status_tool},
    {.name = "get_settings",
     .description = "Every Wi-Fi, MQTT, LED, temperature, and log setting; passwords "
                    "are shown only as set or empty.",
     .input_schema = no_arguments,
     .handler = &get_settings_tool},
    {.name = "configure_wifi",
     .description = "Change the Wi-Fi network; omitted fields stay. Takes effect at "
                    "the next connect, or now with apply. save_settings keeps it. "
                    "Ignored on Linux, which uses the host's network.",
     .input_schema = R"({"type":"object","properties":{)"
                     R"("ssid":{"type":"string","maxLength":32},)"
                     R"("password":{"type":"string","maxLength":63,"description":)"
                     R"("8 to 63 characters, or empty for an open network"},)"
                     R"("apply":{"type":"boolean","description":"reconnect now"}}})",
     .handler = &configure_wifi_tool},
    {.name = "configure_mqtt",
     .description = "Change broker and client settings; omitted fields stay. Takes "
                    "effect at the next connect, or now with apply.",
     .input_schema = R"({"type":"object","properties":{)"
                     R"("server":{"type":"string","minLength":1,"maxLength":128},)"
                     R"("port":{"type":"integer","minimum":1,"maximum":65535},)"
                     R"("username":{"type":"string","maxLength":64},)"
                     R"("password":{"type":"string","maxLength":64},)"
                     R"("client_id":{"type":"string","minLength":1,"maxLength":64},)"
                     R"("unique_topic":{"type":"boolean","description":)"
                     R"("prefix topics with the client ID"},)"
                     R"("keep_alive_s":{"type":"integer","minimum":0,"maximum":65535},)"
                     R"("tls":{"type":"boolean","description":"connect over TLS"},)"
                     R"("apply":{"type":"boolean","description":"reconnect now"}}})",
     .handler = &configure_mqtt_tool},
    {.name = "configure_tls",
     .description = "Change TLS settings and PEM credentials (empty string clears a PEM); "
                    "omitted fields stay. Takes effect at the next connect, or now with apply.",
     .input_schema = R"({"type":"object","properties":{)"
                     R"("enabled":{"type":"boolean"},)"
                     R"("verify":{"type":"boolean","description":"false disables peer check"},)"
                     R"("version":{"type":"string","enum":["any","1.2","1.3"]},)"
                     R"("server_name":{"type":"string","maxLength":128,"description":)"
                     R"("SNI and certificate host override; empty uses mqtt.server"},)"
                     R"("ca":{"type":"string","maxLength":4096},)"
                     R"("cert":{"type":"string","maxLength":4096},)"
                     R"("key":{"type":"string","maxLength":4096},)"
                     R"("apply":{"type":"boolean","description":"reconnect now"}}})",
     .handler = &configure_tls_tool},
    {.name = "configure_led",
     .description = "Choose the LED's GPIO (-1: the board's own GPIO LED, or none) and "
                    "its polarity. Takes effect now.",
     .input_schema = R"({"type":"object","properties":{)"
                     R"("gpio":{"type":"integer","minimum":-1,"maximum":47},)"
                     R"("active_high":{"type":"boolean"}}})",
     .handler = &configure_led_tool},
    {.name = "configure_temperature",
     .description = "Set how often the temperature is sampled, and published when it "
                    "changes, and its units. Takes effect now.",
     .input_schema = R"({"type":"object","properties":{)"
                     R"("period_s":{"type":"integer","minimum":1,"maximum":3600},)"
                     R"("units":{"type":"string","enum":["C","F"]}}})",
     .handler = &configure_temperature_tool},
    {.name = "configure_log",
     .description = "Choose what the log records besides connects, failures, and /print "
                    "text: temperature readings and received messages.",
     .input_schema = R"({"type":"object","properties":{)"
                     R"("temperature":{"type":"boolean"},)"
                     R"("messages":{"type":"boolean"}}})",
     .handler = &configure_log_tool},
    {.name = "save_settings",
     .description = "Store the current settings and TLS credentials (in flash on a Pico, in "
                    "files on Linux); they load at the next start. Passwords and private keys "
                    "are stored in plain text.",
     .input_schema = no_arguments,
     .handler = &save_settings_tool},
    {.name = "reset_settings",
     .description = "Remove the saved settings and return to the compiled defaults.",
     .input_schema = no_arguments,
     .handler = &reset_settings_tool},
    {.name = "connect",
     .description = "Connect, or reconnect, with the current settings, joining Wi-Fi as "
                    "needed, and keep reconnecting if it drops. Waits up to 15 s.",
     .input_schema = no_arguments,
     .handler = &connect_tool},
    {.name = "disconnect",
     .description = "Publish 0 on /online, disconnect from the broker, and stop "
                    "reconnecting. Wi-Fi stays joined.",
     .input_schema = no_arguments,
     .handler = &disconnect_tool},
    {.name = "wifi_status",
     .description = "Wi-Fi state, the network joined, IP address, and signal strength.",
     .input_schema = no_arguments,
     .handler = &wifi_status_tool},
    {.name = "wifi_disconnect",
     .description = "Disconnect from the broker and leave the Wi-Fi network; connect "
                    "joins again.",
     .input_schema = no_arguments,
     .handler = &wifi_disconnect_tool},
    {.name = "subscribe",
     .description = "Subscribe to another topic, as named, wildcards allowed; up to four, "
                    "kept across reconnects. Read them with messages.",
     .input_schema = topic_argument,
     .handler = &subscribe_tool},
    {.name = "unsubscribe",
     .description = "Remove a topic added with subscribe.",
     .input_schema = topic_argument,
     .handler = &unsubscribe_tool},
    {.name = "publish",
     .description = "Publish a message to an MQTT topic, exactly as named, at QoS 1.",
     .input_schema = R"({"type":"object","properties":{)"
                     R"("topic":{"type":"string","minLength":1,"maxLength":128},)"
                     R"("message":{"type":"string","maxLength":512},)"
                     R"("retain":{"type":"boolean"}},"required":["topic"]})",
     .handler = &publish_tool},
    {.name = "read_temperature",
     .description = "Read the chip's internal temperature sensor now.",
     .input_schema = no_arguments,
     .handler = &temperature_tool},
    {.name = "set_led",
     .description = "Turn the LED on or off, and publish /led/state when connected.",
     .input_schema = R"({"type":"object","properties":{"on":{"type":"boolean"}},)"
                     R"("required":["on"]})",
     .handler = &led_tool},
    {.name = "messages",
     .description = "The last eight MQTT messages received, oldest first.",
     .input_schema = no_arguments,
     .handler = &messages_tool},
    {.name = "log",
     .description = "The recent log (2 KB): connects, failures, /print text, and what "
                    "configure_log enables.",
     .input_schema = no_arguments,
     .handler = &log_tool},
    {.name = "clear_log",
     .description = "Empty the log.",
     .input_schema = no_arguments,
     .handler = &clear_log_tool},
}};

}  // namespace

int main() {
    log("MQTTClient starting\n");

    // The console carries MCP only. Without one the client still runs.
    auto& console = mm::stdio::selected_console();
    const bool serving = console.initialize() == mm::stdio::Status::Ok;
    static mm::mcp::Server server{tools, line, console};
    server.set_identity({.name = "mqttclient",
                         .version = "0.3.0",
                         .instructions = "An MQTT client. Start with status and "
                                         "get_settings. configure_* changes settings, "
                                         "connect applies them, save_settings keeps them."});
    for (const auto& tool : tool_table)
        if (server.add_tool(tool) != Status::Ok) log("MCP: a tool did not register\n");

    load_defaults(config, pems);
    storage_mounted = mm::fs::local::mount(settings_mount) == mm::fs::Status::Ok;
    if (storage_mounted) {
        const auto loaded = load_saved(config, pems);
        if (loaded.empty()) {
            settings_saved = true;
            log("Saved settings loaded\n");
        } else if (loaded != "none") {
            log("Saved settings ignored: ");
            log(loaded);
            log("\n");
        }
    } else {
        log("No local file system: settings cannot be saved\n");
    }

    const auto initialized = client().initialize();
    state.radio = initialized == mm::mqtt::Status::Ok;
    if (!state.radio) {
        log("MQTT unavailable: ");
        log(status_name(initialized));
        log("\n");
    }
    led_initialize();
    temperature_initialize();

    while (true) {
        // A reply the host does not take is TransportError: nobody is
        // listening, which is not a reason to stop. The end of input is: on
        // Linux it means the MCP client closed standard input and left. A
        // Pico's USB console never ends.
        if (serving && server.poll() == Status::EndOfInput) {
            disconnect();
            return 0;
        }
        (void)mm::mcu::delay_ms(poll_period_ms);
        if (!state.radio) continue;

        unsigned long now = 0;
        (void)mm::mcu::ticks_ms(now);

        if (!state.connected) {
            if (!config.auto_connect) continue;
            if (state.attempted && now - state.last_attempt_ms < reconnect_period_ms) continue;
            (void)connect();
            continue;
        }

        static mm::mqtt::Message message;
        bool received = false;
        while (state.connected &&
               client().receive(message, received) == mm::mqtt::Status::Ok && received)
            handle(message);
        if (!state.connected) continue;

        sample_temperature(now);

        bool still = false;
        if (client().connected(still) != mm::mqtt::Status::Ok || !still) {
            log("Connection lost\n");
            state.connected = false;
        }
    }
}
