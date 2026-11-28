"""Wire protocol shared with the firmware (docs/protocol.md). Pure: no I/O."""

from __future__ import annotations

import codecs
import json
from collections.abc import Mapping
from dataclasses import asdict, dataclass, field, replace
from enum import StrEnum

PROTOCOL_VERSION = 1
FRAME_START = "\x1e"
LINE_MAX = 200
_FRAME_MAX = 4096

Scalar = str | int | float | bool | None


class Channel(StrEnum):
    UART_RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"  # host -> device
    UART_TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"  # device -> host
    OTA_CONTROL = "9b2a0002-6f1d-4c6e-8b3a-5d0f2c7e1a00"
    OTA_IMAGE = "9b2a0003-6f1d-4c6e-8b3a-5d0f2c7e1a00"


UART_SERVICE = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"


@dataclass(frozen=True)
class Text:
    text: str


@dataclass(frozen=True)
class Frame:
    body: Mapping[str, object]

    @property
    def kind(self) -> str:
        return str(self.body.get("t", ""))


class StreamDecoder:
    """Splits the notification stream into plain text and protocol frames, across packet boundaries."""

    def __init__(self) -> None:
        self._utf8 = codecs.getincrementaldecoder("utf-8")(errors="replace")
        self._frame: str | None = None

    def feed(self, data: bytes) -> list[Text | Frame]:
        events: list[Text | Frame] = []
        rest = self._utf8.decode(data)
        while rest:
            if self._frame is None:
                text, start, rest = rest.partition(FRAME_START)
                if text:
                    events.append(Text(text))
                if start:
                    self._frame = ""
            else:
                part, end, rest = rest.partition("\n")
                # A frame cut by a reset is abandoned when the next one starts.
                self._frame = (self._frame + part).rsplit(FRAME_START, 1)[-1]
                if end:
                    events.append(self._parse(self._frame))
                    self._frame = None
                elif len(self._frame) > _FRAME_MAX:
                    events.append(Text(self._frame))
                    self._frame = None
        return events

    @staticmethod
    def _parse(raw: str) -> Text | Frame:
        try:
            body = json.loads(raw)
        except (json.JSONDecodeError, RecursionError):
            return Text(raw + "\n")
        return Frame(body) if isinstance(body, dict) else Text(raw + "\n")


@dataclass(frozen=True)
class CommandSpec:
    name: str
    args: str
    help: str
    hazard: bool


@dataclass(frozen=True)
class ParamSpec:
    name: str
    type: str
    value: Scalar
    min: float | None
    max: float | None
    help: str


@dataclass(frozen=True)
class Manifest:
    """What the device says about itself."""

    name: str
    firmware: str
    protocol: int
    ota: bool
    commands: tuple[CommandSpec, ...] = field(default=())
    params: tuple[ParamSpec, ...] = field(default=())

    def with_param(self, param: ParamSpec) -> Manifest:
        return replace(self, params=tuple(param if p.name == param.name else p for p in self.params))

    def to_json(self) -> dict[str, object]:
        return asdict(self)


def _number(value: object) -> float | None:
    return float(value) if isinstance(value, int | float) else None


def parse_param(body: Mapping[str, object]) -> ParamSpec:
    value = body.get("value")
    return ParamSpec(
        name=str(body.get("name", "")),
        type=str(body.get("type", "")),
        value=value if isinstance(value, str | int | float | bool) else None,
        min=_number(body.get("min")),
        max=_number(body.get("max")),
        help=str(body.get("help", "")),
    )


class ManifestBuilder:
    """Collects the answer to "!hello": one info frame, commands, params, then end."""

    def __init__(self) -> None:
        self._draft: Manifest | None = None

    @property
    def building(self) -> bool:
        return self._draft is not None

    def feed(self, frame: Frame) -> Manifest | None:
        body = frame.body
        if frame.kind == "info":
            protocol = body.get("proto")
            self._draft = Manifest(
                name=str(body.get("name", "")),
                firmware=str(body.get("fw", "")),
                protocol=protocol if isinstance(protocol, int) else 0,
                ota=body.get("ota") is True,
            )
        elif self._draft is None:
            return None
        elif frame.kind == "cmd":
            command = CommandSpec(
                str(body.get("name", "")), str(body.get("args", "")), str(body.get("help", "")), body.get("hazard") is True
            )
            self._draft = replace(self._draft, commands=(*self._draft.commands, command))
        elif frame.kind == "param":
            self._draft = replace(self._draft, params=(*self._draft.params, parse_param(body)))
        elif frame.kind == "end":
            done, self._draft = self._draft, None
            return done
        return None


def command_line(command: str, request_id: int) -> bytes:
    """Frames one user command. Rejects anything that would smuggle a second command or protocol syntax."""
    command = command.strip()
    if not command:
        raise ValueError("empty command")
    if any(c in command for c in "\r\n\x00" + FRAME_START):
        raise ValueError("a command is a single line")
    if command[0] in "#!":
        raise ValueError("commands cannot start with '#' or '!'")
    line = f"#{request_id} {command}".encode()
    if len(line) > LINE_MAX:
        raise ValueError(f"command longer than {LINE_MAX} bytes")
    return line + b"\n"
