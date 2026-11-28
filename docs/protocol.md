# Protocol (version 1)

## Console: Nordic UART Service

| | UUID |
|---|---|
| Service | `6E400001-B5A3-F393-E0A9-E50E24DCCA9E` |
| RX (host writes) | `6E400002-...` |
| TX (device notifies) | `6E400003-...` |

Both directions are UTF-8 byte streams; packet boundaries carry no meaning.

### Host to device

One command per line (`\n` or `\r`), at most 200 bytes. For phone apps that send no terminator, a client that has not ended any line in this connection has its text run after 250 ms of silence; once it has sent a terminator, lines are only run when terminated.

```
[#<id> ]<name>[ <arguments>]
```

Without `#<id>`, errors are printed as `error: ...`. With it, the outcome comes back in frames. Two names are special:

- `!hello` asks for the device description. It is answered even while a command runs (provided the command calls `poll()`).
- `stop` outranks the queue: commands received before it that have not started fail with `cancelled by stop`, and `stopRequested()` becomes true as soon as the line arrives.

### Device to host

Free text, interleaved with frames: `0x1E`, one JSON object, `\n`. Text written by the sketch cannot contain `0x1E` (it is replaced by `?`).

| Frame | Meaning |
|---|---|
| `{"t":"info","proto":1,"name":..,"fw":..,"ota":bool}` | Start of the description |
| `{"t":"cmd","name":..,"args":..,"help":..,"hazard":bool}` | One command |
| `{"t":"param","name":..,"type":"int\|float\|bool","value":..,"min":..,"max":..,"help":..}` | One parameter; sent again after `set` |
| `{"t":"end"}` | End of the description |
| `{"t":"begin","id":n}` | Command `n` started; following text is its output |
| `{"t":"done","id":n,"ok":bool,"error":..}` | Command `n` finished |
| `{"t":"data","d":{..}}` | Telemetry sample |
| `{"t":"lost","bytes":n}` | Output discarded because the queue was full |
| `{"t":"dropped","lines":n}` | Input discarded (line too long, or input queue full) |

A frame is queued whole or not at all. Part of the output queue is reserved so that `begin` and `done` fit even when text fills it.

## Firmware update

Service `9B2A0001-6F1D-4C6E-8B3A-5D0F2C7E1A00`, present only when the sketch enables OTA. Control `...0002` (write with response, notify), image `...0003` (write without response). Integers are little-endian.

| Host writes (control) | Device notifies |
|---|---|
| `00` hello | `13` + 16-byte nonce |
| `01` + size u32 + sha256 + HMAC-SHA256(secret, nonce \|\| size \|\| sha256) | `10` + window u32 |
| image bytes, on the image characteristic | `11` + bytes written u32, every window and at the end |
| `02` end | `12` + u32 0, then the device restarts |
| `03` abort | nothing |

Errors: `1F` + reason u32 (1 protocol, 2 authentication, 3 size, 4 flash, 5 hash, 6 image). A nonce authorizes one start attempt. The update is aborted after 10 s without data or when the link drops. While it runs, queued commands are not executed.
