#pragma once
// Hardware-free heart of the device side: line assembly, command dispatch, live parameters,
// the self-description ("hello") and the outgoing byte queue. See docs/protocol.md.
#include <stddef.h>
#include <stdint.h>

#include "command.h"
#include "json.h"
#include "mutex.h"
#include "ring.h"

namespace blebridge {

constexpr int kProtocolVersion = 1;
constexpr char kFrameStart = '\x1e';  // ASCII record separator: starts a protocol frame inside the text stream

enum class Source : uint8_t { Radio = 0, Wire = 1 };  // BLE link, or a mirrored serial port

class Engine {
 public:
  static constexpr size_t kMaxCommands = 32;
  static constexpr size_t kMaxParams = 32;
  static constexpr size_t kTxSize = 4096;
  static constexpr size_t kRxSize = 1024;
  static constexpr size_t kTxReserve = 768;  // kept free of user text so protocol frames always fit
  static constexpr size_t kRxReserve = 64;   // kept free of ordinary commands so a stop always fits
  static constexpr uint32_t kIdleLineMs = 250;  // apps that send no newline: a quiet line is complete

  explicit Engine(Mutex& mutex) : mutex_(mutex) {}

  // Setup, before the transport starts. They return false on invalid or duplicate names.
  bool setInfo(const char* name, const char* firmware);
  void setOtaAvailable(bool available) { ota_ = available; }
  bool addCommand(const Command& command);
  bool addParam(const char* name, int& value, int min, int max, const char* help);
  bool addParam(const char* name, float& value, float min, float max, const char* help);
  bool addParam(const char* name, bool& value, const char* help);

  // Transport side (any thread).
  void connected();
  void disconnected();
  void receive(Source source, const uint8_t* data, size_t n, uint32_t nowMs);
  size_t nextPacket(uint8_t* out, size_t max);

  // Application side. write() returns how many bytes were queued; the rest is counted as lost.
  size_t write(const uint8_t* data, size_t n);
  size_t textRoom() const;  // bytes of user text that fit right now
  size_t pending() const;   // bytes waiting to be sent
  bool emitData(JsonWriter& data);
  void poll(uint32_t nowMs);  // runs at most one queued command; safe to call from inside a handler

  bool isConnected() const { return connected_; }
  uint32_t disconnections() const { return disconnections_; }
  // True from the moment a "stop" line arrives until the next other command starts.
  bool stopRequested() const { return stopsQueued_ > 0 || stopLatched_; }

 private:
  enum class Type : uint8_t { Int, Float, Bool };
  struct Param {
    const char* name;
    const char* help;
    Type type;
    void* value;
    double min;
    double max;
  };
  struct LineAssembler {
    char line[kLineMax + 1] = {};
    size_t length = 0;
    uint32_t lastMs = 0;
    bool overflow = false;
    bool terminates = false;  // this client ends its lines, so a pause never completes one
  };

  bool addParam(const Param& param);
  size_t roomLocked() const;
  bool nameTaken(const char* name) const;
  void complete(LineAssembler& assembler);  // locked
  bool nextLine(char* out);
  void dispatch(const char* line);
  Result execute(const char* name, const char* rest);
  Result builtinGet(const Args& args);
  Result builtinSet(const Args& args);
  void printHelp();
  void printParam(const Param& param);
  void streamHello();
  bool helloItem(size_t index, JsonWriter& out) const;
  void paramFrame(const Param& param, JsonWriter& out) const;
  bool sendFrame(JsonWriter& frame, size_t keepFree);
  void reportLosses();
  void print(const char* text);

  Mutex& mutex_;
  const char* name_ = "device";
  const char* firmware_ = "";
  bool ota_ = false;
  Command commands_[kMaxCommands];
  size_t commandCount_ = 0;
  Param params_[kMaxParams] = {};
  size_t paramCount_ = 0;
  ByteRing<kTxSize> tx_;
  ByteRing<kRxSize> rx_;
  LineAssembler assemblers_[2];
  volatile bool connected_ = false;
  volatile uint32_t disconnections_ = 0;
  volatile uint32_t stopsQueued_ = 0;
  volatile bool stopLatched_ = false;
  size_t lostBytes_ = 0;
  uint32_t droppedLines_ = 0;
  volatile int helloCursor_ = -1;
  bool dispatching_ = false;
};

}  // namespace blebridge
