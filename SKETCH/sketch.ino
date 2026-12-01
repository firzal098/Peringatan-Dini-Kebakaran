#include <Arduino.h>

// GPIO 34 is input-only on standard ESP32 boards; GPIO 33 is an adjacent output-capable pin.
constexpr uint8_t LED_PIN = 33;
constexpr unsigned long BLINK_INTERVAL_MS = 1000;

void setup() {
    Serial.begin(115200);
    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, LOW);
    Serial.println("Hello from Arduino! Blinking LED on GPIO 33.");
}

void loop() {
    digitalWrite(LED_PIN, HIGH);
    Serial.println("LED ON");
    delay(BLINK_INTERVAL_MS);

    digitalWrite(LED_PIN, LOW);
    Serial.println("LED OFF");
    delay(BLINK_INTERVAL_MS);
}
