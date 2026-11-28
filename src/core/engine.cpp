#include "engine.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

namespace blebridge {
namespace {

constexpr const char* kStop = "stop";
constexpr const char* kHello = "!hello";

bool validName(const char* name) {
  if (!name || !*name || strlen(name) > 32) return false;
  for (const char* p = name; *p; p++) {
    if (!isalnum(static_cast<unsigned char>(*p)) && *p != '_' && *p != '-') return false;
  }
  return true;
}

// Splits "#12 name rest" into id (-1 when absent), name and rest.
struct Request {
  long long id = -1;
  char name[kLineMax + 1] = {};
  const char* rest = "";
};

Request parse(const char* line) {
  Request request;
  while (*line == ' ') line++;
  if (*line == '#' && isdigit(static_cast<unsigned char>(line[1]))) {
    request.id = 0;
    for (line++; isdigit(static_cast<unsigned char>(*line)); line++) request.id = (request.id * 10 + (*line - '0')) % 1000000000;
    while (*line == ' ') line++;
  }
  size_t n = 0;
  while (*line && *line != ' ' && n < kLineMax) request.name[n++] = *line++;
  while (*line == ' ') line++;
  request.rest = line;
  return request;
}

bool isStop(const char* line) { return strcmp(parse(line).name, kStop) == 0; }

}  // namespace

bool Engine::setInfo(const char* name, const char* firmware) {
  name_ = name;
  firmware_ = firmware;
  JsonWriter probe;
  helloItem(0, probe);
  probe.finish();
  return probe.ok();
}

bool Engine::nameTaken(const char* name) const {
  if (!strcmp(name, "help") || !strcmp(name, "get") || !strcmp(name, "set")) return true;
  for (size_t i = 0; i < commandCount_; i++) {
    if (!strcmp(commands_[i].name, name)) return true;
  }
  return false;
}

bool Engine::addCommand(const Command& command) {
  if (commandCount_ == kMaxCommands || !command.run || !validName(command.name) || nameTaken(command.name)) return false;
  commands_[commandCount_] = command;
  commandCount_++;  // helloItem() reads the slot only when it is counted
  JsonWriter frame;
  helloItem(commandCount_, frame);
  frame.finish();
  if (!frame.ok()) commandCount_--;
  return frame.ok();
}

bool Engine::addParam(const Param& param) {
  if (paramCount_ == kMaxParams || !validName(param.name) || param.min > param.max) return false;
  for (size_t i = 0; i < paramCount_; i++) {
    if (!strcmp(params_[i].name, param.name)) return false;
  }
  params_[paramCount_] = param;
  JsonWriter frame;
  paramFrame(params_[paramCount_], frame);
  frame.finish();
  if (!frame.ok()) return false;
  paramCount_++;
  return true;
}

bool Engine::addParam(const char* name, int& value, int min, int max, const char* help) {
  return addParam(Param{name, help, Type::Int, &value, static_cast<double>(min), static_cast<double>(max)});
}

bool Engine::addParam(const char* name, float& value, float min, float max, const char* help) {
  return addParam(Param{name, help, Type::Float, &value, min, max});
}

bool Engine::addParam(const char* name, bool& value, const char* help) {
  return addParam(Param{name, help, Type::Bool, &value, 0, 1});
}

void Engine::connected() {
  Guard guard(mutex_);
  tx_.clear();
  lostBytes_ = 0;
  droppedLines_ = 0;
  helloCursor_ = -1;
  connected_ = true;
}

void Engine::disconnected() {
  Guard guard(mutex_);
  connected_ = false;
  disconnections_ = disconnections_ + 1;
  tx_.clear();
  rx_.clear();
  assemblers_[static_cast<int>(Source::Radio)] = LineAssembler();
  stopsQueued_ = 0;
  helloCursor_ = -1;
}

void Engine::receive(Source source, const uint8_t* data, size_t n, uint32_t nowMs) {
  Guard guard(mutex_);
  LineAssembler& assembler = assemblers_[static_cast<int>(source)];
  for (size_t i = 0; i < n; i++) {
    const char c = static_cast<char>(data[i]);
    if (c == '\n' || c == '\r') {
      assembler.terminates = true;
      complete(assembler);
    } else if (assembler.length < kLineMax) {
      if (c != '\0') assembler.line[assembler.length++] = c;
    } else {
      assembler.overflow = true;
    }
  }
  assembler.lastMs = nowMs;
}

void Engine::complete(LineAssembler& assembler) {
  const size_t length = assembler.length;
  const bool overflow = assembler.overflow;
  assembler.line[length] = '\0';
  assembler.length = 0;
  assembler.overflow = false;
  if (overflow) {
    droppedLines_++;
    return;
  }
  if (length == 0) return;
  if (!strcmp(parse(assembler.line).name, kHello)) {  // answered even while a command is running
    helloCursor_ = 0;
    return;
  }
  const bool stop = isStop(assembler.line);
  const size_t needed = length + 1;
  if (rx_.free() < needed + (stop ? 0 : kRxReserve)) {
    droppedLines_++;
    if (stop) stopLatched_ = true;  // still interrupts; only repeated stops can fill the reserve
    return;
  }
  rx_.push(reinterpret_cast<const uint8_t*>(assembler.line), needed);
  if (stop) stopsQueued_ = stopsQueued_ + 1;
}

bool Engine::nextLine(char* out) {
  Guard guard(mutex_);
  size_t n = 0;
  uint8_t byte = 0;
  while (rx_.pop(&byte, 1) == 1) {
    out[n] = static_cast<char>(byte);
    if (byte == 0) return true;
    if (n < kLineMax) n++;
  }
  return false;
}

size_t Engine::nextPacket(uint8_t* out, size_t max) {
  Guard guard(mutex_);
  return tx_.pop(out, max);
}

size_t Engine::roomLocked() const { return tx_.free() > kTxReserve ? tx_.free() - kTxReserve : 0; }

size_t Engine::textRoom() const {
  Guard guard(mutex_);
  return roomLocked();
}

size_t Engine::pending() const {
  Guard guard(mutex_);
  return tx_.size();
}

size_t Engine::write(const uint8_t* data, size_t n) {
  Guard guard(mutex_);
  if (!connected_) return n;  // nobody listening
  const size_t room = roomLocked();
  const size_t accepted = n < room ? n : room;
  for (size_t i = 0; i < accepted; i++) {
    const uint8_t byte = data[i] == static_cast<uint8_t>(kFrameStart) ? '?' : data[i];  // text cannot forge frames
    tx_.push(&byte, 1);
  }
  lostBytes_ += n - accepted;
  return accepted;
}

void Engine::print(const char* text) { write(reinterpret_cast<const uint8_t*>(text), strlen(text)); }

bool Engine::sendFrame(JsonWriter& frame, size_t keepFree) {
  const char* body = frame.finish();
  if (!frame.ok()) return false;
  Guard guard(mutex_);
  if (!connected_ || tx_.free() < frame.length() + 2 + keepFree) return false;
  const uint8_t start = kFrameStart, end = '\n';
  tx_.push(&start, 1);
  tx_.push(reinterpret_cast<const uint8_t*>(body), frame.length());
  tx_.push(&end, 1);
  return true;
}

bool Engine::emitData(JsonWriter& data) { return sendFrame(data, kTxReserve); }

void Engine::reportLosses() {
  size_t lost = 0;
  uint32_t dropped = 0;
  {
    Guard guard(mutex_);
    lost = lostBytes_;
    dropped = droppedLines_;
  }
  if (lost > 0 && textRoom() > 0) {
    JsonWriter frame;
    frame.text("t", "lost").integer("bytes", static_cast<long long>(lost));
    if (sendFrame(frame, 0)) {
      Guard guard(mutex_);
      lostBytes_ -= lost;
    }
  }
  if (dropped > 0 && textRoom() > 0) {
    JsonWriter frame;
    frame.text("t", "dropped").integer("lines", dropped);
    if (sendFrame(frame, 0)) {
      Guard guard(mutex_);
      droppedLines_ -= dropped;
    }
  }
}

void Engine::paramFrame(const Param& param, JsonWriter& out) const {
  out.text("t", "param").text("name", param.name);
  switch (param.type) {
    case Type::Int:
      out.text("type", "int").integer("value", *static_cast<int*>(param.value));
      out.integer("min", static_cast<long long>(param.min)).integer("max", static_cast<long long>(param.max));
      break;
    case Type::Float:
      out.text("type", "float").number("value", *static_cast<float*>(param.value));
      out.number("min", param.min).number("max", param.max);
      break;
    case Type::Bool:
      out.text("type", "bool").boolean("value", *static_cast<bool*>(param.value));
      break;
  }
  out.text("help", param.help);
}

// Item 0 is the device, then one per command, one per parameter, then "end".
bool Engine::helloItem(size_t index, JsonWriter& out) const {
  if (index == 0) {
    out.text("t", "info").integer("proto", kProtocolVersion).text("name", name_).text("fw", firmware_).boolean("ota", ota_);
    return true;
  }
  index--;
  if (index < commandCount_) {
    const Command& command = commands_[index];
    out.text("t", "cmd").text("name", command.name).text("args", command.args).text("help", command.help).boolean("hazard", command.hazard);
    return true;
  }
  index -= commandCount_;
  if (index < paramCount_) {
    paramFrame(params_[index], out);
    return true;
  }
  if (index == paramCount_) {
    out.text("t", "end");
    return true;
  }
  return false;
}

void Engine::streamHello() {
  for (int item = helloCursor_; item >= 0; item = helloCursor_) {
    JsonWriter frame;
    const bool exists = helloItem(static_cast<size_t>(item), frame);
    if (exists && !sendFrame(frame, kTxReserve)) return;  // queue full: continue on a later poll
    Guard guard(mutex_);
    if (helloCursor_ == item) helloCursor_ = exists ? item + 1 : -1;  // a new "!hello" restarts instead
  }
}

void Engine::printParam(const Param& param) {
  char line[80];
  switch (param.type) {
    case Type::Int:
      snprintf(line, sizeof line, "%s=%d\n", param.name, *static_cast<int*>(param.value));
      break;
    case Type::Float:
      snprintf(line, sizeof line, "%s=%.7g\n", param.name, static_cast<double>(*static_cast<float*>(param.value)));
      break;
    case Type::Bool:
      snprintf(line, sizeof line, "%s=%s\n", param.name, *static_cast<bool*>(param.value) ? "on" : "off");
      break;
  }
  print(line);
}

void Engine::printHelp() {
  char line[160];
  for (size_t i = 0; i < commandCount_; i++) {
    snprintf(line, sizeof line, "%s %s - %s\n", commands_[i].name, commands_[i].args, commands_[i].help);
    print(line);
  }
  print("help | get [name] | set <name> <value> | stop\n");
}

Result Engine::builtinGet(const Args& args) {
  bool found = false;
  for (size_t i = 0; i < paramCount_; i++) {
    if (args.count() && strcmp(args[0], params_[i].name)) continue;
    printParam(params_[i]);
    found = true;
  }
  return found || !args.count() ? Result::success() : Result::failure("unknown parameter");
}

Result Engine::builtinSet(const Args& args) {
  if (args.count() != 2) return Result::failure("usage: set <name> <value>");
  for (size_t i = 0; i < paramCount_; i++) {
    Param& param = params_[i];
    if (strcmp(args[0], param.name)) continue;
    long integer = 0;
    float real = 0;
    bool flag = false;
    switch (param.type) {
      case Type::Int:
        if (!args.toInt(1, integer)) return Result::failure("expected an integer");
        if (integer < param.min || integer > param.max) return Result::failure("out of range");
        *static_cast<int*>(param.value) = static_cast<int>(integer);
        break;
      case Type::Float:
        if (!args.toFloat(1, real)) return Result::failure("expected a number");
        if (real < static_cast<float>(param.min) || real > static_cast<float>(param.max)) return Result::failure("out of range");
        *static_cast<float*>(param.value) = real;
        break;
      case Type::Bool:
        if (!args.toBool(1, flag)) return Result::failure("expected on or off");
        *static_cast<bool*>(param.value) = flag;
        break;
    }
    printParam(param);
    JsonWriter frame;
    paramFrame(param, frame);
    sendFrame(frame, 0);  // keeps the host's copy of the value current
    return Result::success();
  }
  return Result::failure("unknown parameter");
}

Result Engine::execute(const char* name, const char* rest) {
  for (size_t i = 0; i < commandCount_; i++) {
    if (!strcmp(commands_[i].name, name)) return commands_[i].run(Args(rest));
  }
  if (!strcmp(name, kStop)) return Result::success();
  if (!strcmp(name, "help")) {
    printHelp();
    return Result::success();
  }
  if (!strcmp(name, "get")) return builtinGet(Args(rest));
  if (!strcmp(name, "set")) return builtinSet(Args(rest));
  return Result::failure("unknown command (try: help)");
}

void Engine::dispatch(const char* line) {
  const Request request = parse(line);
  const bool stop = !strcmp(request.name, kStop);
  bool cancelled = false;
  {
    Guard guard(mutex_);
    if (stop) {
      if (stopsQueued_ > 0) stopsQueued_ = stopsQueued_ - 1;
      stopLatched_ = true;
    } else if (stopsQueued_ > 0) {
      cancelled = true;  // queued before a stop that is still waiting its turn
    } else {
      stopLatched_ = false;
    }
  }
  if (request.id >= 0) {
    JsonWriter begin;
    begin.text("t", "begin").integer("id", request.id);
    sendFrame(begin, 0);
  }
  const Result result = cancelled ? Result::failure("cancelled by stop") : execute(request.name, request.rest);
  if (request.id >= 0) {
    JsonWriter done;
    done.text("t", "done").integer("id", request.id).boolean("ok", result.ok());
    if (!result.ok()) done.text("error", result.error());
    sendFrame(done, 0);
  } else if (!result.ok()) {
    char message[120];
    snprintf(message, sizeof message, "error: %s\n", result.error());
    print(message);
  }
}

void Engine::poll(uint32_t nowMs) {
  {
    Guard guard(mutex_);
    for (LineAssembler& assembler : assemblers_) {
      if (!assembler.terminates && assembler.length > 0 && nowMs - assembler.lastMs >= kIdleLineMs) complete(assembler);
    }
  }
  reportLosses();
  streamHello();
  if (dispatching_) return;  // called from inside a handler: only housekeeping
  // Wait for room, so that the "begin" and "done" of the next command cannot be lost.
  if (connected_ && kTxSize - pending() < kTxReserve * 3 / 4) return;
  char line[kLineMax + 1];
  if (!nextLine(line)) return;
  dispatching_ = true;
  dispatch(line);
  dispatching_ = false;
}

}  // namespace blebridge
