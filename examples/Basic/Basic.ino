// Minimal esp32-ble-bridge device: two commands, two live parameters, telemetry and signed OTA.
//   blebridge serve --name ble-demo
//   blebridge send "led on"
//   blebridge send "set blink_ms 100"
//   blebridge data
#include <BleBridge.h>

#if __has_include("secrets.h")
#include "secrets.h"  // #define OTA_SECRET "at-least-16-random-characters"   (never commit it)
#endif

constexpr int kLedPin = 2;

BleBridge ble;
int blinkMs = 500;
bool blinking = false;

void setup() {
  Serial.begin(115200);
  pinMode(kLedPin, OUTPUT);

  ble.mirror(Serial);  // the same commands also work in the serial monitor
  ble.command("led", "<on|off>", "Turn the LED on or off", [](const Args& args) {
    bool on = false;
    if (!args.toBool(0, on)) return Result::failure("usage: led <on|off>");
    blinking = false;
    digitalWrite(kLedPin, on ? HIGH : LOW);
    ble.println(on ? "LED on" : "LED off");
    return Result::success();
  });
  ble.command("count", "<n>", "Count to n, one per 200 ms; \"stop\" interrupts", [](const Args& args) {
    long n = 0;
    if (!args.toInt(0, n) || n < 1 || n > 1000) return Result::failure("usage: count <1..1000>");
    for (long i = 1; i <= n; i++) {
      ble.println(i);
      for (int wait = 0; wait < 20; wait++) {
        ble.poll();  // keeps output flowing and receives "stop"
        if (ble.stopRequested()) return Result::failure("stopped");
        delay(10);
      }
    }
    return Result::success();
  });
  ble.command("blink", "", "Blink until \"led\" or \"stop\"", [](const Args&) {
    blinking = true;
    return Result::success();
  });
  ble.param("blink_ms", blinkMs, 50, 5000, "Blink half period in milliseconds");
  ble.param("blinking", blinking, "Whether the LED is blinking");
#ifdef OTA_SECRET
  ble.enableOta(OTA_SECRET);
#endif
  ble.onConnection([](bool connected) { Serial.println(connected ? "host connected" : "host gone"); });

  if (!ble.begin("ble-demo", "1.0.0")) Serial.println("check the registrations above");
}

void loop() {
  ble.poll();
  if (ble.otaActive()) return;
  if (ble.stopRequested()) blinking = false;

  static uint32_t lastToggle = 0, lastReport = 0;
  if (blinking && millis() - lastToggle >= static_cast<uint32_t>(blinkMs)) {
    lastToggle = millis();
    digitalWrite(kLedPin, !digitalRead(kLedPin));
  }
  if (millis() - lastReport >= 1000) {
    lastReport = millis();
    ble.data().add("uptime_s", millis() / 1000).add("heap", ESP.getFreeHeap()).add("blinking", blinking).send();
  }
}
