#include "command.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace blebridge {

Args::Args(const char* rest) {
  snprintf(rest_, sizeof rest_, "%s", rest);
  memcpy(split_, rest_, sizeof split_);
  char* cursor = split_;
  while (count_ < kMax) {
    while (*cursor == ' ') cursor++;
    if (!*cursor) break;
    tokens_[count_++] = cursor;
    while (*cursor && *cursor != ' ') cursor++;
    if (*cursor) *cursor++ = '\0';
  }
}

bool Args::toInt(size_t i, long& out) const { return parseInt((*this)[i], out); }
bool Args::toFloat(size_t i, float& out) const { return parseFloat((*this)[i], out); }
bool Args::toBool(size_t i, bool& out) const { return parseBool((*this)[i], out); }

bool parseInt(const char* text, long& out) {
  char* end = nullptr;
  errno = 0;
  const long value = strtol(text, &end, 10);
  if (end == text || *end || errno == ERANGE) return false;
  out = value;
  return true;
}

bool parseFloat(const char* text, float& out) {
  char* end = nullptr;
  const float value = strtof(text, &end);
  if (end == text || *end || !isfinite(value)) return false;
  out = value;
  return true;
}

bool parseBool(const char* text, bool& out) {
  if (!strcmp(text, "on") || !strcmp(text, "true") || !strcmp(text, "1")) {
    out = true;
    return true;
  }
  if (!strcmp(text, "off") || !strcmp(text, "false") || !strcmp(text, "0")) {
    out = false;
    return true;
  }
  return false;
}

Result Result::failure(const char* message) {
  Result result;
  result.ok_ = false;
  snprintf(result.error_, sizeof result.error_, "%s", message);
  return result;
}

}  // namespace blebridge
