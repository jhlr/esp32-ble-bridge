// The only file that touches hardware: Nordic UART Service and OTA service on the ESP32 BLE stack.
#include "BleBridge.h"

#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <Update.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>
#if defined(CONFIG_BLUEDROID_ENABLED)
#include <BLE2902.h>  // NimBLE adds the notification descriptor by itself
#endif

#include "core/ota.h"

using blebridge::Engine;
using blebridge::OtaPlatform;
using blebridge::OtaReply;
using blebridge::OtaSession;
using blebridge::Source;

namespace {

constexpr const char* kUartService = "6E400001-B5A3-F393-E0A9-E50E24DCCA9E";  // Nordic UART Service
constexpr const char* kUartRx = "6E400002-B5A3-F393-E0A9-E50E24DCCA9E";       // host writes
constexpr const char* kUartTx = "6E400003-B5A3-F393-E0A9-E50E24DCCA9E";       // device notifies
constexpr const char* kOtaService = "9B2A0001-6F1D-4C6E-8B3A-5D0F2C7E1A00";
constexpr const char* kOtaControl = "9B2A0002-6F1D-4C6E-8B3A-5D0F2C7E1A00";
constexpr const char* kOtaImage = "9B2A0003-6F1D-4C6E-8B3A-5D0F2C7E1A00";

constexpr uint16_t kMtu = 247;
constexpr size_t kPacketMax = kMtu - 3;
constexpr uint32_t kSendIntervalMs = 8;      // notifications faster than this get dropped by the stack
constexpr uint32_t kBackpressureMs = 500;    // longest a write() from loop() waits for room

class RtosMutex : public blebridge::Mutex {
 public:
  RtosMutex() : handle_(xSemaphoreCreateMutexStatic(&storage_)) {}
  void lock() override { xSemaphoreTake(handle_, portMAX_DELAY); }
  void unlock() override { xSemaphoreGive(handle_); }

 private:
  StaticSemaphore_t storage_;
  SemaphoreHandle_t handle_;
};

class Esp32Ota : public OtaPlatform {
 public:
  void random(uint8_t* out, size_t n) override { esp_fill_random(out, n); }
  bool hmacSha256(const uint8_t* key, size_t keyLength, const uint8_t* message, size_t n, uint8_t out[kHash]) override {
    return mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, keyLength, message, n, out) == 0;
  }
  bool begin(uint32_t size) override { return Update.begin(size); }
  bool write(const uint8_t* data, size_t n) override { return Update.write(const_cast<uint8_t*>(data), n) == n; }
  bool finish() override { return Update.end(); }
  void abort() override { Update.abort(); }
  void hashStart() override {
    mbedtls_sha256_free(&sha_);
    mbedtls_sha256_init(&sha_);
    mbedtls_sha256_starts(&sha_, 0);
  }
  void hashUpdate(const uint8_t* data, size_t n) override { mbedtls_sha256_update(&sha_, data, n); }
  void hashFinish(uint8_t out[kHash]) override { mbedtls_sha256_finish(&sha_, out); }

 private:
  mbedtls_sha256_context sha_ = {};
};

RtosMutex engineMutex;
RtosMutex otaMutex;
Engine engine(engineMutex);
Esp32Ota otaPlatform;
OtaSession ota(otaPlatform, otaMutex);

BLEServer* server = nullptr;
BLECharacteristic* uartTx = nullptr;
BLECharacteristic* otaControl = nullptr;

void notify(const OtaReply& reply) {
  if (reply.length == 0) return;
  otaControl->setValue(const_cast<uint8_t*>(reply.data), reply.length);
  otaControl->notify();
}

class ServerEvents : public BLEServerCallbacks {
  void onConnect(BLEServer*) override { engine.connected(); }
  void onDisconnect(BLEServer*) override {
    engine.disconnected();
    ota.abort();
    BLEDevice::startAdvertising();
  }
};

class UartEvents : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override { engine.receive(Source::Radio, c->getData(), c->getLength(), millis()); }
};

class OtaControlEvents : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override { notify(ota.control(c->getData(), c->getLength(), millis())); }
};

class OtaImageEvents : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override { notify(ota.image(c->getData(), c->getLength(), millis())); }
};

ServerEvents serverEvents;
UartEvents uartEvents;
OtaControlEvents otaControlEvents;
OtaImageEvents otaImageEvents;

BLECharacteristic* characteristic(BLEService* service, const char* uuid, uint32_t properties, BLECharacteristicCallbacks* events) {
  BLECharacteristic* c = service->createCharacteristic(uuid, properties);
#if defined(CONFIG_BLUEDROID_ENABLED)
  if (properties & BLECharacteristic::PROPERTY_NOTIFY) c->addDescriptor(new BLE2902());
#endif
  if (events) c->setCallbacks(events);
  return c;
}

}  // namespace

BleData::BleData(Engine& target) : engine_(target) { json_.text("t", "data").beginObject("d"); }
BleData& BleData::add(const char* key, int value) { json_.integer(key, value); return *this; }
BleData& BleData::add(const char* key, unsigned int value) { json_.integer(key, value); return *this; }
BleData& BleData::add(const char* key, long value) { json_.integer(key, value); return *this; }
BleData& BleData::add(const char* key, unsigned long value) { json_.integer(key, value); return *this; }
BleData& BleData::add(const char* key, float value) { json_.number(key, value); return *this; }
BleData& BleData::add(const char* key, double value) { json_.number(key, value); return *this; }
BleData& BleData::add(const char* key, bool value) { json_.boolean(key, value); return *this; }
BleData& BleData::add(const char* key, const char* value) { json_.text(key, value); return *this; }
bool BleData::send() {
  json_.endObject();
  return engine_.emitData(json_);
}

BleBridge::BleBridge() = default;

void BleBridge::note(bool accepted, const char* name) {
  if (accepted) return;
  if (!rejected_) rejected_ = name;
  if (mirror_) mirror_->printf("[ble-bridge] rejected: %s\n", name);
}

BleBridge& BleBridge::command(const char* name, const char* args, const char* help, blebridge::Handler run) {
  note(engine.addCommand({name, args, help, false, run}), name);
  return *this;
}

BleBridge& BleBridge::hazard(const char* name, const char* args, const char* help, blebridge::Handler run) {
  note(engine.addCommand({name, args, help, true, run}), name);
  return *this;
}

BleBridge& BleBridge::param(const char* name, int& value, int min, int max, const char* help) {
  note(engine.addParam(name, value, min, max, help), name);
  return *this;
}

BleBridge& BleBridge::param(const char* name, float& value, float min, float max, const char* help) {
  note(engine.addParam(name, value, min, max, help), name);
  return *this;
}

BleBridge& BleBridge::param(const char* name, bool& value, const char* help) {
  note(engine.addParam(name, value, help), name);
  return *this;
}

void BleBridge::mirror(Stream& serial) { mirror_ = &serial; }
void BleBridge::enableOta(const char* secret) { secret_ = secret; }
void BleBridge::onConnection(std::function<void(bool)> callback) { onConnection_ = callback; }

bool BleBridge::begin(const char* deviceName, const char* firmwareVersion) {
  if (started_) return false;
  note(engine.setInfo(deviceName, firmwareVersion), "device name or version");
  if (secret_) note(ota.setSecret(secret_), "OTA secret (16 to 64 characters)");
  engine.setOtaAvailable(ota.enabled());

  BLEDevice::init(deviceName);
  BLEDevice::setMTU(kMtu);
  server = BLEDevice::createServer();
  server->setCallbacks(&serverEvents);

  BLEService* uart = server->createService(kUartService);
  uartTx = characteristic(uart, kUartTx, BLECharacteristic::PROPERTY_NOTIFY, nullptr);
  characteristic(uart, kUartRx, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR, &uartEvents);
  uart->start();

  if (ota.enabled()) {
    BLEService* update = server->createService(kOtaService);
    otaControl = characteristic(update, kOtaControl, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_NOTIFY, &otaControlEvents);
    characteristic(update, kOtaImage, BLECharacteristic::PROPERTY_WRITE_NR, &otaImageEvents);
    update->start();
  }

  BLEAdvertising* advertising = BLEDevice::getAdvertising();
  advertising->addServiceUUID(kUartService);
  advertising->setScanResponse(true);
  BLEDevice::startAdvertising();
  started_ = true;
  ownerTask_ = xTaskGetCurrentTaskHandle();

  return rejected_ == nullptr;
}

void BleBridge::pump() {
  if (!started_ || !engine.isConnected() || engine.pending() == 0) return;
  const uint32_t now = millis();
  if (now - lastSendMs_ < kSendIntervalMs) return;
  const uint16_t mtu = server->getPeerMTU(server->getConnId());
  size_t limit = mtu > 23 ? mtu - 3 : 20;
  if (limit > kPacketMax) limit = kPacketMax;
  uint8_t packet[kPacketMax];
  const size_t n = engine.nextPacket(packet, limit);
  if (n == 0) return;
  uartTx->setValue(packet, n);
  uartTx->notify();
  lastSendMs_ = now;
}

void BleBridge::readMirror() {
  if (!mirror_) return;
  uint8_t chunk[64];
  size_t n = 0;
  while (n < sizeof chunk && mirror_->available() > 0) chunk[n++] = static_cast<uint8_t>(mirror_->read());
  if (n > 0) engine.receive(Source::Wire, chunk, n, millis());
}

void BleBridge::poll() {
  if (!started_) return;
  ownerTask_ = xTaskGetCurrentTaskHandle();
  const uint32_t drops = engine.disconnections();
  const bool now = engine.isConnected();
  if (onConnection_) {
    if (drops != seenDisconnections_ && wasConnected_) {  // a drop is reported even if the host is already back
      wasConnected_ = false;
      onConnection_(false);
    }
    if (now && !wasConnected_) {
      wasConnected_ = true;
      onConnection_(true);
    }
  }
  seenDisconnections_ = drops;

  readMirror();
  ota.tick(millis());
  if (ota.restartDue(millis())) ESP.restart();
  if (!ota.active()) engine.poll(millis());
  pump();
}

bool BleBridge::connected() const { return engine.isConnected(); }
bool BleBridge::otaActive() const { return ota.active(); }
bool BleBridge::stopRequested() const { return engine.stopRequested(); }

bool BleBridge::drain(uint32_t timeoutMs) {
  const uint32_t start = millis();
  while (engine.isConnected() && engine.pending() > 0) {
    if (millis() - start >= timeoutMs) return false;
    pump();
    delay(1);
  }
  return true;
}

void BleBridge::flush() { drain(1000); }

BleData BleBridge::data() { return BleData(engine); }

size_t BleBridge::write(uint8_t byte) { return write(&byte, 1); }

size_t BleBridge::write(const uint8_t* data, size_t n) {
  if (mirror_) mirror_->write(data, n);
  // From loop() or a handler, wait for the queue to drain instead of losing output.
  const bool mayWait = started_ && xTaskGetCurrentTaskHandle() == ownerTask_;
  const uint32_t start = millis();
  size_t sent = 0;
  while (sent < n) {
    size_t chunk = n - sent < 128 ? n - sent : 128;
    while (mayWait && engine.isConnected() && engine.textRoom() < chunk && millis() - start < kBackpressureMs) {
      pump();
      delay(1);
    }
    engine.write(data + sent, chunk);  // what still does not fit is counted and reported to the host
    sent += chunk;
  }
  return n;
}
