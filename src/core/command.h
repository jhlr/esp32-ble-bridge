#pragma once
#include <stddef.h>

#include <functional>

namespace blebridge {

constexpr size_t kLineMax = 200;  // longest command line, without the newline

// The words after the command name.
class Args {
 public:
  static constexpr size_t kMax = 8;

  explicit Args(const char* rest);
  Args(const Args&) = delete;  // the words point into this object
  Args& operator=(const Args&) = delete;

  size_t count() const { return count_; }
  const char* operator[](size_t i) const { return i < count_ ? tokens_[i] : ""; }
  const char* rest() const { return rest_; }  // everything after the name, untouched
  bool toInt(size_t i, long& out) const;
  bool toFloat(size_t i, float& out) const;
  bool toBool(size_t i, bool& out) const;  // on/off, true/false, 1/0

 private:
  char rest_[kLineMax + 1] = {};
  char split_[kLineMax + 1] = {};
  const char* tokens_[kMax] = {};
  size_t count_ = 0;
};

bool parseInt(const char* text, long& out);
bool parseFloat(const char* text, float& out);
bool parseBool(const char* text, bool& out);

// What a command handler returns. The host receives it as the outcome of that command.
class Result {
 public:
  static Result success() { return Result(); }
  static Result failure(const char* message);

  bool ok() const { return ok_; }
  const char* error() const { return error_; }

 private:
  bool ok_ = true;
  char error_[80] = {};
};

using Handler = std::function<Result(const Args&)>;

// The strings are not copied: pass literals (or storage that outlives the bridge).
struct Command {
  const char* name = "";
  const char* args = "";  // usage hint, e.g. "<on|off>"
  const char* help = "";
  bool hazard = false;  // moves hardware or changes something hard to undo
  Handler run;
};

}  // namespace blebridge
