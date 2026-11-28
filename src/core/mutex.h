#pragma once
// The core runs on two threads on the device (radio callbacks and loop()). The HAL provides the lock.

namespace blebridge {

class Mutex {
 public:
  virtual void lock() = 0;
  virtual void unlock() = 0;

 protected:
  ~Mutex() = default;
};

class Guard {
 public:
  explicit Guard(Mutex& mutex) : mutex_(mutex) { mutex_.lock(); }
  ~Guard() { mutex_.unlock(); }
  Guard(const Guard&) = delete;
  Guard& operator=(const Guard&) = delete;

 private:
  Mutex& mutex_;
};

}  // namespace blebridge
