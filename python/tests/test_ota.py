from __future__ import annotations

import asyncio

import pytest
from conftest import SECRET, SimDevice

from ble_bridge.ota import OtaError
from ble_bridge.protocol import Channel
from ble_bridge.session import Session

IMAGE = bytes(range(256)) * 40  # more than two acknowledgement windows


async def test_a_signed_image_is_written_and_the_device_restarts(session: Session, device: SimDevice) -> None:
    progress: list[int] = []
    await session.flash(IMAGE, SECRET, lambda sent, _: progress.append(sent), pace=0)
    async with asyncio.timeout(5):
        while device.flashed is None:
            await asyncio.sleep(0.02)
    assert device.flashed == len(IMAGE) and progress[-1] == len(IMAGE) and len(progress) == 3


async def test_a_wrong_secret_is_refused(session: Session) -> None:
    with pytest.raises(OtaError, match="wrong secret"):
        await session.flash(IMAGE, "not-the-secret-at-all", pace=0)
    assert (await session.send("echo alive")).ok


async def test_a_recorded_start_message_cannot_be_replayed(session: Session, device: SimDevice) -> None:
    device.corrupt = lambda channel, data: bytes([data[0] ^ 1]) + data[1:] if channel is Channel.OTA_IMAGE else data
    with pytest.raises(OtaError):
        await session.flash(IMAGE[:100], SECRET, pace=0)  # authenticates, then fails on purpose
    recorded = next(data for channel, data in device.written if channel is Channel.OTA_CONTROL and data[0] == 1)
    replies: asyncio.Queue[bytes] = asyncio.Queue()
    await device.subscribe(Channel.OTA_CONTROL, replies.put_nowait)
    for message, expected in ((b"\x03", None), (recorded, b"\x1f\x01"), (b"\x00", b"\x13"), (recorded, b"\x1f\x02")):
        await device.write(Channel.OTA_CONTROL, message, response=True)
        if expected:
            async with asyncio.timeout(5):
                assert (await replies.get()).startswith(expected)


async def test_a_corrupted_image_is_refused(session: Session, device: SimDevice) -> None:
    device.corrupt = lambda channel, data: bytes([data[0] ^ 1]) + data[1:] if channel is Channel.OTA_IMAGE else data
    with pytest.raises(OtaError, match="sha256"):
        await session.flash(IMAGE, SECRET, pace=0)
    assert device.flashed is None


async def test_a_failed_update_leaves_the_device_usable_at_once(session: Session, device: SimDevice) -> None:
    device.corrupt = lambda channel, data: data[:-1] if channel is Channel.OTA_IMAGE else data  # bytes lost on air
    with pytest.raises(OtaError, match="stopped answering"):
        await session.flash(IMAGE, SECRET, pace=0, timeout=0.3)
    assert (await session.send("echo usable", 2)).output == "usable\n"


async def test_an_image_larger_than_the_partition_is_refused(session: Session) -> None:
    with pytest.raises(OtaError, match="size"):
        await session.flash(bytes(200_001), SECRET, pace=0)
