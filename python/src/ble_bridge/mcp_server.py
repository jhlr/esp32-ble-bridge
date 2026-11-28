"""MCP server (stdio) over a running bridge. Each command the device declares becomes a tool."""

from __future__ import annotations

import json
from collections.abc import Awaitable, Callable
from typing import Any

from mcp import types
from mcp.server.context import ServerRequestContext
from mcp.server.lowlevel import NotificationOptions, Server
from mcp.server.stdio import stdio_server

from .client import BridgeDown, Client

COMMAND_PREFIX = "cmd_"
_Arguments = dict[str, Any]


def _schema(required: tuple[str, ...] = (), **properties: dict[str, str]) -> dict[str, object]:
    return {"type": "object", "properties": properties, "required": list(required)}


_TIMEOUT = {"type": "number", "description": "seconds to wait for the command to finish (default 10)"}
_SINCE = {"type": "integer", "description": "log offset returned as 'next' by an earlier call"}
_READ = types.ToolAnnotations(read_only_hint=True)


_Action = Callable[[Client, _Arguments], Awaitable[dict[str, Any]]]


def _timeout(arguments: _Arguments) -> float:
    return float(arguments.get("timeout", 10.0))


async def _device_info(client: Client, _: _Arguments) -> dict[str, Any]:
    status = await client.status()
    return {**status, "description": await client.info() if status["connected"] else None}


_TOOLS: tuple[tuple[types.Tool, _Action], ...] = (
    (
        types.Tool(
            name="device_info",
            description="Connection state and the device's own description: commands, live parameters and their values.",
            input_schema=_schema(),
            annotations=_READ,
        ),
        _device_info,
    ),
    (
        types.Tool(
            name="send_command",
            description='Run one command line on the device, e.g. "set speed 40" or "help". Returns its outcome and output.',
            input_schema=_schema(("command",), command={"type": "string"}, timeout=_TIMEOUT),
        ),
        lambda client, a: client.send(str(a["command"]), _timeout(a)),
    ),
    (
        types.Tool(
            name="stop",
            description="Interrupt the running command and cancel queued ones. Use it whenever something looks wrong.",
            input_schema=_schema(),
        ),
        lambda client, a: client.send("stop", _timeout(a)),
    ),
    (
        types.Tool(
            name="read_log",
            description="Text printed by the device. Pass 'since' to read only what is new; 'wait' blocks until something arrives.",
            input_schema=_schema(since=_SINCE, wait={"type": "number", "description": "seconds"}),
            annotations=_READ,
        ),
        lambda client, a: client.log(int(a.get("since", 0)), float(a.get("wait", 0.0))),
    ),
    (
        types.Tool(
            name="wait_for",
            description="Block until a regular expression appears in the device output.",
            input_schema=_schema(("pattern",), pattern={"type": "string"}, timeout=_TIMEOUT, since=_SINCE),
            annotations=_READ,
        ),
        lambda client, a: client.expect(str(a["pattern"]), _timeout(a), a.get("since")),
    ),
    (
        types.Tool(
            name="device_data",
            description="Latest telemetry values reported by the device.",
            input_schema=_schema(),
            annotations=_READ,
        ),
        lambda client, _: client.data(),
    ),
)

# Listed only when the bridge says the update is possible.
_FLASH: tuple[types.Tool, _Action] = (
    types.Tool(
        name="flash_firmware",
        description="Replace the device firmware over BLE with a .bin file; the device restarts.",
        input_schema=_schema(("path",), path={"type": "string", "description": "absolute path to the firmware .bin"}),
        annotations=types.ToolAnnotations(destructive_hint=True),
    ),
    lambda client, a: client.flash(str(a["path"])),
)

_ACTIONS: dict[str, _Action] = {tool.name: action for tool, action in (*_TOOLS, _FLASH)}


def command_tools(info: dict[str, Any]) -> list[types.Tool]:
    return [
        types.Tool(
            name=COMMAND_PREFIX + command["name"],
            description=f"{command['help']} Usage: {command['name']} {command['args']}".strip()
            + (" (moves hardware or is hard to undo)" if command["hazard"] else ""),
            input_schema=_schema(args={"type": "string", "description": command["args"]}, timeout=_TIMEOUT),
            annotations=types.ToolAnnotations(destructive_hint=command["hazard"]),
        )
        for command in info.get("commands", [])
        if command["name"] != "stop"
    ]


async def list_tools(client: Client) -> list[types.Tool]:
    fixed = [tool for tool, _ in _TOOLS]
    try:
        status = await client.status()
        info = await client.info()
    except BridgeDown:
        return fixed
    flash = [_FLASH[0]] if status.get("can_flash") else []
    return fixed + flash + command_tools(info)


async def call(client: Client, name: str, arguments: _Arguments) -> tuple[dict[str, Any], bool]:
    """Runs a tool. Returns the payload and whether it is an error."""
    if name.startswith(COMMAND_PREFIX):
        line = f"{name.removeprefix(COMMAND_PREFIX)} {arguments.get('args', '')}"
        result = await client.send(line, _timeout(arguments))
    elif name in _ACTIONS:
        result = await _ACTIONS[name](client, arguments)
    else:
        return {"error": f"unknown tool: {name}"}, True
    return result, result.get("ok") is False


def build(client: Client) -> Server[Any]:
    announced: list[str] | None = None

    async def on_list_tools(context: ServerRequestContext[Any], params: types.PaginatedRequestParams | None) -> types.ListToolsResult:
        nonlocal announced
        tools = await list_tools(client)
        announced = [tool.model_dump_json() for tool in tools]
        return types.ListToolsResult(tools=tools)

    async def on_call_tool(context: ServerRequestContext[Any], params: types.CallToolRequestParams) -> types.CallToolResult:
        try:
            payload, failed = await call(client, params.name, dict(params.arguments or {}))
        except (BridgeDown, KeyError, ValueError) as error:
            payload, failed = {"error": str(error)}, True
        # The device (or its firmware) may have changed since the tools were listed.
        if announced is not None and announced != [tool.model_dump_json() for tool in await list_tools(client)]:
            await context.session.send_tool_list_changed()
        text = json.dumps(payload, ensure_ascii=False)
        return types.CallToolResult(content=[types.TextContent(type="text", text=text)], is_error=failed)

    return Server(
        "esp32-ble-bridge",
        instructions="Controls a physical device over BLE. Read device_info first; call stop if anything looks wrong.",
        on_list_tools=on_list_tools,
        on_call_tool=on_call_tool,
    )


async def serve(url: str | None = None) -> None:
    server = build(Client(url))
    async with stdio_server() as (read, write):
        await server.run(read, write, server.create_initialization_options(NotificationOptions(tools_changed=True)))
