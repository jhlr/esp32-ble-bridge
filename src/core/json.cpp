#include "json.h"

#include <math.h>
#include <stdio.h>

namespace blebridge {

void JsonWriter::open() { put('{'); }

void JsonWriter::put(char c) {
  if (length_ + 1 >= kCapacity) {
    ok_ = false;
    return;
  }
  buffer_[length_++] = c;
  buffer_[length_] = '\0';
}

void JsonWriter::raw(const char* s) {
  while (*s) put(*s++);
}

void JsonWriter::quoted(const char* s) {
  put('"');
  for (; *s; s++) {
    const unsigned char c = static_cast<unsigned char>(*s);
    if (c == '"' || c == '\\') {
      put('\\');
      put(static_cast<char>(c));
    } else if (c < 0x20) {
      char escaped[8];
      snprintf(escaped, sizeof escaped, "\\u%04x", c);
      raw(escaped);
    } else {
      put(static_cast<char>(c));
    }
  }
  put('"');
}

void JsonWriter::key(const char* name) {
  if (!first_) put(',');
  first_ = false;
  quoted(name);
  put(':');
}

JsonWriter& JsonWriter::text(const char* name, const char* value) {
  key(name);
  quoted(value);
  return *this;
}

JsonWriter& JsonWriter::integer(const char* name, long long value) {
  char out[24];
  snprintf(out, sizeof out, "%lld", value);
  key(name);
  raw(out);
  return *this;
}

JsonWriter& JsonWriter::number(const char* name, double value) {
  char out[32];
  if (isfinite(value)) {
    snprintf(out, sizeof out, "%.7g", value);
  } else {
    snprintf(out, sizeof out, "null");
  }
  key(name);
  raw(out);
  return *this;
}

JsonWriter& JsonWriter::boolean(const char* name, bool value) {
  key(name);
  raw(value ? "true" : "false");
  return *this;
}

JsonWriter& JsonWriter::beginObject(const char* name) {
  key(name);
  put('{');
  first_ = true;
  return *this;
}

JsonWriter& JsonWriter::endObject() {
  put('}');
  first_ = false;
  return *this;
}

const char* JsonWriter::finish() {
  if (!closed_) {
    put('}');
    closed_ = true;
  }
  return buffer_;
}

}  // namespace blebridge
