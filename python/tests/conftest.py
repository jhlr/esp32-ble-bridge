from __future__ import annotations

import asyncio
import os
import shutil
import subprocess
from collections.abc import AsyncIterator, Callable
from pathlib import Path

import pytest

from ble_bridge.link import Link, LinkError, OnBytes
from ble_bridge.protocol import Channel
from ble_bridge.session import Session

ROOT = Path(__file__).resolve().parents[2]
SECRET = "test-secret-0123456789"
_IN = {Channel.UART_RX: "rx", Channel.OTA_CONTROL: "ctl", Channel.OTA_IMAGE: "img"}
_OUT = {"tx": Channel.UART_TX, "ctl": Channel.OTA_CONTROL}


def _openssl_flags() -> list[str]:
    if shutil.which("pkg-config"):
        env = dict(os.environ)
        brew = Path("/opt/homebrew/opt/openssl@3/lib/pkgconfig")
        if brew.is_dir():
            env["PKG_CONFIG_PATH"] = f"{brew}:{env.get('PKG_CONFIG_PATH', '')}"
        found = subprocess.run(["pkg-config", "--cflags", "--libs", "libcrypto"], capture_output=True, text=True, env=env)
        if found.returncode == 0:
            return found.stdout.split()
    prefix = Path("/opt/homebrew/opt/openssl@3")
    return [f"-I{prefix}/include", f"-L{prefix}/lib", "-lcrypto"] if prefix.is_dir() else ["-lcrypto"]


@pytest.fixture(scope="session")
def sim_binary(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """Builds the real firmware core for the host, so the tests exercise both ends of the protocol."""
    out = tmp_path_factory.mktemp("sim") / "sim"
    sources = [ROOT / "test/host/sim.cpp", *sorted((ROOT / "src/core").glob("*.cpp"))]
    command = [os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror", f"-I{ROOT / 'src'}"]
    subprocess.run([*command, *map(str, sources), *_openssl_flags(), "-o", str(out)], check=True)
    return out


class SimDevice:
    """A Connector whose link talks to the simulator process."""

    def __init__(self, binary: Path) -> None:
        self.binary = binary
        self.process: asyncio.subprocess.Process | None = None
        self.flashed: int | None = None
        self.connections = 0
        self.written: list[tuple[Channel, bytes]] = []
        self.corrupt: Callable[[Channel, bytes], bytes] = lambda _, data: data
        self._subscribers: dict[Channel, OnBytes] = {}
        self._on_disconnect: Callable[[], None] = lambda: None
        self._reader: asyncio.Task[None] | None = None

    @property
    def payload_size(self) -> int:
        return 100

    async def connect(self, on_disconnect: Callable[[], None]) -> Link:
        if self.process is None or self.process.returncode is not None:
            self.process = await asyncio.create_subprocess_exec(
                str(self.binary), SECRET, stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE, limit=1 << 20
            )
            self._reader = asyncio.create_task(self._read(self.process))
        self._on_disconnect = on_disconnect
        self.connections += 1
        await self._line("C")
        return self

    async def _read(self, process: asyncio.subprocess.Process) -> None:
        assert process.stdout
        async for raw in process.stdout:
            kind, *rest = raw.decode().split()
            if kind == "R":
                self.flashed = int(rest[0])
                await process.wait()
                self._on_disconnect()
            else:
                callback = self._subscribers.get(_OUT[rest[0]])
                if callback:
                    callback(bytes.fromhex(rest[1]))

    async def _line(self, line: str) -> None:
        if self.process is None or self.process.returncode is not None or self.process.stdin is None:
            raise LinkError("the device is gone")
        self.process.stdin.write(f"{line}\n".encode())
        await self.process.stdin.drain()

    async def write(self, channel: Channel, data: bytes, *, response: bool) -> None:
        self.written.append((channel, data))
        await self._line(f"W {_IN[channel]} {self.corrupt(channel, data).hex()}")

    async def subscribe(self, channel: Channel, on_bytes: OnBytes) -> None:
        self._subscribers[channel] = on_bytes

    async def unsubscribe(self, channel: Channel) -> None:
        self._subscribers.pop(channel, None)

    async def close(self) -> None:
        self._subscribers.clear()

    async def drop(self) -> None:
        """The radio link falls; the device keeps running."""
        await self._line("D")
        self._on_disconnect()

    async def shutdown(self) -> None:
        if self.process and self.process.returncode is None:
            self.process.kill()
            await self.process.wait()
        if self._reader:
            await self._reader


@pytest.fixture
async def device(sim_binary: Path) -> AsyncIterator[SimDevice]:
    sim = SimDevice(sim_binary)
    yield sim
    await sim.shutdown()


@pytest.fixture
async def session(device: SimDevice) -> AsyncIterator[Session]:
    running = Session(device, retry_delay=0.05)
    task = asyncio.create_task(running.run())
    assert await running.wait_ready(5)
    yield running
    task.cancel()
    await asyncio.gather(task, return_exceptions=True)
