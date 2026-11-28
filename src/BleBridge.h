#pragma once
// esp32-ble-bridge: a wireless console with commands, live parameters, telemetry and signed OTA over BLE.
//
//   BleBridge ble;
//   void setup() {
//     ble.command("hello", "", "Say hello", [](const blebridge::Args&) { ble.println("hi"); return blebridge::Result::success(); });
//     ble.begin("my-device", "1.0.0");
//   }
//   void loop() { ble.poll(); }
#include <Arduino.h>

#include <functional>

#include "core/command.h"
#include "core/engine.h"
#include "core/json.h"

using blebridge::Args;
using blebridge::Result;

class BleBridge;

// One telemetry sample: ble.data().add("distance_mm", d).add("state", "idle").send();
class BleData {
 public:
  explicit BleData(blebridge::Engine& engine);
  BleData& add(const char* key, int value);
  BleData& add(const char* key, unsigned int value);
  BleData& add(const char* key, long value);
  BleData& add(const char* key, unsigned long value);
  BleData& add(const char* key, float value);
  BleData& add(const char* key, double value);
  BleData& add(const char* key, bool value);
  BleData& add(const char* key, const char* value);
  bool send();  // false when it did not fit (too many fields, or the queue is full) or nobody is connected

 private:
  blebridge::Engine& engine_;
  blebridge::JsonWriter json_;
};

// One instance per sketch (the ESP32 has one BLE stack). Everything written to it goes to the connected host.
class BleBridge : public Print {
 public:
  BleBridge();

  // Describe the device before begin(). Names: letters, digits, '_' and '-'; "help", "get" and "set" are reserved.
  // Strings are not copied: pass literals. A rejected registration makes begin() return false.
  BleBridge& command(const char* name, const char* args, const char* help, blebridge::Handler run);
  BleBridge& hazard(const char* name, const char* args, const char* help, blebridge::Handler run);  // moves hardware
  BleBridge& param(const char* name, int& value, int min, int max, const char* help);
  BleBridge& param(const char* name, float& value, float min, float max, const char* help);
  BleBridge& param(const char* name, bool& value, const char* help);

  void mirror(Stream& serial);                  // also print to, and accept commands from, a serial port
  void enableOta(const char* secret);           // 16 to 64 characters; keep it out of version control
  void onConnection(std::function<void(bool)> callback);  // called from poll()

  bool begin(const char* deviceName, const char* firmwareVersion = "");
  void poll();  // call often: runs queued commands and sends queued output

  bool connected() const;
  bool otaActive() const;      // stop actuators and wait while true
  bool stopRequested() const;  // check it inside long loops (after calling poll())
  bool drain(uint32_t timeoutMs);  // sends the queued output now; false on timeout
  void flush() override;           // drain() with a one second limit
  BleData data();

  using Print::write;
  size_t write(uint8_t byte) override;
  size_t write(const uint8_t* data, size_t n) override;

 private:
  void pump();
  void readMirror();
  void note(bool accepted, const char* name);

  Stream* mirror_ = nullptr;
  std::function<void(bool)> onConnection_;
  const char* secret_ = nullptr;
  const char* rejected_ = nullptr;
  uint32_t seenDisconnections_ = 0;
  uint32_t lastSendMs_ = 0;
  bool wasConnected_ = false;
  bool started_ = false;
  void* ownerTask_ = nullptr;
};
