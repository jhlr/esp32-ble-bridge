#pragma once
// Firmware update over BLE, independent of the chip: protocol, authentication and flow control.
// All integers are little-endian. See docs/protocol.md.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "mutex.h"

namespace blebridge {

class OtaPlatform {
 public:
  static constexpr size_t kHash = 32;
  virtual void random(uint8_t* out, size_t n) = 0;
  virtual bool hmacSha256(const uint8_t* key, size_t keyLength, const uint8_t* message, size_t n, uint8_t out[kHash]) = 0;
  virtual bool begin(uint32_t size) = 0;  // false when the image does not fit
  virtual bool write(const uint8_t* data, size_t n) = 0;
  virtual bool finish() = 0;  // validates the image and makes it the boot image
  virtual void abort() = 0;
  virtual void hashStart() = 0;
  virtual void hashUpdate(const uint8_t* data, size_t n) = 0;
  virtual void hashFinish(uint8_t out[kHash]) = 0;

 protected:
  ~OtaPlatform() = default;
};

enum class OtaOp : uint8_t { Hello = 0x00, Start = 0x01, End = 0x02, Abort = 0x03 };
enum class OtaEvent : uint8_t { Ready = 0x10, Ack = 0x11, Done = 0x12, Nonce = 0x13, Error = 0x1F };
enum class OtaError : uint32_t { Protocol = 1, Authentication = 2, Size = 3, Flash = 4, Hash = 5, Image = 6 };

struct OtaReply {
  static constexpr size_t kMax = 17;
  uint8_t data[kMax] = {};
  size_t length = 0;  // 0 = nothing to notify
};

class OtaSession {
 public:
  static constexpr size_t kNonce = 16;
  static constexpr size_t kMinSecret = 16;
  static constexpr size_t kMaxSecret = 64;
  static constexpr uint32_t kWindow = 4096;     // bytes between acknowledgements
  static constexpr uint32_t kIdleMs = 10000;    // silence that aborts an update
  static constexpr uint32_t kRestartMs = 600;   // lets the final notification leave

  OtaSession(OtaPlatform& platform, Mutex& mutex) : platform_(platform), mutex_(mutex) {}

  bool setSecret(const char* secret);  // false when shorter than kMinSecret or too long
  bool enabled() const { return secretLength_ > 0; }

  OtaReply control(const uint8_t* data, size_t n, uint32_t nowMs);
  OtaReply image(const uint8_t* data, size_t n, uint32_t nowMs);
  void tick(uint32_t nowMs);  // aborts an update that went silent
  void abort();

  bool active() const { return active_; }
  bool restartDue(uint32_t nowMs) const { return restartPending_ && nowMs - doneMs_ >= kRestartMs; }

 private:
  OtaReply start(const uint8_t* data, size_t n, uint32_t nowMs);
  OtaReply end(uint32_t nowMs);
  OtaReply fail(OtaError error);
  void discard();  // locked
  static OtaReply reply(OtaEvent event, uint32_t argument);

  OtaPlatform& platform_;
  Mutex& mutex_;
  char secret_[kMaxSecret + 1] = {};
  size_t secretLength_ = 0;
  uint8_t nonce_[kNonce] = {};
  bool nonceValid_ = false;  // each nonce authorizes at most one start
  uint8_t expected_[OtaPlatform::kHash] = {};
  uint32_t size_ = 0;
  uint32_t received_ = 0;
  uint32_t acknowledged_ = 0;
  uint32_t lastMs_ = 0;
  uint32_t doneMs_ = 0;
  volatile bool active_ = false;
  volatile bool restartPending_ = false;
};

}  // namespace blebridge
