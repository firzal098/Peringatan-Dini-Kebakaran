#include <Arduino.h>
#include <DHT.h>

// GPIO 34 is input-only (ADC1_CH6) on ESP32, ideal for analog sensors even with Wi-Fi active.
constexpr uint8_t SOIL_PIN = 34;
constexpr uint8_t DHT_PIN = 4;
constexpr uint8_t DHT_TYPE = DHT22;
constexpr uint8_t SAMPLE_COUNT = 16;
// DHT22 requires at least 2000 ms between reads.
constexpr unsigned long READ_INTERVAL_MS = 2000;

// Capacitive soil sensor outputs HIGHER raw values when dry and LOWER values when wet.
// Calibrate these two constants using the printed "Raw" value in open air (dry) and water (wet).
constexpr int DRY_RAW_VALUE = 3000;
constexpr int WET_RAW_VALUE = 1200;

DHT dht(DHT_PIN, DHT_TYPE);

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

void setup() {
    Serial.begin(115200);
    delay(300);

    analogReadResolution(12);
    analogSetPinAttenuation(SOIL_PIN, ADC_11db);
    dht.begin();

    Serial.println();
    Serial.println("Soil Sensor (GPIO 34) + DHT22 (GPIO 4)");
    Serial.printf("Soil Calibration -> Dry: %d | Wet: %d\n", DRY_RAW_VALUE, WET_RAW_VALUE);
}

void loop() {
    int raw = 0;
    uint32_t milliVolts = 0;
    readSoilSensor(raw, milliVolts);

    int moisturePercent = rawToMoisturePercent(raw);
    float voltage = milliVolts / 1000.0f;

    float tempC = 0.0f;
    float humidity = 0.0f;
    bool dhtOk = readDht22(tempC, humidity);

    Serial.printf("Soil -> Raw: %4d | Voltage: %.2f V | Moisture: %3d%%  ||  ",
                  raw, voltage, moisturePercent);
    if (dhtOk) {
        Serial.printf("DHT22 -> Temp: %.1f C | Humidity: %.1f %%\n", tempC, humidity);
    } else {
        Serial.println("DHT22 -> Read failed (check wiring/pull-up)");
    }

    delay(READ_INTERVAL_MS);
}
