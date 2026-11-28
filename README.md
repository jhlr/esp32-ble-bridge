# esp32-ble-bridge

A wireless console for any ESP32 project, over Bluetooth LE, that people, scripts and AI agents can all use.

The device **describes itself**: you register commands and tunable parameters in the sketch, and the host learns them on connection. There is nothing to configure on the computer and no project-specific code in the bridge.

```
 ESP32 sketch            computer
┌──────────────┐  BLE  ┌──────────────────┐  HTTP (localhost)  ┌─ blebridge CLI
│  BleBridge   │◄─────►│ blebridge serve  │◄───────────────────┼─ MCP server (agents)
└──────────────┘       └──────────────────┘                    └─ your scripts
```

- Commands with arguments, usage text, success or error result, and exactly the output each one printed
- Live parameters (`get` / `set`) with type and range checks
- Telemetry (`key: value`) kept apart from the text log
- `stop` that jumps the queue and interrupts long commands
- Firmware update over BLE, authenticated with HMAC-SHA256 and protected against replay
- Standard Nordic UART Service: phone apps such as nRF Connect or Serial Bluetooth Terminal work too

> **Status:** the firmware core and the host are tested together on a computer, and the library compiles for ESP32 and ESP32-S3. Version 1.0 has **not yet been run on physical hardware**. It is a rewrite of a console used on a competition robot.

## Firmware

PlatformIO (`platformio.ini`):

```ini
lib_deps = https://github.com/jhlr/esp32-ble-bridge.git
board_build.partitions = min_spiffs.csv
```

Requires the Arduino-ESP32 core 3.x (compiled with 3.3.12). On a classic ESP32 the BLE stack does not fit the default partition table, hence `min_spiffs.csv`. Arduino IDE: add the repository as a ZIP library and choose "Minimal SPIFFS".

```cpp
#include <BleBridge.h>

BleBridge ble;
int speed = 40;

void setup() {
  ble.hazard("move", "<mm>", "Drive forward", [](const Args& args) {
    long mm = 0;
    if (!args.toInt(0, mm)) return Result::failure("usage: move <mm>");
    ble.printf("moving %ld mm at %d%%\n", mm, speed);
    return Result::success();
  });
  ble.param("speed", speed, 0, 100, "Speed in percent");
  ble.begin("my-robot", "1.0.0");
}

void loop() {
  ble.poll();
  ble.data().add("battery_v", 7.4f).send();  // rate-limit this in real code
  delay(10);
}
```

See [examples/Basic](examples/Basic/Basic.ino) for OTA, telemetry and an interruptible command.

| Call | Purpose |
|---|---|
| `command(name, args, help, handler)` | Register a command. `hazard(...)` is the same for commands that move hardware |
| `param(name, variable, min, max, help)` | Expose an `int`, `float` or `bool` |
| `begin(deviceName, version)` | Start advertising. `false` if a registration was rejected |
| `poll()` | Run queued commands and send output. Call it often, including inside long handlers |
| `stopRequested()` | `true` from the arrival of `stop` until the next command |
| `print` / `printf` | Text to the host (`mirror(Serial)` copies it to USB and accepts commands from there) |
| `data().add(k, v).send()` | Telemetry sample |
| `onConnection(callback)` | Be told when the host appears or disappears |
| `enableOta(secret)` | Allow firmware updates (16 to 64 characters) |
| `otaActive()` | An update is arriving: keep actuators still |
| `drain(ms)` | Send the queued output now |

`help`, `get`, `set` and `stop` are built in; registering your own `stop` command adds a handler to it (switch motors off there). A disconnection does **not** stop a running command; use `onConnection` or `connected()` if your device must stop when the link drops.

## Host

```bash
uv tool install "git+https://github.com/jhlr/esp32-ble-bridge#subdirectory=python"
```

```bash
blebridge scan
```

```bash
blebridge serve --name my-robot
```

Leave `serve` running (it holds the connection and reconnects by itself) and, in another terminal:

```bash
blebridge info
blebridge send "set speed 55"
blebridge send "move 100"
blebridge stop
blebridge data
blebridge log -f
blebridge expect "arrived" --timeout 30
blebridge console
```

On macOS the terminal application that runs `serve` needs Bluetooth permission. Only one host can be connected to the device at a time. Several devices: one bridge each, with `--port` and `--url`.

## AI agents (MCP)

With the bridge running:

```bash
claude mcp add device -- blebridge mcp
```

Any MCP client works. Tools: `device_info`, `send_command`, `stop`, `read_log`, `wait_for`, `device_data`, `flash_firmware` (only when allowed), plus one `cmd_<name>` tool per command the device declares. Commands registered with `hazard()` are marked destructive, so the client can ask before running them.

## Firmware update over BLE

1. Put a random secret in a file outside version control, for example with `openssl rand -hex 24 > ota.secret`.
2. Give the same value to `enableOta()` in the sketch and flash once over USB.
3. Start the bridge with it: `blebridge serve --name my-robot --ota-secret-file ota.secret` (or `$BLEBRIDGE_OTA_SECRET`).
4. `blebridge flash .pio/build/<env>/firmware.bin`

There is no rollback: a firmware that crashes before `begin()` can only be replaced over USB. Call `begin()` early.

## HTTP API

Bound to `127.0.0.1`. Requests carrying an `Origin` header or a foreign `Host` are refused, and `POST` needs `Content-Type: application/json`, so web pages cannot reach it.

| Request | Body or query |
|---|---|
| `GET /status`, `/info`, `/data` | |
| `GET /log` | `since`, `wait` |
| `POST /send` | `{"command": "move 100", "timeout": 10}` |
| `POST /expect` | `{"pattern": "arrived", "timeout": 30, "since": 0}` |
| `POST /flash` | `{"path": "/absolute/firmware.bin"}` |

## Security

- **The BLE console is open.** There is no pairing or encryption: anyone in radio range can connect while no host is connected, run commands and read output. Do not use it where that matters.
- OTA is authenticated: without the secret no one can install firmware, and a captured exchange cannot be replayed. The image itself travels unencrypted. Use a long random secret, because a captured exchange allows guessing a weak one offline. The secret is stored in the firmware image.
- Any local user or process on the computer can use the HTTP API while the bridge runs, including flashing if you gave it the secret.

## Development

```bash
cd python && uv sync && uv run pytest && uv run mypy && uv run ruff check .
```

```bash
pio run -d test/compile
```

The tests compile `src/core` into a simulator ([test/host/sim.cpp](test/host/sim.cpp), needs a C++17 compiler and OpenSSL headers) and drive it through the Python host, so both ends of the [protocol](docs/protocol.md) are exercised.

## License

MIT
