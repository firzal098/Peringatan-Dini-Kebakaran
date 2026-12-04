#include <Arduino.h>
#include <DHT.h>
#include <OneWire.h>
#include <DallasTemperature.h>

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
constexpr int DRY_RAW_VALUE = 3000;
constexpr int WET_RAW_VALUE = 1200;

// Non-blocking blink half-periods
constexpr unsigned long LED_GREEN_INTERVAL_MS = 150;   // Fast blink
constexpr unsigned long LED_YELLOW_INTERVAL_MS = 450;  // Medium blink
constexpr unsigned long LED_RED_INTERVAL_MS = 1000;    // Slow blink

// Non-blocking buzzer settings
constexpr unsigned int BUZZER_FREQ_HZ = 1000;
constexpr unsigned long BUZZER_ON_MS = 200;
constexpr unsigned long BUZZER_OFF_MS = 1000;

struct LedBlinker {
    uint8_t pin;
    unsigned long intervalMs;
    unsigned long lastToggleMs;
    bool state;
};

DHT dht(DHT_PIN, DHT_TYPE);
OneWire oneWire(DS18B20_PIN);
DallasTemperature ds18b20(&oneWire);

LedBlinker leds[] = {
    {LED_GREEN_PIN, LED_GREEN_INTERVAL_MS, 0, false},
    {LED_YELLOW_PIN, LED_YELLOW_INTERVAL_MS, 0, false},
    {LED_RED_PIN, LED_RED_INTERVAL_MS, 0, false},
};

unsigned long lastSensorReadMs = 0;
unsigned long lastBuzzerToggleMs = 0;
bool buzzerActive = false;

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

void updateLeds(unsigned long now) {
    for (auto& led : leds) {
        if (now - led.lastToggleMs >= led.intervalMs) {
            led.lastToggleMs = now;
            led.state = !led.state;
            digitalWrite(led.pin, led.state ? HIGH : LOW);
        }
    }
}

void updateBuzzer(unsigned long now) {
    if (buzzerActive) {
        if (now - lastBuzzerToggleMs >= BUZZER_ON_MS) {
            noTone(BUZZER_PIN);
            digitalWrite(BUZZER_PIN, LOW);
            buzzerActive = false;
            lastBuzzerToggleMs = now;
        }
    } else if (now - lastBuzzerToggleMs >= BUZZER_OFF_MS) {
        tone(BUZZER_PIN, BUZZER_FREQ_HZ);
        buzzerActive = true;
        lastBuzzerToggleMs = now;
    }
}

void readAndPrintSensors() {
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
}

void setup() {
    Serial.begin(115200);
    delay(300);

    for (const auto& led : leds) {
        pinMode(led.pin, OUTPUT);
        digitalWrite(led.pin, LOW);
    }
    pinMode(BUZZER_PIN, OUTPUT);
    digitalWrite(BUZZER_PIN, LOW);

    analogReadResolution(12);
    analogSetPinAttenuation(MQ2_PIN, ADC_11db);
    analogSetPinAttenuation(SOIL_PIN, ADC_11db);

    dht.begin();
    ds18b20.begin();
    ds18b20.setWaitForConversion(false);
    ds18b20.requestTemperatures();

    unsigned long now = millis();
    lastSensorReadMs = now;
    lastBuzzerToggleMs = now;
    for (auto& led : leds) {
        led.lastToggleMs = now;
    }

    Serial.println();
    Serial.println("ESP32 Sensor Monitor + 3 Status LEDs + Buzzer");
    Serial.printf("Pins -> DHT22: GPIO %u | MQ-2: GPIO %u | Soil: GPIO %u | DS18B20: RX2 (GPIO %u)\n",
                  DHT_PIN, MQ2_PIN, SOIL_PIN, DS18B20_PIN);
    Serial.printf("LEDs -> Green: GPIO %u (%lums) | Yellow: GPIO %u (%lums) | Red: GPIO %u (%lums)\n",
                  LED_GREEN_PIN, LED_GREEN_INTERVAL_MS,
                  LED_YELLOW_PIN, LED_YELLOW_INTERVAL_MS,
                  LED_RED_PIN, LED_RED_INTERVAL_MS);
    Serial.printf("Buzzer -> GPIO %u (%u Hz, %lums on / %lums off)\n",
                  BUZZER_PIN, BUZZER_FREQ_HZ, BUZZER_ON_MS, BUZZER_OFF_MS);
    Serial.printf("Soil Calibration -> Dry: %d | Wet: %d\n", DRY_RAW_VALUE, WET_RAW_VALUE);
}

void loop() {
    unsigned long now = millis();
    updateLeds(now);
    updateBuzzer(now);

    if (now - lastSensorReadMs >= READ_INTERVAL_MS) {
        lastSensorReadMs = now;
        readAndPrintSensors();
    }
}
