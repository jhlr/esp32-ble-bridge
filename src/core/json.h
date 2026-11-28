#pragma once
#include <stddef.h>

namespace blebridge {

// Builds one flat JSON object (optionally with one nested object) into a fixed buffer.
// Any overflow makes ok() false; nothing is allocated.
class JsonWriter {
 public:
  static constexpr size_t kCapacity = 320;

  JsonWriter() { open(); }

  JsonWriter& text(const char* key, const char* value);
  JsonWriter& integer(const char* key, long long value);
  JsonWriter& number(const char* key, double value);  // non-finite becomes null
  JsonWriter& boolean(const char* key, bool value);
  JsonWriter& beginObject(const char* key);
  JsonWriter& endObject();

  // Closes the outer object and returns it. Idempotent.
  const char* finish();
  bool ok() const { return ok_; }
  size_t length() const { return length_; }

 private:
  void open();
  void key(const char* name);
  void put(char c);
  void raw(const char* s);
  void quoted(const char* s);

  char buffer_[kCapacity] = {};
  size_t length_ = 0;
  bool first_ = true;
  bool ok_ = true;
  bool closed_ = false;
};

}  // namespace blebridge
