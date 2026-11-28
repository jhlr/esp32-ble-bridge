from __future__ import annotations

from collections.abc import AsyncIterator
from pathlib import Path

import aiohttp
import pytest
from aiohttp.test_utils import TestServer
from conftest import SECRET, SimDevice
from mcp import Client as McpClient

from ble_bridge import mcp_server
from ble_bridge.client import Client
from ble_bridge.server import create_app
from ble_bridge.session import Session


@pytest.fixture
async def url(session: Session) -> AsyncIterator[str]:
    server = TestServer(create_app(session, SECRET), host="127.0.0.1")
    await server.start_server()
    yield str(server.make_url("")).rstrip("/")
    await server.close()


async def test_http_round_trip(url: str) -> None:
    client = Client(url)
    assert (await client.status())["can_flash"] is True
    mark = (await client.status())["next"]
    assert (await client.send("echo hi"))["output"] == "hi\n"
    assert (await client.expect("^hi$", 2, since=mark))["match"] == "hi"
    assert "hi" in (await client.log(mark))["text"]


@pytest.mark.parametrize(
    ("headers", "body", "status"),
    [
        ({"Origin": "https://example.org", "Content-Type": "application/json"}, '{"command": "move 1"}', 403),
        ({"Host": "rebound.example.org", "Content-Type": "application/json"}, '{"command": "move 1"}', 403),
        ({"Content-Type": "text/plain"}, '{"command": "move 1"}', 415),
        ({"Content-Type": "application/json"}, "[]", 400),
        ({"Content-Type": "application/json"}, "{", 400),
    ],
)
async def test_browsers_and_malformed_requests_are_refused(
    url: str, session: Session, headers: dict[str, str], body: str, status: int
) -> None:
    async with aiohttp.ClientSession() as http, http.post(f"{url}/send", data=body, headers=headers) as response:
        assert response.status == status
    assert "moved" not in session.log.since(0)


async def test_flash_through_http(url: str, tmp_path: Path, device: SimDevice) -> None:
    firmware = tmp_path / "firmware.bin"
    firmware.write_bytes(bytes(5000))
    assert await Client(url).flash(str(firmware)) == {"ok": True}


async def test_mcp_tools_come_from_the_device(url: str) -> None:
    async with McpClient(mcp_server.build(Client(url))) as mcp:
        tools = {tool.name: tool for tool in (await mcp.list_tools()).tools}
        assert {"send_command", "stop", "flash_firmware", "cmd_echo", "cmd_move"} <= tools.keys()
        move, echo = tools["cmd_move"].annotations, tools["cmd_echo"].annotations
        assert move and move.destructive_hint and echo and not echo.destructive_hint
        reply = await mcp.call_tool("cmd_echo", {"args": "from an agent"})
        assert not reply.is_error and "from an agent" in reply.content[0].model_dump()["text"]
        assert (await mcp.call_tool("cmd_move", {"args": "x"})).is_error
