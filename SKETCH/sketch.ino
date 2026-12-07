#include <Arduino.h>
#include <WiFi.h>
#include <mqtt_client.h>
#include <DHT.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <atomic>
#include <cctype>
#include <cstring>
#include <stdio.h>

// Wi-Fi & MQTT configuration (update WIFI_SSID and WIFI_PASSWORD locally before flashing)
constexpr const char* WIFI_SSID = "NAMA_WIFI_ANDA";
constexpr const char* WIFI_PASSWORD = "PASSWORD_WIFI_ANDA";
constexpr unsigned long WIFI_RETRY_INTERVAL_MS = 10000;

constexpr const char* MQTT_BROKER_URI = "mqtt://broker.hivemq.com:1883";
constexpr const char* DEVICE_ID = "ESP32_HW_NODE_01";
constexpr const char* TOPIC_TELEMETRY = "testarossas_vanguard/fire/karhutla/hw/telemetry";
constexpr const char* TOPIC_CONTROL = "testarossas_vanguard/fire/karhutla/hw/control";

// Sensor pins
constexpr uint8_t DHT_PIN = 4;
constexpr uint8_t DHT_TYPE = DHT22;
// GPIO 34 and 35 are input-only ADC1 pins on ESP32, safe to use alongside Wi-Fi.
constexpr uint8_t MQ2_PIN = 34;
constexpr uint8_t SOIL_PIN = 35;
// RX2 on standard ESP32 DevKit corresponds to GPIO 16.
constexpr uint8_t DS18B20_PIN = 16;

// Status LED and buzzer pins
constexpr uint8_t LED_GREEN_PIN = 18;
constexpr uint8_t LED_YELLOW_PIN = 19;
constexpr uint8_t LED_RED_PIN = 21;
constexpr uint8_t BUZZER_PIN = 22;

// Sampling and timing intervals
constexpr uint8_t SAMPLE_COUNT = 16;
// 2000 ms satisfies both the DHT22 2 s minimum interval and DS18B20 12-bit conversion (750 ms).
constexpr unsigned long READ_INTERVAL_MS = 2000;

// Capacitive soil sensor outputs HIGHER raw values when dry and LOWER values when wet.
// Calibrate these two constants using the printed "Raw" value in open air (dry) and water (wet).
constexpr int DRY_RAW_VALUE = 4000;
constexpr int WET_RAW_VALUE = 1300;

// Non-blocking blink and buzzer intervals
constexpr unsigned long LED_BLINK_INTERVAL_MS = 400;
constexpr unsigned int BUZZER_FREQ_HZ = 1000;
constexpr unsigned long BUZZER_SMOLDER_ON_MS = 400;
constexpr unsigned long BUZZER_SMOLDER_OFF_MS = 400;

enum class RiskState : uint8_t {
    AMAN = 0,
    RENDAH = 1,
    SEDANG = 2,
    SMOLDERING = 3,
    EXTREME = 4,
};

DHT dht(DHT_PIN, DHT_TYPE);
OneWire oneWire(DS18B20_PIN);
DallasTemperature ds18b20(&oneWire);

unsigned long lastSensorReadMs = 0;
unsigned long lastYellowBlinkMs = 0;
unsigned long lastRedBlinkMs = 0;
unsigned long lastBuzzerToggleMs = 0;
bool yellowBlinkState = false;
bool redBlinkState = false;
bool buzzerActive = false;

std::atomic<uint8_t> targetRiskState{static_cast<uint8_t>(RiskState::AMAN)};
RiskState appliedRiskState = RiskState::AMAN;

esp_mqtt_client_handle_t mqttClient = nullptr;
bool mqttStarted = false;
std::atomic<bool> mqttConnected{false};
char mqttClientId[48] = {};
unsigned long lastWifiAttemptMs = 0;
bool wifiWasConnected = false;

void readAnalogAveraged(uint8_t pin, int& outRaw, uint32_t& outMilliVolts) {
    long rawSum = 0;
    uint64_t mvSum = 0;

    for (uint8_t i = 0; i < SAMPLE_COUNT; ++i) {
        rawSum += analogRead(pin);
        mvSum += analogReadMilliVolts(pin);
        delayMicroseconds(200);
    }

    outRaw = static_cast<int>(rawSum / SAMPLE_COUNT);
    outMilliVolts = static_cast<uint32_t>(mvSum / SAMPLE_COUNT);
}

int rawToMoisturePercent(int raw) {
    if (DRY_RAW_VALUE == WET_RAW_VALUE) {
        return 0;
    }
    long percent = map(raw, DRY_RAW_VALUE, WET_RAW_VALUE, 0, 100);
    return static_cast<int>(constrain(percent, 0L, 100L));
}

int rawToPercent(int raw) {
    long percent = map(raw, 0, 4095, 0, 100);
    return static_cast<int>(constrain(percent, 0L, 100L));
}

bool readDht22(float& outTempC, float& outHumidity) {
    float humidity = dht.readHumidity();
    float tempC = dht.readTemperature();
    if (isnan(humidity) || isnan(tempC)) {
        return false;
    }
    outHumidity = humidity;
    outTempC = tempC;
    return true;
}

bool readDs18b20(float& outTempC) {
    float tempC = ds18b20.getTempCByIndex(0);
    // Start next conversion asynchronously so the loop never blocks for 750 ms.
    ds18b20.requestTemperatures();
    if (tempC == DEVICE_DISCONNECTED_C || isnan(tempC)) {
        return false;
    }
    outTempC = tempC;
    return true;
}

const char* riskStateName(RiskState state) {
    switch (state) {
        case RiskState::AMAN:       return "aman";
        case RiskState::RENDAH:     return "rendah";
        case RiskState::SEDANG:     return "sedang";
        case RiskState::SMOLDERING: return "smoldering";
        case RiskState::EXTREME:    return "extreme";
        default:                    return "unknown";
    }
}

const char* riskStateOutputSummary(RiskState state) {
    switch (state) {
        case RiskState::AMAN:       return "Hijau: KONSISTEN | Kuning: OFF | Merah: OFF | Buzzer: OFF";
        case RiskState::RENDAH:     return "Hijau: KONSISTEN | Kuning: BERKEDIP | Merah: OFF | Buzzer: OFF";
        case RiskState::SEDANG:     return "Hijau: OFF | Kuning: KONSISTEN | Merah: OFF | Buzzer: OFF";
        case RiskState::SMOLDERING: return "Hijau: OFF | Kuning: KONSISTEN | Merah: BERKEDIP | Buzzer: NYALA";
        case RiskState::EXTREME:    return "Hijau: OFF | Kuning: OFF | Merah: KONSISTEN | Buzzer: NYALA";
        default:                    return "Unknown";
    }
}

void enterRiskState(RiskState state, unsigned long now) {
    noTone(BUZZER_PIN);
    digitalWrite(BUZZER_PIN, LOW);
    buzzerActive = false;
    yellowBlinkState = false;
    redBlinkState = false;
    lastYellowBlinkMs = now;
    lastRedBlinkMs = now;
    lastBuzzerToggleMs = now;
    appliedRiskState = state;

    switch (state) {
        case RiskState::AMAN:
            digitalWrite(LED_GREEN_PIN, HIGH);
            digitalWrite(LED_YELLOW_PIN, LOW);
            digitalWrite(LED_RED_PIN, LOW);
            break;
        case RiskState::RENDAH:
            digitalWrite(LED_GREEN_PIN, HIGH);
            yellowBlinkState = true;
            digitalWrite(LED_YELLOW_PIN, HIGH);
            digitalWrite(LED_RED_PIN, LOW);
            break;
        case RiskState::SEDANG:
            digitalWrite(LED_GREEN_PIN, LOW);
            digitalWrite(LED_YELLOW_PIN, HIGH);
            digitalWrite(LED_RED_PIN, LOW);
            break;
        case RiskState::SMOLDERING:
            digitalWrite(LED_GREEN_PIN, LOW);
            digitalWrite(LED_YELLOW_PIN, HIGH);
            redBlinkState = true;
            digitalWrite(LED_RED_PIN, HIGH);
            tone(BUZZER_PIN, BUZZER_FREQ_HZ);
            buzzerActive = true;
            break;
        case RiskState::EXTREME:
            digitalWrite(LED_GREEN_PIN, LOW);
            digitalWrite(LED_YELLOW_PIN, LOW);
            digitalWrite(LED_RED_PIN, HIGH);
            tone(BUZZER_PIN, BUZZER_FREQ_HZ);
            buzzerActive = true;
            break;
    }

    Serial.printf("[RISK] Status aktif -> %s | %s\n",
                  riskStateName(state),
                  riskStateOutputSummary(state));
}

void applyRiskOutputs(unsigned long now) {
    RiskState nextState = static_cast<RiskState>(targetRiskState.load());
    if (nextState != appliedRiskState) {
        enterRiskState(nextState, now);
        return;
    }

    if (appliedRiskState == RiskState::RENDAH) {
        if (now - lastYellowBlinkMs >= LED_BLINK_INTERVAL_MS) {
            lastYellowBlinkMs = now;
            yellowBlinkState = !yellowBlinkState;
            digitalWrite(LED_YELLOW_PIN, yellowBlinkState ? HIGH : LOW);
        }
    } else if (appliedRiskState == RiskState::SMOLDERING) {
        if (now - lastRedBlinkMs >= LED_BLINK_INTERVAL_MS) {
            lastRedBlinkMs = now;
            redBlinkState = !redBlinkState;
            digitalWrite(LED_RED_PIN, redBlinkState ? HIGH : LOW);
        }
        if (buzzerActive) {
            if (now - lastBuzzerToggleMs >= BUZZER_SMOLDER_ON_MS) {
                noTone(BUZZER_PIN);
                digitalWrite(BUZZER_PIN, LOW);
                buzzerActive = false;
                lastBuzzerToggleMs = now;
            }
        } else if (now - lastBuzzerToggleMs >= BUZZER_SMOLDER_OFF_MS) {
            tone(BUZZER_PIN, BUZZER_FREQ_HZ);
            buzzerActive = true;
            lastBuzzerToggleMs = now;
        }
    }
}

bool equalsIgnoreCase(const char* a, const char* b) {
    if (a == nullptr || b == nullptr) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        if (tolower(static_cast<unsigned char>(*a)) != tolower(static_cast<unsigned char>(*b))) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool extractJsonStringField(const char* json, const char* key, char* outBuf, size_t outSize) {
    if (json == nullptr || key == nullptr || outBuf == nullptr || outSize == 0) {
        return false;
    }
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* keyPos = strstr(json, pattern);
    if (keyPos == nullptr) {
        return false;
    }
    const char* p = keyPos + strlen(pattern);
    while (*p != '\0' && isspace(static_cast<unsigned char>(*p))) {
        ++p;
    }
    if (*p != ':') {
        return false;
    }
    ++p;
    while (*p != '\0' && isspace(static_cast<unsigned char>(*p))) {
        ++p;
    }
    if (*p != '"') {
        return false;
    }
    ++p;
    size_t idx = 0;
    while (*p != '\0' && *p != '"' && idx + 1 < outSize) {
        outBuf[idx++] = *p++;
    }
    outBuf[idx] = '\0';
    return *p == '"';
}

bool parseRiskState(const char* rawText, RiskState& outState) {
    if (rawText == nullptr) {
        return false;
    }
    char cleaned[32];
    size_t idx = 0;
    const char* p = rawText;
    while (*p != '\0' && isspace(static_cast<unsigned char>(*p))) {
        ++p;
    }
    while (*p != '\0' && !isspace(static_cast<unsigned char>(*p)) && idx + 1 < sizeof(cleaned)) {
        cleaned[idx++] = static_cast<char>(tolower(static_cast<unsigned char>(*p)));
        ++p;
    }
    cleaned[idx] = '\0';

    if (strcmp(cleaned, "aman") == 0) {
        outState = RiskState::AMAN;
        return true;
    }
    if (strcmp(cleaned, "rendah") == 0) {
        outState = RiskState::RENDAH;
        return true;
    }
    if (strcmp(cleaned, "sedang") == 0) {
        outState = RiskState::SEDANG;
        return true;
    }
    if (strcmp(cleaned, "smoldering") == 0) {
        outState = RiskState::SMOLDERING;
        return true;
    }
    if (strcmp(cleaned, "extreme") == 0 || strcmp(cleaned, "ekstrem") == 0) {
        outState = RiskState::EXTREME;
        return true;
    }
    return false;
}

void handleControlMessage(const char* payload) {
    char targetDevice[64];
    if (extractJsonStringField(payload, "device_id", targetDevice, sizeof(targetDevice))) {
        if (!equalsIgnoreCase(targetDevice, DEVICE_ID) && !equalsIgnoreCase(targetDevice, "ALL")) {
            Serial.printf("[MQTT] Control ignored (target device_id=%s).\n", targetDevice);
            return;
        }
    }

    char statusText[64];
    if (!extractJsonStringField(payload, "status", statusText, sizeof(statusText))) {
        strncpy(statusText, payload, sizeof(statusText) - 1);
        statusText[sizeof(statusText) - 1] = '\0';
    }

    RiskState parsedState = RiskState::AMAN;
    if (parseRiskState(statusText, parsedState)) {
        targetRiskState.store(static_cast<uint8_t>(parsedState));
        Serial.printf("[MQTT] Control received -> status='%s'\n", riskStateName(parsedState));
    } else {
        Serial.printf("[MQTT] Unknown control status payload: %s\n", payload);
    }
}

void mqttEventHandler(void* handlerArgs, esp_event_base_t base, int32_t eventId, void* eventData) {
    (void)handlerArgs;
    (void)base;
    auto* event = static_cast<esp_mqtt_event_handle_t>(eventData);

    switch (static_cast<esp_mqtt_event_id_t>(eventId)) {
        case MQTT_EVENT_CONNECTED: {
            mqttConnected.store(true);
            Serial.printf("[MQTT] Connected to %s as %s\n", MQTT_BROKER_URI, mqttClientId);
            int subId = esp_mqtt_client_subscribe(mqttClient, TOPIC_CONTROL, 0);
            Serial.printf("[MQTT] Subscribed to %s (msg_id=%d)\n", TOPIC_CONTROL, subId);
            break;
        }
        case MQTT_EVENT_DISCONNECTED:
            mqttConnected.store(false);
            Serial.println("[MQTT] Disconnected from broker.");
            break;
        case MQTT_EVENT_DATA: {
            if (event == nullptr || event->topic == nullptr || event->data == nullptr) {
                break;
            }
            const size_t expectedTopicLen = strlen(TOPIC_CONTROL);
            if (static_cast<size_t>(event->topic_len) != expectedTopicLen ||
                strncmp(event->topic, TOPIC_CONTROL, expectedTopicLen) != 0) {
                break;
            }
            char payloadBuf[512];
            int copyLen = event->data_len;
            if (copyLen < 0) {
                break;
            }
            if (copyLen >= static_cast<int>(sizeof(payloadBuf))) {
                copyLen = static_cast<int>(sizeof(payloadBuf)) - 1;
            }
            memcpy(payloadBuf, event->data, static_cast<size_t>(copyLen));
            payloadBuf[copyLen] = '\0';
            handleControlMessage(payloadBuf);
            break;
        }
        case MQTT_EVENT_ERROR:
            Serial.println("[MQTT] Transport or broker error.");
            break;
        default:
            break;
    }
}

void startMqttClient() {
    if (mqttStarted) {
        return;
    }

    esp_mqtt_client_config_t mqttCfg = {};
    mqttCfg.broker.address.uri = MQTT_BROKER_URI;
    mqttCfg.credentials.client_id = mqttClientId;
    mqttCfg.session.keepalive = 60;
    mqttCfg.network.reconnect_timeout_ms = 5000;

    mqttClient = esp_mqtt_client_init(&mqttCfg);
    if (mqttClient == nullptr) {
        Serial.println("[MQTT] Failed to initialize client.");
        return;
    }

    esp_mqtt_client_register_event(mqttClient, MQTT_EVENT_ANY, mqttEventHandler, nullptr);
    if (esp_mqtt_client_start(mqttClient) == ESP_OK) {
        mqttStarted = true;
        Serial.println("[MQTT] Client started.");
    } else {
        Serial.println("[MQTT] Failed to start client.");
    }
}

void maintainNetwork(unsigned long now) {
    if (WiFi.status() == WL_CONNECTED) {
        if (!wifiWasConnected) {
            wifiWasConnected = true;
            Serial.printf("[WiFi] Connected! IP: %s\n", WiFi.localIP().toString().c_str());
        }
        if (!mqttStarted) {
            startMqttClient();
        }
        return;
    }

    if (wifiWasConnected) {
        wifiWasConnected = false;
        mqttConnected.store(false);
        Serial.println("[WiFi] Connection lost.");
    }

    if (now - lastWifiAttemptMs >= WIFI_RETRY_INTERVAL_MS) {
        lastWifiAttemptMs = now;
        Serial.printf("[WiFi] Connecting to '%s'...\n", WIFI_SSID);
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
}

void formatOptionalFloat(bool ok, float value, int decimals, char* outBuf, size_t outSize) {
    if (!ok) {
        snprintf(outBuf, outSize, "null");
        return;
    }
    snprintf(outBuf, outSize, "%.*f", decimals, value);
}

void publishTelemetry(unsigned long uptimeMs,
                      bool dhtOk,
                      float dhtTempC,
                      float dhtHumidity,
                      bool dsOk,
                      float dsTempC,
                      int mq2Raw,
                      uint32_t mq2Mv,
                      int mq2Percent,
                      int soilRaw,
                      uint32_t soilMv,
                      int soilMoisture) {
    if (mqttClient == nullptr || !mqttConnected.load()) {
        Serial.println("[MQTT] Skipped publish (not connected yet).");
        return;
    }

    char airTempStr[16];
    char airHumStr[16];
    char soilTempStr[16];
    formatOptionalFloat(dhtOk, dhtTempC, 1, airTempStr, sizeof(airTempStr));
    formatOptionalFloat(dhtOk, dhtHumidity, 1, airHumStr, sizeof(airHumStr));
    formatOptionalFloat(dsOk, dsTempC, 2, soilTempStr, sizeof(soilTempStr));

    char payload[512];
    int written = snprintf(
        payload,
        sizeof(payload),
        "{\"device_id\":\"%s\",\"uptime_ms\":%lu,\"dht_ok\":%s,"
        "\"air_temp_c\":%s,\"air_humidity_pct\":%s,\"ds18b20_ok\":%s,"
        "\"soil_temp_c\":%s,\"mq2_raw\":%d,\"mq2_mv\":%lu,"
        "\"mq2_level_pct\":%d,\"soil_raw\":%d,\"soil_mv\":%lu,"
        "\"soil_moisture_pct\":%d}",
        DEVICE_ID,
        uptimeMs,
        dhtOk ? "true" : "false",
        airTempStr,
        airHumStr,
        dsOk ? "true" : "false",
        soilTempStr,
        mq2Raw,
        static_cast<unsigned long>(mq2Mv),
        mq2Percent,
        soilRaw,
        static_cast<unsigned long>(soilMv),
        soilMoisture);

    if (written <= 0 || static_cast<size_t>(written) >= sizeof(payload)) {
        Serial.println("[MQTT] Payload truncated; publish aborted.");
        return;
    }

    int msgId = esp_mqtt_client_enqueue(mqttClient, TOPIC_TELEMETRY, payload, 0, 0, 0, true);
    if (msgId >= 0) {
        Serial.printf("[MQTT] Published -> %s\n", TOPIC_TELEMETRY);
    } else {
        Serial.printf("[MQTT] Failed to enqueue payload (err=%d).\n", msgId);
    }
}

void readAndPrintSensors(unsigned long now) {
    float dhtTempC = 0.0f;
    float dhtHumidity = 0.0f;
    bool dhtOk = readDht22(dhtTempC, dhtHumidity);

    float dsTempC = 0.0f;
    bool dsOk = readDs18b20(dsTempC);

    int mq2Raw = 0;
    uint32_t mq2Mv = 0;
    readAnalogAveraged(MQ2_PIN, mq2Raw, mq2Mv);
    int mq2Percent = rawToPercent(mq2Raw);

    int soilRaw = 0;
    uint32_t soilMv = 0;
    readAnalogAveraged(SOIL_PIN, soilRaw, soilMv);
    int soilMoisture = rawToMoisturePercent(soilRaw);

    Serial.println("--------------------------------------------------");
    if (dhtOk) {
        Serial.printf("DHT22   (GPIO %u)  -> Temp: %.1f C | Humidity: %.1f %%\n",
                      DHT_PIN, dhtTempC, dhtHumidity);
    } else {
        Serial.printf("DHT22   (GPIO %u)  -> Read failed (check wiring/pull-up)\n", DHT_PIN);
    }

    if (dsOk) {
        Serial.printf("DS18B20 (RX2/%u)  -> Temp: %.2f C\n", DS18B20_PIN, dsTempC);
    } else {
        Serial.printf("DS18B20 (RX2/%u)  -> Read failed (check wiring/4.7k pull-up)\n", DS18B20_PIN);
    }

    Serial.printf("MQ-2    (GPIO %u) -> Raw: %4d | Voltage: %.2f V | Level: %3d%%\n",
                  MQ2_PIN, mq2Raw, mq2Mv / 1000.0f, mq2Percent);
    Serial.printf("Soil    (GPIO %u) -> Raw: %4d | Voltage: %.2f V | Moisture: %3d%%\n",
                  SOIL_PIN, soilRaw, soilMv / 1000.0f, soilMoisture);

    publishTelemetry(now,
                     dhtOk,
                     dhtTempC,
                     dhtHumidity,
                     dsOk,
                     dsTempC,
                     mq2Raw,
                     mq2Mv,
                     mq2Percent,
                     soilRaw,
                     soilMv,
                     soilMoisture);
}

void setup() {
    Serial.begin(115200);
    delay(300);

    pinMode(LED_GREEN_PIN, OUTPUT);
    pinMode(LED_YELLOW_PIN, OUTPUT);
    pinMode(LED_RED_PIN, OUTPUT);
    digitalWrite(LED_GREEN_PIN, LOW);
    digitalWrite(LED_YELLOW_PIN, LOW);
    digitalWrite(LED_RED_PIN, LOW);
    pinMode(BUZZER_PIN, OUTPUT);
    digitalWrite(BUZZER_PIN, LOW);

    analogReadResolution(12);
    analogSetPinAttenuation(MQ2_PIN, ADC_11db);
    analogSetPinAttenuation(SOIL_PIN, ADC_11db);

    dht.begin();
    ds18b20.begin();
    ds18b20.setWaitForConversion(false);
    ds18b20.requestTemperatures();

    uint64_t chipMac = ESP.getEfuseMac();
    snprintf(mqttClientId, sizeof(mqttClientId), "%s_%06lX",
             DEVICE_ID, static_cast<unsigned long>(chipMac & 0xFFFFFFULL));

    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    unsigned long now = millis();
    lastSensorReadMs = now;
    lastWifiAttemptMs = now;

    Serial.println();
    Serial.println("ESP32 Sensor Monitor + MQTT Telemetry & ML Control");
    Serial.printf("Wi-Fi -> SSID: %s\n", WIFI_SSID);
    Serial.printf("MQTT  -> Broker: %s | Device: %s\n", MQTT_BROKER_URI, DEVICE_ID);
    Serial.printf("MQTT  -> Telemetry: %s | Control: %s\n", TOPIC_TELEMETRY, TOPIC_CONTROL);
    Serial.printf("Pins  -> DHT22: GPIO %u | MQ-2: GPIO %u | Soil: GPIO %u | DS18B20: RX2 (GPIO %u)\n",
                  DHT_PIN, MQ2_PIN, SOIL_PIN, DS18B20_PIN);
    Serial.printf("Out   -> Green: GPIO %u | Yellow: GPIO %u | Red: GPIO %u | Buzzer: GPIO %u (%u Hz)\n",
                  LED_GREEN_PIN, LED_YELLOW_PIN, LED_RED_PIN, BUZZER_PIN, BUZZER_FREQ_HZ);
    Serial.printf("Blink -> %lums | Soil Calibration -> Dry: %d | Wet: %d\n",
                  LED_BLINK_INTERVAL_MS, DRY_RAW_VALUE, WET_RAW_VALUE);

    enterRiskState(RiskState::AMAN, now);
}

void loop() {
    unsigned long now = millis();
    maintainNetwork(now);
    applyRiskOutputs(now);

    if (now - lastSensorReadMs >= READ_INTERVAL_MS) {
        lastSensorReadMs = now;
        readAndPrintSensors(now);
    }
}
