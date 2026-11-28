from __future__ import annotations

import asyncio

from conftest import SimDevice

from ble_bridge.protocol import Channel
from ble_bridge.session import Session


async def test_the_device_describes_itself(session: Session) -> None:
    manifest = session.manifest
    assert manifest and (manifest.name, manifest.firmware, manifest.ota) == ("sim", "9.9", True)
    assert [c.name for c in manifest.commands] == ["echo", "move", "count", "spam", "report"]
    assert [c.name for c in manifest.commands if c.hazard] == ["move"]
    assert [(p.name, p.type, p.value) for p in manifest.params] == [("speed", "int", 10), ("gain", "float", 1.5), ("armed", "bool", False)]


async def test_reply_carries_exactly_the_command_output(session: Session) -> None:
    first, second = await asyncio.gather(session.send("echo alpha  beta"), session.send("echo gamma"))
    assert (first.ok, first.output) == (True, "alpha  beta\n")
    assert (second.ok, second.output) == (True, "gamma\n")


async def test_errors_come_back_as_errors(session: Session) -> None:
    assert (await session.send("nope")).error.startswith("unknown command")
    assert (await session.send("move far")).error == "usage: move <mm>"
    assert (await session.send("echo a\nmove 5")).error == "a command is a single line"


async def test_parameters_are_checked_and_mirrored(session: Session) -> None:
    assert (await session.send("set speed 55")).output == "speed=55\n"
    assert session.manifest and session.manifest.params[0].value == 55
    assert (await session.send("set speed 101")).error == "out of range"
    assert (await session.send("set speed 5x")).error == "expected an integer"
    assert (await session.send("set gain nan")).error == "expected a number"
    assert (await session.send("set armed on")).ok
    assert (await session.send("get")).output == "speed=55\ngain=1.5\narmed=on\n"


async def test_stop_interrupts_and_cancels_what_was_queued(session: Session) -> None:
    counting = asyncio.create_task(session.send("count 500"))
    match, _ = await session.expect("^3$", 5, since=0)
    assert match
    stop = await session.send("stop", 5)
    result = await counting
    assert stop.ok and not result.ok and result.error == "stopped"
    assert (await session.send("echo after")).ok


async def test_commands_queued_on_the_device_before_a_stop_are_cancelled(session: Session, device: SimDevice) -> None:
    mark = session.log.end
    await device.write(Channel.UART_RX, b"#900 count 500\n", response=True)
    assert (await session.expect("^2$", 5, since=mark))[0]
    await device.write(Channel.UART_RX, b"move 7\nstop\n", response=True)
    match, _ = await session.expect("cancelled by stop", 5, since=mark)
    assert match and "moved 7" not in session.log.since(mark)


async def test_a_client_that_sends_no_newline_gets_its_line_run_after_a_pause(device: SimDevice) -> None:
    received = bytearray()
    await device.connect(lambda: None)
    await device.subscribe(Channel.UART_TX, received.extend)
    await device.write(Channel.UART_RX, b"echo lonely", response=True)
    async with asyncio.timeout(5):
        while b"lonely\n" not in received:
            await asyncio.sleep(0.02)


async def test_a_stalled_line_is_not_run_in_pieces(session: Session, device: SimDevice) -> None:
    mark = session.log.end
    await device.write(Channel.UART_RX, b"move 5", response=True)
    await asyncio.sleep(0.5)
    await device.write(Channel.UART_RX, b"00\n", response=True)
    assert (await session.expect("^moved 500$", 5, since=mark))[0]
    assert "moved 5\n" not in session.log.since(mark)


async def test_a_second_description_keeps_the_parameters(session: Session, device: SimDevice) -> None:
    mark = session.log.end
    await device.write(Channel.UART_RX, b"!hello\n", response=True)
    assert (await session.expect("5 commands, 3 parameters", 5, since=mark))[0]


async def test_an_overlong_line_is_dropped_and_reported(session: Session, device: SimDevice) -> None:
    mark = session.log.end
    await device.write(Channel.UART_RX, b"echo " + b"x" * 300 + b"\n", response=True)
    assert (await session.expect("dropped 1 input lines", 5, since=mark))[0]


async def test_output_beyond_the_queue_is_reported_and_the_reply_still_arrives(session: Session) -> None:
    mark = session.log.end
    assert (await session.send("spam")).ok
    assert (await session.expect(r"lost \d+ bytes", 5, since=mark))[0]


async def test_telemetry_is_kept_apart_from_the_log(session: Session) -> None:
    mark = session.log.end
    assert (await session.send("report")).output == ""
    assert session.data == {"distance": 42, "state": 'ok "quoted" é'}
    assert "distance" not in session.log.since(mark)


async def test_a_timeout_says_the_command_may_still_run(session: Session) -> None:
    result = await session.send("count 500", 0.2)
    assert not result.ok and "may still be running" in result.error and result.output.startswith("1\n")
    assert (await session.send("stop")).ok


async def test_disconnection_fails_the_pending_command_and_reconnects(session: Session, device: SimDevice) -> None:
    counting = asyncio.create_task(session.send("count 500"))
    assert (await session.expect("^2$", 5, since=0))[0]
    await device.drop()
    assert (await counting).error.startswith("disconnected")
    assert await session.wait_ready(5) and device.connections == 2
    # The device handler is still counting until it sees a stop.
    assert (await session.send("stop")).ok
    assert (await session.send("echo back")).output == "back\n"
