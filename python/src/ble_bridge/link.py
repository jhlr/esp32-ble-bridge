"""Transport. `Link` is what the session needs; `BleConnector` implements it with bleak."""

from __future__ import annotations

from collections.abc import Callable
from typing import Protocol

from bleak import BleakClient, BleakScanner
from bleak.backends.characteristic import BleakGATTCharacteristic
from bleak.backends.device import BLEDevice
from bleak.exc import BleakError

from .protocol import UART_SERVICE, Channel

OnBytes = Callable[[bytes], None]


class LinkError(Exception):
    """The transport failed: not found, dropped or refused."""


class Link(Protocol):
    @property
    def payload_size(self) -> int: ...

    async def write(self, channel: Channel, data: bytes, *, response: bool) -> None: ...

    async def subscribe(self, channel: Channel, on_bytes: OnBytes) -> None: ...

    async def unsubscribe(self, channel: Channel) -> None: ...

    async def close(self) -> None: ...


class Connector(Protocol):
    async def connect(self, on_disconnect: Callable[[], None]) -> Link: ...


async def scan(timeout: float = 5.0) -> list[tuple[BLEDevice, str]]:
    """Devices advertising the UART service, with their advertised names."""
    found = await BleakScanner.discover(timeout=timeout, return_adv=True)
    return [
        (device, advertisement.local_name or device.name or "?")
        for device, advertisement in found.values()
        if UART_SERVICE in (uuid.lower() for uuid in advertisement.service_uuids)
    ]


class BleLink:
    def __init__(self, client: BleakClient) -> None:
        self._client = client

    @property
    def payload_size(self) -> int:
        return max(20, min(self._client.mtu_size - 3, 244))

    async def write(self, channel: Channel, data: bytes, *, response: bool) -> None:
        try:
            await self._client.write_gatt_char(channel.value, data, response=response)
        except (BleakError, OSError, TimeoutError) as error:
            raise LinkError(f"write failed: {error}") from error

    async def subscribe(self, channel: Channel, on_bytes: OnBytes) -> None:
        def forward(_: BleakGATTCharacteristic, data: bytearray) -> None:
            on_bytes(bytes(data))

        try:
            await self._client.start_notify(channel.value, forward)
        except (BleakError, ValueError, OSError, TimeoutError) as error:
            raise LinkError(f"subscribe failed: {error}") from error

    async def unsubscribe(self, channel: Channel) -> None:
        if not self._client.is_connected:
            return  # a dropped link has no subscriptions left
        try:
            await self._client.stop_notify(channel.value)
        except (BleakError, ValueError, OSError, TimeoutError) as error:
            raise LinkError(f"unsubscribe failed: {error}") from error

    async def close(self) -> None:
        try:
            await self._client.disconnect()
        except (BleakError, OSError, TimeoutError) as error:
            raise LinkError(f"disconnect failed: {error}") from error


class BleConnector:
    """Finds the device by address, by name, or (neither given) the only one advertising the service."""

    def __init__(self, name: str | None = None, address: str | None = None, scan_timeout: float = 10.0) -> None:
        self.name = name
        self.address = address
        self._scan_timeout = scan_timeout

    async def _find(self) -> BLEDevice:
        if self.address:
            device = await BleakScanner.find_device_by_address(self.address, timeout=self._scan_timeout)
        elif self.name:
            device = await BleakScanner.find_device_by_name(self.name, timeout=self._scan_timeout)
        else:
            found = await scan(self._scan_timeout)
            if len(found) > 1:
                raise LinkError(f"several devices: {', '.join(name for _, name in found)}; choose one with --name")
            device = found[0][0] if found else None
        if device is None:
            raise LinkError(f"{self.address or self.name or 'no device'} not found (powered on, in range, not connected elsewhere?)")
        return device

    async def connect(self, on_disconnect: Callable[[], None]) -> Link:
        try:
            client = BleakClient(await self._find(), disconnected_callback=lambda _: on_disconnect())
            await client.connect()
        except (BleakError, OSError, TimeoutError) as error:
            raise LinkError(f"connection failed: {error}") from error
        return BleLink(client)
