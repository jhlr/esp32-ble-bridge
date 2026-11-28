// The firmware core running on the host, with stdin/stdout standing in for the radio.
//   in:  C | D | W <rx|ctl|img> <hex>
//   out: N <tx|ctl> <hex> | R <bytes> (restart after an update)
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <poll.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "core/engine.h"
#include "core/ota.h"

using namespace blebridge;

namespace {

constexpr size_t kPayload = 41;  // small, so that frames and lines are split across packets

class NoThreads : public Mutex {
  void lock() override {}
  void unlock() override {}
};

class HostOta : public OtaPlatform {
 public:
  static constexpr uint32_t kPartition = 200000;
  void random(uint8_t* out, size_t n) override { RAND_bytes(out, static_cast<int>(n)); }
  bool hmacSha256(const uint8_t* key, size_t keyLength, const uint8_t* message, size_t n, uint8_t out[kHash]) override {
    unsigned int length = 0;
    return HMAC(EVP_sha256(), key, static_cast<int>(keyLength), message, n, out, &length) != nullptr;
  }
  bool begin(uint32_t size) override {
    image_.clear();
    return size <= kPartition;
  }
  bool write(const uint8_t* data, size_t n) override {
    image_.insert(image_.end(), data, data + n);
    return true;
  }
  bool finish() override { return true; }
  void abort() override { image_.clear(); }
  void hashStart() override { EVP_DigestInit_ex(sha_, EVP_sha256(), nullptr); }
  void hashUpdate(const uint8_t* data, size_t n) override { EVP_DigestUpdate(sha_, data, n); }
  void hashFinish(uint8_t out[kHash]) override { EVP_DigestFinal_ex(sha_, out, nullptr); }
  size_t size() const { return image_.size(); }
  ~HostOta() { EVP_MD_CTX_free(sha_); }

 private:
  std::vector<uint8_t> image_;
  EVP_MD_CTX* sha_ = EVP_MD_CTX_new();
};

NoThreads mutex;
Engine engine(mutex);
HostOta platform;
OtaSession ota(platform, mutex);

uint32_t millis() {
  using namespace std::chrono;
  static const auto start = steady_clock::now();
  return static_cast<uint32_t>(duration_cast<milliseconds>(steady_clock::now() - start).count());
}

void emit(const char* channel, const uint8_t* data, size_t n) {
  printf("N %s ", channel);
  for (size_t i = 0; i < n; i++) printf("%02x", data[i]);
  printf("\n");
}

void say(const std::string& text) { engine.write(reinterpret_cast<const uint8_t*>(text.data()), text.size()); }

void handle(const std::string& line) {
  if (line == "C") return engine.connected();
  if (line == "D") {
    engine.disconnected();
    return ota.abort();
  }
  if (line.size() < 6 || line[0] != 'W') return;
  const size_t space = line.find(' ', 2);
  const std::string channel = line.substr(2, space - 2);
  std::vector<uint8_t> data;
  for (size_t i = space + 1; i + 1 < line.size(); i += 2) data.push_back(static_cast<uint8_t>(std::stoi(line.substr(i, 2), nullptr, 16)));
  if (channel == "rx") return engine.receive(Source::Radio, data.data(), data.size(), millis());
  const OtaReply reply = channel == "ctl" ? ota.control(data.data(), data.size(), millis()) : ota.image(data.data(), data.size(), millis());
  if (reply.length) emit("ctl", reply.data, reply.length);
}

// stdin is read unbuffered so that poll() sees everything that is pending.
bool readInput(int waitMs) {
  static std::string buffer;
  pollfd fd{STDIN_FILENO, POLLIN, 0};
  while (poll(&fd, 1, waitMs) > 0) {
    char chunk[4096];
    const ssize_t n = read(STDIN_FILENO, chunk, sizeof chunk);
    if (n <= 0) return false;
    buffer.append(chunk, static_cast<size_t>(n));
    size_t end;
    while ((end = buffer.find('\n')) != std::string::npos) {
      handle(buffer.substr(0, end));
      buffer.erase(0, end + 1);
    }
    waitMs = 0;
  }
  return true;
}

void pump() {
  uint8_t packet[kPayload];
  size_t n;
  while ((n = engine.nextPacket(packet, sizeof packet)) > 0) emit("tx", packet, n);
  fflush(stdout);
}

// What ble.poll() does inside a long handler.
void service() {
  readInput(1);
  engine.poll(millis());
  pump();
}

int speed = 10;
float gain = 1.5f;
bool armed = false;

void describe() {
  engine.setInfo("sim", "9.9");
  engine.addCommand({"echo", "<text>", "Print the text back", false, [](const Args& args) {
                       say(std::string(args.rest()) + "\n");
                       return Result::success();
                     }});
  engine.addCommand({"move", "<mm>", "Drive forward", true, [](const Args& args) {
                       long mm = 0;
                       if (!args.toInt(0, mm)) return Result::failure("usage: move <mm>");
                       say("moved " + std::to_string(mm) + "\n");
                       return Result::success();
                     }});
  engine.addCommand({"count", "<n>", "Count slowly", false, [](const Args& args) {
                       long n = 0;
                       if (!args.toInt(0, n)) return Result::failure("usage: count <n>");
                       for (long i = 1; i <= n; i++) {
                         say(std::to_string(i) + "\n");
                         for (int wait = 0; wait < 10; wait++) {
                           service();
                           if (engine.stopRequested()) return Result::failure("stopped");
                         }
                       }
                       return Result::success();
                     }});
  engine.addCommand({"spam", "", "Print more than the queue holds", false, [](const Args&) {
                       for (int i = 0; i < 400; i++) say("0123456789012345678901234567890123456789\n");
                       return Result::success();
                     }});
  engine.addCommand({"report", "", "Send a telemetry sample", false, [](const Args&) {
                       JsonWriter data;
                       data.text("t", "data").beginObject("d").integer("distance", 42).text("state", "ok \"quoted\" é").endObject();
                       engine.emitData(data);
                       return Result::success();
                     }});
  engine.addParam("speed", speed, 0, 100, "Speed in percent");
  engine.addParam("gain", gain, 0.0f, 10.0f, "Controller gain");
  engine.addParam("armed", armed, "Safety switch");
}

}  // namespace

int main(int argc, char** argv) {
  describe();
  if (argc > 1) {
    if (!ota.setSecret(argv[1])) return 2;
    engine.setOtaAvailable(true);
  }
  while (readInput(2)) {
    ota.tick(millis());
    if (!ota.active()) engine.poll(millis());
    pump();
    if (ota.restartDue(millis())) {
      printf("R %zu\n", platform.size());
      fflush(stdout);
      return 0;
    }
  }
  return 0;
}
