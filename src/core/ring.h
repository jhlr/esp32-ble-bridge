#pragma once
#include <stddef.h>
#include <stdint.h>

namespace blebridge {

// Fixed-size byte FIFO. Not thread safe: the owner locks around it.
template <size_t Capacity>
class ByteRing {
 public:
  size_t size() const { return size_; }
  size_t free() const { return Capacity - size_; }
  void clear() { head_ = size_ = 0; }

  // All or nothing, so a protocol frame is never cut in half.
  bool push(const uint8_t* data, size_t n) {
    if (n > free()) return false;
    for (size_t i = 0; i < n; i++) buffer_[(head_ + size_ + i) % Capacity] = data[i];
    size_ += n;
    return true;
  }

  size_t pop(uint8_t* out, size_t max) {
    const size_t n = max < size_ ? max : size_;
    for (size_t i = 0; i < n; i++) out[i] = buffer_[(head_ + i) % Capacity];
    head_ = (head_ + n) % Capacity;
    size_ -= n;
    return n;
  }

 private:
  uint8_t buffer_[Capacity] = {};
  size_t head_ = 0;
  size_t size_ = 0;
};

}  // namespace blebridge
