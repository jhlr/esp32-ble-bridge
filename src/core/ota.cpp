#include "ota.h"

namespace blebridge {
namespace {

uint32_t readU32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 | static_cast<uint32_t>(p[3]) << 24;
}

bool equalConstantTime(const uint8_t* a, const uint8_t* b, size_t n) {
  uint8_t difference = 0;
  for (size_t i = 0; i < n; i++) difference |= a[i] ^ b[i];
  return difference == 0;
}

}  // namespace

bool OtaSession::setSecret(const char* secret) {
  const size_t length = strlen(secret);
  if (length < kMinSecret || length > kMaxSecret) return false;
  memcpy(secret_, secret, length + 1);
  secretLength_ = length;
  return true;
}

OtaReply OtaSession::reply(OtaEvent event, uint32_t argument) {
  OtaReply out;
  out.data[0] = static_cast<uint8_t>(event);
  for (int i = 0; i < 4; i++) out.data[1 + i] = static_cast<uint8_t>(argument >> (8 * i));
  out.length = 5;
  return out;
}

void OtaSession::discard() {
  if (active_) platform_.abort();
  active_ = false;
}

OtaReply OtaSession::fail(OtaError error) {
  discard();
  return reply(OtaEvent::Error, static_cast<uint32_t>(error));
}

void OtaSession::abort() {
  Guard guard(mutex_);
  discard();
  nonceValid_ = false;
}

OtaReply OtaSession::control(const uint8_t* data, size_t n, uint32_t nowMs) {
  Guard guard(mutex_);
  if (!enabled() || n < 1 || restartPending_) return fail(OtaError::Protocol);
  switch (static_cast<OtaOp>(data[0])) {
    case OtaOp::Hello: {
      discard();
      platform_.random(nonce_, kNonce);
      nonceValid_ = true;
      OtaReply out;
      out.data[0] = static_cast<uint8_t>(OtaEvent::Nonce);
      memcpy(out.data + 1, nonce_, kNonce);
      out.length = 1 + kNonce;
      return out;
    }
    case OtaOp::Start:
      return start(data, n, nowMs);
    case OtaOp::End:
      return end(nowMs);
    case OtaOp::Abort:
      discard();
      return OtaReply();
  }
  return fail(OtaError::Protocol);
}

// Start: op | size u32 | sha256 | HMAC-SHA256(secret, nonce || size || sha256)
OtaReply OtaSession::start(const uint8_t* data, size_t n, uint32_t nowMs) {
  constexpr size_t kHash = OtaPlatform::kHash;
  if (n != 1 + 4 + kHash + kHash || !nonceValid_) return fail(OtaError::Protocol);
  nonceValid_ = false;
  uint8_t message[kNonce + 4 + kHash];
  memcpy(message, nonce_, kNonce);
  memcpy(message + kNonce, data + 1, 4 + kHash);
  uint8_t mac[kHash];
  if (!platform_.hmacSha256(reinterpret_cast<const uint8_t*>(secret_), secretLength_, message, sizeof message, mac) ||
      !equalConstantTime(mac, data + 5 + kHash, kHash)) {
    return fail(OtaError::Authentication);
  }
  discard();
  size_ = readU32(data + 1);
  if (size_ == 0 || !platform_.begin(size_)) return fail(OtaError::Size);
  memcpy(expected_, data + 5, kHash);
  platform_.hashStart();
  received_ = acknowledged_ = 0;
  lastMs_ = nowMs;
  active_ = true;
  return reply(OtaEvent::Ready, kWindow);
}

OtaReply OtaSession::image(const uint8_t* data, size_t n, uint32_t nowMs) {
  Guard guard(mutex_);
  if (!active_) return OtaReply();
  lastMs_ = nowMs;
  if (n > size_ - received_) return fail(OtaError::Size);
  if (!platform_.write(data, n)) return fail(OtaError::Flash);
  platform_.hashUpdate(data, n);
  received_ += static_cast<uint32_t>(n);
  if (received_ - acknowledged_ < kWindow && received_ != size_) return OtaReply();
  acknowledged_ = received_;
  return reply(OtaEvent::Ack, received_);
}

OtaReply OtaSession::end(uint32_t nowMs) {
  if (!active_ || received_ != size_) return fail(OtaError::Protocol);
  uint8_t hash[OtaPlatform::kHash];
  platform_.hashFinish(hash);
  if (!equalConstantTime(hash, expected_, sizeof hash)) return fail(OtaError::Hash);
  if (!platform_.finish()) return fail(OtaError::Image);
  active_ = false;
  doneMs_ = nowMs;
  restartPending_ = true;
  return reply(OtaEvent::Done, 0);
}

void OtaSession::tick(uint32_t nowMs) {
  Guard guard(mutex_);
  if (active_ && nowMs - lastMs_ > kIdleMs) discard();
}

}  // namespace blebridge
