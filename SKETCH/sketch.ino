#include <Arduino.h>

// GPIO 34 is input-only (ADC1_CH6) on ESP32, ideal for analog sensors even with Wi-Fi active.
constexpr uint8_t SOIL_PIN = 34;
constexpr uint8_t SAMPLE_COUNT = 16;
constexpr unsigned long READ_INTERVAL_MS = 1000;

// Capacitive soil sensor outputs HIGHER raw values when dry and LOWER values when wet.
// Calibrate these two constants using the printed "Raw" value in open air (dry) and water (wet).
constexpr int DRY_RAW_VALUE = 3000;
constexpr int WET_RAW_VALUE = 1200;

void readSoilSensor(int& outRaw, uint32_t& outMilliVolts) {
    long rawSum = 0;
    uint64_t mvSum = 0;

    for (uint8_t i = 0; i < SAMPLE_COUNT; ++i) {
        rawSum += analogRead(SOIL_PIN);
        mvSum += analogReadMilliVolts(SOIL_PIN);
        delay(5);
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

void setup() {
    Serial.begin(115200);
    delay(300);

    analogReadResolution(12);
    analogSetPinAttenuation(SOIL_PIN, ADC_11db);

    Serial.println();
    Serial.println("Capacitive Soil Moisture Sensor (GPIO 34)");
    Serial.printf("Calibration -> Dry: %d | Wet: %d\n", DRY_RAW_VALUE, WET_RAW_VALUE);
}

void loop() {
    int raw = 0;
    uint32_t milliVolts = 0;
    readSoilSensor(raw, milliVolts);

    int moisturePercent = rawToMoisturePercent(raw);
    float voltage = milliVolts / 1000.0f;

    Serial.printf("Raw: %4d | Voltage: %.2f V | Moisture: %3d%%\n",
                  raw, voltage, moisturePercent);

    delay(READ_INTERVAL_MS);
}
