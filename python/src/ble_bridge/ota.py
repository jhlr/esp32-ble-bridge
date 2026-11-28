"""Signed firmware update over an open link (docs/protocol.md)."""

from __future__ import annotations

import asyncio
import hashlib
import hmac
import struct
from collections.abc import Callable
from enum import IntEnum

from .link import Link, LinkError
from .protocol import Channel

NONCE_SIZE = 16
_REASONS = {
    1: "protocol",
    2: "wrong secret",
    3: "size (does not fit in the partition)",
    4: "flash write",
    5: "sha256 mismatch",
    6: "invalid image",
}


class Op(IntEnum):
    HELLO = 0x00
    START = 0x01
    END = 0x02
    ABORT = 0x03


class Event(IntEnum):
    READY = 0x10
    ACK = 0x11
    DONE = 0x12
    NONCE = 0x13
    ERROR = 0x1F


class OtaError(Exception):
    """The update did not finish; the message says why."""


def start_message(image: bytes, secret: str, nonce: bytes) -> bytes:
    """0x01 | size u32 | sha256 | HMAC-SHA256(secret, nonce || size || sha256). The nonce prevents replays."""
    size = struct.pack("<I", len(image))
    digest = hashlib.sha256(image).digest()
    return bytes([Op.START]) + size + digest + hmac.new(secret.encode(), nonce + size + digest, hashlib.sha256).digest()


async def flash(
    link: Link,
    image: bytes,
    secret: str,
    progress: Callable[[int, int], None] | None = None,
    pace: float = 0.012,
    timeout: float = 10.0,
) -> None:
    if not image:
        raise OtaError("empty image")
    replies: asyncio.Queue[bytes] = asyncio.Queue()

    async def expect(event: Event, size: int) -> bytes:
        while True:
            try:
                async with asyncio.timeout(timeout):
                    reply = await replies.get()
            except TimeoutError:
                raise OtaError(f"the device stopped answering (waiting for {event.name})") from None
            if reply[:1] == bytes([Event.ERROR]) and len(reply) >= 5:
                reason = int.from_bytes(reply[1:5], "little")
                raise OtaError(f"the device refused: {_REASONS.get(reason, reason)}")
            if reply[:1] == bytes([event]) and len(reply) >= 1 + size:
                return reply[1 : 1 + size]

    async def expect_u32(event: Event) -> int:
        return int.from_bytes(await expect(event, 4), "little")

    async def command(op: Op) -> None:
        await link.write(Channel.OTA_CONTROL, bytes([op]), response=True)

    completed = False
    try:
        await link.subscribe(Channel.OTA_CONTROL, replies.put_nowait)
        await command(Op.HELLO)
        nonce = await expect(Event.NONCE, NONCE_SIZE)
        await link.write(Channel.OTA_CONTROL, start_message(image, secret, nonce), response=True)
        window = await expect_u32(Event.READY)
        sent = 0
        while sent < len(image):
            window_end = min(sent + window, len(image))
            while sent < window_end:
                chunk = image[sent : min(sent + link.payload_size, window_end)]
                await link.write(Channel.OTA_IMAGE, chunk, response=False)
                sent += len(chunk)
                # Writes without response have no flow control on some hosts (macOS drops packets when flooded).
                await asyncio.sleep(pace)
            confirmed = await expect_u32(Event.ACK)
            if confirmed != sent:
                raise OtaError(f"bytes lost: sent {sent}, device wrote {confirmed}")
            if progress:
                progress(sent, len(image))
        await command(Op.END)
        await expect(Event.DONE, 4)
        completed = True
    finally:
        if not completed:  # otherwise the device ignores commands until its idle timeout
            try:
                await command(Op.ABORT)
            except LinkError:
                pass  # the link is gone, and the device aborts on disconnection
        try:
            await link.unsubscribe(Channel.OTA_CONTROL)
        except LinkError:
            pass  # the device restarts and drops the link right after DONE
