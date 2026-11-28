"""The owner of the device link: connects, reconnects, decodes, correlates replies and flashes."""

from __future__ import annotations

import asyncio
import itertools
import random
import re
import time
from collections.abc import Callable
from dataclasses import asdict, dataclass, field
from pathlib import Path

from . import ota
from .link import Connector, Link, LinkError
from .log import Log
from .protocol import PROTOCOL_VERSION, Channel, Frame, Manifest, ManifestBuilder, StreamDecoder, Text, command_line, parse_param

STOP = "stop"


@dataclass(frozen=True)
class Reply:
    ok: bool
    output: str = ""
    error: str = ""

    def to_json(self) -> dict[str, object]:
        return asdict(self)


@dataclass
class _Pending:
    future: asyncio.Future[Reply]
    output: list[str] = field(default_factory=list)


class Session:
    def __init__(self, connector: Connector, log_path: Path | None = None, retry_delay: float = 1.0) -> None:
        self.log = Log(log_path)
        self.manifest: Manifest | None = None
        self.data: dict[str, object] = {}
        self.data_time: float | None = None
        self.flashing = False
        self._connector = connector
        self._retry_delay = retry_delay
        self._link: Link | None = None
        self._decoder = StreamDecoder()
        self._builder = ManifestBuilder()
        # A random start: a reply left over from an earlier bridge cannot match a new request.
        self._ids = itertools.count(random.randrange(1, 100_000_000))
        self._pending: dict[int, _Pending] = {}
        self._running: int | None = None  # the command whose output is arriving
        self._turn = asyncio.Lock()  # one ordinary command at a time
        self._write = asyncio.Lock()  # lines are never interleaved
        self._ready = asyncio.Event()  # connected and described

    @property
    def connected(self) -> bool:
        return self._link is not None

    async def wait_ready(self, timeout: float) -> bool:
        try:
            async with asyncio.timeout(timeout):
                await self._ready.wait()
        except TimeoutError:
            return False
        return True

    def note(self, message: str) -> None:
        self.log.append(f"\n[bridge {time.strftime('%H:%M:%S')}: {message}]\n")

    async def run(self) -> None:
        """Keeps the link up until cancelled."""
        last_failure = ""
        while True:
            dropped = asyncio.Event()
            try:
                link = await self._connector.connect(dropped.set)
            except LinkError as error:
                if str(error) != last_failure:  # say it once, not on every retry
                    last_failure = str(error)
                    self.note(last_failure)
                await asyncio.sleep(self._retry_delay)
                continue
            last_failure = ""
            try:
                self._decoder = StreamDecoder()
                self._builder = ManifestBuilder()
                await link.subscribe(Channel.UART_TX, self._receive)
                self._link = link
                self.note("connected")
                await self._send_line(b"!hello\n")
                await dropped.wait()
            except LinkError as error:
                self.note(str(error))
            finally:
                self._forget_link()
                try:
                    await link.close()
                except LinkError as error:
                    self.note(str(error))
            self.note("disconnected")
            await asyncio.sleep(self._retry_delay)

    def _forget_link(self) -> None:
        self._link = None
        self._ready.clear()
        self.manifest = None
        self.data, self.data_time = {}, None
        self._running = None
        for pending in self._pending.values():
            if not pending.future.done():
                pending.future.set_result(
                    Reply(False, "".join(pending.output), "disconnected: the command may or may not have run to the end")
                )

    def _receive(self, data: bytes) -> None:
        for event in self._decoder.feed(data):
            if isinstance(event, Text):
                self.log.append(event.text)
                if self._running in self._pending:
                    self._pending[self._running].output.append(event.text)
            else:
                self._frame(event)

    def _frame(self, frame: Frame) -> None:
        body = frame.body
        request = body.get("id")
        if frame.kind == "begin" and isinstance(request, int):
            self._running = request
        elif frame.kind == "done" and isinstance(request, int):
            self._running = None
            pending = self._pending.get(request)
            if pending and not pending.future.done():
                pending.future.set_result(Reply(body.get("ok") is True, "".join(pending.output), str(body.get("error", ""))))
        elif frame.kind == "data" and isinstance(values := body.get("d"), dict):
            self.data.update(values)
            self.data_time = time.time()
        elif frame.kind == "lost":
            self.note(f"the device lost {body.get('bytes')} bytes of output")
        elif frame.kind == "dropped":
            self.note(f"the device dropped {body.get('lines')} input lines (too long, or its queue was full)")
        elif frame.kind == "param" and self.manifest and not self._builder.building:
            self.manifest = self.manifest.with_param(parse_param(body))
        else:
            manifest = self._builder.feed(frame)
            if manifest:
                self.manifest = manifest
                self._ready.set()
                if manifest.protocol != PROTOCOL_VERSION:
                    self.note(f"device speaks protocol {manifest.protocol}, this bridge speaks {PROTOCOL_VERSION}")
                self.note(f"{manifest.name} {manifest.firmware}: {len(manifest.commands)} commands, {len(manifest.params)} parameters")

    async def _send_line(self, line: bytes) -> None:
        async with self._write:
            link = self._link
            if link is None:
                raise LinkError("not connected")
            for i in range(0, len(line), link.payload_size):
                await link.write(Channel.UART_RX, line[i : i + link.payload_size], response=True)

    async def send(self, command: str, timeout: float = 10.0) -> Reply:
        """Runs one command and returns its outcome and exactly the text it printed. "stop" jumps the queue."""
        if command.split()[:1] == [STOP]:
            return await self._request(command, timeout)
        async with self._turn:
            return await self._request(command, timeout)

    async def _request(self, command: str, timeout: float) -> Reply:
        if self.flashing:
            return Reply(False, error="a firmware update is in progress")
        request = next(self._ids)
        try:
            line = command_line(command, request)
        except ValueError as error:
            return Reply(False, error=str(error))
        pending = _Pending(asyncio.get_running_loop().create_future())
        self._pending[request] = pending
        try:
            self.log.append(f"\n>>> {command.strip()}\n")
            async with asyncio.timeout(timeout):
                await self._send_line(line)
                return await asyncio.shield(pending.future)
        except TimeoutError:
            return Reply(False, "".join(pending.output), f"no result after {timeout:g} s; the command may still be running")
        except LinkError as error:
            return Reply(False, error=str(error))
        finally:
            del self._pending[request]

    async def expect(self, pattern: str, timeout: float = 10.0, since: int | None = None) -> tuple[re.Match[str] | None, int]:
        """Waits for a regular expression in the log (from `since`, default: now). Returns the match and the next offset."""
        regex = re.compile(pattern, re.MULTILINE)
        offset = self.log.end if since is None else since
        try:
            async with asyncio.timeout(timeout):
                while True:
                    text = self.log.since(offset)
                    match = regex.search(text)
                    if match:
                        return match, self.log.end - len(text) + match.end()
                    await self.log.changed()
        except TimeoutError:
            return None, self.log.end

    async def flash(
        self,
        image: bytes,
        secret: str,
        progress: Callable[[int, int], None] | None = None,
        pace: float = 0.012,
        timeout: float = 10.0,
    ) -> None:
        if self.flashing:
            raise ota.OtaError("a firmware update is already in progress")
        if self.manifest is None or self._link is None:
            raise ota.OtaError("not connected")
        if not self.manifest.ota:
            raise ota.OtaError("this firmware did not enable OTA")
        self.flashing = True
        self.note(f"flashing {len(image)} bytes")
        try:
            await ota.flash(self._link, image, secret, progress, pace, timeout)
        except (ota.OtaError, LinkError) as error:
            self.note(f"flash failed: {error}")
            raise ota.OtaError(str(error)) from error
        else:
            self.note("flash accepted, the device is restarting")
        finally:
            self.flashing = False
