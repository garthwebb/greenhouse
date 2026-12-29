// Gateway uplink: reads sensor lines from the gateway radio over UART and publishes each reading to
// MQTT on tiger-pi.  This board is an ordinary WiFi client and can roam between APs freely.
//
// It also serves a small web page at http://<HOSTNAME>.local/ listing every sensor it has heard from,
// where each one can be given a name.  Names are kept in NVS and sent with every reading.

#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include <time.h>
#include <map>
#include <string>

#include <Logger.h>
#include "WirelessControl.h"

#include "wifi-info.h"
#include "remote_sensor_protocol.h"

//----------------------------------------------------
// Defines

#ifndef HOSTNAME
#define HOSTNAME "greenhouse-sensor-gateway"
#endif

#ifndef RADIO_TX_PIN
#define RADIO_TX_PIN D6
#endif
#ifndef RADIO_RX_PIN
#define RADIO_RX_PIN D7
#endif

// Syslog server connection info
#define SYSLOG_SERVER "tigerbackup.local"
#define SYSLOG_PORT 514
#define APP_NAME "sensor-gateway"

// MQTT broker on tiger-pi
#ifndef MQTT_HOST
#define MQTT_HOST "192.168.3.88"
#endif
#ifndef MQTT_PORT
#define MQTT_PORT 1883
#endif
#define MQTT_SENSOR_TOPIC_PREFIX "greenhouse/sensors/"
#define MQTT_STATUS_TOPIC "greenhouse/gateway/status"
#define MQTT_BUFFER_SIZE 512
#define MQTT_RECONNECT_PERIOD_MS 5000

// Epoch seconds before which we assume NTP hasn't synced yet
#define MIN_VALID_EPOCH 1700000000

// Send a heartbeat every 60 minutes to the logger
#define HEARTBEAT_PERIOD_MS (60 * 60 * 1000)

#define WDT_TIMEOUT_S 120

// Sensor names are stored in NVS as one JSON object, {"<mac>": "<name>", ...}
#define NAMES_NVS_NAMESPACE "sensor-names"
#define NAMES_NVS_KEY "names"
#define MAX_NAME_LENGTH 32

//----------------------------------------------------
// Globals

Logger *LOGGER = nullptr;

WiFiClient wifi_client;
PubSubClient mqtt(wifi_client);

char line_buffer[UART_LINK_MAX_LINE];
size_t line_length = 0;

// Last sequence number published per sensor, to drop resends whose ACK was lost
std::map<std::string, uint32_t> last_seq;

// Names given on the web page, keyed by sensor MAC
std::map<std::string, std::string> sensor_names;

// Latest reading from each sensor heard since boot, for the web page
struct SensorStatus {
    float temperature_f;
    float humidity;
    unsigned int battery_mv;
    float battery_pct;
    int rssi;
    time_t last_seen;
};
std::map<std::string, SensorStatus> sensor_status;

WebServer web(80);

uint32_t published_count = 0;
uint32_t duplicate_count = 0;
uint32_t dropped_count = 0;
uint32_t bad_line_count = 0;

// Make sure we try to connect immediately
unsigned long last_mqtt_attempt_ms = millis() - MQTT_RECONNECT_PERIOD_MS;
unsigned long last_heartbeat_ms = millis();

//----------------------------------------------------
// Functions

void load_names() {
    Preferences prefs;
    prefs.begin(NAMES_NVS_NAMESPACE, true);
    String stored = prefs.getString(NAMES_NVS_KEY, "{}");
    prefs.end();

    JsonDocument doc;
    if (deserializeJson(doc, stored)) {
        return;
    }
    for (JsonPair pair : doc.as<JsonObject>()) {
        sensor_names[pair.key().c_str()] = pair.value().as<const char *>();
    }
}

void save_names() {
    JsonDocument doc;
    for (const auto &pair : sensor_names) {
        doc[pair.first] = pair.second;
    }
    String stored;
    serializeJson(doc, stored);

    Preferences prefs;
    prefs.begin(NAMES_NVS_NAMESPACE, false);
    prefs.putString(NAMES_NVS_KEY, stored);
    prefs.end();
}

// A sensor's name, or its MAC if it hasn't been given one, so every reading has a name
std::string sensor_name(const std::string &id) {
    auto found = sensor_names.find(id);
    return found == sensor_names.end() ? id : found->second;
}

String html_escape(const String &text) {
    String escaped;
    for (char c : text) {
        switch (c) {
            case '&': escaped += "&amp;"; break;
            case '<': escaped += "&lt;"; break;
            case '>': escaped += "&gt;"; break;
            case '"': escaped += "&quot;"; break;
            case '\'': escaped += "&#39;"; break;
            default: escaped += c;
        }
    }
    return escaped;
}

String format_age(time_t last_seen) {
    if (last_seen == 0) {
        return "not since boot";
    }
    long age_s = (long)(time(nullptr) - last_seen);
    if (age_s < 120) {
        return String(age_s) + " s ago";
    }
    if (age_s < 2 * 3600) {
        return String(age_s / 60) + " min ago";
    }
    return String(age_s / 3600) + " h ago";
}

void handle_root() {
    // Every sensor heard since boot, plus any named one that hasn't reported yet
    std::map<std::string, SensorStatus> sensors = sensor_status;
    for (const auto &pair : sensor_names) {
        sensors.emplace(pair.first, SensorStatus{NAN, NAN, 0, NAN, 0, 0});
    }

    String html;
    html.reserve(2048 + sensors.size() * 768);
    html += F("<!doctype html><html><head><meta charset=\"utf-8\">"
              "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
              "<title>Sensor gateway</title><style>"
              "body{font-family:system-ui,sans-serif;margin:16px;color:#222;background:#fff}"
              "table{border-collapse:collapse}td,th{padding:6px 10px;border-bottom:1px solid #ddd;text-align:left}"
              "td.n{text-align:right;font-variant-numeric:tabular-nums}code{font-size:0.95em}"
              "input[type=text]{width:12em}p.note{color:#666;max-width:40em}"
              "</style></head><body><h1>Remote sensors</h1>");

    if (sensors.empty()) {
        html += F("<p>No sensors heard from since boot. Each one reports every 5 minutes.</p>");
    } else {
        html += F("<table><tr><th>Sensor</th><th>Name</th><th>Temp</th><th>Humidity</th><th>Battery</th>"
                  "<th>RSSI</th><th>Last seen</th></tr>");
        for (const auto &pair : sensors) {
            const String id = pair.first.c_str();
            const SensorStatus &status = pair.second;
            auto named = sensor_names.find(pair.first);
            String name = named == sensor_names.end() ? "" : named->second.c_str();

            html += "<tr><td><code>" + id + "</code></td><td>"
                    "<form method=\"post\" action=\"/name\"><input type=\"hidden\" name=\"id\" value=\"" + id + "\">"
                    "<input type=\"text\" name=\"name\" maxlength=\"" + String(MAX_NAME_LENGTH) + "\" value=\"" +
                    html_escape(name) + "\" placeholder=\"" + id + "\"> <button>Save</button></form></td>";

            if (status.last_seen == 0) {
                html += F("<td></td><td></td><td></td><td></td>");
            } else {
                html += "<td class=\"n\">" + String(status.temperature_f, 1) + " &deg;F</td>"
                        "<td class=\"n\">" + String(status.humidity, 1) + "%</td><td class=\"n\">";
                if (status.battery_mv > 0) {
                    html += String(status.battery_mv / 1000.0f, 3) + " V";
                }
                if (!isnan(status.battery_pct)) {
                    html += " " + String(status.battery_pct, 0) + "%";
                }
                html += "</td><td class=\"n\">" + String(status.rssi) + "</td>";
            }
            html += "<td>" + format_age(status.last_seen) + "</td></tr>";
        }
        html += F("</table>");
    }

    html += F("<p class=\"note\">Names go out with each sensor's next reading and are stored as the "
              "<code>sensor_name</code> tag in InfluxDB. Renaming a sensor starts a new series under the new "
              "name; its full history stays under <code>sensor_id</code>. Clear a name to go back to the MAC.</p>"
              "</body></html>");

    web.send(200, "text/html", html);
}

bool is_sensor_id(const String &id) {
    if (id.length() != 12) {
        return false;
    }
    for (char c : id) {
        if (!isxdigit(c) || isupper(c)) {
            return false;
        }
    }
    return true;
}

void handle_name() {
    String id = web.arg("id");
    if (!is_sensor_id(id)) {
        web.send(400, "text/plain", "Bad sensor id");
        return;
    }

    // Printable ASCII only, so names are safe in MQTT, Influx tags and syslog alike
    String name;
    for (char c : web.arg("name")) {
        if (c >= 0x20 && c < 0x7f && name.length() < MAX_NAME_LENGTH) {
            name += c;
        }
    }
    name.trim();

    std::string key = id.c_str();
    if (name.isEmpty() || name == id) {
        if (sensor_names.erase(key) > 0) {
            LOGGER->log("Cleared name of remote sensor " + id);
        }
    } else {
        sensor_names[key] = name.c_str();
        LOGGER->log("Named remote sensor " + id + " \"" + name + "\"");
    }
    save_names();

    web.sendHeader("Location", "/");
    web.send(303);
}

void init_web() {
    web.on("/", HTTP_GET, handle_root);
    web.on("/name", HTTP_POST, handle_name);
    web.onNotFound([]() { web.send(404, "text/plain", "Not found"); });
    web.begin();

    if (MDNS.begin(HOSTNAME)) {
        MDNS.addService("http", "tcp", 80);
    } else {
        LOGGER->log_error("mDNS failed to start");
    }
}

void monitor_mqtt() {
    if (mqtt.connected()) {
        mqtt.loop();
        return;
    }

    if (millis() - last_mqtt_attempt_ms < MQTT_RECONNECT_PERIOD_MS) {
        return;
    }
    last_mqtt_attempt_ms = millis();

    // The broker publishes "offline" for us if we drop off without saying goodbye
    if (mqtt.connect(HOSTNAME, nullptr, nullptr, MQTT_STATUS_TOPIC, 0, true, "offline")) {
        mqtt.publish(MQTT_STATUS_TOPIC, "online", true);
        LOGGER->log("Connected to MQTT broker at " + String(MQTT_HOST) + ":" + String(MQTT_PORT));
    } else {
        LOGGER->log_error("MQTT connection failed, state " + String(mqtt.state()));
    }
}

void publish_reading(const char *id, uint32_t seq, int temp_centi_c, unsigned int humidity_centi,
                     unsigned int battery_mv, int rssi, unsigned int attempt, unsigned int missed,
                     unsigned int battery_used_mah, unsigned int battery_capacity_mah) {
    auto previous = last_seq.find(id);
    if (previous != last_seq.end() && previous->second == seq) {
        duplicate_count++;
        return;
    }

    // Temperature in F to match the controller and the existing "weather" series in InfluxDB
    float temp_f = (temp_centi_c / 100.0f) * (9.0f / 5.0f) + 32.0f;
    float battery_pct = NAN;
    if (battery_capacity_mah > 0) {
        float remaining = 100.0f * (1.0f - (float)battery_used_mah / battery_capacity_mah);
        battery_pct = constrain(remaining, 0.0f, 100.0f);
    }

    time_t now = time(nullptr);
    sensor_status[id] = SensorStatus{temp_f, humidity_centi / 100.0f, battery_mv, battery_pct, rssi,
                                     now >= MIN_VALID_EPOCH ? now : 0};

    if (now < MIN_VALID_EPOCH) {
        LOGGER->log_warn("Dropping reading from " + String(id) + ": no NTP time yet");
        dropped_count++;
        return;
    }

    if (!mqtt.connected()) {
        LOGGER->log_warn("Dropping reading from " + String(id) + ": MQTT not connected");
        dropped_count++;
        return;
    }

    JsonDocument doc;
    doc["id"] = id;
    doc["name"] = sensor_name(id);
    doc["temperature"] = serialized(String(temp_f, 2));
    doc["humidity"] = serialized(String(humidity_centi / 100.0f, 2));
    if (battery_mv > 0) {
        doc["battery_v"] = serialized(String(battery_mv / 1000.0f, 3));
    }
    if (battery_capacity_mah > 0) {
        doc["battery_used_mah"] = battery_used_mah;
        doc["battery_pct"] = serialized(String(battery_pct, 1));
    }
    doc["rssi"] = rssi;
    doc["seq"] = seq;
    doc["attempt"] = attempt;
    doc["missed"] = missed;
    doc["ts"] = (uint32_t)now;

    char payload[MQTT_BUFFER_SIZE];
    serializeJson(doc, payload, sizeof(payload));

    // Retained so a subscriber that (re)connects gets the latest reading from every sensor right away
    String topic = String(MQTT_SENSOR_TOPIC_PREFIX) + id + "/state";
    if (!mqtt.publish(topic.c_str(), payload, true)) {
        LOGGER->log_error("Failed to publish reading from " + String(id));
        dropped_count++;
        return;
    }

    last_seq[id] = seq;
    published_count++;
    Serial.printf("%s %s\n", topic.c_str(), payload);
}

void handle_line(const char *line) {
    const char *star = strrchr(line, '*');
    if (line[0] != '$' || star == nullptr) {
        bad_line_count++;
        return;
    }

    unsigned int expected_checksum;
    if (sscanf(star + 1, "%2x", &expected_checksum) != 1 ||
        uart_link_checksum(line + 1, star - line - 1) != expected_checksum) {
        bad_line_count++;
        return;
    }

    char id[13];
    unsigned int seq, humidity_centi, battery_mv, attempt, missed, battery_used_mah, battery_capacity_mah;
    int temp_centi_c, rssi;
    int fields = sscanf(line, "$GH,%12[0-9a-f],%u,%d,%u,%u,%d,%u,%u,%u,%u*",
                        id, &seq, &temp_centi_c, &humidity_centi, &battery_mv, &rssi, &attempt, &missed,
                        &battery_used_mah, &battery_capacity_mah);
    if (fields != 10) {
        bad_line_count++;
        return;
    }

    publish_reading(id, seq, temp_centi_c, humidity_centi, battery_mv, rssi, attempt, missed,
                    battery_used_mah, battery_capacity_mah);
}

void read_radio() {
    while (Serial1.available()) {
        char c = Serial1.read();

        if (c == '$') {
            // Start of a line; also resyncs us after any garbage
            line_length = 0;
        }

        if (c == '\n') {
            line_buffer[line_length] = '\0';
            if (line_length > 0) {
                handle_line(line_buffer);
            }
            line_length = 0;
        } else if (c != '\r' && line_length < sizeof(line_buffer) - 1) {
            line_buffer[line_length++] = c;
        }
    }
}

void setup() {
    Serial.begin(115200);
    Serial1.begin(UART_LINK_BAUD, SERIAL_8N1, RADIO_RX_PIN, RADIO_TX_PIN);

    // Initialize the logger so WirelessControl can use it, but LOGGER should not be used
    // until after the init_wifi() returns
    LOGGER = new Logger();
    LOGGER->init(SYSLOG_SERVER, SYSLOG_PORT, HOSTNAME, APP_NAME);

    WirelessControl::init_wifi(WIFI_SSID, WIFI_PASSWORD, HOSTNAME);
    LOGGER->log("Sensor gateway uplink power cycled, starting up ...");

    load_names();
    init_web();

    // UTC is all we need; the timestamp goes into InfluxDB as epoch seconds
    configTime(0, 0, "pool.ntp.org", "time.nis.gov");

    mqtt.setServer(MQTT_HOST, MQTT_PORT);
    mqtt.setBufferSize(MQTT_BUFFER_SIZE);

    esp_task_wdt_init(WDT_TIMEOUT_S, true);
    esp_task_wdt_add(NULL);
}

void loop() {
    // Make sure we still have a wifi connection
    WirelessControl::monitor();

    monitor_mqtt();
    read_radio();
    web.handleClient();

    if (millis() - last_heartbeat_ms >= HEARTBEAT_PERIOD_MS) {
        LOGGER->log("Sensor gateway running: published=" + String(published_count) +
                    " duplicates=" + String(duplicate_count) + " dropped=" + String(dropped_count) +
                    " bad_lines=" + String(bad_line_count));
        last_heartbeat_ms = millis();
    }

    esp_task_wdt_reset();
}
